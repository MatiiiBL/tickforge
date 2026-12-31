# tickforge

An FPGA market data engine in SystemVerilog targeting Lattice ECP5 (`LFE5U-85F-6BG381C`, open-source flow via Yosys + `nextpnr-ecp5`), with vendor-specific memory/FIFO primitives isolated behind wrappers in `rtl/common/` for future Xilinx portability.

**Simulation-only portfolio project.** No broker, no exchange connection, no real orders, and no claims about profitability.

## Pipeline

```
Ethernet II / IPv4 / UDP (64-bit MSB-first)
  -> rx_fifo (512 x 106b, 3 EBRs)
  -> tf_eth_udp_parser
  -> tf_moldudp64_parser (session, seq, gap request, dup, bad-len)
  -> tf_itch_decoder (all 23 ITCH 5.0 types, exact spec lengths)
  -> tf_symbol_filter (8-entry 16-bit stock_locate CAM)
  -> tf_order_book (8 symbols, top 5 levels, 4-way hash + 16-bank sorted levels)
  -> tf_strategy (L1 imbalance rule, integer cross-multiply)
  -> tf_risk_check (kill switch, size, signed pos, price band, sliding-window rate)
  -> tf_ouch_encoder (OUCH 5.0 Enter Order 'O', 47 B, empty appendage)
```

All interfaces use one flattened `valid`/`ready` streaming contract (documented in [docs/architecture.md](docs/architecture.md)). Protocol layouts were read directly from Nasdaq's official PDFs ([docs/specs.md](docs/specs.md)).

## Setup & One-Command Verification

Requires CMake, Ninja, a C++20 compiler, Python 3.10+, and [`oss-cad-suite`](https://github.com/YosysHQ/oss-cad-suite-build) (Verilator 5, Yosys, `nextpnr-ecp5`, SymbiYosys, `bitwuzla`), installed at `~/tools/oss-cad-suite` (or on `PATH`):

```sh
python3 -m venv .venv
.venv/bin/pip install cocotb==2.1.0 pytest==9.2.0
```

Then run everything in one command:

```sh
scripts/run_all.sh                                             # synthetic + formal + cocotb
scripts/run_all.sh --real-itch data/12302019.NASDAQ_ITCH50.gz  # + 1M real NASDAQ msgs
scripts/run_all.sh --synth                                     # + ECP5 Yosys/nextpnr OOC run
```

Market data is never committed. Use `scripts/download_itch.sh` to fetch Nasdaq's sample file into gitignored `data/`, or rely solely on `scripts/gen_synthetic.py`.

## Results (Simulated, Not Measured on Hardware)

### ECP5 Full-Chip Utilization & Timing (`LFE5U-85F-6BG381C`, OOC)

Command:

```sh
synth/run_synth.sh tickforge_top --ooc --seed 1 --freq 75
```

(Runs Yosys `synth_ecp5` and `nextpnr-ecp5 --85k --package CABGA381 --speed 6 --out-of-context --freq 75 --seed 1 --router router1 --timing-allow-fail`. Summary saved in [results/ecp5_tickforge_top_summary.txt](results/ecp5_tickforge_top_summary.txt). Out-of-context is used because `tickforge_top` exposes 149 flattened config/stat ports = 5,641 bits vs. 205 user I/O pins on BG381.)

| Metric | Used / Available | Share |
|---|---:|---:|
| `TRELLIS_COMB` | 31,238 / 83,640 | 37.3% |
| `TRELLIS_FF` | 26,186 / 83,640 | 31.3% |
| `TRELLIS_RAMW` | 45 / 10,455 | 0.4% |
| `DP16KD` (18 Kb EBR) | 115 / 208 | 55.3% |
| `MULT18X18D` | 4 / 156 | 2.6% |
| Achieved `fmax[clk]` (1 seed) | **53.15 MHz** | `18.82 ns` period |

Yosys netlist breakdown: `24,226` logic `LUT4`, `5,846` carry LUTs, `180` RAM LUTs, `45` `TRELLIS_DPR16X4`, `26,186` `TRELLIS_FF`, `115` `DP16KD`, `4` `MULT18X18D`. `DP16KD` matches the frozen `docs/architecture.md` budget (`115 / 208`) exactly.

The worst critical path (`18.81 ns`: `5.27 ns` logic, `13.02 ns` routing, `0.52 ns` clk-to-q) runs inside `u_risk` from `cycle_cnt` through the rate-window subtractor/compare and `do_pass` to `risk_pass_cnt.CE` (a 4.34 ns cross-chip route).

#### Out-of-Context Per-Module Estimates (1 seed each, indicative only)

Reproduce any row with `synth/run_synth.sh <module> --ooc --seed 1 --freq 75`:

| Module | Fmax | `TRELLIS_COMB` | FF | EBR | MULT | Notes |
|---|---:|---:|---:|---:|---:|---|
| `tf_ouch_encoder` | 204.21 MHz | 396 | 334 | 0 | 0 | `260` logic LUT4, `48` CCU2C |
| `tf_itch_decoder` | 135.4 MHz | 543 | 1,067 | 0 | 0 | Early OOC run (1 seed) |
| `tf_eth_udp_parser` | 115.7 MHz | 995 | 649 | 0 | 0 | Early OOC run (1 seed) |
| `tf_strategy` | 105.20 MHz | 1,562 | 1,245 | 0 | 4 | `764` logic LUT4, `353` CCU2C |
| `tf_symbol_filter` | 99.2 MHz | 2,132 | 772 | 0 | 0 | Early OOC run (1 seed) |
| `tf_moldudp64_parser` | 90.2 MHz | 2,003 | 1,610 | 0 | 0 | Early OOC run (`45` DPR16X4) |
| `tf_order_book` | 76.95 MHz | 19,151 | 18,328 | 112 | 0 | Regenerated at `b8b7f49` (1 seed; reproduced at `cef520b`) |
| `tf_risk_check` | 63.86 MHz | 2,986 | 1,636 | 0 | 0 | `2,236` logic LUT4, `327` CCU2C |

*(Note: `TRELLIS_COMB` counts logic LUT4 + carry/mux primitives.)*

### End-to-End Simulated Latency & Goal Check

Latency is measured **externally** by `tb/verilator/tb_tickforge.cpp` from `seq` and the exact cycle the last byte entered `rx_*`, then multiplied by the routed `53.15 MHz` period (`18.815 ns`). Internal `rx_ts` is not used as the headline number because carried-over words in `tf_eth_udp_parser` stamp up to one RX beat late (measured `max=32` vs. exact `max=40` cycles).

Note on pacing: `--line-rate` in `tb_tickforge.cpp` drives a fixed 8 cycles per 8-byte beat (`1 Gbit/s` at the `125 MHz` target, **`425 Mbit/s`** at the achieved `53.15 MHz`). Both that replay and a true `1 Gbit/s` (`3.4016` cycles/beat @ `53.15 MHz`) measurement on `m2.frames.jsonl` (20,000 msgs, 8 symbols, `max_fifo=1`, 683 orders) are shown below (**simulated, not measured on hardware**):

| Metric | 8 cyc/beat (425 Mbit/s @ 53.15 MHz) | 3.4016 cyc/beat (1 Gbit/s @ 53.15 MHz) |
|---|---:|---:|
| `last_in -> first_out` (min/p50/p99/max) | 23 / 32 / 35 / 35 cyc (**433 / 602 / 659 / 659 ns**) | 23 / 27 / 30 / 31 cyc (**433 / 508 / 564 / 583 ns**) |
| `last_in -> last_out` (min/p50/p99/max) | 28 / 37 / 40 / 40 cyc (**527 / 696 / 753 / 753 ns**) | 28 / 32 / 35 / 36 cyc (**527 / 602 / 659 / 677 ns**) |

- **`< 1 us` goal**: **MET (simulated, uncongested)** — maximum observed in this replay is `753 ns` (`677 ns` at true `1 Gbit/s` pacing) at `53.15 MHz`. Under heavy queueing (`hostile.frames.jsonl` driven at 1 beat/cycle), the two emitted orders took `113–117` cycles to first beat (`118–122` to last beat, `~2.2–2.3 us`).
- **`1 Gbit/s` zero-loss line-rate goal**: **NOT MET at `53.15 MHz` for sustained worst-case `'D'` messages.** A 21 B `'D'` message (`19 B` payload + `2 B` Mold length) arrives every `168 ns` at 1 Gbit/s. The order book's worst-case `'D'` initiation interval is `10` cycles (`10 × 18.815 ns = 188.2 ns > 168 ns`), so sustained zero-loss worst-case `'D'` requires **`>= 59.52 MHz`** (`6.4 MHz` faster than achieved). Realistic mixes (`m2`, `12302019` slice) pass with `max_fifo=1` at true `1 Gbit/s`; on synthetic rank-63 deletes at `1 Gbit/s`, a 2,500-delete burst fits (`442 / 512` FIFO peak) while 3,000+ overflows.

### Verification Summary

| Suite | Result |
|---|---|
| C++20 reference model (`ctest`) | `13/13` pass (units + `e2e_m1`, `e2e_m2`, `e2e_hostile`; Release + ASan/UBSan) |
| Verilator WP D (`tb_wp_d`) | `5/5` pass (`15k` strat, `12k` risk across `2^32` wrap, `500` OUCH TIF `'0'`/`'3'`, directed risk & strat corners) |
| Verilator beat-error parity (`tb_beat_parity`) | Exact `parse_beats` parity across IHL `5..15`, multi-beat errors, `ST_DRAIN`, `bad_len` + error, truncation + error, `req_ready=0` `stat_req_drop_cnt`, and random backpressure |
| M1 synthetic (`line-rate` + `backpressure`) | `1,912 / 1,912` book updates exact, all counters & stability checks pass |
| M2 8-symbol synthetic (`20k` msgs, `line-rate` + `backpressure`) | `19,393 / 19,393` book updates exact, `peak=566`, `col=282` |
| M2 real NASDAQ `12302019.NASDAQ_ITCH50.gz` (`10M` msgs, 8 syms) | `237,832 / 237,832` book updates exact (`peak=8,192`, `col=15,598`, `full=143,069`, `miss=30,698`, `lvl_ovf=3,277`, `lvl_ev=1,538`, `max_fifo=1`, `bk_lat` `14..31` cyc); `run_all.sh --real-itch` runs a `1M`-msg slice (`8,570` updates exact) |
| M3 full uncongested (`m2`, packet-in → OUCH out) | `19,393 / 19,393` updates exact, `683 / 683` OUCH 5.0 47 B byte-identical, all counters & `risk_pos` exact |
| M3 full hostile (`hostile.frames.jsonl`, burst) | `180 / 180` updates exact, `10 / 10` gap requests (`session`/`seq`/`count`) exact, `6 / 6` risk rejects exact, `2 / 2` OUCH 5.0 byte-identical, all counters exact |
| Deep `'D'` worst-case burst (`1,000` deletes, 40 levels) | `2,002 / 2,002` exact at 8 cyc/beat (`max_fifo=1`); at 1 beat/cycle (`max_fifo=512`), the testbench stalled the input for `5,886` cycles (a real MAC would drop frames) |
| cocotb (Verilator) | `tf_fifo_sync` & `tf_ouch_encoder` pass (`almost_full`, `count`, `tx_seq`, `tx_ts`, per-beat `tx_tkeep`, backpressure stability) |
| SymbiYosys (`bitwuzla`) | `fifo.sby` (`bmc`+`cover` d=20), `risk.sby` (`bmc`+`cover` d=14), `strat_ouch.sby` (`bmc`+`cover` d=20), `itch_flt.sby` (`prove` k-induction) all PASS |

### Real Market Data Capacity Finding (`12302019.NASDAQ_ITCH50.gz`)

Across the full trading day (`268,744,780` messages, symbols `AAPL,MSFT,NVDA,AMZN,GOOGL,FB,TSLA,AMD` — Meta traded as `FB` in 2019):

| | Unbounded Golden Model | Hardware Book (`2048×4`, `64` levels) |
|---|---:|---:|
| Book commands | 7,053,253 | 7,053,253 |
| Decode rejects / order misses | 0 / 0 | 0 / 3,435,250 |
| Peak live orders | 151,169 | 8,192 (table capacity) |
| Rejected by full set | n/a | 2,818,424 |
| Max levels on one side | 4,227 (`AAPL` bid) | 64 |
| Live orders after close | 0 | 0 |

The ECP5 `8,192`-slot book cannot hold 8 liquid full-day stocks (first degrades at `06:49 ET`; `AAPL` alone peaks at `27,110` live orders and degrades at `08:00 ET`). Overflow is never silent: `table_full`, `level_overflow`, `level_evict`, and `book_degraded` latch and count every anomaly, and the RTL matches the bounded C++20 model exactly across saturation.

## Replay Dashboard

Open [dashboard/index.html](dashboard/index.html) in a browser and load `build/replay.json` (generated by `scripts/run_all.sh` or `tb_tickforge --replay-json`), or serve both files from a local HTTP server. Set the P&R `Fmax` field to `53.15` (default) to view simulated nanosecond latencies alongside exact cycle counts.

## What Was Not Tested / Known Limits

- No physical FPGA board, pin constraints, PLL, Ethernet MAC/PCS, or CDC (single `clk` domain).
- Only one P&R seed (`seed=1`) was routed for full-chip `tickforge_top`; `u_risk`'s `risk_pass_cnt.CE` path is the current full-chip critical path to clear `59.52 MHz`.
- `synth/run_synth.sh` passes `--timing-allow-fail` by default so `scripts/run_all.sh --synth` reports timing cleanly; pass `--strict-timing` to make missed timing exit non-zero.
- Formal proofs for `fifo.sby`, `risk.sby`, and `strat_ouch.sby` are bounded BMC (`depth 20/14/20`), not unbounded k-induction. No formal proofs exist for `tf_order_book` or full `tf_moldudp64_parser` packet logic.
- `scripts/gen_synthetic.py` still emits `"err": 0` only; mid-beat errors are tested via `tb_beat_parity` and model unit tests, while full-top `tickforge_top` replay with injected mid-beat errors has not been run.
- 32-bit counter saturation at `0xFFFF_FFFF`, `UserRefNum` exhaustion at `0xFFFF_FFFE`, and reset mid-frame are not exercised end-to-end across `tickforge_top`.
- The dashboard JS was syntax-checked (`node --check`) and exercised with a stub DOM against `build/replay.json`, but not inspected interactively in a real browser.
- Local builds ran on macOS arm64 (AppleClang 21, plus GCC 16.2 for `model/`); Linux CI runs on GitHub Actions (`.github/workflows/ci.yml`) on push to `main`.

## Documentation

- [docs/specs.md](docs/specs.md) — Verified Nasdaq ITCH 5.0, MoldUDP64 V1.00, and OUCH 5.0 layouts and official links
- [docs/architecture.md](docs/architecture.md) — Frozen v1.0/v1.1 architecture, interfaces, memory budget, and cycle latency budget
- [model/README.md](model/README.md) — C++20 reference model contract, `--cycle-mode`, `--beat-cycles`, `--hw-exact`, `--sat-counters`, beat-accurate `parse_beats` (`"beat_err"` / `"err_beat"` / `"rx_cycle"` / `"req_ready"`), and full-day replay table

## License

MIT — see [LICENSE](LICENSE).
