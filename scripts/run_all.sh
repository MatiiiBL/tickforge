#!/usr/bin/env bash
# Single-command verification runner for tickforge.
# Runs:
#   1. C++20 reference model build + unit/e2e tests (ctest)
#   2. Verilator -Wall lint + Yosys structural check on all RTL modules and tops
#   3. Verilator C++ differential tests (WP D, M1 synthetic, M2 8-symbol synthetic, M3 full+hostile)
#   4. cocotb test suites (FIFO + OUCH encoder)
#   5. SymbiYosys formal proofs (FIFO, risk limits, strategy+OUCH, decoder+filter)
# Optional flags:
#   --real-itch <file.gz>  Also run M2 real NASDAQ ITCH slice parity check (e.g., 12302019.NASDAQ_ITCH50.gz)
#   --synth                Also run ECP5 synthesis and P&R timing report for tickforge_top
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/scripts/env.sh"

REAL_ITCH=""
DO_SYNTH=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --real-itch) [[ $# -ge 2 ]] || { echo "--real-itch requires a path" >&2; exit 2; }; REAL_ITCH="$2"; shift 2 ;;
        --synth)     DO_SYNTH=1; shift ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

if [[ -n "$REAL_ITCH" && ! -f "$REAL_ITCH" ]]; then
    echo "Error: --real-itch file not found: $REAL_ITCH" >&2
    exit 2
fi

if [[ "$(uname -s)" == "Darwin" ]]; then
    VL_LDFLAGS=(-Wl,-U,__Z15vl_time_stamp64v,-U,__Z13sc_time_stampv,-U,_vlog_startup_routines)
else
    VL_LDFLAGS=(-Wl,--unresolved-symbols=ignore-in-object-files)
fi

echo "=== [1/5] C++20 reference model ==="
cmake -S "$ROOT/model" -B "$ROOT/model/build" -G Ninja
cmake --build "$ROOT/model/build"
ctest --test-dir "$ROOT/model/build" -j 4 --output-on-failure

PKG="$ROOT/rtl/include/tf_types_pkg.sv"
COMMON=("$ROOT/rtl/common/tf_ram_sdp.sv" "$ROOT/rtl/common/tf_fifo_sync.sv")
WPB=("$ROOT/rtl/net/tf_eth_udp_parser.sv" "$ROOT/rtl/net/tf_moldudp64_parser.sv"
     "$ROOT/rtl/itch/tf_itch_decoder.sv" "$ROOT/rtl/itch/tf_symbol_filter.sv")
WPC=("$ROOT/rtl/book/tf_order_book.sv")
WPD=("$ROOT/rtl/strat/tf_strategy.sv" "$ROOT/rtl/strat/tf_risk_check.sv" "$ROOT/rtl/ouch/tf_ouch_encoder.sv")
TOPS=("$ROOT/rtl/top/tickforge_m1_top.sv" "$ROOT/rtl/top/tickforge_top.sv")
ALL_RTL=("$PKG" "${COMMON[@]}" "${WPB[@]}" "${WPC[@]}" "${WPD[@]}" "${TOPS[@]}")

echo "=== [2/5] Verilator -Wall lint + Yosys check ==="
nice -n 10 verilator --lint-only -Wall --sv -Wno-UNUSEDPARAM "${ALL_RTL[@]}" --top-module tickforge_top
YOSYS_READ="read_verilog -sv"
for f in "${ALL_RTL[@]}"; do YOSYS_READ+=" \"$f\""; done
nice -n 10 yosys -q -p "$YOSYS_READ; hierarchy -check -top tickforge_top; proc; opt; check -assert"

echo "=== [3/5] Verilator differential tests ==="
# Generate deterministic synthetic fixtures into build/synth_data (gitignored)
SYN="$ROOT/build/synth_data"
mkdir -p "$SYN"
python3 "$ROOT/scripts/gen_synthetic.py" --mode m1 --seed 1 --out-dir "$SYN"
python3 "$ROOT/scripts/gen_synthetic.py" --mode m2 --seed 1 --msgs 20000 --out-dir "$SYN"
python3 "$ROOT/scripts/gen_synthetic.py" --mode hostile --seed 1 --out-dir "$SYN"

# WP D differential test
mkdir -p "$ROOT/build/veril_wpd"
for spec in "strat:tf_strategy:$ROOT/rtl/strat/tf_strategy.sv" \
            "risk:tf_risk_check:$ROOT/rtl/strat/tf_risk_check.sv" \
            "ouch:tf_ouch_encoder:$ROOT/rtl/ouch/tf_ouch_encoder.sv"; do
    IFS=: read -r dir top file <<< "$spec"
    nice -n 10 verilator --cc -j 4 -Wall --sv -Wno-UNUSEDPARAM --Mdir "$ROOT/build/veril_wpd/$dir" "$PKG" "$file" --top-module "$top"
    make -C "$ROOT/build/veril_wpd/$dir" -f "V${top}.mk" -j 4 -s
done
VINC="$(verilator --getenv VERILATOR_ROOT)/include"
c++ -std=c++20 -O2 "${VL_LDFLAGS[@]}" \
    -I"$ROOT/model/include" -I"$ROOT/build/veril_wpd/strat" -I"$ROOT/build/veril_wpd/risk" -I"$ROOT/build/veril_wpd/ouch" \
    -I"$VINC" -I"$VINC/vltstd" "$ROOT/tb/verilator/tb_wp_d.cpp" \
    "$ROOT/build/veril_wpd/strat/Vtf_strategy__ALL.a" \
    "$ROOT/build/veril_wpd/risk/Vtf_risk_check__ALL.a" \
    "$ROOT/build/veril_wpd/ouch/Vtf_ouch_encoder__ALL.a" \
    "$ROOT/build/veril_wpd/strat/verilated.o" \
    "$ROOT/build/veril_wpd/strat/verilated_threads.o" \
    "$ROOT/model/build/libtickforge.a" -pthread -o "$ROOT/build/veril_wpd/tb_wp_d"
"$ROOT/build/veril_wpd/tb_wp_d"

# Full top differential binary
mkdir -p "$ROOT/build/veril_top"
nice -n 10 verilator --cc -j 4 -Wall --sv -Wno-UNUSEDPARAM --Mdir "$ROOT/build/veril_top/m1" \
    "$PKG" "${COMMON[@]}" "${WPB[@]}" "${WPC[@]}" "$ROOT/rtl/top/tickforge_m1_top.sv" --top-module tickforge_m1_top
make -C "$ROOT/build/veril_top/m1" -f Vtickforge_m1_top.mk -j 4 -s
c++ -std=c++20 -O2 -DTF_MODE_M1 "${VL_LDFLAGS[@]}" \
    -I"$ROOT/model/include" -I"$ROOT/build/veril_top/m1" -I"$VINC" -I"$VINC/vltstd" \
    "$ROOT/tb/verilator/tb_tickforge.cpp" \
    "$ROOT/build/veril_top/m1/Vtickforge_m1_top__ALL.a" \
    "$ROOT/build/veril_top/m1/verilated.o" "$ROOT/build/veril_top/m1/verilated_threads.o" \
    "$ROOT/model/build/libtickforge.a" -pthread -o "$ROOT/build/veril_top/tb_m1"

nice -n 10 verilator --cc -j 4 -Wall --sv -Wno-UNUSEDPARAM --Mdir "$ROOT/build/veril_top/full" \
    "${ALL_RTL[@]}" --top-module tickforge_top
make -C "$ROOT/build/veril_top/full" -f Vtickforge_top.mk -j 4 -s
c++ -std=c++20 -O2 -DTF_MODE_FULL "${VL_LDFLAGS[@]}" \
    -I"$ROOT/model/include" -I"$ROOT/build/veril_top/full" -I"$VINC" -I"$VINC/vltstd" \
    "$ROOT/tb/verilator/tb_tickforge.cpp" \
    "$ROOT/build/veril_top/full/Vtickforge_top__ALL.a" \
    "$ROOT/build/veril_top/full/verilated.o" "$ROOT/build/veril_top/full/verilated_threads.o" \
    "$ROOT/model/build/libtickforge.a" -pthread -o "$ROOT/build/veril_top/tb_full"

echo "--- M1: 1 symbol synthetic (line-rate & backpressure) ---"
"$ROOT/build/veril_top/tb_m1" --frames "$SYN/m1.frames.jsonl" --symbols AAPL --line-rate
"$ROOT/build/veril_top/tb_m1" --frames "$SYN/m1.frames.jsonl" --symbols AAPL --backpressure --seed 7

echo "--- M2: 8 symbols synthetic ---"
"$ROOT/build/veril_top/tb_m1" --frames "$SYN/m2.frames.jsonl" --symbols AAPL,MSFT,NVDA,AMZN,GOOGL,META,TSLA,AMD --line-rate
"$ROOT/build/veril_top/tb_m1" --frames "$SYN/m2.frames.jsonl" --symbols AAPL,MSFT,NVDA,AMZN,GOOGL,META,TSLA,AMD --backpressure --seed 11

if [[ -n "$REAL_ITCH" ]]; then
    echo "--- M2: real NASDAQ ITCH slice (first 1,000,000 msgs) ---"
    # tb_m1 stops reading after --max-msgs, sending SIGPIPE (141) to gzip.
    { gzip -dc "$REAL_ITCH" || [[ $? -eq 141 ]]; } | "$ROOT/build/veril_top/tb_m1" --itch - --max-msgs 1000000 \
        --symbols AAPL,MSFT,NVDA,AMZN,GOOGL,FB,TSLA,AMD --line-rate
fi

echo "--- M3: full pipeline uncongested line-rate + replay dump ---"
"$ROOT/build/veril_top/tb_full" --frames "$SYN/m2.frames.jsonl" \
    --symbols AAPL,MSFT,NVDA,AMZN,GOOGL,META,TSLA,AMD --strategy \
    --imb-num 1 --imb-den 2 --min-depth 100 --max-spread 10000 --order-qty 100 \
    --max-order-qty 1000 --max-pos 100000 --price-max 20000000 --max-orders-per-win 16 --rate-window 100 \
    --line-rate --replay-json "$ROOT/build/replay.json" --max-events-dump 5000

echo "--- M3: full pipeline hostile (all counters & gap requests checked) ---"
"$ROOT/build/veril_top/tb_full" --frames "$SYN/hostile.frames.jsonl" \
    --symbols AAPL,MSFT,NVDA,AMZN,GOOGL,META,TSLA,AMD --strategy \
    --imb-num 1 --imb-den 2 --min-depth 10000 --max-spread 1000 --order-qty 100 \
    --max-pos 300 --price-max 5000000 --max-orders-per-win 2 --rate-window 125000

echo "--- Beat-level error parity (tf_eth_udp_parser + tf_moldudp64_parser) ---"
mkdir -p "$ROOT/build/veril_beat_parity"
nice -n 10 verilator --cc -j 4 -Wall --sv -Wno-UNUSEDPARAM --Mdir "$ROOT/build/veril_beat_parity" \
    "$PKG" "$ROOT/rtl/net/tf_eth_udp_parser.sv" "$ROOT/rtl/net/tf_moldudp64_parser.sv" \
    "$ROOT/tb/verilator/tb_beat_parity.sv" --top-module tb_beat_parity
make -C "$ROOT/build/veril_beat_parity" -f Vtb_beat_parity.mk -j 4 -s
c++ -std=c++20 -O2 "${VL_LDFLAGS[@]}" \
    -I"$ROOT/model/include" -I"$ROOT/build/veril_beat_parity" -I"$VINC" -I"$VINC/vltstd" \
    "$ROOT/tb/verilator/tb_beat_parity.cpp" \
    "$ROOT/build/veril_beat_parity/Vtb_beat_parity__ALL.a" \
    "$ROOT/build/veril_beat_parity/verilated.o" "$ROOT/build/veril_beat_parity/verilated_threads.o" \
    "$ROOT/model/build/libtickforge.a" -pthread -o "$ROOT/build/veril_beat_parity/tb_beat_parity"
"$ROOT/build/veril_beat_parity/tb_beat_parity"

echo "=== [4/5] cocotb tests ==="
"$ROOT/.venv/bin/python" "$ROOT/tb/cocotb/run_cocotb.py" --suite all

echo "=== [5/5] SymbiYosys formal proofs ==="
mkdir -p "$ROOT/build/sby"
(cd "$ROOT/tb/formal" && \
    nice -n 10 sby -f fifo.sby --prefix "$ROOT/build/sby/fifo" && \
    nice -n 10 sby -f risk.sby --prefix "$ROOT/build/sby/risk" && \
    nice -n 10 sby -f strat_ouch.sby --prefix "$ROOT/build/sby/strat_ouch" && \
    nice -n 10 sby -f itch_flt.sby --prefix "$ROOT/build/sby/itch_flt")

if [[ "$DO_SYNTH" -eq 1 ]]; then
    echo "=== [OPT] ECP5 synthesis & timing (OOC) ==="
    "$ROOT/synth/run_synth.sh" tickforge_top --ooc --seed 1 --freq 75
fi

echo "=== ALL CHECKS PASSED ==="
