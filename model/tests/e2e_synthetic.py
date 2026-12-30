#!/usr/bin/env python3
"""End-to-end check: gen_synthetic.py -> tickforge_model, compared with the generator's manifest.

The generator computes its expected counters and final book on its own, so agreement here is
evidence about both programs rather than about one implementation compared with itself.
"""

import argparse
import gzip
import json
import subprocess
import sys
from pathlib import Path

failures = []


def check(condition, message):
    if not condition:
        failures.append(message)
        print(f"  FAIL {message}")


def run_model(model, source, args, out_base, stdin=None):
    trace, stats = Path(f"{out_base}.trace.jsonl"), Path(f"{out_base}.stats.json")
    command = [str(model), *args, "--quiet", "--trace-jsonl", str(trace), "--stats-json", str(stats), str(source)]
    subprocess.run(command, check=True, stdin=stdin)
    return trace.read_text().splitlines(), json.loads(stats.read_text())


def check_expected(label, expect, stats, skip=()):
    for section, counters in expect.items():
        if section in skip:
            continue
        for name, value in counters.items():
            got = stats.get(section, {}).get(name)
            check(got == value, f"{label}: {section}.{name} = {got}, expected {value}")


def check_final_book(label, final_top5, updates):
    last = {}
    for update in updates:
        if update["msg_type"] != "S":
            last[update["stock"]] = update
    for symbol, sides in final_top5.items():
        for side, expected in sides.items():
            update = last.get(symbol)
            got = [] if update is None else [
                [update[f"{side}_price"][i], update[f"{side}_qty"][i], update[f"{side}_cnt"][i]]
                for i in range(5) if update[f"{side}_valid"] >> i & 1]
            check(got == expected, f"{label}: final {symbol} {side} = {got}, expected {expected}")


def book_updates(trace, with_seq=True):
    updates = [record for record in map(json.loads, trace) if record["kind"] == "book"]
    if not with_seq:
        for update in updates:
            del update["seq"]
            if "order" in update:
                update["order"].pop("seq", None)
    return updates


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--generator", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--mode", required=True)
    parser.add_argument("--seed", default="1")
    parser.add_argument("--no-gzip", action="store_true", help="the model was built without zlib")
    args = parser.parse_args()

    runs = [args.work_dir / "a", args.work_dir / "b"]
    for run in runs:
        subprocess.run([sys.executable, str(args.generator), "--mode", args.mode, "--seed", args.seed,
                        "--out-dir", str(run), "--pcap"], check=True)
    for suffix in ("itch", "frames.jsonl", "manifest.json", "pcap"):
        first, second = (run / f"{args.mode}.{suffix}" for run in runs)
        check(first.read_bytes() == second.read_bytes(), f"generator is not deterministic: {suffix}")

    base = runs[0] / args.mode
    itch, frames = Path(f"{base}.itch"), Path(f"{base}.frames.jsonl")
    manifest = json.loads(Path(f"{base}.manifest.json").read_text())
    expect, options = manifest["expect"], manifest["model_args"]
    hostile = args.mode == "hostile"

    traces = {}
    # hostile overflows the hardware tables on purpose, so its counters only hold for --bounded.
    for book in ("--bounded",) if hostile else ("--unbounded", "--bounded"):
        for name, source, skip in (("itch", itch, ("eth", "mold")), ("frames", frames, ())):
            label = f"{name} {book}"
            trace, stats = run_model(args.model, source, [*options, book], f"{base}.{name}{book}")
            traces[label] = trace
            check_expected(label, expect, stats, skip)
            check(stats["input"]["messages"] == manifest["messages"], f"{label}: message count")
            updates = book_updates(trace)
            check(len(updates) == stats["book"]["stat_cmd_cnt"], f"{label}: one trace line per command")
            check_final_book(label, manifest["final_top5"], updates)
            print(f"  {label}: {len(updates)} book updates, peak {stats['book']['stat_peak_orders']} orders, "
                  f"{stats['book']['stat_collision_cnt']} collisions")

    if hostile:
        # Lost packets shift sequence numbers, so compare everything except them.
        check(book_updates(traces["itch --bounded"], False) == book_updates(traces["frames --bounded"], False),
              "frames and itch traces differ")
        requests = [json.loads(line) for line in traces["frames --bounded"] if '"gap_request"' in line]
        check([request["req_count"] for request in requests] == [5, 3, 0xFFFF, 2, 2, 2, 1, 1, 2, 1],
              f"gap request counts: {[request['req_count'] for request in requests]}")
    else:
        for label, trace in traces.items():
            check(trace == traces["itch --unbounded"], f"trace of {label} differs from the golden itch trace")

        compressed = Path(f"{base}.itch.gz")
        compressed.write_bytes(gzip.compress(itch.read_bytes()))
        if args.no_gzip:
            result = subprocess.run([str(args.model), str(compressed)], capture_output=True, text=True)
            check(result.returncode == 1 and "gzip -dc" in result.stderr, "gzip input must be refused without zlib")
        else:
            trace, _ = run_model(args.model, compressed, options, f"{base}.gz")
            check(trace == traces["itch --unbounded"], "gzip input differs")
        with open(itch, "rb") as stdin:
            trace, _ = run_model(args.model, "-", options, f"{base}.stdin", stdin)
        check(trace == traces["itch --unbounded"], "stdin input differs")
        trace, stats = run_model(args.model, itch, [*options, "--max-msgs", "100"], f"{base}.max")
        check(stats["input"]["messages"] == 100 and trace == traces["itch --unbounded"][:len(trace)], "--max-msgs")

    print(f"{args.mode}: {'FAILED' if failures else 'ok'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
