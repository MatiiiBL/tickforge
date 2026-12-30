// Ethernet II + IPv4 (IHL 5..15) + UDP parser (docs/architecture.md 4.3).
//
// Cut-through: payload is realigned to lane 0 and leaves one cycle after the beat that completes
// each output word. The UDP payload starts at byte 22 + 4*IHL, so only two alignments exist:
// lane 2 (odd IHL) and lane 6 (even IHL).
//
// The final output word is released only once the frame end is known: when Ethernet padding follows
// the payload, that word waits for rx_tlast so a late rx_tuser_err is never missed.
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
        ST_FLUSH,   // frame ended, res_q still has to be sent
        ST_DRAIN    // discarding the rest of the frame
    } state_e;

    typedef enum logic [2:0] {
        RSN_PASS, RSN_ERR, RSN_ETH, RSN_IP, RSN_CSUM, RSN_FRAG, RSN_UDP, RSN_LEN
    } reason_e;

    function automatic logic [31:0] sat_inc(input logic [31:0] cnt, input logic en);
        sat_inc = (en && (cnt != 32'hFFFF_FFFF)) ? cnt + 32'd1 : cnt;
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
    logic [3:0]  hdr_last_q;        // beat in which the UDP header ends and the payload starts
    logic [20:0] sum_q;             // 30 words * 0xFFFF fits in 21 bits, folded once at the end
    logic [15:0] total_len_q;
    logic [15:0] ip_pay_q;          // total_len - IHL*4
    logic        ip_len_ok_q;
    logic        frag_q;
    logic        proto_ok_q;
    logic [31:0] dst_ip_q;
    logic [15:0] dport_q;
    logic [15:0] ulen_q;

    // Payload
    logic [15:0] plen_q;
    logic [15:0] pay_rem_q, pay_rem_d;  // payload bytes still to be received
    logic [63:0] res_q, res_d;          // residue or held final word, left aligned
    logic [3:0]  res_nb_q, res_nb_d;    // byte count, only meaningful in ST_HOLD / ST_FLUSH
    logic [31:0] res_ts_q;
    logic        res_err_q, res_err_d;
    logic        res_load;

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
    logic        ip_tail;           // beat carrying the end of the IPv4 header
    logic        at_hdr_last, hdr_done;
    logic [15:0] dport, ulen, plen;
    logic [16:0] csum_fold;
    logic        csum_ok, len_ok;
    reason_e     hdr_rsn;

    assign odd         = ihl_q[0];
    assign sh          = odd ? 4'd2 : 4'd6;
    assign room        = odd ? 4'd6 : 4'd2;
    assign ip_tail     = (beat_q + 4'd1 == hdr_last_q);
    assign at_hdr_last = (beat_q == hdr_last_q) && (beat_q > 4'd1);
    assign hdr_done    = at_hdr_last && (nb >= sh);
    assign dport       = odd ? dport_q : rx_tdata[63:48];
    assign ulen        = odd ? ulen_q  : rx_tdata[47:32];
    assign plen        = ulen - 16'd8;
    assign csum_fold   = {1'b0, sum_q[15:0]} + {12'd0, sum_q[20:16]};
    assign csum_ok     = (csum_fold == 17'h0_FFFF);
    assign len_ok      = ip_len_ok_q && (ulen >= 16'd8) && (ulen <= ip_pay_q);

    always_comb begin
        if      (!csum_ok)                                          hdr_rsn = RSN_CSUM;
        else if (frag_q)                                            hdr_rsn = RSN_FRAG;
        else if (!proto_ok_q)                                       hdr_rsn = RSN_UDP;
        else if (cfg_filter_ip_en && (dst_ip_q != cfg_dst_ip))      hdr_rsn = RSN_IP;
        else if (cfg_filter_port_en && (dport != cfg_dst_port))     hdr_rsn = RSN_UDP;
        else if (!len_ok)                                           hdr_rsn = RSN_LEN;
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
    logic [3:0]  first_nb;          // payload bytes in the first payload beat
    logic        first_fits, first_trunc;
    logic [3:0]  have;              // payload bytes in the current ST_PAY beat
    logic        pay_ends, pay_trunc;
    logic [3:0]  word_nb;

    assign beat_tail   = odd ? {rx_tdata[47:0], 16'd0} : {rx_tdata[15:0], 48'd0};
    assign word        = odd ? {res_q[63:16], rx_tdata[63:48]} : {res_q[63:48], rx_tdata[63:16]};

    assign first_fits  = (plen <= {12'd0, room});
    assign first_nb    = (plen < {12'd0, nb - sh}) ? plen[3:0] : (nb - sh);
    assign first_trunc = (plen > {12'd0, nb - sh});

    assign pay_ends    = (pay_rem_q <= 16'd8);
    assign pay_trunc   = (pay_rem_q > {12'd0, nb});
    assign have        = pay_trunc ? nb : pay_rem_q[3:0];
    assign word_nb     = room + ((have < sh) ? have : sh);

    // -------------------------------------------------------------------------
    // Control
    // -------------------------------------------------------------------------
    logic        em_v, em_last, em_err;
    logic [63:0] em_data;
    logic [3:0]  em_nb;
    logic [31:0] em_ts;
    logic [15:0] em_len;
    reason_e     fin_rsn;           // classification applied when rx_tlast is taken

    always_comb begin
        state_d    = state_q;
        drop_rsn_d = drop_rsn_q;
        pay_rem_d  = pay_rem_q;
        res_load   = 1'b0;
        res_d      = beat_tail;
        res_nb_d   = 4'd0;
        res_err_d  = 1'b0;
        em_v       = 1'b0;
        em_data    = word;
        em_nb      = 4'd8;
        em_last    = 1'b0;
        em_err     = 1'b0;
        em_ts      = rx_ts;
        em_len     = plen_q;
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
                        em_data   = beat_tail;
                        em_nb     = first_nb;
                        em_len    = plen;
                        pay_rem_d = plen - {12'd0, room};
                        res_load  = 1'b1;
                        res_nb_d  = first_nb;
                        if (err_now) begin
                            em_v       = (first_nb != 4'd0);
                            em_last    = 1'b1;
                            em_err     = 1'b1;
                            fin_rsn    = RSN_ERR;
                            drop_rsn_d = RSN_ERR;
                            state_d    = ST_DRAIN;
                        end else if (rx_tlast) begin
                            em_v    = (first_nb != 4'd0);
                            em_last = 1'b1;
                            em_err  = first_trunc;
                            fin_rsn = first_trunc ? RSN_LEN : RSN_PASS;
                        end else begin
                            state_d = first_fits ? ST_HOLD : ST_PAY;
                        end
                    end
                end else begin
                    fin_rsn = err_now ? RSN_ERR : RSN_LEN;
                end
                if (rx_tlast) state_d = ST_HDR;
                // Beat 1 rejects that end immediately are runts.
                if (rx_tlast && (beat_q == 4'd1)) fin_rsn = err_now ? RSN_ERR : RSN_LEN;
            end

            ST_PAY: if (take) begin
                em_v      = 1'b1;
                pay_rem_d = pay_rem_q - 16'd8;
                res_load  = 1'b1;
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
                    em_v    = 1'b1;
                    state_d = ST_HDR;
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
            state_q     <= ST_HDR;
            drop_rsn_q  <= RSN_PASS;
            beat_q      <= 4'd0;
            err_q       <= 1'b0;
            ihl_q       <= 4'd5;
            hdr_last_q  <= 4'd5;
            sum_q       <= 21'd0;
            total_len_q <= 16'd0;
            ip_pay_q    <= 16'd0;
            ip_len_ok_q <= 1'b0;
            frag_q      <= 1'b0;
            proto_ok_q  <= 1'b0;
            dst_ip_q    <= 32'd0;
            dport_q     <= 16'd0;
            ulen_q      <= 16'd0;
            plen_q      <= 16'd0;
            pay_rem_q   <= 16'd0;
            res_q       <= 64'd0;
            res_nb_q    <= 4'd0;
            res_ts_q    <= 32'd0;
            res_err_q   <= 1'b0;
        end else begin
            state_q    <= state_d;
            drop_rsn_q <= drop_rsn_d;
            pay_rem_q  <= pay_rem_d;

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

            if (take && (state_q == ST_HDR)) begin
                case (beat_q)
                    4'd1: begin
                        ihl_q      <= rx_tdata[11:8];
                        hdr_last_q <= 4'(({1'b0, rx_tdata[11:8]} + 5'd5) >> 1);
                        sum_q      <= {5'd0, rx_tdata[15:0]};
                    end
                    4'd2: begin
                        total_len_q <= rx_tdata[63:48];
                        frag_q      <= (rx_tdata[29:16] != 14'd0);  // MF and fragment offset
                        proto_ok_q  <= (rx_tdata[7:0] == 8'd17);
                    end
                    4'd3: begin
                        dst_ip_q[31:16] <= rx_tdata[15:0];
                        ip_pay_q        <= total_len_q - {10'd0, ihl_q, 2'b00};
                        ip_len_ok_q     <= (total_len_q >= ({10'd0, ihl_q, 2'b00} + 16'd8));
                    end
                    4'd4: dst_ip_q[15:0] <= rx_tdata[63:48];
                    default: ;
                endcase

                // The IPv4 header ends in the beat before hdr_last_q: 1 word (odd IHL) or 3 (even).
                if ((beat_q > 4'd1) && (beat_q < hdr_last_q)) begin
                    sum_q <= sum_q
                           + {5'd0, rx_tdata[63:48]}
                           + ((ip_tail && odd) ? 21'd0 : {5'd0, rx_tdata[47:32]})
                           + ((ip_tail && odd) ? 21'd0 : {5'd0, rx_tdata[31:16]})
                           + (ip_tail          ? 21'd0 : {5'd0, rx_tdata[15:0]});
                end
                if (ip_tail) begin  // odd IHL: destination port and length are in this beat
                    dport_q <= rx_tdata[31:16];
                    ulen_q  <= rx_tdata[15:0];
                end
                if (hdr_done) plen_q <= plen;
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
            udp_len       <= em_len;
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
