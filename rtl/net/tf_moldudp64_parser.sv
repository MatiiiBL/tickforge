// MoldUDP64 V1.00 downstream parser (docs/architecture.md 4.4, docs/specs.md).
//
// Structure: 3-beat input buffer -> byte-offset window over two beats -> block FSM -> message FIFO.
//
// The raw_* stream has no abort signal, so a message becomes visible only after its last byte has
// arrived intact. Beats are written behind a speculative pointer that is committed on the last byte
// and rolled back when the block turns out truncated or errored, so a partial message never reaches
// raw_*. raw_ts is udp_ts of the beat holding the last byte, on every beat of the message.
// Latency from the last byte on udp_* to raw_tlast is 1 + ceil(msg_len / 8) cycles.
//
// Policy:
//   - A beat carrying udp_tuser_err is never used: messages that ended in earlier beats are kept,
//     anything needing a byte of the errored beat is discarded.
//   - expected_seq advances once per emitted message, and to pkt_seq on a gap when
//     cfg_drop_on_gap = 0 (heartbeat and end-of-session included). An aborted packet therefore
//     shows up as a gap on the next one and its lost tail is requested again.
//   - Every out-of-order packet counts as one gap and raises one request. The request waits in a
//     one-entry register; a new one arriving while it is still unaccepted is dropped and counted.
//   - stat_dup_pkt_cnt counts full duplicates only; skipped prefix blocks of a partial overlap go
//     to stat_dup_msg_cnt.
//   - malformed, truncated and trailing are counted at the end of the packet and only when it
//     carried no udp_tuser_err (stat_pkt_err_cnt covers those).
module tf_moldudp64_parser (
    input  logic        clk,
    input  logic        rst,

    input  logic [79:0] cfg_session_id,
    input  logic        cfg_session_lock_en,
    input  logic        cfg_seq_init_en,    // sampled in reset and until the first accepted packet
    input  logic [63:0] cfg_seq_init,
    input  logic        cfg_drop_on_gap,

    input  logic        udp_valid,
    output logic        udp_ready,
    input  logic [63:0] udp_tdata,
    input  logic [7:0]  udp_tkeep,
    input  logic        udp_tlast,
    input  logic        udp_tuser_err,
    input  logic [31:0] udp_ts,
    input  logic [15:0] udp_len,

    output logic        raw_valid,
    input  logic        raw_ready,
    output logic [63:0] raw_tdata,
    output logic [7:0]  raw_tkeep,
    output logic        raw_tlast,
    output logic [63:0] raw_seq,
    output logic [15:0] raw_msg_len,
    output logic [31:0] raw_ts,

    output logic        req_valid,
    input  logic        req_ready,
    output logic [79:0] req_session,
    output logic [63:0] req_seq,
    output logic [15:0] req_count,

    output logic [31:0] stat_pkt_cnt,
    output logic [31:0] stat_msg_out_cnt,
    output logic [31:0] stat_hb_cnt,
    output logic [31:0] stat_eos_cnt,
    output logic [31:0] stat_gap_cnt,
    output logic [31:0] stat_dup_pkt_cnt,
    output logic [31:0] stat_dup_msg_cnt,
    output logic [31:0] stat_bad_len_cnt,
    output logic [31:0] stat_truncated_cnt,
    output logic [31:0] stat_trailing_byte_cnt,
    output logic [31:0] stat_session_err_cnt,
    output logic [31:0] stat_malformed_pkt_cnt,
    output logic [31:0] stat_pkt_err_cnt,
    output logic [31:0] stat_req_drop_cnt,
    output logic [63:0] expected_seq,
    output logic        flag_gap_seen,
    output logic        flag_eos_seen
);
    localparam logic [15:0] HDR_LEN     = 16'd20;
    localparam logic [15:0] EOS_COUNT   = 16'hFFFF;
    localparam logic [15:0] MAX_MSG_LEN = 16'(tf_types_pkg::TF_MAX_ITCH_LEN);

    typedef enum logic [3:0] {
        ST_HDR0,    // session[79:16]
        ST_HDR1,    // session[15:0], sequence[63:16]
        ST_HDR2,    // sequence[15:0], message count
        ST_CHK,     // register the sequence and session comparisons
        ST_ACT,     // act on them
        ST_LEN,     // 2-byte message length
        ST_LCHK,    // validate it
        ST_DATA,    // message bytes
        ST_DRAIN    // consume the rest of the packet and close its accounting
    } state_e;

    typedef struct packed {
        logic [63:0] data;
        logic [7:0]  keep;          // usable bytes (none when errored)
        logic        last;
        logic        err;
        logic [31:0] ts;
        logic [15:0] len;           // udp_len
    } beat_t;

    function automatic logic [31:0] sat_add(input logic [31:0] cnt, input logic [15:0] inc);
        logic [32:0] sum;
        sum     = {1'b0, cnt} + {17'd0, inc};
        sat_add = sum[32] ? 32'hFFFF_FFFF : sum[31:0];
    endfunction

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

    // Keep mask of min(bytes, 8).
    function automatic logic [7:0] nb_to_keep(input logic [5:0] nb);
        case (nb)
            6'd0:    nb_to_keep = 8'h00;
            6'd1:    nb_to_keep = 8'h80;
            6'd2:    nb_to_keep = 8'hC0;
            6'd3:    nb_to_keep = 8'hE0;
            6'd4:    nb_to_keep = 8'hF0;
            6'd5:    nb_to_keep = 8'hF8;
            6'd6:    nb_to_keep = 8'hFC;
            6'd7:    nb_to_keep = 8'hFE;
            default: nb_to_keep = 8'hFF;
        endcase
    endfunction

    // -------------------------------------------------------------------------
    // Input buffer: e0 is the oldest beat. Three entries keep udp_ready registered at full rate.
    // -------------------------------------------------------------------------
    beat_t e0_q, e1_q, e2_q, in_beat;
    logic  v0_q, v1_q, v2_q;        // filled in order: v2_q implies v1_q implies v0_q
    logic  pop, push;

    assign udp_ready    = !v2_q;
    assign push         = udp_valid && udp_ready;
    assign in_beat.data = udp_tdata;
    assign in_beat.keep = udp_tuser_err ? 8'h00 : (udp_tlast ? udp_tkeep : 8'hFF);
    assign in_beat.last = udp_tlast;
    assign in_beat.err  = udp_tuser_err;
    assign in_beat.ts   = udp_ts;
    assign in_beat.len  = udp_len;

    // An entry that is empty or moving up takes its successor, or the input if that is empty too.
    // Contents are don't care while the valid bit is low, which keeps the enables shallow.
    always_ff @(posedge clk) begin
        if (rst) begin
            v0_q <= 1'b0;
            v1_q <= 1'b0;
            v2_q <= 1'b0;
            e0_q <= '0;
            e1_q <= '0;
            e2_q <= '0;
        end else begin
            v0_q <= pop ? (v1_q || push)           : (v0_q || push);
            v1_q <= pop ? (v2_q || (v1_q && push)) : (v1_q || (v0_q && push));
            v2_q <= !pop && (v2_q || (v1_q && push));
            if (pop || !v0_q) e0_q <= v1_q ? e1_q : in_beat;
            if (pop || !v1_q) e1_q <= v2_q ? e2_q : in_beat;
            if (!v2_q)        e2_q <= in_beat;
        end
    end

    // -------------------------------------------------------------------------
    // 8-byte window at byte offset off_q of e0, with a validity bit per byte. Errored beats
    // contribute no bytes. off_q reaches 8 only when the packet's last beat is fully consumed; e0
    // then waits for ST_DRAIN.
    // -------------------------------------------------------------------------
    logic [3:0]  off_q, off_d;
    logic [63:0] win;
    logic [7:0]  win_keep;
    logic [7:0]  need_keep_q, need_keep_d;  // bytes the FSM wants this cycle
    logic [3:0]  need;                      // the same as a count
    logic [4:0]  off_sum;           // end of those bytes relative to e0
    logic        have, abort;
    logic        e0_more;           // e1 continues the same packet
    logic        eop_in_win, err_in_win;

    assign win        = 64'(({e0_q.data, e1_q.data} << {off_q[2:0], 3'b000}) >> 64);
    assign e0_more    = v0_q && !e0_q.err && !e0_q.last;
    assign win_keep   = 8'(({e0_q.keep, e1_q.keep & {8{e0_more && v1_q}}} << off_q[2:0]) >> 8);
    assign need       = keep_to_nb(need_keep_q);
    assign off_sum    = {1'b0, off_q} + {1'b0, need};
    assign have       = v0_q && !off_q[3] && ((need_keep_q & ~win_keep) == 8'h00);
    assign err_in_win = v0_q && (e0_q.err || (e0_more && v1_q && e1_q.err));
    assign eop_in_win = v0_q && (e0_q.last || (v1_q && e1_q.last));
    assign abort      = !have && (err_in_win || eop_in_win);    // missing bytes will never arrive

    // -------------------------------------------------------------------------
    // Block FSM
    // -------------------------------------------------------------------------
    state_e      state_q, state_d;
    logic [79:0] session_q;         // current packet
    logic [63:0] seq_q;
    logic [15:0] count_q;
    logic [15:0] rem_q, rem_d;      // bytes left per udp_len
    logic [79:0] lock_session_q;    // first session seen
    logic        lock_valid_q;
    logic        started_q;
    logic [63:0] exp_q, exp_d;
    logic [63:0] ahead_q, behind_q; // pkt_seq - expected_seq and its negation
    logic        is_ahead_q, is_behind_q, sess_ok_q;
    logic [15:0] blocks_q, blocks_d;
    logic [15:0] skip_q, skip_d;    // duplicate prefix blocks still to skip
    logic        skipping_q, skipping_d;    // skip_q != 0
    logic [15:0] msg_len_q, msg_len_d;
    logic [5:0]  msg_left_q, msg_left_d;
    logic        malformed_q, malformed_d;
    logic        truncated_q, truncated_d;
    logic        trail_q, trail_d;  // remaining bytes are trailing garbage
    logic        err_seen_q;
    logic [15:0] trail_acc_q;

    logic        go;
    logic        last_word;
    logic        len_bad, len_over;
    logic        fifo_full, wr_en, commit, rollback;
    logic        gap, dup_full, accept_pkt;
    logic [15:0] n_blocks;
    logic        eop;

    // Statistic events
    logic        ev_hb, ev_eos, ev_dup_pkt, ev_bad_len, ev_session, ev_dup_msg;

    assign last_word = (msg_left_q[5:3] == 3'd0) || (msg_left_q == 6'd8);
    assign len_bad   = (msg_len_q == 16'd0) || (msg_len_q > MAX_MSG_LEN);
    assign len_over  = (msg_len_q > rem_q);             // block extends past udp_len
    assign n_blocks  = (count_q == EOS_COUNT) ? 16'd0 : count_q;
    assign dup_full  = (behind_q[63:16] != 48'd0) || (behind_q[15:0] >= n_blocks);

    assign eop = (state_q == ST_DRAIN) && v0_q && e0_q.last;

    // Consume the wanted bytes as soon as they are all there. This may happen in a cycle that also
    // rejects the packet, which is harmless because ST_DRAIN discards the rest anyway.
    always_comb begin
        case (state_q)
            ST_HDR0, ST_HDR1, ST_HDR2, ST_LEN: go = have;
            ST_DATA:                           go = have && (skipping_q || !fifo_full);
            default:                           go = 1'b0;
        endcase
    end

    always_comb begin
        state_d     = state_q;
        rem_d       = rem_q;
        exp_d       = exp_q;
        blocks_d    = blocks_q;
        skip_d      = skip_q;
        msg_len_d   = msg_len_q;
        msg_left_d  = msg_left_q;
        need_keep_d = need_keep_q;
        malformed_d = malformed_q;
        truncated_d = truncated_q;
        trail_d     = trail_q;
        skipping_d  = skipping_q;
        wr_en       = 1'b0;
        commit      = 1'b0;
        rollback    = 1'b0;
        gap         = 1'b0;
        accept_pkt  = 1'b0;
        ev_hb       = 1'b0;
        ev_eos      = 1'b0;
        ev_dup_pkt  = 1'b0;
        ev_dup_msg  = 1'b0;
        ev_bad_len  = 1'b0;
        ev_session  = 1'b0;

        case (state_q)
            ST_HDR0, ST_HDR1, ST_HDR2: begin
                if (go) begin
                    case (state_q)
                        ST_HDR0: begin
                            rem_d   = e0_q.len;
                            state_d = ST_HDR1;
                        end
                        ST_HDR1: begin
                            need_keep_d = 8'hF0;
                            state_d     = ST_HDR2;
                        end
                        default: begin
                            rem_d   = rem_q - HDR_LEN;
                            state_d = ST_CHK;
                            if (rem_q < HDR_LEN) begin
                                malformed_d = 1'b1;
                                state_d     = ST_DRAIN;
                            end
                        end
                    endcase
                end else if (abort) begin
                    malformed_d = 1'b1;
                    state_d     = ST_DRAIN;
                end
            end

            ST_CHK: state_d = ST_ACT;

            ST_ACT: begin
                need_keep_d = 8'hC0;
                state_d     = ST_DRAIN;
                if (!sess_ok_q) begin
                    ev_session = 1'b1;
                end else begin
                    accept_pkt = 1'b1;
                    ev_hb      = (count_q == 16'd0);
                    ev_eos     = (count_q == EOS_COUNT);
                    gap        = is_ahead_q;
                    blocks_d   = n_blocks;
                    skip_d     = is_behind_q ? behind_q[15:0] : 16'd0;
                    skipping_d = is_behind_q;
                    if (is_ahead_q && cfg_drop_on_gap) begin
                        state_d = ST_DRAIN;
                    end else if (is_behind_q && (n_blocks != 16'd0) && dup_full) begin
                        ev_dup_pkt = 1'b1;
                    end else begin
                        if (is_ahead_q) exp_d = seq_q;
                        if (n_blocks == 16'd0) trail_d = 1'b1;
                        else                   state_d = ST_LEN;
                    end
                end
            end

            ST_LEN: begin
                msg_len_d  = win[63:48];
                msg_left_d = win[53:48];
                if ((rem_q < 16'd2) || abort) begin
                    truncated_d = 1'b1;
                    state_d     = ST_DRAIN;
                end else if (go) begin
                    rem_d   = rem_q - 16'd2;
                    state_d = ST_LCHK;
                end
            end

            ST_LCHK: begin
                need_keep_d = nb_to_keep(msg_left_q);
                rem_d       = rem_q - msg_len_q;
                state_d     = ST_DATA;
                if (len_bad || len_over) begin
                    ev_bad_len  = len_bad;
                    truncated_d = !len_bad;
                    state_d     = ST_DRAIN;
                end
            end

            ST_DATA: begin
                wr_en = go && !skipping_q;
                if (abort) begin
                    truncated_d = 1'b1;
                    rollback    = 1'b1;
                    state_d     = ST_DRAIN;
                end else if (go) begin
                    msg_left_d  = msg_left_q - 6'd8;    // unused after the last word
                    need_keep_d = last_word ? 8'hC0 : nb_to_keep(msg_left_q - 6'd8);
                    if (last_word) begin
                        blocks_d = blocks_q - 16'd1;
                        if (skipping_q) begin
                            skip_d     = skip_q - 16'd1;
                            skipping_d = (skip_q != 16'd1);
                            ev_dup_msg = 1'b1;
                        end else begin
                            commit = 1'b1;
                            exp_d  = exp_q + 64'd1;
                        end
                        if (blocks_q == 16'd1) begin
                            trail_d = 1'b1;
                            state_d = ST_DRAIN;
                        end else begin
                            state_d = ST_LEN;
                        end
                    end
                end
            end

            default: begin // ST_DRAIN
                if (eop) begin
                    malformed_d = 1'b0;
                    truncated_d = 1'b0;
                    trail_d     = 1'b0;
                    need_keep_d = 8'hFF;
                    state_d     = ST_HDR0;
                end
            end
        endcase
    end

    // Consume `need` bytes, or whole beats while draining. The packet's last beat is popped only by
    // ST_DRAIN, so every packet closes its accounting there.
    always_comb begin
        pop   = 1'b0;
        off_d = off_q;
        if (state_q == ST_DRAIN) begin
            pop = v0_q;
            if (v0_q) off_d = 4'd0;
        end else if (go) begin
            if (!e0_q.last && (off_sum >= 5'd8)) begin
                pop   = 1'b1;
                off_d = {1'b0, off_sum[2:0]};
            end else begin
                off_d = off_sum[3:0];
            end
        end
    end

    logic       pkt_err;
    logic [3:0] n0;                 // bytes left in e0, for the trailing-byte count
    assign pkt_err = err_seen_q || e0_q.err;
    assign n0      = keep_to_nb(e0_q.keep) - off_q;

    always_ff @(posedge clk) begin
        if (rst) begin
            off_q          <= 4'd0;
            state_q        <= ST_HDR0;
            session_q      <= 80'd0;
            seq_q          <= 64'd0;
            count_q        <= 16'd0;
            rem_q          <= 16'd0;
            lock_session_q <= 80'd0;
            lock_valid_q   <= 1'b0;
            started_q      <= 1'b0;
            exp_q          <= cfg_seq_init_en ? cfg_seq_init : 64'd1;
            ahead_q        <= 64'd0;
            behind_q       <= 64'd0;
            is_ahead_q     <= 1'b0;
            is_behind_q    <= 1'b0;
            sess_ok_q      <= 1'b0;
            blocks_q       <= 16'd0;
            skip_q         <= 16'd0;
            skipping_q     <= 1'b0;
            msg_len_q      <= 16'd0;
            need_keep_q    <= 8'hFF;
            msg_left_q     <= 6'd0;
            malformed_q    <= 1'b0;
            truncated_q    <= 1'b0;
            trail_q        <= 1'b0;
            err_seen_q     <= 1'b0;
            trail_acc_q    <= 16'd0;
            flag_gap_seen  <= 1'b0;
            flag_eos_seen  <= 1'b0;
        end else begin
            off_q       <= off_d;
            state_q     <= state_d;
            rem_q       <= rem_d;
            blocks_q    <= blocks_d;
            skip_q      <= skip_d;
            skipping_q  <= skipping_d;
            msg_len_q   <= msg_len_d;
            msg_left_q  <= msg_left_d;
            need_keep_q <= need_keep_d;
            malformed_q <= malformed_d;
            truncated_q <= truncated_d;
            trail_q     <= trail_d;
            exp_q       <= (cfg_seq_init_en && !started_q && !accept_pkt) ? cfg_seq_init : exp_d;

            // Reloaded every cycle of the state; the value taken with `go` is the one that stays.
            case (state_q)
                ST_HDR0: session_q[79:16] <= win;
                ST_HDR1: begin
                    session_q[15:0] <= win[63:48];
                    seq_q[63:16]    <= win[47:0];
                end
                ST_HDR2: begin
                    seq_q[15:0] <= win[63:48];
                    count_q     <= win[47:32];
                end
                default: ;
            endcase

            ahead_q     <= seq_q - exp_q;
            behind_q    <= exp_q - seq_q;
            is_ahead_q  <= (seq_q > exp_q);
            is_behind_q <= (seq_q < exp_q);
            if (cfg_session_lock_en) sess_ok_q <= (session_q == cfg_session_id);
            else                     sess_ok_q <= !lock_valid_q || (session_q == lock_session_q);

            if (accept_pkt) begin
                started_q <= 1'b1;
                if (!lock_valid_q) begin
                    lock_valid_q   <= 1'b1;
                    lock_session_q <= session_q;
                end
            end
            if (gap)    flag_gap_seen <= 1'b1;
            if (ev_eos) flag_eos_seen <= 1'b1;

            if ((state_q == ST_DRAIN) && v0_q) begin
                err_seen_q  <= !e0_q.last && pkt_err;
                trail_acc_q <= (e0_q.last || !trail_q) ? 16'd0 : trail_acc_q + {12'd0, n0};
            end
        end
    end

    assign expected_seq = exp_q;

    // -------------------------------------------------------------------------
    // Message FIFO: 16 beats plus one descriptor per message. Asynchronous-read register arrays
    // (LUT RAM on ECP5 and Xilinx, no EBR). The longest message is 7 beats, so an uncommitted
    // message always fits once older ones drain.
    // -------------------------------------------------------------------------
    localparam int FIFO_AW = 4;

    logic [72:0]        beat_mem [0:(1 << FIFO_AW)-1];  // {last, keep, data}
    logic [101:0]       desc_mem [0:(1 << FIFO_AW)-1];  // {seq, msg_len, ts}
    logic [FIFO_AW:0]   wr_ptr_q, cm_ptr_q, rd_ptr_q;   // speculative write, committed, read
    logic [FIFO_AW-1:0] dwr_ptr_q, drd_ptr_q;
    logic [72:0]        beat_rd;
    logic [101:0]       desc_rd;
    logic [63:0]        wr_mask;
    logic [31:0]        wr_ts;
    logic               raw_take;

    assign fifo_full = (wr_ptr_q[FIFO_AW-1:0] == rd_ptr_q[FIFO_AW-1:0])
                     && (wr_ptr_q[FIFO_AW] != rd_ptr_q[FIFO_AW]);
    assign wr_mask   = {{8{need_keep_q[7]}}, {8{need_keep_q[6]}}, {8{need_keep_q[5]}},
                        {8{need_keep_q[4]}}, {8{need_keep_q[3]}}, {8{need_keep_q[2]}},
                        {8{need_keep_q[1]}}, {8{need_keep_q[0]}}};
    assign wr_ts     = (off_sum > 5'd8) ? e1_q.ts : e0_q.ts;    // beat holding the last byte
    assign raw_take  = raw_valid && raw_ready;

    // The addressed slots stay free until the pointers move, so writing them every cycle is
    // harmless. Descriptors never outnumber beats, so !fifo_full covers both arrays.
    always_ff @(posedge clk) begin
        if (!fifo_full) begin
            beat_mem[wr_ptr_q[FIFO_AW-1:0]] <= {last_word, need_keep_q, win & wr_mask};
            desc_mem[dwr_ptr_q]             <= {exp_q, msg_len_q[5:0], wr_ts};
        end
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            wr_ptr_q  <= '0;
            cm_ptr_q  <= '0;
            rd_ptr_q  <= '0;
            dwr_ptr_q <= '0;
            drd_ptr_q <= '0;
        end else begin
            if (rollback)   wr_ptr_q <= cm_ptr_q;
            else if (wr_en) wr_ptr_q <= wr_ptr_q + 5'd1;
            if (commit) begin
                cm_ptr_q  <= wr_ptr_q + 5'd1;
                dwr_ptr_q <= dwr_ptr_q + 4'd1;
            end
            if (raw_take) begin
                rd_ptr_q <= rd_ptr_q + 5'd1;
                if (raw_tlast) drd_ptr_q <= drd_ptr_q + 4'd1;
            end
        end
    end

    assign beat_rd     = beat_mem[rd_ptr_q[FIFO_AW-1:0]];
    assign desc_rd     = desc_mem[drd_ptr_q];
    assign raw_valid   = (rd_ptr_q != cm_ptr_q);
    assign raw_tdata   = beat_rd[63:0];
    assign raw_tkeep   = beat_rd[71:64];
    assign raw_tlast   = beat_rd[72];
    assign raw_seq     = desc_rd[101:38];
    assign raw_msg_len = {10'd0, desc_rd[37:32]};
    assign raw_ts      = desc_rd[31:0];

    // -------------------------------------------------------------------------
    // Gap request: never stalls the data path
    // -------------------------------------------------------------------------
    logic req_free;
    assign req_free = !req_valid || req_ready;

    always_ff @(posedge clk) begin
        if (rst) begin
            req_valid   <= 1'b0;
            req_session <= 80'd0;
            req_seq     <= 64'd0;
            req_count   <= 16'd0;
        end else if (gap && req_free) begin
            req_valid   <= 1'b1;
            req_session <= session_q;
            req_seq     <= exp_q;
            req_count   <= (ahead_q[63:16] != 48'd0) ? 16'hFFFF : ahead_q[15:0];
        end else if (req_ready) begin
            req_valid   <= 1'b0;
        end
    end

    // -------------------------------------------------------------------------
    // Statistics (32-bit saturating, one cycle behind the event)
    // -------------------------------------------------------------------------
    typedef struct packed {
        logic        pkt, msg_out, hb, eos, gap, dup_pkt, bad_len, truncated, session, malformed,
                     pkt_err, req_drop;
        logic [15:0] dup_msgs;
        logic [15:0] trail_bytes;
    } events_t;

    events_t ev_d, ev_q;
    assign ev_d.pkt         = eop;
    assign ev_d.msg_out     = raw_take && raw_tlast;
    assign ev_d.hb          = ev_hb;
    assign ev_d.eos         = ev_eos;
    assign ev_d.gap         = gap;
    assign ev_d.dup_pkt     = ev_dup_pkt;
    assign ev_d.bad_len     = ev_bad_len;
    assign ev_d.truncated   = eop && truncated_q && !pkt_err;
    assign ev_d.session     = ev_session;
    assign ev_d.malformed   = eop && malformed_q && !pkt_err;
    assign ev_d.pkt_err     = eop && pkt_err;
    assign ev_d.req_drop    = gap && !req_free;
    assign ev_d.dup_msgs    = ev_dup_pkt ? n_blocks : {15'd0, ev_dup_msg};
    assign ev_d.trail_bytes = (eop && trail_q && !pkt_err) ? (trail_acc_q + {12'd0, n0}) : 16'd0;

    always_ff @(posedge clk) begin
        if (rst) begin
            stat_pkt_cnt           <= 32'd0;
            stat_msg_out_cnt       <= 32'd0;
            stat_hb_cnt            <= 32'd0;
            stat_eos_cnt           <= 32'd0;
            stat_gap_cnt           <= 32'd0;
            stat_dup_pkt_cnt       <= 32'd0;
            stat_dup_msg_cnt       <= 32'd0;
            stat_bad_len_cnt       <= 32'd0;
            stat_truncated_cnt     <= 32'd0;
            stat_trailing_byte_cnt <= 32'd0;
            stat_session_err_cnt   <= 32'd0;
            stat_malformed_pkt_cnt <= 32'd0;
            stat_pkt_err_cnt       <= 32'd0;
            stat_req_drop_cnt      <= 32'd0;
            ev_q                   <= '0;
        end else begin
            ev_q                   <= ev_d;
            stat_pkt_cnt           <= sat_add(stat_pkt_cnt,           {15'd0, ev_q.pkt});
            stat_msg_out_cnt       <= sat_add(stat_msg_out_cnt,       {15'd0, ev_q.msg_out});
            stat_hb_cnt            <= sat_add(stat_hb_cnt,            {15'd0, ev_q.hb});
            stat_eos_cnt           <= sat_add(stat_eos_cnt,           {15'd0, ev_q.eos});
            stat_gap_cnt           <= sat_add(stat_gap_cnt,           {15'd0, ev_q.gap});
            stat_dup_pkt_cnt       <= sat_add(stat_dup_pkt_cnt,       {15'd0, ev_q.dup_pkt});
            stat_dup_msg_cnt       <= sat_add(stat_dup_msg_cnt,       ev_q.dup_msgs);
            stat_bad_len_cnt       <= sat_add(stat_bad_len_cnt,       {15'd0, ev_q.bad_len});
            stat_truncated_cnt     <= sat_add(stat_truncated_cnt,     {15'd0, ev_q.truncated});
            stat_trailing_byte_cnt <= sat_add(stat_trailing_byte_cnt, ev_q.trail_bytes);
            stat_session_err_cnt   <= sat_add(stat_session_err_cnt,   {15'd0, ev_q.session});
            stat_malformed_pkt_cnt <= sat_add(stat_malformed_pkt_cnt, {15'd0, ev_q.malformed});
            stat_pkt_err_cnt       <= sat_add(stat_pkt_err_cnt,       {15'd0, ev_q.pkt_err});
            stat_req_drop_cnt      <= sat_add(stat_req_drop_cnt,      {15'd0, ev_q.req_drop});
        end
    end

endmodule
