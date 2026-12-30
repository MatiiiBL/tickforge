"""cocotb test for tf_fifo_sync: random valid/ready traffic, full/empty boundaries, backpressure,
and exact FIFO ordering check."""
import random
from collections import deque

import cocotb
from cocotb.clock import Clock
from cocotb.triggers import RisingEdge


@cocotb.test()
async def test_fifo_random_backpressure(dut):
    cocotb.start_soon(Clock(dut.clk, 8, unit="ns").start())
    rng = random.Random(1337)
    depth = 16

    dut.rst.value = 1
    dut.in_valid.value = 0
    dut.in_data.value = 0
    dut.out_ready.value = 0
    for _ in range(3):
        await RisingEdge(dut.clk)
    dut.rst.value = 0
    await RisingEdge(dut.clk)

    assert dut.out_valid.value == 0
    assert int(dut.count.value) == 0
    assert dut.in_ready.value == 1

    model = deque()
    sent = 0
    recv = 0
    prev_hold = False
    prev_data = 0

    for _ in range(3000):
        # Burst full, burst empty, and random stall phases
        phase = (sent // 200) % 3
        if phase == 0:
            do_in = sent < 1000
            do_out = rng.random() < 0.35
        elif phase == 1:
            do_in = sent < 1000 and rng.random() < 0.35
            do_out = True
        else:
            do_in = sent < 1000 and rng.random() < 0.65
            do_out = rng.random() < 0.65

        val = rng.getrandbits(32)
        dut.in_valid.value = 1 if do_in else 0
        dut.in_data.value = val
        dut.out_ready.value = 1 if do_out else 0

        await RisingEdge(dut.clk)

        assert int(dut.count.value) == len(model), f"count {int(dut.count.value)} != model {len(model)}"
        assert int(dut.almost_full.value) == (1 if len(model) >= depth - 4 else 0)

        if prev_hold:
            assert dut.out_valid.value == 1, "FIFO dropped out_valid under backpressure"
            assert int(dut.out_data.value) == prev_data, "FIFO changed out_data under backpressure"

        popped = dut.out_valid.value == 1 and dut.out_ready.value == 1
        pushed = dut.in_valid.value == 1 and dut.in_ready.value == 1

        if popped:
            assert len(model) > 0, "FIFO underflow"
            exp = model.popleft()
            got = int(dut.out_data.value)
            assert got == exp, f"FIFO mismatch: got {got:#x} exp {exp:#x}"
            recv += 1
        if pushed:
            assert len(model) < depth, "FIFO overflow"
            model.append(val)
            sent += 1

        if dut.out_valid.value == 1 and dut.out_ready.value == 0:
            prev_hold = True
            prev_data = int(dut.out_data.value)
        else:
            prev_hold = False

        if sent == 1000 and recv == 1000:
            break

    await RisingEdge(dut.clk)
    assert sent == 1000 and recv == 1000, f"Incomplete: sent={sent} recv={recv} q={len(model)}"
    assert int(dut.count.value) == 0
    assert dut.out_valid.value == 0
