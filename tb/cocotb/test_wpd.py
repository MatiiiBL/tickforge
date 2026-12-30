"""cocotb tests for tickforge WP D (tf_ouch_encoder) verifying exact OUCH 5.0 47-byte wire framing,
backpressure stability, TIF switching, and reset behavior under Verilator.
"""
import random
import struct
import cocotb
from cocotb.clock import Clock
from cocotb.triggers import RisingEdge


def pack_order_req(sym_idx: int, symbol: str, side: int, qty: int, price: int, seq: int, rx_ts: int) -> int:
    sym_bytes = symbol.encode("ascii").ljust(8, b" ")
    sym_val = int.from_bytes(sym_bytes, "big")
    val = 0
    val = (val << 3) | (sym_idx & 0x7)
    val = (val << 64) | sym_val
    val = (val << 1) | (side & 0x1)
    val = (val << 32) | (qty & 0xFFFFFFFF)
    val = (val << 32) | (price & 0xFFFFFFFF)
    val = (val << 64) | (seq & 0xFFFFFFFFFFFFFFFF)
    val = (val << 32) | (rx_ts & 0xFFFFFFFF)
    return val


def ref_ouch50(user_ref: int, side: int, qty: int, symbol: str, price: int, tif: str) -> bytes:
    clord = f"TF{user_ref:012X}".encode("ascii")
    return struct.pack(
        ">cIcI8sQccccc14sH",
        b"O", user_ref, b"S" if side else b"B", qty,
        symbol.encode("ascii").ljust(8, b" "),
        price, tif.encode("ascii"),
        b"Y", b"P", b"N", b"N", clord, 0,
    )


@cocotb.test()
async def test_ouch_encoder_backpressure(dut):
    cocotb.start_soon(Clock(dut.clk, 8, unit="ns").start())
    rng = random.Random(42)

    dut.rst.value = 1
    dut.cfg_tif.value = ord("0")
    dut.pass_valid.value = 0
    dut.pass_req.value = 0
    dut.tx_ready.value = 0
    for _ in range(3):
        await RisingEdge(dut.clk)
    dut.rst.value = 0
    await RisingEdge(dut.clk)

    assert dut.tx_valid.value == 0
    assert dut.stat_tx_order_cnt.value == 0

    orders = [
        (0, "AAPL", 0, 100, 1900500, 10, 111, "0"),
        (1, "MSFT", 1, 999999, 1999999900, 20, 222, "3"),
        (2, "NVDA", 0, 1, 100, 30, 333, "0"),
        (7, "GOOGL", 1, 2500, 1400100, 40, 444, "3"),
    ]
    expected = [ref_ouch50(i + 1, o[2], o[3], o[1], o[4], o[7]) for i, o in enumerate(orders)]
    got = []
    cur = bytearray()
    send_idx = 0

    # Track valid/ready stability
    prev_hold = False
    prev_sig = None

    for _ in range(400):
        tx_rdy = 0 if rng.random() < 0.3 else 1
        dut.tx_ready.value = tx_rdy
        if send_idx < len(orders):
            o = orders[send_idx]
            dut.cfg_tif.value = ord(o[7])
            dut.pass_req.value = pack_order_req(o[0], o[1], o[2], o[3], o[4], o[5], o[6])
            dut.pass_valid.value = 1
        else:
            dut.pass_valid.value = 0

        await RisingEdge(dut.clk)

        if prev_hold:
            assert dut.tx_valid.value == 1, "tx_valid dropped while stalled"
            sig = (int(dut.tx_tdata.value), int(dut.tx_tkeep.value), int(dut.tx_tlast.value), int(dut.tx_user_ref.value))
            assert sig == prev_sig, "tx payload changed while stalled"

        if dut.pass_valid.value == 1 and dut.pass_ready.value == 1:
            send_idx += 1

        if dut.tx_valid.value == 1 and dut.tx_ready.value == 1:
            word = int(dut.tx_tdata.value)
            keep = int(dut.tx_tkeep.value)
            ord_meta = orders[len(got)]
            assert int(dut.tx_seq.value) == ord_meta[5], f"tx_seq mismatch"
            assert int(dut.tx_ts.value) == ord_meta[6], f"tx_ts mismatch"
            beat_idx = len(cur) // 8
            if beat_idx < 5:
                assert keep == 0xFF and dut.tx_tlast.value == 0
            else:
                assert keep == 0xFE and dut.tx_tlast.value == 1
            for lane in range(8):
                if (keep >> (7 - lane)) & 1:
                    cur.append((word >> (8 * (7 - lane))) & 0xFF)
            if dut.tx_tlast.value == 1:
                got.append(bytes(cur))
                cur.clear()
            prev_hold = False
        elif dut.tx_valid.value == 1 and dut.tx_ready.value == 0:
            prev_hold = True
            prev_sig = (int(dut.tx_tdata.value), int(dut.tx_tkeep.value), int(dut.tx_tlast.value), int(dut.tx_user_ref.value))
        else:
            prev_hold = False

        if len(got) == len(orders):
            break

    assert got == expected, f"OUCH mismatch: {got!r} != {expected!r}"
    assert int(dut.stat_tx_order_cnt.value) == len(orders)
    assert int(dut.last_user_ref.value) == len(orders)
    assert int(dut.flag_ref_exhausted.value) == 0
