// Ethernet II + IPv4 (IHL 5..15) + UDP parser (docs/architecture.md 4.3).
//
// Cut-through: payload is realigned to lane 0 and leaves one cycle after the beat that completes
// each output word (two for a residue left by the frame's last beat, or a payload that fits in the
// first beat). The UDP payload starts at byte 22 + 4*IHL, so only two alignments exist:
// lane 2 (odd IHL) and lane 6 (even IHL).
//
// The final output word is released only once the frame end is known: when Ethernet padding follows
// the payload, that word waits for rx_tlast so a late rx_tuser_err is never missed.
//
// udp_ts belongs to the latest rx beat in the word. A message that ends in the part of the word
// carried over from the previous beat is therefore stamped one rx beat after its true arrival; the
// last message of a datagram is always exact.
//
// Every frame increments stat_rx_pkt_cnt and exactly one of pass / drop_*, at its rx_tlast beat.
// First match wins:
//   header incomplete (includes < 42 B) : err if rx_tuser_err was seen, else len
//   ethertype != 0x0800                 : eth
//   version != 4 or IHL < 5             : ip
//   IPv4 header checksum                : csum
//   MF or fragment offset               : frag
//   protocol != 17                      : udp
//   destination IP filter               : ip
//   destination port filter             : udp
//   total_len / udp_len inconsistent    : len
//   rx_tuser_err                        : err  \ payload bytes already received are still
//   frame ends inside the UDP payload   : len  / delivered, closed with udp_tuser_err
// A valid datagram with an empty payload counts as pass and produces no output beat.
// The UDP checksum is not verified.
module tf_eth_udp_parser (
    input  logic        clk,
    input  logic        rst,

    input  logic        cfg_filter_ip_en,
    input  logic [31:0] cfg_dst_ip,
    input  logic        cfg_filter_port_en,
    input  logic [15:0] cfg_dst_port,

    input  logic        rx_valid,
    output logic        rx_ready,
    input  logic [63:0] rx_tdata,
    input  logic [7:0]  rx_tkeep,
    input  logic        rx_tlast,
    input  logic        rx_tuser_err,
    input  logic [31:0] rx_ts,

    output logic        udp_valid,
    input  logic        udp_ready,
    output logic [63:0] udp_tdata,
    output logic [7:0]  udp_tkeep,
    output logic        udp_tlast,
    output logic        udp_tuser_err,
    output logic [31:0] udp_ts,         // rx_ts of the latest beat contributing to this word
    output logic [15:0] udp_len,        // payload bytes per the UDP header, stable for the packet

    output logic [31:0] stat_rx_pkt_cnt,
    output logic [31:0] stat_udp_pass_cnt,
    output logic [31:0] stat_drop_err_cnt,
    output logic [31:0] stat_drop_eth_cnt,
    output logic [31:0] stat_drop_ip_cnt,
    output logic [31:0] stat_drop_csum_cnt,
    output logic [31:0] stat_drop_frag_cnt,
    output logic [31:0] stat_drop_udp_cnt,
    output logic [31:0] stat_drop_len_cnt
);
    typedef enum logic [2:0] {
        ST_HDR,     // collecting headers
        ST_PAY,     // streaming payload, res_q holds a partial word
        ST_HOLD,    // payload complete, res_q holds the final word until rx_tlast
        ST_FLUSH,   // send res_q as the final word, rx stalled for one cycle
        ST_DRAIN    // discarding the rest of the frame
    } state_e;

    typedef enum logic [2:0] {
        RSN_PASS, RSN_ERR, RSN_ETH, RSN_IP, RSN_CSUM, RSN_FRAG, RSN_UDP, RSN_LEN
    } reason_e;

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
    endfunction

    function automatic logic udp_len_ok(input logic [15:0] len, input logic [15:0] ip_payload);
        udp_len_ok = (len[15:3] != 13'd0) && (len <= ip_payload);
    endfunction

    // Number of valid bytes in an MSB-first contiguous keep mask.
    function automatic logic [3:0] keep_to_nb(input logic [7:0] keep);
        casez (keep)
            8'b1111_1111: keep_to_nb = 4'd8;
            8'b1111_1110: keep_to_nb = 4'd7;
            8'b1111_110?: keep_to_nb = 4'd6;
            8'b1111_10??: keep_to_nb = 4'd5;
            8'b1111_0???: keep_to_nb = 4'd4;
            8'b1110_????: keep_to_nb = 4'd3;
            8'b110?_????: keep_to_nb = 4'd2;
            8'b10??_????: keep_to_nb = 4'd1;
            default:      keep_to_nb = 4'd0;
        endcase
    endfunction

    function automatic logic [7:0] nb_to_keep(input logic [3:0] nb);
        case (nb)
            4'd0:    nb_to_keep = 8'h00;
            4'd1:    nb_to_keep = 8'h80;
            4'd2:    nb_to_keep = 8'hC0;
            4'd3:    nb_to_keep = 8'hE0;
            4'd4:    nb_to_keep = 8'hF0;
            4'd5:    nb_to_keep = 8'hF8;
            4'd6:    nb_to_keep = 8'hFC;
            4'd7:    nb_to_keep = 8'hFE;
            default: nb_to_keep = 8'hFF;
        endcase
    endfunction

    state_e      state_q, state_d;
    reason_e     drop_rsn_q, drop_rsn_d;

    // Header fields
    logic [3:0]  beat_q;            // beat index within the frame, saturates at 15
    logic        err_q;             // rx_tuser_err seen earlier in this frame
    logic [3:0]  ihl_q;
    logic [3:0]  hdr_left_q;        // beats before the one that ends the UDP header
    logic        ip_tail_q;         // this beat carries the end of the IPv4 header
    logic        sum_one_q;         // ... and only its first 16-bit word belongs to it (odd IHL)
    logic        at_hdr_last_q;     // this beat ends the UDP header and starts the payload
    logic [20:0] sum_q;             // 30 words * 0xFFFF fits in 21 bits, folded once at the end
    logic [15:0] total_len_q;
    logic [15:0] ip_pay_q;          // total_len - IHL*4
    logic        ip_len_ok_q;
    logic        frag_q;
    logic        proto_ok_q;
    logic        ip_hi_ok_q, ip_lo_ok_q;    // destination IP halves match cfg_dst_ip
    logic        dport_ok_q;                // odd IHL: destination port matches
    logic        ulen_ok_q;                 // odd IHL: udp_len is consistent
    logic [15:0] ulen_q;                    // odd IHL: udp_len

    // Payload
    logic [15:0] plen_q;
    logic [15:0] pay_rem_q, pay_rem_d;  // payload bytes still to be received
    logic [63:0] res_q, res_d;          // residue or held final word, left aligned
    logic [3:0]  res_nb_q, res_nb_d;    // byte count, only meaningful in ST_HOLD / ST_FLUSH
    logic [31:0] res_ts_q;
    logic        res_err_q, res_err_d;
    logic        res_load;
    logic        more_q, more_d;        // ST_FLUSH: frame not finished yet, drain it afterwards

    logic        out_free, take;
    assign out_free = !udp_valid || udp_ready;
    assign rx_ready = out_free && (state_q != ST_FLUSH);
    assign take     = rx_valid && rx_ready;

    logic [3:0]  nb;
    logic        err_now;
    assign nb      = rx_tlast ? keep_to_nb(rx_tkeep) : 4'd8;
    assign err_now = err_q || rx_tuser_err;

    // -------------------------------------------------------------------------
    // Header checks, evaluated on the beat that completes the UDP header
    // -------------------------------------------------------------------------
    logic        odd;               // odd IHL: payload starts at lane 2, else lane 6
    logic [3:0]  sh, room;          // payload start lane; payload lanes in the first payload beat
    logic        hdr_done;
    logic        dport_ok, ulen_ok;
    logic [15:0] ulen;
    logic        csum_ok;
    reason_e     hdr_rsn;

    assign odd         = ihl_q[0];
    assign sh          = odd ? 4'd2 : 4'd6;
    assign room        = odd ? 4'd6 : 4'd2;
    assign hdr_done    = at_hdr_last_q && (nb >= sh);
    // With an odd IHL the port and length arrived (and were checked) one beat earlier.
    assign dport_ok    = odd ? dport_ok_q : (rx_tdata[63:48] == cfg_dst_port);
    assign ulen        = odd ? ulen_q     : rx_tdata[47:32];
    assign ulen_ok     = odd ? ulen_ok_q  : udp_len_ok(rx_tdata[47:32], ip_pay_q);
    // Folding the carries back in must give 0xFFFF, i.e. sum[15:0] == 0xFFFF - sum[20:16].
    assign csum_ok     = (sum_q[15:0] == ~{11'd0, sum_q[20:16]});

    always_comb begin
        if      (!csum_ok)                                          hdr_rsn = RSN_CSUM;
        else if (frag_q)                                            hdr_rsn = RSN_FRAG;
        else if (!proto_ok_q)                                       hdr_rsn = RSN_UDP;
        else if (cfg_filter_ip_en && !(ip_hi_ok_q && ip_lo_ok_q))   hdr_rsn = RSN_IP;
        else if (cfg_filter_port_en && !dport_ok)                   hdr_rsn = RSN_UDP;
        else if (!(ip_len_ok_q && ulen_ok))                         hdr_rsn = RSN_LEN;
        else                                                        hdr_rsn = RSN_PASS;
    end

    // Ethertype, version and IHL all sit in beat 1.
    logic eth_ok, ip_ok;
    assign eth_ok = (rx_tdata[31:16] == 16'h0800);
    assign ip_ok  = (rx_tdata[15:12] == 4'd4) && (rx_tdata[11:8] >= 4'd5);

    // -------------------------------------------------------------------------
    // Realignment
    // -------------------------------------------------------------------------
    logic [63:0] beat_tail;         // payload lanes left over after completing a word
    logic [63:0] word;              // residue + leading lanes of the current beat
    logic [3:0]  first_room;        // lanes of the first payload beat that hold frame bytes
    logic [3:0]  first_nb;          // payload bytes in the first payload beat
    logic        first_short, first_fits, first_trunc;
    logic [3:0]  have;              // payload bytes in the current ST_PAY beat
    logic        pay_long, pay_ends, pay_trunc;
    logic [3:0]  word_nb;

    assign beat_tail   = odd ? {rx_tdata[47:0], 16'd0} : {rx_tdata[15:0], 48'd0};
    assign word        = odd ? {res_q[63:16], rx_tdata[63:48]} : {res_q[63:48], rx_tdata[63:16]};

    // udp_len 8..15 is a payload of 0..7 bytes, given by its low three bits. Only those can end in
    // the first payload beat, which has room for at most 6.
    assign first_short = (ulen[15:3] == 13'd1);
    assign first_room  = nb - sh;
    assign first_fits  = first_short && ({1'b0, ulen[2:0]} <= room);
    assign first_trunc = !first_short || ({1'b0, ulen[2:0]} > first_room);
    assign first_nb    = first_trunc ? first_room : {1'b0, ulen[2:0]};

    assign pay_long    = (pay_rem_q[15:4] != 12'd0);
    assign pay_ends    = !pay_long && (pay_rem_q[3:0] <= 4'd8);
    assign pay_trunc   = pay_long || (pay_rem_q[3:0] > nb);
    assign have        = pay_trunc ? nb : pay_rem_q[3:0];
    assign word_nb     = room + ((have < sh) ? have : sh);

    // -------------------------------------------------------------------------
    // Control
    // -------------------------------------------------------------------------
    logic        em_v, em_last, em_err;
    logic [63:0] em_data;
    logic [3:0]  em_nb;
    logic [31:0] em_ts;
    reason_e     fin_rsn;           // classification applied when rx_tlast is taken

    always_comb begin
        state_d    = state_q;
        drop_rsn_d = drop_rsn_q;
        pay_rem_d  = pay_rem_q;
        res_load   = take && ((state_q == ST_HDR) || (state_q == ST_PAY));
        res_d      = beat_tail;
        res_nb_d   = 4'd0;
        res_err_d  = 1'b0;
        em_v       = 1'b0;
        em_data    = word;
        em_nb      = 4'd8;
        em_last    = 1'b0;
        em_err     = 1'b0;
        em_ts      = rx_ts;
        more_d     = more_q;
        fin_rsn    = RSN_PASS;

        case (state_q)
            ST_HDR: if (take) begin
                if ((beat_q == 4'd1) && !(eth_ok && ip_ok)) begin
                    drop_rsn_d = eth_ok ? RSN_IP : RSN_ETH;
                    state_d    = ST_DRAIN;
                end else if (hdr_done) begin
                    if (hdr_rsn != RSN_PASS) begin
                        fin_rsn    = hdr_rsn;
                        drop_rsn_d = hdr_rsn;
                        state_d    = ST_DRAIN;
                    end else begin
                        pay_rem_d = ulen - (odd ? 16'd14 : 16'd10);     // udp_len - 8 - room
                        res_nb_d  = first_nb;
                        res_err_d = err_now || first_trunc;
                        if (err_now || rx_tlast) begin
                            fin_rsn    = err_now ? RSN_ERR : (first_trunc ? RSN_LEN : RSN_PASS);
                            drop_rsn_d = RSN_ERR;
                            more_d     = !rx_tlast;
                            state_d    = ST_FLUSH;
                        end else begin
                            state_d    = first_fits ? ST_HOLD : ST_PAY;
                        end
                    end
                end else begin
                    fin_rsn = err_now ? RSN_ERR : RSN_LEN;
                end
                if (rx_tlast && (state_d != ST_FLUSH)) state_d = ST_HDR;
                // Beat 1 rejects that end immediately are runts.
                if (rx_tlast && (beat_q == 4'd1)) fin_rsn = err_now ? RSN_ERR : RSN_LEN;
            end

            ST_PAY: if (take) begin
                em_v      = 1'b1;
                pay_rem_d = pay_rem_q - 16'd8;
                if (rx_tuser_err) begin
                    em_nb      = word_nb;
                    em_last    = 1'b1;
                    em_err     = 1'b1;
                    fin_rsn    = RSN_ERR;
                    drop_rsn_d = RSN_ERR;
                    state_d    = rx_tlast ? ST_HDR : ST_DRAIN;
                end else if (rx_tlast || pay_ends) begin
                    fin_rsn = pay_trunc ? RSN_LEN : RSN_PASS;
                    if (have <= sh) begin
                        // This word is the final one: send it now or hold it for the frame end.
                        em_v     = rx_tlast;
                        em_nb    = word_nb;
                        em_last  = 1'b1;
                        em_err   = pay_trunc;
                        res_d    = word;
                        res_nb_d = word_nb;
                        state_d  = rx_tlast ? ST_HDR : ST_HOLD;
                    end else begin
                        res_nb_d  = have - sh;
                        res_err_d = pay_trunc;
                        more_d    = 1'b0;
                        state_d   = rx_tlast ? ST_FLUSH : ST_HOLD;
                    end
                end
            end

            ST_HOLD: begin
                em_data = res_q;
                em_nb   = res_nb_q;
                em_ts   = res_ts_q;
                em_last = 1'b1;
                em_err  = rx_tuser_err;
                if (take && (rx_tlast || rx_tuser_err)) begin
                    em_v       = (res_nb_q != 4'd0);
                    fin_rsn    = rx_tuser_err ? RSN_ERR : RSN_PASS;
                    drop_rsn_d = RSN_ERR;
                    state_d    = rx_tlast ? ST_HDR : ST_DRAIN;
                end
            end

            ST_FLUSH: begin
                em_data = res_q;
                em_nb   = res_nb_q;
                em_ts   = res_ts_q;
                em_last = 1'b1;
                em_err  = res_err_q;
                if (out_free) begin
                    em_v    = (res_nb_q != 4'd0);
                    state_d = more_q ? ST_DRAIN : ST_HDR;
                end
            end

            ST_DRAIN: if (take && rx_tlast) begin
                if ((beat_q < 4'd5) || ((beat_q == 4'd5) && (nb < 4'd2))) begin
                    fin_rsn = err_now ? RSN_ERR : RSN_LEN;  // < 42 B
                end else begin
                    fin_rsn = drop_rsn_q;
                end
                state_d = ST_HDR;
            end

            default: state_d = ST_HDR;
        endcase
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            state_q       <= ST_HDR;
            drop_rsn_q    <= RSN_PASS;
            beat_q        <= 4'd0;
            err_q         <= 1'b0;
            ihl_q         <= 4'd5;
            hdr_left_q    <= 4'd0;
            ip_tail_q     <= 1'b0;
            sum_one_q     <= 1'b0;
            at_hdr_last_q <= 1'b0;
            sum_q         <= 21'd0;
            total_len_q   <= 16'd0;
            ip_pay_q      <= 16'd0;
            ip_len_ok_q   <= 1'b0;
            frag_q        <= 1'b0;
            proto_ok_q    <= 1'b0;
            ip_hi_ok_q    <= 1'b0;
            ip_lo_ok_q    <= 1'b0;
            dport_ok_q    <= 1'b0;
            ulen_ok_q     <= 1'b0;
            ulen_q        <= 16'd0;
            plen_q        <= 16'd0;
            pay_rem_q     <= 16'd0;
            res_q         <= 64'd0;
            res_nb_q      <= 4'd0;
            res_ts_q      <= 32'd0;
            res_err_q     <= 1'b0;
            more_q        <= 1'b0;
        end else begin
            state_q    <= state_d;
            drop_rsn_q <= drop_rsn_d;
            pay_rem_q  <= pay_rem_d;
            more_q     <= more_d;

            if (take) begin
                beat_q <= rx_tlast ? 4'd0 : ((beat_q == 4'd15) ? 4'd15 : beat_q + 4'd1);
                err_q  <= !rx_tlast && err_now;
            end

            if (res_load) begin
                res_q     <= res_d;
                res_nb_q  <= res_nb_d;
                res_err_q <= res_err_d;
                res_ts_q  <= rx_ts;
            end

            if (take) begin
                hdr_left_q    <= hdr_left_q - 4'd1;
                ip_tail_q     <= !rx_tlast && (beat_q > 4'd1) && (hdr_left_q == 4'd2);
                sum_one_q     <= !rx_tlast && (beat_q > 4'd1) && (hdr_left_q == 4'd2) && odd;
                at_hdr_last_q <= !rx_tlast && ip_tail_q;
            end

            if (take && (state_q == ST_HDR)) begin
                case (beat_q)
                    4'd1: begin
                        ihl_q      <= rx_tdata[11:8];
                        hdr_left_q <= 4'(({1'b0, rx_tdata[11:8]} + 5'd1) >> 1);
                        sum_q      <= {5'd0, rx_tdata[15:0]};
                    end
                    4'd2: begin
                        total_len_q <= rx_tdata[63:48];
                        frag_q      <= (rx_tdata[29:16] != 14'd0);  // MF and fragment offset
                        proto_ok_q  <= (rx_tdata[7:0] == 8'd17);
                    end
                    4'd3: begin
                        ip_hi_ok_q  <= (rx_tdata[15:0] == cfg_dst_ip[31:16]);
                        ip_pay_q    <= total_len_q - {10'd0, ihl_q, 2'b00};
                        ip_len_ok_q <= (total_len_q >= ({10'd0, ihl_q, 2'b00} + 16'd8));
                    end
                    4'd4: ip_lo_ok_q <= (rx_tdata[63:48] == cfg_dst_ip[15:0]);
                    default: ;
                endcase

                // The last IPv4 header beat holds one header word (odd IHL) or three (even).
                if ((beat_q > 4'd1) && !at_hdr_last_q) begin
                    sum_q <= sum_q
                           + {5'd0, rx_tdata[63:48]}
                           + (sum_one_q ? 21'd0 : {5'd0, rx_tdata[47:32]})
                           + (sum_one_q ? 21'd0 : {5'd0, rx_tdata[31:16]})
                           + (ip_tail_q ? 21'd0 : {5'd0, rx_tdata[15:0]});
                end
                if (ip_tail_q) begin
                    dport_ok_q <= (rx_tdata[31:16] == cfg_dst_port);
                    ulen_q     <= rx_tdata[15:0];
                    ulen_ok_q  <= udp_len_ok(rx_tdata[15:0], ip_pay_q);
                end
                if (at_hdr_last_q) plen_q <= ulen - 16'd8;
            end
        end
    end

    // -------------------------------------------------------------------------
    // Output register
    // -------------------------------------------------------------------------
    logic [7:0]  em_keep;
    logic [63:0] em_mask;
    assign em_keep = nb_to_keep(em_nb);
    assign em_mask = {{8{em_keep[7]}}, {8{em_keep[6]}}, {8{em_keep[5]}}, {8{em_keep[4]}},
                      {8{em_keep[3]}}, {8{em_keep[2]}}, {8{em_keep[1]}}, {8{em_keep[0]}}};

    always_ff @(posedge clk) begin
        if (rst) begin
            udp_valid     <= 1'b0;
            udp_tdata     <= 64'd0;
            udp_tkeep     <= 8'd0;
            udp_tlast     <= 1'b0;
            udp_tuser_err <= 1'b0;
            udp_ts        <= 32'd0;
            udp_len       <= 16'd0;
        end else if (em_v) begin    // em_v implies out_free
            udp_valid     <= 1'b1;
            udp_tdata     <= em_data & em_mask;
            udp_tkeep     <= em_keep;
            udp_tlast     <= em_last;
            udp_tuser_err <= em_err;
            udp_ts        <= em_ts;
            udp_len       <= plen_q;
        end else if (udp_ready) begin
            udp_valid     <= 1'b0;
        end
    end

    // -------------------------------------------------------------------------
    // Statistics (one cycle behind the rx_tlast beat)
    // -------------------------------------------------------------------------
    logic    fin_v_q;
    reason_e fin_rsn_q;

    always_ff @(posedge clk) begin
        if (rst) begin
            fin_v_q            <= 1'b0;
            fin_rsn_q          <= RSN_PASS;
            stat_rx_pkt_cnt    <= 32'd0;
            stat_udp_pass_cnt  <= 32'd0;
            stat_drop_err_cnt  <= 32'd0;
            stat_drop_eth_cnt  <= 32'd0;
            stat_drop_ip_cnt   <= 32'd0;
            stat_drop_csum_cnt <= 32'd0;
            stat_drop_frag_cnt <= 32'd0;
            stat_drop_udp_cnt  <= 32'd0;
            stat_drop_len_cnt  <= 32'd0;
        end else begin
            fin_v_q            <= take && rx_tlast;
            fin_rsn_q          <= fin_rsn;
            stat_rx_pkt_cnt    <= sat_inc(stat_rx_pkt_cnt,    fin_v_q);
            stat_udp_pass_cnt  <= sat_inc(stat_udp_pass_cnt,  fin_v_q && (fin_rsn_q == RSN_PASS));
            stat_drop_err_cnt  <= sat_inc(stat_drop_err_cnt,  fin_v_q && (fin_rsn_q == RSN_ERR));
            stat_drop_eth_cnt  <= sat_inc(stat_drop_eth_cnt,  fin_v_q && (fin_rsn_q == RSN_ETH));
            stat_drop_ip_cnt   <= sat_inc(stat_drop_ip_cnt,   fin_v_q && (fin_rsn_q == RSN_IP));
            stat_drop_csum_cnt <= sat_inc(stat_drop_csum_cnt, fin_v_q && (fin_rsn_q == RSN_CSUM));
            stat_drop_frag_cnt <= sat_inc(stat_drop_frag_cnt, fin_v_q && (fin_rsn_q == RSN_FRAG));
            stat_drop_udp_cnt  <= sat_inc(stat_drop_udp_cnt,  fin_v_q && (fin_rsn_q == RSN_UDP));
            stat_drop_len_cnt  <= sat_inc(stat_drop_len_cnt,  fin_v_q && (fin_rsn_q == RSN_LEN));
        end
    end

endmodule
