#!/usr/bin/env python3
"""Run tickforge cocotb tests under Verilator."""
import argparse
import os
import sys
from pathlib import Path

from cocotb_tools.runner import get_runner

ROOT = Path(__file__).resolve().parents[2]
PKG = ROOT / "rtl/include/tf_types_pkg.sv"


def run_ouch(build_dir: Path) -> None:
    runner = get_runner("verilator")
    runner.build(
        sources=[PKG, ROOT / "rtl/ouch/tf_ouch_encoder.sv"],
        hdl_toplevel="tf_ouch_encoder",
        build_dir=build_dir / "ouch",
        build_args=["-Wall", "--sv", "-Wno-UNUSEDPARAM"],
        always=False,
    )
    xml_path = runner.test(
        hdl_toplevel="tf_ouch_encoder",
        test_module="test_wpd",
        test_dir=ROOT / "tb/cocotb",
        build_dir=build_dir / "ouch",
    )
    _check_results(xml_path)


def _check_results(xml_path) -> None:
    import xml.etree.ElementTree as ET
    root = ET.parse(xml_path).getroot()
    failures = list(root.iter("failure"))
    if failures:
        raise SystemExit(f"cocotb failed ({len(failures)} failures) in {xml_path}")


def run_fifo(build_dir: Path) -> None:
    runner = get_runner("verilator")
    runner.build(
        sources=[ROOT / "rtl/common/tf_ram_sdp.sv", ROOT / "rtl/common/tf_fifo_sync.sv"],
        hdl_toplevel="tf_fifo_sync",
        build_dir=build_dir / "fifo",
        build_args=["-Wall", "--sv", "-Wno-UNUSEDPARAM"],
        parameters={"WIDTH": 32, "DEPTH": 16},
        always=False,
    )
    xml_path = runner.test(
        hdl_toplevel="tf_fifo_sync",
        test_module="test_fifo",
        test_dir=ROOT / "tb/cocotb",
        build_dir=build_dir / "fifo",
    )
    _check_results(xml_path)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--suite", choices=["all", "ouch", "fifo"], default="all")
    args = parser.parse_args()

    build_dir = ROOT / "build/cocotb"
    build_dir.mkdir(parents=True, exist_ok=True)
    os.environ.setdefault("COCOTB_LOG_LEVEL", "WARNING")

    if args.suite in ("all", "ouch"):
        run_ouch(build_dir)
    if args.suite in ("all", "fifo"):
        run_fifo(build_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
