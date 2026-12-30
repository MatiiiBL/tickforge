#!/usr/bin/env bash
# Reproducible Lattice ECP5 (LFE5U-85F-6BG381C) synthesis and place-and-route via Yosys + nextpnr-ecp5.
# Usage: synth/run_synth.sh <top_module> [--ooc] [--seed N] [--freq MHZ]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/scripts/env.sh"

TOP="${1:-tickforge_top}"
shift || true
OOC=0
SEED=1
FREQ=125
STRICT_TIMING=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --ooc)           OOC=1; shift ;;
        --strict-timing) STRICT_TIMING=1; shift ;;
        --seed)          [[ $# -ge 2 ]] || { echo "--seed requires a value" >&2; exit 2; }; SEED="$2"; shift 2 ;;
        --freq)          [[ $# -ge 2 ]] || { echo "--freq requires a value" >&2; exit 2; }; FREQ="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

OUT="$ROOT/build/synth/${TOP}_s${SEED}"
mkdir -p "$OUT"

SRCS=(
    "$ROOT/rtl/include/tf_types_pkg.sv"
    "$ROOT/rtl/common/tf_ram_sdp.sv"
    "$ROOT/rtl/common/tf_fifo_sync.sv"
    "$ROOT/rtl/net/tf_eth_udp_parser.sv"
    "$ROOT/rtl/net/tf_moldudp64_parser.sv"
    "$ROOT/rtl/itch/tf_itch_decoder.sv"
    "$ROOT/rtl/itch/tf_symbol_filter.sv"
    "$ROOT/rtl/book/tf_order_book.sv"
    "$ROOT/rtl/strat/tf_strategy.sv"
    "$ROOT/rtl/strat/tf_risk_check.sv"
    "$ROOT/rtl/ouch/tf_ouch_encoder.sv"
    "$ROOT/rtl/top/tickforge_m1_top.sv"
    "$ROOT/rtl/top/tickforge_top.sv"
)

echo "=== Yosys synth_ecp5: $TOP (seed=$SEED freq=${FREQ}MHz ooc=$OOC) ==="
YOSYS_READ="read_verilog -sv"
for f in "${SRCS[@]}"; do YOSYS_READ+=" \"$f\""; done
nice -n 10 yosys -l "$OUT/yosys.log" -q -p "$YOSYS_READ; synth_ecp5 -top $TOP -json \"$OUT/netlist.json\""

PNR_ARGS=(--85k --package CABGA381 --speed 6 --freq "$FREQ" --seed "$SEED" --router router1
          --json "$OUT/netlist.json" --report "$OUT/report.json" --log "$OUT/nextpnr.log")
if [[ "$STRICT_TIMING" -eq 0 ]]; then
    PNR_ARGS+=(--timing-allow-fail)
fi
if [[ "$OOC" -eq 1 ]]; then
    PNR_ARGS+=(--out-of-context)
else
    PNR_ARGS+=(--lpf-allow-unconstrained)
fi

echo "=== nextpnr-ecp5 ==="
PNR_RC=0
nice -n 10 nextpnr-ecp5 "${PNR_ARGS[@]}" || PNR_RC=$?

if [[ -f "$OUT/report.json" ]]; then
    python3 - "$OUT/report.json" "$TOP" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
u = r.get("utilization", {})
fmax = r.get("fmax", {})
print(f"=== Report: {sys.argv[2]} ===")
for clk, info in fmax.items():
    print(f"  fmax[{clk}]: {info.get('achieved', 0):.2f} MHz (constraint {info.get('constraint', 0):.2f} MHz)")
for k in ("TRELLIS_COMB", "TRELLIS_FF", "TRELLIS_RAMW", "CCU2C", "DP16KD", "MULT18X18D"):
    if k in u:
        print(f"  {k}: {u[k]['used']} / {u[k]['available']}")
cp = r.get("critical_paths", [])
if cp:
    print(f"  critical_path_ns: {sum(s.get('delay', 0) for s in cp[0].get('path', [])):.2f}")
PY
fi
exit "$PNR_RC"
