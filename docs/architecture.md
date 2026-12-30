# Tickforge Architecture (Frozen Interface Spec v1.0)

Status: **FROZEN** before RTL split across work packages A–F. Any change to a port, packed struct, byte ordering rule, or error policy requires updating this document and `rtl/include/tf_types_pkg.sv` together.

Protocol references: [docs/specs.md](specs.md).

---

## 1. Goals & Honesty Policy

- **Target FPGA**: Lattice ECP5 `LFE5U-85F-6BG381C` (speed grade 6, ~84,000 LUT4s, 208 x 18 Kb sysMEM EBRs = 3,744 Kb, 156 multipliers; used on open-source boards such as ULX3S). No physical board is attached; timing and area are from `yosys` + `nextpnr-ecp5`.
- **Vendor Portability**: All memories, FIFOs, and clock/reset primitives live behind wrapper modules in `rtl/common/` (`tf_ram_sdp.sv`, `tf_ram_tdp.sv`, `tf_fifo_sync.sv`). Core logic uses synthesizable SystemVerilog-2012 compatible with Verilator 5, Yosys, SymbiYosys, and Xilinx Vivado.
- **Goals (to be measured, not assumed)**:
  1. **Latency**: `< 1 us` from the last byte of an ITCH message entering `tickforge_top` (`rx_*`) to the order exiting `tickforge_top` (`tx_*`). Reported both as `last_in -> first_out` and `last_in -> last_out`, computed as `simulated_cycles * pnr_clock_period_ns`, always labeled **"simulated, not measured on hardware"**.
  2. **Throughput**: Zero messages lost at **1 Gbit/s** line rate (125 MB/s raw wire rate).
     - Worst-case book-modifying ITCH 5.0 message: `'D'` (19 B payload + 2 B MoldUDP64 length = **21 B** -> **5.95M msgs/s**, 168 ns/msg).
     - Worst-case ITCH 5.0 message overall: `'S'` / `'W'` (12 B + 2 B = **14 B** -> **8.93M msgs/s**, 112 ns/msg).
- **Simulation Only**: No exchange connectivity, no broker, no real orders, no profit claims.

---

## 2. Block Diagram

```mermaid
flowchart LR
    RX["Eth/IPv4/UDP RX\n64-bit stream\n(125 MHz target)"] --> RXF["tf_fifo_sync\n512 x 106b\n(3 EBRs)"]
    RXF --> ETH["tf_eth_udp_parser\nEth II + IPv4 + UDP\ncsum / len / port"]
    ETH --> MOLD["tf_moldudp64_parser\nSession, seq, gap,\ndup, bad-len, unpack"]
    MOLD -.-> GAP["MoldUDP64 Gap/Req\nsideband stream"]
    MOLD --> DEC["tf_itch_decoder\nAll 23 ITCH 5.0 types\nspec length check"]
    DEC --> FLT["tf_symbol_filter\n8-entry 16b locate CAM\nlearned from 'R'"]
    FLT --> BK["tf_order_book\n8 symbols, Top-5,\n4-way hash + 16-bank lvls"]
    BK --> STR["tf_strategy\nL1 imbalance rule\n(integer cross-mult)"]
    STR --> RSK["tf_risk_check\nKill, size, pos, band,\nsliding-window rate"]
    RSK -.-> REJ["Risk Reject\nsideband + counters"]
    RSK --> OUCH["tf_ouch_encoder\nOUCH 5.0 'O' (47 B)\n64-bit stream"]
    OUCH --> TX["tx_* 64-bit stream\n+ rx_ts_cycles"]
```

---

## 3. Clock, Reset & Global Stream Convention

### 3.1 Clock & Reset
- **Single synchronous core clock**: `clk`.
  - Target frequency: **125 MHz** (`8.0 ns` period; 1 byte/cycle @ 1 Gbit/s).
  - Minimum acceptable frequency for 1 Gbit/s worst-case `'D'` throughput: `168 ns / worst_case_cycles` (at 12 cycles/msg worst-case, **71.4 MHz**; even at 80 MHz, 12 cycles = 150 ns < 168 ns).
  - Note: actual achieved `fmax` will be reported from `nextpnr-ecp5`. If `fmax < 125 MHz`, we will explicitly check whether both `< 1 us` and 1 Gbit/s line rate still hold at the achieved `fmax` and report honestly if not.
- **Reset**: Synchronous active-high reset `rst` on all flip-flops (matches ECP5 and Xilinx best practice; keeps SymbiYosys formal proofs simple). Memories do not require bulk reset except valid-bit clearing or an internal init FSM (`init_done` output!).
  - **Init FSM**: `tf_order_book` runs an explicit synchronous clear sweep over `ORDER_TABLE_SETS` (2,048 cycles = 16.4 us @ 125 MHz) and `LEVEL_ROWS * 2 * NUM_SYMBOLS` (64 cycles) after `rst` deasserts, asserting `init_done = 1`. While `!init_done`, `cmd_ready = 0` so no order can ever hit uninitialized EBR state (essential for real hardware AND Verilator `--x-assign unique` / X-safety!).

### 3.2 Unified Valid/Ready Stream Convention
Open-source Yosys/SBY has edge-case bugs with SystemVerilog `interface` modports, so **every** block uses **plain flattened ports** with identical valid/ready semantics:
- **Handshake**: Transfer occurs strictly on `posedge clk` when `<p>_valid && <p>_ready`.
- **Stability rule** (formally verified!): Once `<p>_valid` is asserted with `!<p>_ready`, `<p>_valid` MUST stay asserted and ALL payload signals (`<p>_data`, `<p>_keep`, `<p>_last`, `<p>_user`, etc.) MUST remain unchanged until the transfer completes (`<p>_valid && <p>_ready`).
- **No combinational `ready -> valid` loops**: `<p>_valid` must not depend combinationally on `<p>_ready`.
- **Reset rule**: `<p>_valid == 1'b0` on the cycle after `rst == 1'b1`.

### 3.3 64-bit Byte-Stream Lane Ordering (Big-Endian Wire Order)
Every byte stream (`rx_*`, `udp_*`, `itch_raw_*`, `tx_*`) is **64 bits wide (8 bytes/beat)** in **MSB-first network byte order**:
```
Byte offset in beat:   +0      +1      +2      +3      +4      +5      +6      +7
Bit slice:           [63:56] [55:48] [47:40] [39:32] [31:24] [23:16] [15:8]  [7:0]
tkeep bit:           tkeep[7] tkeep[6] tkeep[5] tkeep[4] tkeep[3] tkeep[2] tkeep[1] tkeep[0]
```
- All non-final beats (`tlast == 0`) must have `tkeep == 8'hFF`.
- On final beats (`tlast == 1`), `tkeep` is a contiguous MSB prefix mask for `1..8` valid bytes (e.g., 1 byte -> `8'b1000_0000`, 7 bytes -> `8'b1111_1110`, 8 bytes -> `8'b1111_1111`). Unused low byte lanes should be driven to `8'h00`.
- Example: OUCH 5.0 `'O'` (47 B) occupies 6 beats: beats 0–4 have `tkeep = 8'hFF`, beat 5 has `tkeep = 8'hFE` (`tlast = 1`).

### 3.4 Built-In Cycle Timestamping
`tickforge_top` maintains a free-running 32-bit cycle counter `cycle_cnt` (`0` on reset, +1 per `clk`).
- At `rx_valid && rx_ready` of the beat carrying the **last byte** of an ITCH message, the arrival cycle is captured as `rx_ts_cycles[31:0]`.
  - Specifically: `tf_moldudp64_parser` captures `cycle_cnt` on the beat delivering the last byte of each ITCH message (accurate to the exact wire beat arriving from `rx_fifo`; for end-to-end measurement from `tickforge_top.rx_*`, `tf_fifo_sync` stores an optional 32b entry timestamp or the top-level wrapper/testbench computes `tx_cycle - rx_last_byte_cycle` using `msg_seq`!).
  - To guarantee exact end-to-end top-level latency **without** FIFO masking delay: `rx_tuser` on `rx_fifo` carries `rx_in_ts[31:0]` captured **before** the RX FIFO at `tickforge_top.rx_valid && rx_tready`!Wait: `rx_in_ts` goes into the FIFO payload? `512 x (64 + 8 + 1 + 1 + 32) = 106 bits` -> **3 EBRs** (`512x36 * 3 = 108 bits`)! Even better: only `rx_tlast`? No, a packet can hold multiple ITCH messages whose last bytes arrive on different beats, so storing `rx_in_ts[31:0]` per beat in the RX FIFO costs only 1 extra EBR (3 vs 2!) and gives **exact beat-level arrival timestamping** through the entire pipeline!
  - Exact latency reported per emitted order:
    - `lat_first_beat = tx_first_beat_cycle - ord_rx_ts_cycles`
    - `lat_last_beat  = tx_last_beat_cycle  - ord_rx_ts_cycles`
    - Also `lat_rx_to_book_update` measured in simulation for M1/M2!

---

## 4. Module Interfaces (Exact Port Contracts)

All shared packed structs and constants live in `rtl/include/tf_types_pkg.sv`.

### 4.1 `tf_fifo_sync` (`rtl/common/tf_fifo_sync.sv`)
Parameters: `WIDTH` (default 64), `DEPTH` (power of 2, default 512), `ALMOST_FULL_THRESH`.
Ports: `clk`, `rst`, `in_valid`, `in_ready`, `in_data[WIDTH-1:0]`, `out_valid`, `out_ready`, `out_data[WIDTH-1:0]`, `count[$clog2(DEPTH+1)-1:0]`, `almost_full`.
Implementation: Wraps `tf_ram_sdp`, 0-cycle FWFT (show-ahead) output register so `out_valid` has no combinational dependency on `out_ready`. Formally verified in SymbiYosys!

### 4.2 `tf_ram_sdp` / `tf_ram_tdp` (`rtl/common/`)
Generic synchronous-read inferred BRAM/EBR wrappers (Parameters: `WIDTH`, `DEPTH`, `INIT_ZERO`). Cleanly replaceable by Xilinx `xpm_memory_sdpram` / `BRAM` primitives later.

### 4.3 `tf_eth_udp_parser` (`rtl/net/tf_eth_udp_parser.sv`)
Parses Ethernet II (14 B) + IPv4 (20 B, supports `IHL = 5..15`) + UDP (8 B). Drops and counts: `rx_err`, runt frame (< 42 B), non-IPv4 (`ethertype != 0x0800`), IPv4 version != 4 or `IHL < 5`, non-UDP (`proto != 17`), bad IPv4 header checksum, fragmented IPv4 (`MF=1` or `frag_offset != 0`), destination IP mismatch (when `cfg_filter_ip_en`), destination UDP port mismatch (when `cfg_filter_port_en`), truncated UDP/IPv4 length (`total_len` mismatch or beat ends early). Strips padding beyond `udp_len - 8`!
- Config inputs: `cfg_filter_ip_en`, `cfg_dst_ip[31:0]`, `cfg_filter_port_en`, `cfg_dst_port[15:0]`.
- Input stream: `rx_valid`, `rx_ready`, `rx_tdata[63:0]`, `rx_tkeep[7:0]`, `rx_tlast`, `rx_tuser_err`, `rx_ts[31:0]`.
- Output stream: `udp_valid`, `udp_ready`, `udp_tdata[63:0]`, `udp_tkeep[7:0]`, `udp_tlast`, `udp_tuser_err`, `udp_ts[31:0]`, `udp_len[15:0]` (UDP payload byte length = `header.udp_len - 8`).
- Length policy (v1.1 reconciliation with WP B): accepts `udp_len >= 8 && udp_len <= total_len - IHL*4` (strips trailing IP/Ethernet padding beyond `udp_len - 8`). An empty valid datagram (`udp_len == 8`) counts as `stat_udp_pass_cnt` and emits no output beat.
- Timestamp caveat (v1.1): `udp_ts` carries the `rx_ts` of the latest RX beat contributing to each realigned output word, which can stamp carried-over bytes up to one RX beat late. End-to-end headline latency is therefore measured directly in the testbench from `seq` and the exact cycle the last byte entered `rx_*` so latency is never understated.
- Cut-through design: IPv4 checksum and header checks complete by beat 5 (byte 42); **Note on truncation**: if a frame ends prematurely *after* payload bytes started streaming, `udp_tlast` is asserted with `udp_tuser_err = 1`, which causes `tf_moldudp64_parser` to discard the incomplete trailing message block and flag `stat_pkt_err_cnt`.
- Stats (32-bit saturating counters): `stat_rx_pkt_cnt`, `stat_udp_pass_cnt`, `stat_drop_err_cnt`, `stat_drop_eth_cnt`, `stat_drop_ip_cnt`, `stat_drop_csum_cnt`, `stat_drop_frag_cnt`, `stat_drop_udp_cnt`, `stat_drop_len_cnt`.

### 4.4 `tf_moldudp64_parser` (`rtl/net/tf_moldudp64_parser.sv`)
Parses MoldUDP64 V1.00 header (20 B) and unpacks `Message Count` length-prefixed ITCH message blocks across arbitrary 64-bit word boundaries.
- Config inputs:
  - `cfg_session_id[79:0]` (10 ASCII bytes, MSB first)
  - `cfg_session_lock_en` (if 0, accept & latch first seen session; if 1, enforce `cfg_session_id`)
  - `cfg_seq_init_en`, `cfg_seq_init[63:0]` (optional start sequence; default 1)
  - `cfg_drop_on_gap` (`0` default: emit gap event & request, set `expected_seq = pkt_seq` and increment `expected_seq` per emitted message so aborted/truncated tails trigger gap recovery on the next packet, keep parsing while latching `flag_gap_seen`; `1`: drop out-of-order packets until `expected_seq` arrives)
- Input stream: `udp_*` from `tf_eth_udp_parser`.
- Output ITCH raw framed stream (one message per `tlast`-delimited frame):
  - `raw_valid`, `raw_ready`, `raw_tdata[63:0]`, `raw_tkeep[7:0]`, `raw_tlast`, `raw_seq[63:0]`, `raw_msg_len[15:0]`, `raw_ts[31:0]` (arrival cycle of the beat carrying this message's **last** byte!).
- Gap / Request output stream (20-byte Request Packet descriptor per MoldUDP64 spec):
  - `req_valid`, `req_ready`, `req_session[79:0]`, `req_seq[63:0]`, `req_count[15:0]`.
  - Note: Gap request emission is non-blocking with respect to data path (if `req_ready == 0`, increment `stat_req_drop_cnt` rather than stalling the market data feed!).
- Special handling:
  - `msg_count == 0` (Heartbeat): checks `pkt_seq` vs `expected_seq`; if `pkt_seq > expected_seq`, flags gap & emits Request; updates `stat_hb_cnt`.
  - `msg_count == 16'hFFFF` (End of Session): sets sticky `flag_eos_seen`, increments `stat_eos_cnt`, checks gap if `pkt_seq > expected_seq`.
  - Duplicates (`pkt_seq < expected_seq`):
    - Full duplicate (`pkt_seq + msg_count <= expected_seq`): drop packet, increment `stat_dup_pkt_cnt` and `stat_dup_msg_cnt += msg_count`.
    - Partial overlap (`pkt_seq < expected_seq < pkt_seq + msg_count`): skip already-seen prefix messages, count them in `stat_dup_msg_cnt`, emit only new tail messages!
  - Bad lengths / malformed:
    - Packet shorter than 20 B -> drop & `stat_malformed_pkt_cnt`.
    - `msg_len == 0` or `msg_len > 50` -> flag `stat_bad_len_cnt`, abort remainder of packet cleanly (never emit corrupt msg).
    - Block extends past UDP payload length or `udp_tlast` -> abort incomplete block, `stat_truncated_cnt`.
    - Extra trailing bytes after `msg_count` blocks -> `stat_trailing_byte_cnt` (all complete valid blocks before trailing garbage were delivered).
    - `udp_tuser_err` asserted -> discard any message needing a byte of the errored beat (messages already completed in earlier intact beats are kept), ignore Mold header if errored, count `stat_pkt_err_cnt` only (not malformed/truncated/trailing).
    - Session mismatch -> drop packet, `stat_session_err_cnt`.
- Stats: `stat_pkt_cnt`, `stat_msg_out_cnt`, `stat_hb_cnt`, `stat_eos_cnt`, `stat_gap_cnt`, `stat_dup_pkt_cnt`, `stat_dup_msg_cnt`, `stat_bad_len_cnt`, `stat_truncated_cnt`, `stat_trailing_byte_cnt`, `stat_session_err_cnt`, `stat_malformed_pkt_cnt`, `stat_pkt_err_cnt`, `stat_req_drop_cnt`, plus `expected_seq[63:0]`, `flag_gap_seen`, `flag_eos_seen`.

### 4.5 `tf_itch_decoder` (`rtl/itch/tf_itch_decoder.sv`)
Collects each framed 64-bit ITCH message (`raw_*`), checks `raw_msg_len` against the exact 23-type ITCH 5.0 spec table in [docs/specs.md](specs.md), rejects wrong-length or unknown message types (counts them, never emits garbage), and outputs a single packed `tf_itch_msg_t` per valid message.
- Input stream: `raw_*` from `tf_moldudp64_parser`.
- Output stream: `dec_valid`, `dec_ready`, `dec_msg` (`tf_itch_msg_t`).
- `tf_itch_msg_t` fields:
  - `kind [3:0]`: `ITCH_SYS`, `ITCH_DIR`, `ITCH_TRADE_ACT`, `ITCH_ADD`, `ITCH_EXEC`, `ITCH_EXEC_PX`, `ITCH_CANCEL`, `ITCH_DELETE`, `ITCH_REPLACE`, `ITCH_NONBOOK`
  - `msg_type [7:0]` (raw ASCII byte)
  - `has_mpid [0:0]` (`1` for `'F'`)
  - `printable [0:0]` (`1` for `'C'` with `'Y'`)
  - `side [0:0]` (`0` = Buy `'B'`, `1` = Sell `'S'`)
  - `stock_locate [15:0]`
  - `tracking_num [15:0]`
  - `timestamp_ns [47:0]`
  - `order_ref [63:0]` (for `'U'`, this is `Original Order Reference Number`)
  - `new_order_ref [63:0]` (for `'U'`, `New Order Reference Number`; else `0`)
  - `price [31:0]` (`Price(4)`, host unsigned integer; note for `'C'`, holds `Execution Price` while book still uses resting display price!)
  - `shares [31:0]`
  - `stock_symbol [63:0]` (8 ASCII bytes, MSB = char 0)
  - `event_code [7:0]` (`'S'` event code or `'H'` trading state)
  - `seq [63:0]`
  - `rx_ts [31:0]`
- Validation rules:
  - Exact length match for all 23 types.
  - `'A'`/`'F'`: reject if `side` not `'B'`/`'S'` (count `stat_bad_field_cnt`).
  - `'C'`: reject if `printable` not `'Y'`/`'N'` (count `stat_bad_field_cnt`).
- Stats: `stat_decoded_cnt`, `stat_book_msg_cnt`, `stat_nonbook_cnt`, `stat_unknown_type_cnt`, `stat_bad_len_cnt`, `stat_bad_field_cnt`.

### 4.6 `tf_symbol_filter` (`rtl/itch/tf_symbol_filter.sv`)
Filters ITCH messages to `NUM_SYMBOLS = 8` configured symbols using an **8-entry 16-bit CAM** (0 EBRs, 1-cycle lookup, covers full `0..65535` `stock_locate` space without aliasing!).
- Config inputs:
  - `cfg_sym_en [7:0]`
  - `cfg_sym_name [7:0][63:0]` (8-byte right-space-padded ASCII ticker per slot)
  - `cfg_static_locate_en [7:0]` + `cfg_static_locate [7:0][15:0]` (optional pre-loaded locate codes for tests without `'R'`)
- Dynamic `'R'` learning: when `dec_msg.kind == ITCH_DIR`, compare `stock_symbol` against enabled `cfg_sym_name[i]`; on match, bind `locate_table[i] <= dec_msg.stock_locate` and `locate_valid[i] <= 1`.
- Trading state tracking: on `ITCH_TRADE_ACT` (`'H'`) matching slot `i` by `stock_locate`, update `sym_halted[i] <= (dec_msg.event_code != "T")`. (Note: per spec, symbols start halted only if absent from pre-open spin; initialize `sym_halted = 8'h00` when `cfg_assume_trading_default = 1`, or `8'hFF` if strict pre-open spin required; default `1` for easy synthetic replay, configurable!)
- System events (`'S'`): forwarded with `cmd_op = CMD_SYS`, `sym_idx = 0`, `stock_symbol = 0` (on `'C'` End of Messages or `'O'` Start, exposed via `last_sys_event[7:0]`).
- Output stream: `cmd_valid`, `cmd_ready`, `cmd_msg` (`tf_book_cmd_t`):
  - `op [3:0]`: `CMD_ADD`, `CMD_EXEC`, `CMD_CANCEL`, `CMD_DELETE`, `CMD_REPLACE`, `CMD_SYS`
  - `sym_idx [2:0]`
  - `side [0:0]`
  - `sym_halted [0:0]`
  - `msg_type [7:0]`
  - `order_ref [63:0]`
  - `new_order_ref [63:0]`
  - `price [31:0]`
  - `shares [31:0]`
  - `seq [63:0]`
  - `rx_ts [31:0]`
  - `stock_symbol [63:0]` (for downstream OUCH symbol without extra lookup!)
- Non-matching symbols and `ITCH_NONBOOK` are consumed immediately (1 cycle) and counted in `stat_filtered_cnt`.
- Stats: `stat_pass_cnt`, `stat_filtered_cnt`, `stat_dir_bind_cnt`, `sym_locate_valid[7:0]`, `sym_halted[7:0]`, `last_sys_event[7:0]`.

### 4.7 `tf_order_book` (`rtl/book/tf_order_book.sv`)
Maintains order state and **Top 5 price levels per side for 8 symbols** (`A`/`F`/`E`/`C`/`X`/`D`/`U`).

#### Parameters (frozen defaults, shrinkable in tests)
- `NUM_SYMBOLS = 8`
- `TOP_K = 5`
- `ORDER_SETS = 2048` (power of 2)
- `ORDER_WAYS = 4` -> **8,192 live orders across 8 symbols**
- `LEVEL_BANKS = 16` (power of 2, interleaved across price ranks so `bank = rank % 16`, `row = rank / 16`)
- `LEVEL_ROWS = 4` -> **64 tracked price levels per `(symbol, side)` = 1,024 total levels**

#### Order-ID Hash Table Design (EBR)
- Hash function: bijective-style mixing fold over 64-bit `order_ref`:
  `h = order_ref ^ (order_ref >> 17) ^ (order_ref >> 33) ^ (order_ref >> 49); idx = h[LOG_SETS-1:0];`
  (XOR + fixed shifts = 0 DSPs, tiny LUT depth, spreads sequential & sparse refs across all sets; exact same function in C++20 reference model!)
- Entry layout (144 bits/slot, fits 4 x 36b or 8 x 18b ECP5 EBRs per way):
  - `[143]` `valid` (1 b)
  - `[142:140]` `sym_idx` (3 b)
  - `[139]` `side` (1 b)
  - `[138:132]` reserved (7 b, 0)
  - `[131:68]` `order_ref` (64 b — exact full tag, zero aliasing)
  - `[67:36]` `price` (32 b — resting display `Price(4)`)
  - `[35:4]` `shares` (32 b — remaining display shares)
  - `[3:0]` reserved (4 b, 0)
- **Collision & Full-Table Policy (never fails silently!)**:
  - Up to `ORDER_WAYS` (4) colliding orders coexist in one bucket with 1-cycle parallel tag check across all 4 ways.
  - **Bucket full on Add / Replace-Add**: Reject insertion of the new order into the table AND do NOT add its shares to the price-level table (keeps order table and price-level totals strictly consistent!). Increment `stat_table_full_cnt`, latch `flag_table_full = 1`, record `last_full_ref[63:0]`, set `book_degraded = 1`.
  - **Duplicate `order_ref` on Add**: Reject duplicate, increment `stat_dup_ref_cnt`, latch `flag_dup_ref = 1`.
  - **Order miss on Execute / Cancel / Delete / Replace**: Do not modify any price level (for `'U'`, do not insert phantom order since side/symbol are unknown per spec). Increment `stat_order_miss_cnt`, latch `flag_order_miss = 1`.
  - **Over-execute / Over-cancel** (`cmd.shares > entry.shares`): Clamp deduction to `entry.shares` and delete order cleanly (never underflow price level). Increment `stat_over_exec_cnt`, latch `flag_over_exec = 1`.
  - **Zero-share Add**: Reject, increment `stat_zero_qty_cnt`.
  - **Zero-share Replace**: Deletes original order without inserting a new one (per spec: 0 remaining display shares = dead order).
  - **Cross-symbol mismatch** (E/C/X/D/U locate disagrees with stored `entry.sym_idx`): Treat as error, increment `stat_sym_mismatch_cnt`, flag `flag_sym_mismatch = 1`, do not corrupt another symbol's book.

#### Price-Level Table Design (Banked Sorted EBR)
- Per `(sym_idx, side)` stores up to `LEVEL_DEPTH = LEVEL_BANKS * LEVEL_ROWS = 64` active price levels sorted best-to-worst (bid: descending price; ask: ascending price).
- Layout per entry (80 bits, packed inside `3 x 36b = 108b` EBR slice per bank):
  - `[79:64]` `order_cnt` (16 b; entry valid iff `order_cnt != 0`)
  - `[63:32]` `price` (32 b)
  - `[31:0]` `shares` (32 b, saturating? Actually widened check: if `shares + add_qty` would overflow 32b, flag `stat_qty_overflow_cnt` and saturate at `32'hFFFF_FFFF`).
- Bank mapping: `bank = rank[3:0]`, `row = {sym_idx, side, rank[5:4]}` (64 rows total per bank; EBR depth 64 uses `512x36` slices on ECP5!).
- **Overflow policy (when 64 levels already occupied and a new distinct price arrives)**:
  - If new price is **worse** than rank 63: keep Top-64 intact, do NOT evict any better level, increment `stat_level_overflow_cnt`, latch `flag_level_overflow = 1`. (Note: order table tracks `level_dropped`? Even simpler: keep a 1-bit `in_levels` flag in the **reserved bits `[138]`** of the 144-bit order table entry!! That way, when an untracked deep order is later deleted/executed/replaced, it does **NOT** trigger a spurious `level_miss` — and the C++20 hardware-exact model mirrors the exact same `in_levels` bit!)
  - If new price is **better** than rank 63: shift ranks down, evict rank 63 cleanly, increment `stat_level_evict_cnt`, latch `flag_level_overflow = 1`, mark `book_degraded = 1` (since a subsequent delete of an order at the evicted rank 63 price won't find its level; we count that in `stat_level_miss_cnt` without corrupting any active level!).
- **Top-5 Mirror (Registers)**: Ranks `0..4` per `(sym_idx, side)` are mirrored in registers (`8 x 2 x 5 x 80b = 6,400 FFs`) and updated immediately whenever rank `0..4` changes.
- **Output stream**: `bk_valid`, `bk_ready`, `bk_upd` (`tf_book_update_t`), emitted once per processed command (after Top-5 is updated; wait: on `'U'`, emits once after both old delete and new add complete, so Strategy never sees a transient half-replaced empty book!):
  - `sym_idx [2:0]`, `stock_symbol [63:0]`, `sym_halted [0:0]`
  - `seq [63:0]`, `rx_ts [31:0]`, `msg_type [7:0]`
  - `bbo_changed [0:0]`, `top5_changed [0:0]`, `book_degraded [0:0]`, `init_done` (port)
  - `bid_valid [4:0]`, `bid_price [4:0][31:0]`, `bid_qty [4:0][31:0]`, `bid_cnt [4:0][15:0]`
  - `ask_valid [4:0]`, `ask_price [4:0][31:0]`, `ask_qty [4:0][31:0]`, `ask_cnt [4:0][15:0]`
- Note: `bk_upd` is a packed struct with `bid_valid`/`ask_valid` bit 0 = best (L1) and bit 4 = L5.
- Stats & sticky flags: `init_done`, `book_degraded`, `flag_table_full`, `flag_dup_ref`, `flag_order_miss`, `flag_over_exec`, `flag_sym_mismatch`, `flag_level_overflow`, `stat_cmd_cnt`, `stat_live_orders[15:0]`, `stat_peak_orders[15:0]`, `stat_collision_cnt`, `stat_table_full_cnt`, `stat_dup_ref_cnt`, `stat_order_miss_cnt`, `stat_over_exec_cnt`, `stat_zero_qty_cnt`, `stat_sym_mismatch_cnt`, `stat_level_overflow_cnt`, `stat_level_evict_cnt`, `stat_level_miss_cnt`, `stat_qty_overflow_cnt`, `last_full_ref[63:0]`.

### 4.8 `tf_strategy` (`rtl/strat/tf_strategy.sv`)
Deterministic **L1 Order Book Imbalance** signal generator (no profit claims).
- Trigger conditions (all must hold on `bk_valid && bk_upd.bbo_changed` or configurable `cfg_eval_on_any`):
  1. `cfg_strat_en == 1`
  2. `!bk_upd.sym_halted`
  3. `!(cfg_halt_on_degraded && bk_upd.book_degraded)`
  4. `bk_upd.bid_valid[0] && bk_upd.ask_valid[0]` and `bk_upd.ask_price[0] > bk_upd.bid_price[0]` (valid non-crossed book)
  5. `(bk_upd.ask_price[0] - bk_upd.bid_price[0]) <= cfg_max_spread`
  6. `total = {1'b0, bid0} + {1'b0, ask0}; total >= cfg_min_depth`
  7. **Buy**: `bid0 > ask0` and `({1'b0, bid0 - ask0} * cfg_imb_den) >= (total * cfg_imb_num)`
     **Sell**: `ask0 > bid0` and `({1'b0, ask0 - bid0} * cfg_imb_den) >= (total * cfg_imb_num)`
  8. Edge-trigger (when `cfg_edge_only`): fires only when `side_sig` transitions from `NONE` (or opposite side) to `BUY`/`SELL`.
  9. Per-symbol cooldown: `cfg_cooldown_cycles` elapsed since the symbol's last fire (implemented via a per-symbol decrementing counter `cd_left_q` + `cd_active_q`, immune to 32-bit `cycle_cnt` wraparound; disabled if `cfg_cooldown_cycles == 0`). Note: takes effect using the `cfg_cooldown_cycles` value active when the symbol fired.
- Order parameters:
  - `qty = cfg_order_qty`
  - `price = cfg_aggressive ? (buy ? ask0 : bid0) : (buy ? bid0 : ask0)`
- Output stream: `ord_valid`, `ord_ready`, `ord_req` (`tf_order_req_t`: `sym_idx[2:0]`, `stock_symbol[63:0]`, `side`, `qty[31:0]`, `price[31:0]`, `seq[63:0]`, `rx_ts[31:0]`).
- Config inputs:
  - `cycle_cnt[31:0]` (shared free-running cycle counter from `tickforge_top`)
  - `cfg_strat_en`, `cfg_halt_on_degraded`, `cfg_eval_on_any`, `cfg_edge_only`, `cfg_aggressive`, `cfg_imb_num[7:0]`, `cfg_imb_den[7:0]`, `cfg_min_depth[31:0]`, `cfg_max_spread[31:0]`, `cfg_order_qty[31:0]`, `cfg_cooldown_cycles[31:0]`.
- Stats: `stat_eval_cnt`, `stat_buy_sig_cnt`, `stat_sell_sig_cnt`, `stat_cooldown_skip_cnt`.

### 4.9 `tf_risk_check` (`rtl/strat/tf_risk_check.sv`)
Hard pre-trade risk gate (formally verified in SymbiYosys).
Parameters: `NUM_SYMBOLS = 8`, `RATE_SLOTS = 16` (timestamps stored for exact sliding window!).
- Config inputs:
  - `cycle_cnt[31:0]` (shared free-running cycle counter from `tickforge_top`)
  - `cfg_kill_switch` (external active-high kill input)
  - `cfg_kill_clear` (clears latched kill ONLY when `!cfg_kill_switch`)
  - `cfg_max_order_qty[31:0]`
  - `cfg_max_pos[31:0]` (symmetric per-symbol `[-cfg_max_pos, +cfg_max_pos]`, signed conservative exposure)
  - `cfg_price_min[7:0][31:0]`, `cfg_price_max[7:0][31:0]` (per-symbol price band; also enforces `0 < price <= 32'd2_000_000_000`)
  - `cfg_max_orders_per_win[$clog2(RATE_SLOTS+1)-1:0]` (0..`RATE_SLOTS`; `0` blocks all orders)
  - `cfg_rate_window_cycles[31:0]` (sliding window length in clock cycles, must be `< 2^31`; if `cfg_rate_en == 1 && cfg_rate_window_cycles == 0`, fails closed by rejecting all orders)
  - `cfg_rate_en`
- Exact 5 checks (bitmask `reason[4:0]`):
  - `[0]` `REJ_KILL`: `cfg_kill_switch || kill_latched`
  - `[1]` `REJ_SIZE`: `qty == 0 || qty > cfg_max_order_qty || qty >= 32'd1_000_000` (OUCH 5.0 max qty!)
  - `[2]` `REJ_POS`: widened 35-bit signed `next_pos = side ? (pos[sym] - qty) : (pos[sym] + qty)` violates `[-cfg_max_pos, +cfg_max_pos]`
  - `[3]` `REJ_PRICE`: `price == 0 || price > 32'd1_999_999_900` (OUCH 5.0 max limit price) or `price < cfg_price_min[sym]` or `price > cfg_price_max[sym]`
  - `[4]` `REJ_RATE`: `cfg_rate_en` and (`cfg_max_orders_per_win == 0` or count of valid emitted timestamps with `(cycle_cnt - ts) < cfg_rate_window_cycles` is `>= cfg_max_orders_per_win`)
- Note on timestamp wraparound in sliding window: mark timestamps older than `cfg_rate_window_cycles` expired each cycle when `cycle_cnt - ts >= cfg_rate_window_cycles` (works accurately across 32-bit wrap as long as `cfg_rate_window_cycles < 2^31`!).
- Input stream: `ord_valid`, `ord_ready`, `ord_req` (`tf_order_req_t`).
- Output stream: `pass_valid`, `pass_ready`, `pass_req` (`tf_order_req_t`).
- Reject event (non-blocking sideband): `rej_valid`, `rej_reason[4:0]`, `rej_seq[63:0]`, `rej_sym[2:0]`.
- Position update: occurs atomically when a passing order commits into the output register (`do_pass`, never double-counted under `pass_ready` backpressure; conservative open-loop full-fill assumption, documented clearly). Note: `cfg_max_pos` is clamped at `32'h7FFF_FFFF` (`INT32_MAX`).
- Outputs/stats: `kill_latched`, `pos[7:0][31:0]` (signed), `stat_pass_cnt`, `stat_reject_cnt`, `stat_rej_kill_cnt`, `stat_rej_size_cnt`, `stat_rej_pos_cnt`, `stat_rej_price_cnt`, `stat_rej_rate_cnt`.

### 4.10 `tf_ouch_encoder` (`rtl/ouch/tf_ouch_encoder.sv`)
Encodes `tf_order_req_t` into exact 47-byte OUCH 5.0 Enter Order (`'O'`) per [docs/specs.md](specs.md) with empty optional appendage (`Appendage Length = 0x0000`).
- Config inputs: `cfg_tif[7:0]` (default `8'h30` = `'0'` Day; `'3'` = IOC).
- Input stream: `pass_valid`, `pass_ready`, `pass_req` (`tf_order_req_t`).
- Output stream: `tx_valid`, `tx_ready`, `tx_tdata[63:0]`, `tx_tkeep[7:0]`, `tx_tlast`, `tx_ts[31:0]` (`rx_ts` carried through!), `tx_user_ref[31:0]`, `tx_seq[63:0]`.
- `UserRefNum`: starts at `1`, increments by `1` on each accepted order. When `0xFFFF_FFFE` is accepted, `flag_ref_exhausted` latches `1` and `pass_ready` drops to `0`, so `0xFFFF_FFFF` is never emitted and the counter never wraps.
- `ClOrdID`: 14 ASCII bytes = `"TF"` + 12 uppercase hex chars (`{16'h0, user_ref_num}` formatted as 12 hex digits `'0'..'9','A'..'F'`).
- Output beat schedule: 6 beats (`47 B`: beats `0..4` have `tkeep = 8'hFF`, beat `5` has `tkeep = 8'hFE`, `tlast = 1`).
- Stats: `stat_tx_order_cnt`, `last_user_ref[31:0]`, `flag_ref_exhausted`.

### 4.11 `tickforge_top` (`rtl/top/tickforge_top.sv`)
Top-level integration wrapper connecting all modules above:
- `rx_fifo` (`tf_fifo_sync`, `DEPTH = 512`, `WIDTH = 106`: `64 data + 8 keep + 1 last + 1 err + 32 rx_in_ts`)
- `tf_eth_udp_parser` -> `tf_moldudp64_parser` -> `tf_itch_decoder` -> `tf_symbol_filter` -> `tf_order_book` -> `tf_strategy` -> `tf_risk_check` -> `tf_ouch_encoder`
- Exposes `cycle_cnt`, `lat_first_beat`, `lat_last_beat`, `lat_min_first`, `lat_max_first`, `lat_min_last`, `lat_max_last`, plus all config/status ports.
- Also provides `tickforge_m1_top` (or parameter `ENABLE_ORDER_OUT` / standalone M1/M2 harness wrapper) so M1 verifies `eth_udp -> moldudp64 -> itch_decoder -> symbol_filter -> order_book` before M3 enables `strategy -> risk -> ouch`.

---

## 5. Memory Budget (`LFE5U-85F-6BG381C`: 208 x 18 Kb EBR = 3,744 Kb)

| Block | Organization | Bits | Est. EBRs (18 Kb) | Notes |
|---|---|---:|---:|---|
| `rx_fifo` | `512 x 106 b` | 54,272 | 3 | Absorbs ~2.7 full 1500 B Ethernet frames |
| `tf_order_book` order table | `4 ways x 2048 sets x 144 b` (8,192 orders) | 1,179,648 | 64 | `2048 x 18 b = 2 EBRs` x `8 slices x 4 ways` |
| `tf_order_book` level table | `16 banks x 64 rows x 80 b` (64 lvls x 8 sym x 2 sides) | 81,920 | 48 | `512 x 36 b` slice wastes depth at 64 rows (3 EBRs/bank); fast 4-row parallel scan |
| `tf_order_book` Top-5 mirror | `8 sym x 2 sides x 5 x 80 b` | 6,400 | 0 | Registers (~6.4K FFs, <8% of 83.6K FFs) |
| `tf_symbol_filter` locate CAM | `8 x (1 + 16 + 64 + 1) b` | 656 | 0 | Registers (0 EBRs, full 16b locate range) |
| `tf_risk_check` rate window | `16 x 33 b` | 528 | 0 | Registers |
| **Total Estimated** | | **1,323,424** | **115 / 208 (55.3%)** | Generous headroom for P&R routing & timing |

*Note: Actual Yosys/nextpnr LUT4, FF, EBR, and DSP numbers will replace these estimates at M4.*

---

## 6. Latency Budget (Cycles, `last_byte_in -> order_out`)

Measured from the cycle `rx_valid && rx_ready` accepts the beat containing the **last byte** of the triggering ITCH message at `tickforge_top`:

| Stage | Best / Fast Path (cycles) | Worst Case (cycles) | Notes |
|---|---:|---:|---|
| `rx_fifo` (empty path) | 1 | 1 | FWFT output reg |
| `tf_eth_udp_parser` (cut-through) | 1 | 2 | Payload already past header |
| `tf_moldudp64_parser` (realign + emit) | 2 | 3 | Cross-word realignment |
| `tf_itch_decoder` (collect + decode) | 2 | 2 | Last beat closes frame, 1-cycle decode |
| `tf_symbol_filter` (CAM lookup) | 1 | 1 | Registered output |
| `tf_order_book` (hash + level update + Top-5) | 5 | 14 | Fast path Top-5; `'U'` or rank-63 shift worst case |
| `tf_strategy` (3-stage pipelined mult + reg) | 3 | 3 | Registered multiply breaks DSP->cmp path |
| `tf_risk_check` (5 checks + commit) | 2 | 2 | 1-cycle check + 1-cycle reg |
| `tf_ouch_encoder` (`first beat` / `last beat`) | 1 / 6 | 1 / 6 | 47 B = 6 beats @ 64-bit |
| **Total (`last_in -> first_out`)** | **17 cycles** | **28 cycles** | |
| **Total (`last_in -> last_out`)** | **22 cycles** | **33 cycles** | |

### Target Check Against `< 1 us` Goal (Budgeted, Pre-Simulation)
- At **125 MHz** (`8.0 ns`): `22..33 cycles` = **176–264 ns** (3.8x–5.7x margin under 1 us).
- At **100 MHz** (`10.0 ns`): `22..33 cycles` = **220–330 ns** (3.0x–4.5x margin under 1 us).
- At **62.5 MHz** (`16.0 ns`): `22..33 cycles` = **352–528 ns** (1.9x–2.8x margin under 1 us).

### Target Check Against 1 Gbit/s Line Rate (Budgeted, Pre-Simulation)
- Worst-case `'D'` message spacing = **168 ns** (21 B @ 125 MB/s).
- Worst-case `tf_order_book` initiation interval (II): **~12 cycles** (no burst stall!).
  - At **100 MHz**: `12 cycles = 120 ns < 168 ns` (1.4x margin).
  - At **80 MHz**: `12 cycles = 150 ns < 168 ns` (1.1x margin).
  - At **62.5 MHz**: `12 cycles = 192 ns > 168 ns` -> would overflow on sustained back-to-back deep `'D'` messages unless II <= 10 cycles! (We will measure exact II in simulation and report honestly!)

---

## 7. Work Package Ownership & Directory Layout

```
tickforge/
├── docs/
│   ├── specs.md                 # Verified Nasdaq spec summary
│   └── architecture.md          # THIS frozen contract
├── rtl/
│   ├── include/tf_types_pkg.sv  # Frozen structs, enums, constants
│   ├── common/                  # tf_ram_sdp, tf_ram_tdp, tf_fifo_sync
│   ├── net/                     # WP B: tf_eth_udp_parser, tf_moldudp64_parser
│   ├── itch/                    # WP B: tf_itch_decoder, tf_symbol_filter
│   ├── book/                    # WP C: tf_order_book
│   ├── strat/                   # WP D: tf_strategy, tf_risk_check
│   ├── ouch/                    # WP D: tf_ouch_encoder
│   └── top/                     # tickforge_top
├── model/                       # WP A: C++20 reference model (CMake + CLI + tests)
├── scripts/                     # download_itch.sh, gen_synthetic.py, run_all.sh
├── tb/                          # WP E: cocotb + Verilator tests & formal/ (.sby)
├── synth/                       # WP F: Yosys + nextpnr-ecp5 scripts + constraints
├── dashboard/                   # WP F: session replay dashboard
└── .github/workflows/ci.yml     # Lint, C++ tests, Verilator/cocotb, formal
```

- **WP A (`wp-model`)**: `model/`, `scripts/gen_synthetic.py`, `scripts/download_itch.sh`
- **WP B (`wp-net-dec`)**: `rtl/net/`, `rtl/itch/`
- **WP C (`wp-book`)**: `rtl/book/`
- **WP D (`wp-strat-risk`)**: `rtl/strat/`, `rtl/ouch/`
- **WP E (`wp-verif`)**: `tb/` (cocotb, Verilator, SymbiYosys formal proofs)
- **WP F (`wp-results`)**: `synth/`, `dashboard/`, `README.md` results

---

## 8. Milestone Gates

| Milestone | Scope | Exit Gate |
|---|---|---|
| **M1** | 1 symbol, decoder + order book match C++20 model on synthetic data | Verilator + cocotb per-message compare passes, lint clean, independent review passes |
| **M2** | 8 symbols match C++20 model on real `12302019` ITCH slice (and large synthetic fallback) | Per-message parity + peak table/level stats reported honestly, independent review passes |
| **M3** | Full pipeline packet-in -> OUCH 5.0 out, risk limits + hostile/backpressure tests + SymbiYosys proofs | All sim + formal proofs pass, latency cycles measured, independent review passes |
| **M4** | Yosys + `nextpnr-ecp5` P&R + timing closure, replay dashboard, README + CI | Real LUT/FF/EBR/DSP/fmax figures with exact commands, dashboard replays session, independent review passes |
