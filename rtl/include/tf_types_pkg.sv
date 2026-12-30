// Tickforge frozen interface package (v1.0)
// Matches docs/architecture.md and docs/specs.md exactly.
// All multi-byte wire fields on byte streams are big-endian (lane 0 = [63:56]).
// Decoded struct integer fields are host unsigned binary integers.

package tf_types_pkg;

    // -------------------------------------------------------------------------
    // Core Parameters (defaults match LFE5U-85F-6BG381C target)
    // -------------------------------------------------------------------------
    localparam int TF_DATA_W       = 64;
    localparam int TF_KEEP_W       = TF_DATA_W / 8; // 8
    localparam int TF_NUM_SYMBOLS  = 8;
    localparam int TF_SYM_W        = 3;             // $clog2(8)
    localparam int TF_TOP_K        = 5;
    localparam int TF_MAX_ITCH_LEN = 50;            // 'I' NOII message
    localparam int TF_OUCH_LEN     = 47;            // OUCH 5.0 Enter Order 'O' (empty appendage)
    localparam logic [31:0] TF_MAX_PRICE4   = 32'd2_000_000_000; // $200,000.0000 (0x77359400)
    localparam logic [31:0] TF_OUCH_MAX_PX  = 32'd1_999_999_900; // $199,999.9900 (0x7735939C)
    localparam logic [31:0] TF_OUCH_MAX_QTY = 32'd999_999;       // OUCH 5.0 max qty (< 1,000,000)

    // -------------------------------------------------------------------------
    // ITCH 5.0 Message Type ASCII Codes & Exact Spec Lengths
    // Source: NQTVITCHspecification.pdf (see docs/specs.md)
    // -------------------------------------------------------------------------
    localparam logic [7:0] ITCH_T_SYS       = 8'h53; // 'S' 12 B
    localparam logic [7:0] ITCH_T_DIR       = 8'h52; // 'R' 39 B
    localparam logic [7:0] ITCH_T_TRD_ACT   = 8'h48; // 'H' 25 B
    localparam logic [7:0] ITCH_T_REG_SHO   = 8'h59; // 'Y' 20 B
    localparam logic [7:0] ITCH_T_MP_POS    = 8'h4C; // 'L' 26 B
    localparam logic [7:0] ITCH_T_MWCB_DECL = 8'h56; // 'V' 35 B
    localparam logic [7:0] ITCH_T_MWCB_STAT = 8'h57; // 'W' 12 B
    localparam logic [7:0] ITCH_T_IPO_QUOTE = 8'h4B; // 'K' 28 B
    localparam logic [7:0] ITCH_T_LULD      = 8'h4A; // 'J' 35 B
    localparam logic [7:0] ITCH_T_OP_HALT   = 8'h68; // 'h' 21 B
    localparam logic [7:0] ITCH_T_ADD       = 8'h41; // 'A' 36 B
    localparam logic [7:0] ITCH_T_ADD_MPID  = 8'h46; // 'F' 40 B
    localparam logic [7:0] ITCH_T_EXEC      = 8'h45; // 'E' 31 B
    localparam logic [7:0] ITCH_T_EXEC_PX   = 8'h43; // 'C' 36 B
    localparam logic [7:0] ITCH_T_CANCEL    = 8'h58; // 'X' 23 B
    localparam logic [7:0] ITCH_T_DELETE    = 8'h44; // 'D' 19 B
    localparam logic [7:0] ITCH_T_REPLACE   = 8'h55; // 'U' 35 B
    localparam logic [7:0] ITCH_T_TRADE     = 8'h50; // 'P' 44 B
    localparam logic [7:0] ITCH_T_CROSS     = 8'h51; // 'Q' 40 B
    localparam logic [7:0] ITCH_T_BROKEN    = 8'h42; // 'B' 19 B
    localparam logic [7:0] ITCH_T_NOII      = 8'h49; // 'I' 50 B
    localparam logic [7:0] ITCH_T_RPII      = 8'h4E; // 'N' 20 B
    localparam logic [7:0] ITCH_T_DLCR      = 8'h4F; // 'O' 48 B

    function automatic logic [7:0] tf_itch_msg_len(input logic [7:0] msg_type);
        case (msg_type)
            ITCH_T_SYS:       tf_itch_msg_len = 8'd12;
            ITCH_T_DIR:       tf_itch_msg_len = 8'd39;
            ITCH_T_TRD_ACT:   tf_itch_msg_len = 8'd25;
            ITCH_T_REG_SHO:   tf_itch_msg_len = 8'd20;
            ITCH_T_MP_POS:    tf_itch_msg_len = 8'd26;
            ITCH_T_MWCB_DECL: tf_itch_msg_len = 8'd35;
            ITCH_T_MWCB_STAT: tf_itch_msg_len = 8'd12;
            ITCH_T_IPO_QUOTE: tf_itch_msg_len = 8'd28;
            ITCH_T_LULD:      tf_itch_msg_len = 8'd35;
            ITCH_T_OP_HALT:   tf_itch_msg_len = 8'd21;
            ITCH_T_ADD:       tf_itch_msg_len = 8'd36;
            ITCH_T_ADD_MPID:  tf_itch_msg_len = 8'd40;
            ITCH_T_EXEC:      tf_itch_msg_len = 8'd31;
            ITCH_T_EXEC_PX:   tf_itch_msg_len = 8'd36;
            ITCH_T_CANCEL:    tf_itch_msg_len = 8'd23;
            ITCH_T_DELETE:    tf_itch_msg_len = 8'd19;
            ITCH_T_REPLACE:   tf_itch_msg_len = 8'd35;
            ITCH_T_TRADE:     tf_itch_msg_len = 8'd44;
            ITCH_T_CROSS:     tf_itch_msg_len = 8'd40;
            ITCH_T_BROKEN:    tf_itch_msg_len = 8'd19;
            ITCH_T_NOII:      tf_itch_msg_len = 8'd50;
            ITCH_T_RPII:      tf_itch_msg_len = 8'd20;
            ITCH_T_DLCR:      tf_itch_msg_len = 8'd48;
            default:          tf_itch_msg_len = 8'd0;
        endcase
    endfunction

    // Shared hash mixer for 64-bit order_ref (must match C++20 reference model!)
    function automatic logic [63:0] tf_hash_order_ref(input logic [63:0] order_ref);
        tf_hash_order_ref = order_ref
                          ^ (order_ref >> 17)
                          ^ (order_ref >> 33)
                          ^ (order_ref >> 49);
    endfunction

    // -------------------------------------------------------------------------
    // Decoded ITCH Message Kind (tf_itch_decoder -> tf_symbol_filter)
    // -------------------------------------------------------------------------
    typedef enum logic [3:0] {
        ITCH_KIND_SYS      = 4'd0,
        ITCH_KIND_DIR      = 4'd1,
        ITCH_KIND_TRD_ACT  = 4'd2,
        ITCH_KIND_ADD      = 4'd3,
        ITCH_KIND_EXEC     = 4'd4,
        ITCH_KIND_EXEC_PX  = 4'd5,
        ITCH_KIND_CANCEL   = 4'd6,
        ITCH_KIND_DELETE   = 4'd7,
        ITCH_KIND_REPLACE  = 4'd8,
        ITCH_KIND_NONBOOK  = 4'd9
    } tf_itch_kind_e;

    // -------------------------------------------------------------------------
    // Book Command Op (tf_symbol_filter -> tf_order_book)
    // -------------------------------------------------------------------------
    typedef enum logic [2:0] {
        CMD_ADD     = 3'd0,
        CMD_EXEC    = 3'd1,
        CMD_CANCEL  = 3'd2,
        CMD_DELETE  = 3'd3,
        CMD_REPLACE = 3'd4,
        CMD_SYS     = 3'd5
    } tf_book_op_e;

    // Side encoding: 0 = Buy ('B'), 1 = Sell ('S')
    localparam logic TF_SIDE_BUY  = 1'b0;
    localparam logic TF_SIDE_SELL = 1'b1;

    // Risk rejection bitmask positions
    localparam int TF_REJ_KILL_BIT  = 0;
    localparam int TF_REJ_SIZE_BIT  = 1;
    localparam int TF_REJ_POS_BIT   = 2;
    localparam int TF_REJ_PRICE_BIT = 3;
    localparam int TF_REJ_RATE_BIT  = 4;

    // -------------------------------------------------------------------------
    // Packed Stream Structs
    // -------------------------------------------------------------------------
    typedef struct packed {
        tf_itch_kind_e kind;
        logic [7:0]    msg_type;
        logic          has_mpid;
        logic          printable;
        logic          side;
        logic [15:0]   stock_locate;
        logic [15:0]   tracking_num;
        logic [47:0]   timestamp_ns;
        logic [63:0]   order_ref;
        logic [63:0]   new_order_ref;
        logic [31:0]   price;
        logic [31:0]   shares;
        logic [63:0]   stock_symbol;
        logic [7:0]    event_code;
        logic [63:0]   seq;
        logic [31:0]   rx_ts;
    } tf_itch_msg_t;

    typedef struct packed {
        tf_book_op_e          op;
        logic [TF_SYM_W-1:0]  sym_idx;
        logic                 side;
        logic                 sym_halted;
        logic [7:0]           msg_type;
        logic [63:0]          order_ref;
        logic [63:0]          new_order_ref;
        logic [31:0]          price;
        logic [31:0]          shares;
        logic [63:0]          seq;
        logic [31:0]          rx_ts;
        logic [63:0]          stock_symbol;
        logic [7:0]           event_code;
    } tf_book_cmd_t;

    // Bit 0 of bid_*/ask_* is best level (L1); bit 4 is L5.
    typedef struct packed {
        logic [TF_SYM_W-1:0]              sym_idx;
        logic [63:0]                      stock_symbol;
        logic                             sym_halted;
        logic [63:0]                      seq;
        logic [31:0]                      rx_ts;
        logic [7:0]                       msg_type;
        logic                             bbo_changed;
        logic                             top5_changed;
        logic                             book_degraded;
        logic [TF_TOP_K-1:0]              bid_valid;
        logic [TF_TOP_K-1:0][31:0]        bid_price;
        logic [TF_TOP_K-1:0][31:0]        bid_qty;
        logic [TF_TOP_K-1:0][15:0]        bid_cnt;
        logic [TF_TOP_K-1:0]              ask_valid;
        logic [TF_TOP_K-1:0][31:0]        ask_price;
        logic [TF_TOP_K-1:0][31:0]        ask_qty;
        logic [TF_TOP_K-1:0][15:0]        ask_cnt;
    } tf_book_update_t;

    typedef struct packed {
        logic [TF_SYM_W-1:0] sym_idx;
        logic [63:0]         stock_symbol;
        logic                side;
        logic [31:0]         qty;
        logic [31:0]         price;
        logic [63:0]         seq;
        logic [31:0]         rx_ts;
    } tf_order_req_t;

    // Order table slot layout (144 bits = 4 x 36b or 8 x 18b EBR)
    localparam int TF_ORD_SLOT_W = 144;
    typedef struct packed {
        logic        valid;        // [143]
        logic [2:0]  sym_idx;      // [142:140]
        logic        side;         // [139]
        logic        in_levels;    // [138] 1 iff price level currently tracked in level table
        logic [5:0]  rsvd_hi;      // [137:132]
        logic [63:0] order_ref;    // [131:68]
        logic [31:0] price;        // [67:36]
        logic [31:0] shares;       // [35:4]
        logic [3:0]  rsvd_lo;      // [3:0]
    } tf_ord_entry_t;

    // Price level slot layout (80 bits)
    localparam int TF_LVL_SLOT_W = 80;
    typedef struct packed {
        logic [15:0] order_cnt;    // [79:64] valid iff != 0
        logic [31:0] price;        // [63:32]
        logic [31:0] shares;       // [31:0]
    } tf_lvl_entry_t;

endpackage
