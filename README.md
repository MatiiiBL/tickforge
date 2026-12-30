# tickforge

An FPGA market data engine in SystemVerilog targeting Lattice ECP5 (`LFE5U-85F-6BG381C`, open-source flow via Yosys + `nextpnr-ecp5`), with vendor-specific memory/FIFO primitives isolated behind wrappers for future Xilinx portability.

**Simulation-only portfolio project**: no broker, no exchange connection, no real orders, no profit claims.

## Pipeline

```
Ethernet II / IPv4 / UDP -> MoldUDP64 -> ITCH 5.0 decoder -> symbol filter
  -> order book (8 symbols, top 5 levels) -> imbalance strategy -> risk checks
  -> OUCH 5.0 Enter Order ('O', 47 B)
```

## Documentation

- [docs/specs.md](docs/specs.md) — Verified official Nasdaq ITCH 5.0, MoldUDP64 V1.00, and OUCH 5.0 layouts and links
- [docs/architecture.md](docs/architecture.md) — Frozen architecture, interfaces, memory budget, and cycle latency budget

## Status

Work in progress (pre-M1: frozen architecture and shared RTL package complete). Real synthesis, timing, simulation, and latency results will be added as each milestone passes independent review.
