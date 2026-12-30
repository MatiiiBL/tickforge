# tickforge reference model

C++20 reference for the tickforge pipeline. It decodes ITCH 5.0, builds the book, and runs the
strategy, risk and OUCH stages with the rules in [docs/architecture.md](../docs/architecture.md).
Simulation only: it never connects to a broker or an exchange.

## Build and test

```sh
cmake -S model -B model/build -G Ninja
cmake --build model/build
ctest --test-dir model/build -j 4 --output-on-failure
```

`unit_*` tests cover each stage. `e2e_*` tests run `scripts/gen_synthetic.py`, replay its output, and
compare the result with counters and a final book that the generator computes on its own. Add
`-DTICKFORGE_SANITIZE=ON` for an AddressSanitizer and UBSan build. zlib is optional; without it, pipe
compressed files through `gzip -dc`.

## Run

```sh
python3 scripts/gen_synthetic.py --mode m1 --seed 1 --out-dir data/synthetic

model/build/tickforge_model --symbols AAPL --unbounded \
    --trace-jsonl golden.jsonl --stats-json golden.json data/synthetic/m1.itch
model/build/tickforge_model --symbols AAPL --bounded \
    --trace-jsonl bounded.jsonl --stats-json bounded.json data/synthetic/m1.frames.jsonl
cmp golden.jsonl bounded.jsonl
```

- `--unbounded` (default) is the exact golden book.
- `--bounded` is the hardware-exact book: same hash, table sizes, overflow policies and counters as
  `tf_order_book`. Resize it with `--order-sets`, `--order-ways` and `--level-depth`.
- `--cycle-mode` switches from ITCH timestamp pacing to explicit cycle/event mode (uses `"rx_cycle"`
  from frame JSONL when present, otherwise accumulates `--beat-cycles` per 64-bit beat, default `8`,
  and emits `"cycle"` in trace JSONL).
- `--hw-exact` enables RTL-exact edge semantics in `Strategy`, `RiskCheck`, and `OuchEncoder`
  (latched cooldown duration, `INT32_MAX` `max_pos` clamp, 32-bit `cycle_cnt` wrap, FIFO-head rate
  ring cleared on `window=0`, and `flag_ref_exhausted` latched on `0xFFFFFFFE`).
- `--sat-counters` clamps emitted `stat_*` counters to 32 bits (`UINT32_MAX`).
- Frame JSONL accepts optional `"beat_err": [0, 1, ...]` or `"err_beat": k` for per-64-bit-beat
  transport error injection via `EthUdpParser::parse_beats` / `MoldUdp64Parser::parse_beats`, plus
  optional `"rx_cycle"` and `"req_ready"` (`"req_ready"` is held for the frame; `1` drains the
  1-entry gap-request register immediately after accepting a gap request, `0` leaves it pending).
  Contradictory `"err": 1` with clean `"beat_err"`, specifying both `"beat_err"` and `"err_beat"`,
  and out-of-range `"err_beat"` / oversized `"beat_err"` are rejected with a line number.
- Input is length-prefixed ITCH (plain, gzip, or `-` for stdin) or frame JSONL. The format is detected.
- `MODE.manifest.json` lists the options (`model_args`) and expected counters for each generated file.
- `--help` lists everything else.

## Trace format

One JSON object per line, in processing order. `"kind": "book"` lines mirror `tf_book_update_t`, plus
the command that caused them:

| Field | Meaning |
|---|---|
| `seq`, `ts_ns`, `msg_type`, `op` | Sequence number (message index for raw ITCH), ITCH timestamp, type, book command |
| `sym_idx`, `stock`, `sym_halted` | Filter slot, ticker, halt state |
| `side`, `order_ref`, `new_order_ref`, `price`, `shares` | Command fields. `side` is null except for adds. References are hex strings |
| `bbo_changed`, `top5_changed`, `book_degraded` | Flags after the command |
| `bid_valid`, `bid_price`, `bid_qty`, `bid_cnt`, and `ask_*` | Top 5. Index 0 and bit 0 are the best level |
| `order` | Only when the strategy fires: `side`, `qty`, `price`, `reject_reason`, and `user_ref` / `ouch_hex` if sent |

`"kind": "gap_request"` lines carry the MoldUDP64 request: `session`, `req_seq`, `req_count`, `hex`.

## Interpretations of the contract

The architecture document leaves these points open. The model does the following, and RTL that
differs will show up as a mismatch:

**Ethernet and MoldUDP64**
1. Every frame counts once, in `stat_udp_pass_cnt` or one drop counter. Version, IHL and destination IP
   go to `drop_ip`; protocol and port to `drop_udp`; runts and length errors to `drop_len`.
2. `expected_seq` advances once per emitted message (and resets to `pkt_seq` on a gap when
   `cfg_drop_on_gap` is clear), matching `tf_moldudp64_parser`, so messages lost in a truncated or
   bad-length tail show up as a gap on the next packet.
3. A heartbeat or end-of-session packet that reveals a gap also sets `expected_seq = pkt_seq`, unless
   `cfg_drop_on_gap` is set.
4. Legacy packet-level `parse(payload, true)` delivers complete blocks and only `stat_pkt_err_cnt`
   counts (not truncated, trailing or malformed). Beat-accurate `parse_beats` (enabled by `"beat_err"`
   or `"err_beat"` in frame JSONL) mirrors `tf_eth_udp_parser` cut-through realignment across odd/even
   IPv4 IHL and `tf_moldudp64_parser` dropping every byte from the first errored 64-bit beat onward
   (a damaged `< 20 B` header drops the whole packet with `stat_pkt_err_cnt` only; earlier complete
   messages are kept and advance `expected_seq`).
5. `stat_trailing_byte_cnt` counts bytes, not packets.

**Decoder and filter**

6. `stat_book_msg_cnt` is A F E C X D U. S, R and H are in neither that nor `stat_nonbook_cnt`.
7. `'H'` matches a slot by `stock_locate`, matching `tf_symbol_filter`. When `'R'` or `'H'` matches,
   it counts as neither passed nor filtered.
8. A static locate is a reset value; a later `'R'` rebinds it.
9. Every `'S'` is forwarded and produces one update for slot 0 with `stock_symbol = 0`, `sym_halted = 0`, and both change flags clear.

**Order book**

10. The change flags compare the top 5 before and after the whole command, so a replace with the same
    price and size reports no change.
11. An add is checked for zero shares, then duplicate reference, then a full set. A replace removes the
    original first, and the original stays removed if the new order is rejected.
12. `stat_collision_cnt` counts successful inserts into a set that already holds another order.
13. `book_degraded` is one sticky bit for all symbols. A full set or an eviction sets it; a new level
    worse than the last tracked one does not.
14. Orders at an evicted price keep `in_levels = 1`. If that price is tracked again later, removing such
    an order still reduces the new level, clamped at zero.

**Strategy, risk and OUCH**

15. The cooldown does not apply before a symbol's first order. An edge suppressed by the cooldown is not retried.
16. `stat_buy_sig_cnt` and `stat_sell_sig_cnt` count emitted orders.
17. `cfg_rate_window_cycles = 0` with `cfg_rate_en = 1` fails closed and rejects all orders, matching `tf_risk_check`.
18. `UserRefNum` `0xFFFFFFFF` is never sent. In RTL and `--hw-exact` mode, `flag_ref_exhausted` latches
    when `0xFFFFFFFE` is accepted; in the default C++ model, on the next call.
19. Note: `tf_symbol_filter` treats `cfg_static_locate_en[i] = 1` as permanently overriding `'R'` (and binds/halts all matching slots if duplicate names/locates are configured); the C++ model lets `'R'` overwrite a static locate and picks the lowest slot index. Unique configured symbols with `'R'` learning match identically.

Default mode derives cooldown/rate cycles from ITCH timestamp / `--clock-ns` and uses 64-bit counters;
pass `--cycle-mode`, `--hw-exact`, and `--sat-counters` to exercise explicit wire/event cycles,
RTL-exact strategy/risk/OUCH edge behavior, and 32-bit saturating counters. Still not modelled:
internal pipeline latency in cycles, `rx_ts` latching, stream backpressure, and `init_done`. Gap
request dropping (`stat_req_drop_cnt`) is modelled via `Engine::on_gap_request` / `"req_ready"`.

## Full-day replay of real data

`12302019.NASDAQ_ITCH50.gz` (268,744,780 messages), symbols `AAPL,MSFT,NVDA,AMZN,GOOGL,FB,TSLA,AMD`
(Meta traded as `FB` in 2019), about 20 seconds per run:

| | Unbounded | Bounded, 2048 x 4 orders, 64 levels |
|---|---:|---:|
| Book commands | 7,053,253 | 7,053,253 |
| Decode rejects | 0 | 0 |
| Order misses | 0 | 3,435,250 |
| Peak live orders | 151,169 | 8,192 (table capacity) |
| Rejected by a full set | n/a | 2,818,424 |
| Most levels on one side | 4,227 (AAPL bid) | 64 |
| Live orders after the close | 0 | 0 |

The golden book balances exactly over the whole day. The hardware-sized book does not hold this
workload: it first degrades at 06:49 ET, before the open. With AAPL alone (27,110 peak live orders) it
first degrades at 08:00 ET.
