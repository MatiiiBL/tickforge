#!/usr/bin/env python3
"""Deterministic synthetic market data for tickforge (simulation only, no Nasdaq data).

Writes three files to --out-dir:

  MODE.itch           raw ITCH 5.0, [2B big-endian length][message]... as in Nasdaq's sample files
  MODE.frames.jsonl   one Ethernet II / IPv4 / UDP / MoldUDP64 frame per line, as hex plus metadata
  MODE.manifest.json  symbols, model options, expected counters and the expected final top 5
  MODE.pcap           the same frames as a capture file (only with --pcap)

Modes:

  m1       one symbol, scripted order lifecycle and all 23 message types, then random activity
  m2       eight symbols, bursts, wide depth, --msgs messages
  hostile  transport faults, malformed ITCH, invalid order flow, table and level overflow, and
           strategy / risk scenarios, each with counters that are known by construction

Message layouts come from docs/specs.md; the non-book bodies it only lists by length were checked
against the Nasdaq TotalView-ITCH 5.0 PDF linked there. The expected values in the manifest are
computed here, independently of the C++ model.
"""

import argparse
import json
import random
import struct
import sys
from collections import Counter
from pathlib import Path

M2_SYMBOLS = ["AAPL", "MSFT", "NVDA", "AMZN", "GOOGL", "META", "TSLA", "AMD"]
START_PRICE = {  # Price(4)
    "AAPL": 1_900_000, "MSFT": 3_000_000, "NVDA": 9_000_000, "AMZN": 1_800_000,
    "GOOGL": 1_400_000, "META": 4_800_000, "TSLA": 2_500_000, "AMD": 1_600_000, "ZVZZT": 100_000,
}
NOISE_SYMBOL = "ZVZZT"  # Nasdaq test ticker, never configured in the filter
TICK = 100  # $0.01

SESSION = b"TICKFORGE1"
DST_MAC = bytes.fromhex("01005e7c0001")
SRC_MAC = bytes.fromhex("020000000001")
SRC_IP = bytes([192, 0, 2, 1])  # TEST-NET-1
DST_IP = bytes([233, 252, 0, 1])  # MCAST-TEST-NET
SRC_PORT = 30000
DST_PORT = 26400
MAX_UDP_PAYLOAD = 1400
MOLD_EOS = 0xFFFF

SEC = 1_000_000_000
PRE_OPEN = 4 * 3600 * SEC
OPEN = 9 * 3600 * SEC + 1800 * SEC
CLOSE = 16 * 3600 * SEC

ORDER_SETS = 2048
ORDER_WAYS = 4
LEVEL_DEPTH = 64


class Rng:
    """Uses only random.random(), whose sequence Python guarantees across versions."""

    def __init__(self, seed):
        self._random = random.Random(seed).random

    def below(self, n):
        return int(self._random() * n)

    def between(self, low, high):
        return low + self.below(high - low + 1)

    def chance(self, p):
        return self._random() < p

    def pick(self, items):
        return items[self.below(len(items))]

    def weighted(self, pairs):
        point = self._random() * sum(weight for _, weight in pairs)
        for item, weight in pairs:
            point -= weight
            if point < 0:
                return item
        return pairs[-1][0]

    def geometric(self, p_continue, limit):
        n = 0
        while n < limit and self.chance(p_continue):
            n += 1
        return n

    def bits64(self):
        return self.below(1 << 32) << 32 | self.below(1 << 32)


# ---------------------------------------------------------------------------
# ITCH 5.0 message builders
# ---------------------------------------------------------------------------

def stock8(symbol):
    return symbol.encode("ascii").ljust(8)


def itch(kind, locate, ts, body_format="", *fields):
    header = struct.pack(">cHHHI", kind.encode("ascii"), locate, 0, ts >> 32, ts & 0xFFFF_FFFF)
    return header + struct.pack(">" + body_format, *fields)


def itch_add(ref, side, shares, symbol, price, locate, ts, mpid=None):
    body = (ref, side.encode("latin-1"), shares, stock8(symbol), price)
    if mpid is None:
        return itch("A", locate, ts, "QcI8sI", *body)
    return itch("F", locate, ts, "QcI8sI4s", *body, mpid.encode("ascii").ljust(4))


def itch_exec(ref, shares, match, locate, ts):
    return itch("E", locate, ts, "QIQ", ref, shares, match)


def itch_exec_px(ref, shares, match, printable, price, locate, ts):
    return itch("C", locate, ts, "QIQcI", ref, shares, match, printable.encode("ascii"), price)


def itch_cancel(ref, shares, locate, ts):
    return itch("X", locate, ts, "QI", ref, shares)


def itch_delete(ref, locate, ts):
    return itch("D", locate, ts, "Q", ref)


def itch_replace(ref, new_ref, shares, price, locate, ts):
    return itch("U", locate, ts, "QQII", ref, new_ref, shares, price)


NON_BOOK_TYPES = "YLVWKJhPQBINO"


def itch_non_book(kind, symbol, locate, price, match, ts):
    stock = stock8(symbol)
    if kind == "Y":
        return itch(kind, locate, ts, "8sc", stock, b"0")
    if kind == "L":
        return itch(kind, locate, ts, "4s8sccc", b"TFMM", stock, b"Y", b"N", b"A")
    if kind == "V":  # Price(8): S&P 500 style index levels
        return itch(kind, 0, ts, "QQQ", *(level * 10**8 for level in (4650, 4350, 4000)))
    if kind == "W":
        return itch(kind, 0, ts, "c", b"1")
    if kind == "K":
        return itch(kind, 0, ts, "8sIcI", stock, 34_800, b"A", price)
    if kind == "J":
        return itch(kind, locate, ts, "8sIIII", stock, price, price * 21 // 20, price * 19 // 20, 0)
    if kind == "h":
        return itch(kind, locate, ts, "8scc", stock, b"Q", b"T")
    if kind == "P":  # Order reference is always 0 and side always 'B' (docs/specs.md)
        return itch(kind, locate, ts, "QcI8sIQ", 0, b"B", 100, stock, price, match)
    if kind == "Q":
        return itch(kind, locate, ts, "Q8sIQc", 50_000, stock, price, match, b"O")
    if kind == "B":
        return itch(kind, locate, ts, "Q", match)
    if kind == "I":
        return itch(kind, locate, ts, "QQc8sIIIcc", 40_000, 1_500, b"B", stock, price, price, price, b"C", b"L")
    if kind == "N":
        return itch(kind, locate, ts, "8sc", stock, b"A")
    if kind == "O":
        return itch(kind, locate, ts, "8scIIIQII", stock, b"Y", price * 4 // 5, price * 9 // 5, price, ts,
                    price * 9 // 10, price * 11 // 10)
    raise ValueError(kind)


# ---------------------------------------------------------------------------
# Feed: valid message flow plus an independent copy of the resulting book
# ---------------------------------------------------------------------------

class Order:
    __slots__ = ("symbol", "side", "price", "shares")

    def __init__(self, symbol, side, price, shares):
        self.symbol, self.side, self.price, self.shares = symbol, side, price, shares


class Feed:
    """Emits ITCH messages into `pending` and tracks the orders they leave resting."""

    def __init__(self, rng, symbols):
        self.rng = rng
        self.symbols = symbols
        # Locates above 255. The noise symbol shares AAPL's low byte, so an 8-bit compare would alias.
        self.locate = {symbol: 269 + 257 * i for i, symbol in enumerate(symbols)}
        self.locate[NOISE_SYMBOL] = self.locate[symbols[0]] + 256 * 100
        self.ts = PRE_OPEN
        self.next_ref = 1001
        self.next_match = 1
        self.orders = {}
        self.by_symbol = {symbol: [] for symbol in self.locate}  # Live refs, unordered
        self.slot = {}  # ref -> index in by_symbol, for O(1) removal
        self.levels = {(symbol, side): {} for symbol in self.locate for side in "BS"}  # price -> [shares, count]
        self.live = 0  # Live orders of the configured symbols
        self.peak = 0
        self.pending = []

    def take(self):
        messages, self.pending = self.pending, []
        return messages

    def emit(self, message):
        self.pending.append(message)

    def advance(self, ns):
        self.ts += ns

    # Book state ----------------------------------------------------------

    def _insert(self, ref, order):
        self.orders[ref] = order
        self.slot[ref] = len(self.by_symbol[order.symbol])
        self.by_symbol[order.symbol].append(ref)
        level = self.levels[order.symbol, order.side].setdefault(order.price, [0, 0])
        level[0] += order.shares
        level[1] += 1
        if order.symbol != NOISE_SYMBOL:
            self.live += 1
            self.peak = max(self.peak, self.live)

    def reduce(self, ref, shares):
        """Takes shares off a resting order; removes it at zero."""
        order = self.orders[ref]
        side_levels = self.levels[order.symbol, order.side]
        level = side_levels[order.price]
        order.shares -= shares
        level[0] -= shares
        if order.shares:
            return
        level[1] -= 1
        if not level[1]:
            del side_levels[order.price]
        refs = self.by_symbol[order.symbol]
        index = self.slot.pop(ref)
        last = refs.pop()
        if last != ref:
            refs[index] = last
            self.slot[last] = index
        del self.orders[ref]
        if order.symbol != NOISE_SYMBOL:
            self.live -= 1

    def remove(self, ref):
        self.reduce(ref, self.orders[ref].shares)

    def best(self, symbol, side):
        prices = self.levels[symbol, side]
        if not prices:
            return None
        return max(prices) if side == "B" else min(prices)

    def ranked(self, symbol, side):
        """[price, shares, order count] per level, best first."""
        levels = self.levels[symbol, side]
        return [[price, *levels[price]] for price in sorted(levels, reverse=side == "B")]

    def refs_at(self, symbol, side, price):
        return [ref for ref in self.by_symbol[symbol]
                if self.orders[ref].side == side and self.orders[ref].price == price]

    # Messages ------------------------------------------------------------

    def _new_ref(self, ref):
        if ref is None:
            ref = self.next_ref
            self.next_ref += 1
        return ref

    def _match(self):
        self.next_match += 1
        return self.next_match - 1

    def _locate_of(self, ref):
        return self.locate[self.orders[ref].symbol]

    def system(self, code):
        self.emit(itch("S", 0, self.ts, "c", code.encode("ascii")))

    def directory(self, symbol):
        self.emit(itch("R", self.locate[symbol], self.ts, "8sccIcc2scccccIc", stock8(symbol), b"Q", b"N", 100,
                       b"N", b"C", b"Z ", b"P", b"N", b"N", b"1", b"N", 0, b"N"))

    def action(self, symbol, state):
        reason = b"T1  " if state == "H" else b"    "
        self.emit(itch("H", self.locate[symbol], self.ts, "8scc4s", stock8(symbol), state.encode("ascii"), b" ",
                       reason))

    def non_book(self, kind, symbol):
        self.emit(itch_non_book(kind, symbol, self.locate[symbol], START_PRICE[symbol], self._match(), self.ts))

    def add(self, symbol, side, shares, price, mpid=None, ref=None):
        ref = self._new_ref(ref)
        self.emit(itch_add(ref, side, shares, symbol, price, self.locate[symbol], self.ts, mpid))
        self._insert(ref, Order(symbol, side, price, shares))
        return ref

    def execute(self, ref, shares):
        self.emit(itch_exec(ref, shares, self._match(), self._locate_of(ref), self.ts))
        self.reduce(ref, shares)

    def execute_px(self, ref, shares, price, printable="Y"):
        self.emit(itch_exec_px(ref, shares, self._match(), printable, price, self._locate_of(ref), self.ts))
        self.reduce(ref, shares)

    def cancel(self, ref, shares):
        self.emit(itch_cancel(ref, shares, self._locate_of(ref), self.ts))
        self.reduce(ref, shares)

    def delete(self, ref):
        self.emit(itch_delete(ref, self._locate_of(ref), self.ts))
        self.remove(ref)

    def replace(self, ref, shares, price, new_ref=None):
        new_ref = self._new_ref(new_ref)
        old = self.orders[ref]
        self.emit(itch_replace(ref, new_ref, shares, price, self._locate_of(ref), self.ts))
        self.remove(ref)
        if shares:
            self._insert(new_ref, Order(old.symbol, old.side, price, shares))
        return new_ref


# ---------------------------------------------------------------------------
# Random activity shared by m1 and m2
# ---------------------------------------------------------------------------

class Activity:
    def __init__(self, feed, symbols, live_target, depth_p):
        self.feed = feed
        self.rng = feed.rng
        self.symbols = symbols
        self.live_target = live_target
        self.depth_p = depth_p  # Chance of resting one more tick away from the mid
        self.mid = {symbol: START_PRICE[symbol] for symbol in symbols}
        self.burst_left = 0
        self.burst_symbol = symbols[0]

    def _price(self, symbol, side):
        """A passive price near the mid that never locks or crosses the opposite side."""
        feed, rng = self.feed, self.rng
        distance = TICK * (1 + rng.geometric(self.depth_p, 60))
        if side == "B":
            price = self.mid[symbol] - distance
            ask = feed.best(symbol, "S")
            return price if ask is None else min(price, ask - TICK)
        price = self.mid[symbol] + distance
        bid = feed.best(symbol, "B")
        return price if bid is None else max(price, bid + TICK)

    def _size(self):
        rng = self.rng
        return rng.between(1, 99) if rng.chance(0.1) else 100 * (1 + rng.geometric(0.6, 20))

    def step(self):
        """Emits exactly one message."""
        feed, rng = self.feed, self.rng
        if self.burst_left:
            self.burst_left -= 1
            symbol = self.burst_symbol
            feed.advance(rng.between(40, 250))
        else:
            symbol = rng.pick(self.symbols)
            feed.advance(rng.between(1_000, 40_000))
            if rng.chance(0.005):
                self.burst_left = rng.between(20, 150)
                self.burst_symbol = symbol

        if rng.chance(0.02):
            feed.non_book(rng.pick(NON_BOOK_TYPES), symbol)
            return
        if rng.chance(0.01):  # Traffic for a symbol the filter must drop.
            feed.add(NOISE_SYMBOL, rng.pick("BS"), 100, START_PRICE[NOISE_SYMBOL])
            return
        if rng.chance(0.03):
            self.mid[symbol] += TICK * rng.pick((-1, 1))

        refs = feed.by_symbol[symbol]
        if len(refs) < 2 or rng.chance(0.65 if len(refs) < self.live_target else 0.35):
            side = rng.pick("BS")
            mpid = rng.pick(("NSDQ", "TFMM", "ABCD")) if rng.chance(0.15) else None
            feed.add(symbol, side, self._size(), self._price(symbol, side), mpid)
            return

        kind = rng.weighted((("D", 50), ("U", 24), ("E", 16), ("X", 6), ("C", 4)))
        ref = rng.pick(refs)
        if kind in "EC":  # Executions hit the touch.
            side = feed.orders[ref].side
            ref = rng.pick(feed.refs_at(symbol, side, feed.best(symbol, side)))
        order = feed.orders[ref]
        part = order.shares if rng.chance(0.5) else rng.between(1, order.shares)
        if kind == "D":
            feed.delete(ref)
        elif kind == "E":
            feed.execute(ref, part)
        elif kind == "C":
            feed.execute_px(ref, part, order.price + TICK * rng.pick((-1, 0, 1)), rng.pick("YN"))
        elif kind == "X":
            feed.cancel(ref, part)
        elif rng.chance(0.02):
            feed.replace(ref, 0, order.price)
        else:
            price = order.price if rng.chance(0.3) else self._price(symbol, order.side)
            feed.replace(ref, self._size(), price)


def pre_open(feed):
    feed.system("O")
    feed.advance(SEC)
    feed.system("S")
    for symbol in feed.locate:
        feed.advance(1_000)
        feed.directory(symbol)
        feed.action(symbol, "T")


def after_close(feed):
    feed.ts = max(feed.ts, CLOSE)
    feed.system("M")
    feed.advance(SEC)
    feed.system("E")
    feed.advance(SEC)
    feed.system("C")


# ---------------------------------------------------------------------------
# m1 and m2
# ---------------------------------------------------------------------------

def generate_m1(feed, msgs):
    symbol = "AAPL"
    base = START_PRICE[symbol]

    def step(ns=5_000):
        feed.advance(ns)

    pre_open(feed)
    for kind in "YLVKh":
        step()
        feed.non_book(kind, symbol)
    feed.ts = OPEN
    feed.system("Q")

    # Eight levels per side, two orders on every other level.
    for i in range(8):
        for side, price in (("B", base - TICK * (i + 1)), ("S", base + TICK * (i + 1))):
            step()
            feed.add(symbol, side, 100 * (i + 1), price)
            if i % 2 == 0:
                step()
                feed.add(symbol, side, 50 + i, price, mpid="NSDQ")
    step()
    feed.add(NOISE_SYMBOL, "B", 500, START_PRICE[NOISE_SYMBOL])

    # Empty a level inside the top 5 on each side, so rank 5 moves up to rank 4.
    for ref in feed.refs_at(symbol, "B", feed.ranked(symbol, "B")[2][0]):
        step()
        feed.delete(ref)
    for ref in feed.refs_at(symbol, "S", feed.best(symbol, "S")):
        shares = feed.orders[ref].shares
        step()
        feed.execute(ref, shares // 3)
        step()
        feed.execute(ref, shares - shares // 3)

    # 'C' prints away from the resting price; the book must still use the resting price.
    ref = feed.refs_at(symbol, "B", feed.best(symbol, "B"))[0]
    step()
    feed.execute_px(ref, 10, feed.orders[ref].price - 3 * TICK, "Y")
    step()
    feed.execute_px(ref, 5, feed.orders[ref].price + 2 * TICK, "N")
    step()
    feed.cancel(ref, 20)
    step()
    feed.cancel(ref, feed.orders[ref].shares)

    # Replace: same price, new best, away from the touch, reused shares, and killed by zero shares.
    ref = feed.refs_at(symbol, "B", feed.ranked(symbol, "B")[1][0])[0]
    order = feed.orders[ref]
    for shares, price in ((order.shares, order.price), (700, base), (300, base - 20 * TICK), (0, base)):
        step()
        ref = feed.replace(ref, shares, price)

    # Halt, trade through every state, resume. The book keeps updating while halted.
    for state in "HPQT":
        step()
        feed.action(symbol, state)
        step()
        feed.add(symbol, "S", 100, base + 4 * TICK)
    for kind in "JPQBINOW":
        step()
        feed.non_book(kind, symbol)

    # Empty one side completely, then rebuild it through the random phase.
    for ref in list(feed.by_symbol[symbol]):
        if feed.orders[ref].side == "B":
            step()
            feed.delete(ref)

    activity = Activity(feed, [symbol], live_target=60, depth_p=0.85)
    while len(feed.pending) < msgs - 3:
        activity.step()
    after_close(feed)


def generate_m2(feed, msgs, live_per_symbol):
    pre_open(feed)
    feed.ts = OPEN
    feed.system("Q")
    activity = Activity(feed, feed.symbols, live_target=live_per_symbol, depth_p=0.9)
    halts = {msgs // 3: "H", msgs // 2: "Q", msgs // 2 + 100: "T"}
    while len(feed.pending) < msgs - 3:
        state = halts.pop(len(feed.pending), None)
        if state:
            feed.action("TSLA", state)
        else:
            activity.step()
    after_close(feed)


# ---------------------------------------------------------------------------
# Frames
# ---------------------------------------------------------------------------

def ones_complement_sum(data):
    total = sum(struct.unpack(f">{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return total


def mold_packet(seq, blocks, count=None, session=SESSION):
    """`blocks` are message payloads; count overrides the header's message count."""
    header = struct.pack(">10sQH", session, seq, len(blocks) if count is None else count)
    return header + b"".join(struct.pack(">H", len(block)) + block for block in blocks)


class FrameLog:
    def __init__(self):
        self.records = []

    def add(self, payload, ts, tags=(), *, seq=None, count=None, ethertype=0x0800, version=4, options=b"",
            fragment=0x4000, protocol=17, dst_port=DST_PORT, corrupt_checksum=False, cut=0):
        """Appends one frame. `cut` drops bytes from the end after all lengths are computed."""
        udp = struct.pack(">HHHH", SRC_PORT, dst_port, 8 + len(payload), 0) + payload  # 0 = no UDP checksum
        ihl = 5 + len(options) // 4
        ip = struct.pack(">BBHHHBBH4s4s", version << 4 | ihl, 0, 4 * ihl + len(udp), len(self.records) & 0xFFFF,
                         fragment, 1, protocol, 0, SRC_IP, DST_IP) + options
        checksum = ones_complement_sum(ip) ^ 0xFFFF
        if corrupt_checksum:
            checksum ^= 0x0100
        ip = ip[:10] + struct.pack(">H", checksum) + ip[12:]
        frame = DST_MAC + SRC_MAC + struct.pack(">H", ethertype) + ip + udp
        frame = frame[:len(frame) - cut] if cut else frame.ljust(60, b"\0")  # Ethernet minimum without FCS
        self.records.append({"frame": len(self.records), "ts_ns": ts, "len": len(frame), "seq": seq, "count": count,
                             "tags": list(tags), "err": 0, "hex": frame.hex()})

    def write_jsonl(self, path):
        with open(path, "w", encoding="ascii") as out:
            for record in self.records:
                out.write(json.dumps(record, separators=(",", ":")) + "\n")

    def write_pcap(self, path):
        with open(path, "wb") as out:
            out.write(struct.pack(">IHHiIII", 0xA1B23C4D, 2, 4, 0, 0, 65535, 1))  # Nanosecond pcap, Ethernet
            for record in self.records:
                frame = bytes.fromhex(record["hex"])
                out.write(struct.pack(">IIII", *divmod(record["ts_ns"], SEC), len(frame), len(frame)) + frame)


def packetize(messages, log, rng):
    """Packs clean traffic into packets of varying size, which spreads messages over all alignments."""
    index = 0
    while index < len(messages):
        limit = rng.pick((1, 1, 2, 3, 5, 8, 20, 40))
        blocks, size = [], 20
        while index + len(blocks) < len(messages) and len(blocks) < limit:
            message = messages[index + len(blocks)]
            if size + 2 + len(message) > MAX_UDP_PAYLOAD:
                break
            blocks.append(message)
            size += 2 + len(message)
        ts = int.from_bytes(blocks[-1][5:11], "big")
        log.add(mold_packet(index + 1, blocks), ts, seq=index + 1, count=len(blocks))
        index += len(blocks)


# ---------------------------------------------------------------------------
# hostile
# ---------------------------------------------------------------------------

def hash_order_ref(ref):
    return ref ^ (ref >> 17) ^ (ref >> 33) ^ (ref >> 49)


class Hostile:
    """Each scenario sends frames and adds the counter changes a correct design must show."""

    MODEL_ARGS = ["--bounded", "--strategy", "--imb-num", "1", "--imb-den", "2", "--min-depth", "10000",
                  "--max-spread", "1000", "--order-qty", "100", "--max-pos", "300", "--price-max", "5000000",
                  "--max-orders-per-win", "2", "--rate-window", "125000"]

    def __init__(self, feed, log):
        self.feed = feed
        self.log = log
        self.seq = 1
        self.expected_seq = 1
        self.delivered = []  # What the decoder must receive, in order
        self.expect = {name: Counter() for name in
                       ("eth", "mold", "decoder", "book", "strategy", "risk", "ouch", "position")}

    # Sending -------------------------------------------------------------

    def frame(self, payload, tag, *, drop=None, **options):
        """One frame. `drop` names the Ethernet-stage counter for frames that must not pass."""
        self.feed.advance(10_000)
        self.log.add(payload, self.feed.ts, [tag], **options)
        self.expect["eth"]["stat_rx_pkt_cnt"] += 1
        self.expect["eth"][drop or "stat_udp_pass_cnt"] += 1

    def packet(self, blocks, tag, *, seq=None, count=None, delivered=None, extra=b"", trim=0, session=SESSION,
               **options):
        """One MoldUDP64 packet that reaches the parser, and what the parser must pass on."""
        seq = self.seq if seq is None else seq
        payload = mold_packet(seq, blocks, count, session) + extra
        payload = payload[:len(payload) - trim] if trim else payload
        count = len(blocks) if count is None else count
        delivered = blocks if delivered is None else delivered
        self.frame(payload, tag, seq=seq, count=count, **options)
        self.expect["mold"]["stat_pkt_cnt"] += 1
        self.expect["mold"]["stat_msg_out_cnt"] += len(delivered)
        self.delivered += delivered
        if session == SESSION:
            if seq > self.expected_seq:
                self.expected_seq = seq + len(delivered)
            else:
                self.expected_seq += len(delivered)
            self.seq = max(self.seq, seq + (0 if count == MOLD_EOS else count))

    def flush(self, tag):
        """Sends everything the feed produced as clean packets."""
        messages = self.feed.take()
        while messages:
            self.packet(messages[:12], tag)
            messages = messages[12:]

    def quote(self, count=1):
        """A few small valid AAPL orders used as payload for transport scenarios."""
        for _ in range(count):
            self.feed.add("AAPL", "B", 100, START_PRICE["AAPL"] - TICK * self.feed.rng.between(1, 9))
        return self.feed.take()

    def filler(self):
        """A valid message that never reaches the book, for blocks that must be lost."""
        return itch_non_book("P", "AAPL", self.feed.locate["AAPL"], START_PRICE["AAPL"], 1, self.feed.ts)

    # Scenarios -----------------------------------------------------------

    def run(self):
        self.opening()
        self.strategy_and_risk()
        self.transport()
        self.ethernet()
        self.malformed_itch()
        self.invalid_orders()
        self.full_bucket()
        self.level_overflow()
        self.closing()

    def opening(self):
        pre_open(self.feed)
        self.feed.ts = OPEN
        self.feed.system("Q")
        self.flush("pre_open")
        self.quote_both_sides("AAPL")
        self.flush("clean")

    def quote_both_sides(self, symbol):
        base = START_PRICE[symbol]
        for i in range(1, 7):
            self.feed.add(symbol, "B", 100 * i, base - TICK * i)
            self.feed.add(symbol, "S", 100 * i, base + TICK * i)

    def strategy_and_risk(self):
        """Runs first: later scenarios set the sticky book_degraded flag, which stops trading."""
        feed = self.feed
        millisecond = 1_000_000  # The rate window: 125,000 cycles of 8 ns

        def pulse(symbol, side, gap_ns):
            """Raises a 5:1 imbalance on one side, then removes it so the next pulse is a new edge."""
            feed.advance(gap_ns)
            price = feed.best(symbol, side)
            ref = feed.add(symbol, side, 16_000, price)
            feed.advance(100)
            feed.delete(ref)

        def balanced(symbol):
            feed.add(symbol, "S", 4_000, START_PRICE[symbol] + TICK)
            feed.add(symbol, "B", 4_000, START_PRICE[symbol])

        balanced("MSFT")
        for _ in range(4):  # Three buys reach the 300 share limit; the fourth is rejected on position.
            pulse("MSFT", "B", 2 * millisecond)
        feed.advance(2 * millisecond)
        for _ in range(3):  # The third sell within one window is rejected on rate.
            pulse("MSFT", "S", 1_000)
        balanced("NVDA")  # Trades above --price-max.
        pulse("NVDA", "B", 2 * millisecond)
        balanced("TSLA")
        feed.action("TSLA", "H")
        pulse("TSLA", "B", 2 * millisecond)  # Halted: no order.
        feed.action("TSLA", "T")
        self.flush("strategy_risk")

        self.expect["strategy"].update(stat_buy_sig_cnt=5, stat_sell_sig_cnt=3, stat_cooldown_skip_cnt=0)
        self.expect["risk"].update(stat_pass_cnt=5, stat_reject_cnt=3, stat_rej_pos_cnt=1, stat_rej_rate_cnt=1,
                                   stat_rej_price_cnt=1, stat_rej_size_cnt=0, stat_rej_kill_cnt=0)
        self.expect["ouch"].update(stat_tx_order_cnt=5, last_user_ref=5, flag_ref_exhausted=0)
        self.expect["position"].update(MSFT=100, NVDA=0, TSLA=0)

    def transport(self):
        mold = self.expect["mold"]

        self.packet([], "heartbeat")
        mold["stat_hb_cnt"] += 1

        self.packet(self.quote(2), "gap", seq=self.seq + 5)
        self.packet([], "heartbeat_gap", seq=self.seq + 3)
        mold["stat_hb_cnt"] += 1
        self.packet(self.quote(1), "gap_over_65535", seq=self.seq + 70_000)
        mold["stat_gap_cnt"] += 3

        blocks = self.quote(4)
        first = self.seq
        self.packet(blocks, "clean")
        self.packet(blocks, "full_duplicate", seq=first, delivered=[])
        self.packet(blocks[1:3], "full_duplicate", seq=first + 1, delivered=[])
        mold["stat_dup_pkt_cnt"] += 2
        mold["stat_dup_msg_cnt"] += 6
        fresh = self.quote(3)
        self.packet(blocks[2:] + fresh, "partial_overlap", seq=first + 2, delivered=fresh)
        mold["stat_dup_msg_cnt"] += 2
        self.packet([], "stale_heartbeat", seq=first)
        mold["stat_hb_cnt"] += 1

        # Under the v1.1 contract, expected_seq advances per emitted message, so each packet
        # aborted by a bad length or truncation leaves a gap that the next packet requests.
        for length in (0, 51, 0xFFFF):
            good = self.quote(2)
            bad = b"" if length == 0 else b"\xAA" * 51
            payload_fix = {} if length != 0xFFFF else {"claimed": length}
            self.bad_block(good, bad, **payload_fix)
            mold["stat_bad_len_cnt"] += 1
            mold["stat_gap_cnt"] += 1

        good = self.quote(2)
        self.packet([*good, self.filler()], "truncated_block", trim=9, delivered=good)
        good = self.quote(2)
        self.packet([*good, self.filler()], "truncated_length_field", trim=45, delivered=good)
        good = self.quote(1)
        self.packet(good, "count_too_high", count=3, delivered=good)
        mold["stat_truncated_cnt"] += 3
        mold["stat_gap_cnt"] += 3

        self.packet(self.quote(2), "trailing_garbage", extra=b"\xDE\xAD\xBE\xEF\x00\x24A")
        mold["stat_trailing_byte_cnt"] += 7

        self.frame(mold_packet(self.seq, [])[:12], "malformed_header")
        mold["stat_pkt_cnt"] += 1
        mold["stat_malformed_pkt_cnt"] += 1

        self.packet([self.filler()], "wrong_session", session=b"INTRUDER01", delivered=[])
        mold["stat_session_err_cnt"] += 1
        self.packet(self.quote(1), "clean")

    def bad_block(self, good, bad, claimed=None):
        """Two good blocks, one with an illegal length, and one more that must be discarded."""
        length = len(bad) if claimed is None else claimed
        blocks = b"".join(struct.pack(">H", len(block)) + block for block in good)
        rest = struct.pack(">H", length) + bad + struct.pack(">H", len(self.filler())) + self.filler()
        self.packet([], "bad_block_length", count=4, extra=blocks + rest, delivered=good)

    def ethernet(self):
        """Every dropped frame is sent again intact, so the sequence stays contiguous."""
        faults = [
            ("bad_ip_checksum", "stat_drop_csum_cnt", {"corrupt_checksum": True}),
            ("wrong_port", "stat_drop_udp_cnt", {"dst_port": DST_PORT + 1}),
            ("not_udp", "stat_drop_udp_cnt", {"protocol": 6}),
            ("not_ipv4", "stat_drop_eth_cnt", {"ethertype": 0x86DD}),
            ("bad_ip_version", "stat_drop_ip_cnt", {"version": 5}),
            ("more_fragments", "stat_drop_frag_cnt", {"fragment": 0x2000}),
            ("fragment_offset", "stat_drop_frag_cnt", {"fragment": 0x0010}),
        ]
        for tag, counter, options in faults:
            blocks = self.quote(1)
            self.frame(mold_packet(self.seq, blocks), tag, drop=counter, seq=self.seq, count=1, **options)
            self.packet(blocks, "clean")

        blocks = self.quote(1)
        payload = mold_packet(self.seq, blocks)
        self.frame(payload, "runt_frame", drop="stat_drop_len_cnt", seq=self.seq, count=1, cut=len(payload) + 2)
        self.packet(blocks, "clean")
        self.packet(self.quote(2), "ipv4_options", options=b"\x01" * 4)

        # Cut-through: the first messages were streamed before the frame ended early in the last one.
        good = self.quote(2)
        self.packet([*good, self.filler()], "truncated_frame", drop="stat_drop_len_cnt", cut=20, delivered=good)
        self.expect["mold"]["stat_gap_cnt"] += 1
        self.expect["mold"]["stat_pkt_err_cnt"] += 1

    def malformed_itch(self):
        feed, decoder = self.feed, self.expect["decoder"]
        locate, price, ts = feed.locate["AAPL"], START_PRICE["AAPL"], feed.ts
        valid = itch_add(1, "B", 100, "AAPL", price, locate, ts)
        self.packet([valid[:-1], valid + b"\0", itch_delete(1, locate, ts) + b"\0", b"S"], "bad_itch_length")
        decoder["stat_bad_len_cnt"] += 4
        self.packet([b"Z" + valid[1:], b"a" + valid[1:], b"\0" * 12], "unknown_itch_type")
        decoder["stat_unknown_type_cnt"] += 3
        self.packet([itch_add(1, "X", 100, "AAPL", price, locate, ts),
                     itch_add(1, "b", 100, "AAPL", price, locate, ts, "NSDQ"),
                     itch_exec_px(1, 100, 1, "Q", price, locate, ts)], "bad_itch_field")
        decoder["stat_bad_field_cnt"] += 3

    def invalid_orders(self):
        feed, book = self.feed, self.expect["book"]
        locate, price = feed.locate["AMZN"], START_PRICE["AMZN"]
        a, b, c, d = (feed.add("AMZN", "B", 100 * i, price - TICK * i) for i in range(1, 5))

        feed.emit(itch_add(a, "S", 50, "AMZN", price + TICK, locate, feed.ts))
        book["stat_dup_ref_cnt"] += 1
        missing = 0xFEED_FACE_0000_0001
        feed.emit(itch_exec(missing, 1, 1, locate, feed.ts))
        feed.emit(itch_exec_px(missing, 1, 1, "Y", price, locate, feed.ts))
        feed.emit(itch_cancel(missing, 1, locate, feed.ts))
        feed.emit(itch_delete(missing, locate, feed.ts))
        feed.emit(itch_replace(missing, missing + 1, 100, price, locate, feed.ts))
        feed.emit(itch_delete(missing + 1, locate, feed.ts))  # The replace must not have created this.
        book["stat_order_miss_cnt"] += 6

        feed.emit(itch_exec(a, 101, 1, locate, feed.ts))
        feed.remove(a)
        feed.emit(itch_exec_px(b, 0xFFFF_FFFF, 1, "N", price, locate, feed.ts))
        feed.remove(b)
        feed.emit(itch_cancel(c, 301, locate, feed.ts))
        feed.remove(c)
        book["stat_over_exec_cnt"] += 3

        feed.emit(itch_add(missing, "B", 0, "AMZN", price, locate, feed.ts))
        book["stat_zero_qty_cnt"] += 1
        e = feed.add("AMZN", "S", 500, price + TICK)
        f = feed.add("AMZN", "S", 600, price + 2 * TICK)
        feed.replace(e, 0, price)
        feed.emit(itch_replace(f, d, 10, price, locate, feed.ts))  # New reference already rests.
        feed.remove(f)
        book["stat_dup_ref_cnt"] += 1

        foreign = feed.locate["GOOGL"]  # A configured symbol that does not own order d.
        feed.emit(itch_exec(d, 1, 1, foreign, feed.ts))
        feed.emit(itch_delete(d, foreign, feed.ts))
        feed.emit(itch_replace(d, missing, 1, price, foreign, feed.ts))
        book["stat_sym_mismatch_cnt"] += 3
        self.flush("invalid_orders")

    def full_bucket(self):
        """Overfills one order-table set using full-width references, so every hash fold matters."""
        feed, book = self.feed, self.expect["book"]
        locate, price = feed.locate["META"], START_PRICE["META"]
        target = 700  # Not used by the sequential references, which start at 1001.
        colliding = []
        while len(colliding) < ORDER_WAYS + 3:
            ref = feed.rng.bits64()
            if hash_order_ref(ref) % ORDER_SETS == target:
                colliding.append(ref)

        for i, ref in enumerate(colliding[:ORDER_WAYS]):
            feed.add("META", "B", 100, price - TICK * i, ref=ref)
        book["stat_collision_cnt"] += ORDER_WAYS - 1
        rejected, replacement, late = colliding[ORDER_WAYS:]
        feed.emit(itch_add(rejected, "B", 900, "META", price, locate, feed.ts))
        feed.emit(itch_exec(rejected, 100, 1, locate, feed.ts))
        victim = feed.add("META", "B", 300, price)
        feed.emit(itch_replace(victim, replacement, 300, price, locate, feed.ts))
        feed.remove(victim)
        book["stat_table_full_cnt"] += 2
        book["stat_order_miss_cnt"] += 1
        book["last_full_ref"] = replacement
        feed.delete(colliding[1])
        feed.add("META", "B", 700, price - TICK, ref=late)  # The freed way is usable again.
        book["stat_collision_cnt"] += 1
        self.flush("full_bucket")

    def level_overflow(self):
        feed, book = self.feed, self.expect["book"]
        locate, base = feed.locate["AMD"], START_PRICE["AMD"]
        refs = [feed.add("AMD", "S", 100 + i, base + TICK * i) for i in range(LEVEL_DEPTH)]
        worse = feed.add("AMD", "S", 100, base + TICK * LEVEL_DEPTH)
        book["stat_level_overflow_cnt"] += 1
        feed.execute(worse, 40)  # Untracked, so neither message may count a level miss.
        feed.delete(worse)
        feed.add("AMD", "S", 100, base - TICK)
        book["stat_level_evict_cnt"] += 1
        feed.delete(refs[-1])
        book["stat_level_miss_cnt"] += 1
        feed.delete(refs[2])  # Still promotes rank 5 to rank 4.
        self.flush("level_overflow")

    def closing(self):
        after_close(self.feed)
        self.flush("close")
        self.packet([], "end_of_session", count=MOLD_EOS)
        self.expect["mold"].update(stat_eos_cnt=1, expected_seq=self.seq, flag_gap_seen=1, flag_eos_seen=1)
        self.expect["book"].update(book_degraded=1, stat_live_orders=self.feed.live, stat_peak_orders=self.feed.peak,
                                   stat_qty_overflow_cnt=0)


# ---------------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------------

ZERO_COUNTERS = {
    "eth": "drop_err drop_eth drop_ip drop_csum drop_frag drop_udp drop_len",
    "mold": "hb eos gap dup_pkt dup_msg bad_len truncated trailing_byte session_err malformed_pkt pkt_err",
    "decoder": "unknown_type bad_len bad_field",
    "book": "dup_ref order_miss over_exec zero_qty sym_mismatch table_full level_overflow level_evict level_miss "
            "qty_overflow",
}


def build_manifest(args, feed, messages, log, hostile):
    """Expected values. Sections match tickforge_model --stats-json; unlisted counters are unchecked."""
    expect = {section: {f"stat_{name}_cnt": 0 for name in names.split()} for section, names in ZERO_COUNTERS.items()}
    if hostile:
        for section, counters in hostile.expect.items():
            expect.setdefault(section, {}).update(counters)
    else:
        expect["eth"].update(stat_rx_pkt_cnt=len(log.records), stat_udp_pass_cnt=len(log.records))
        expect["mold"].update(stat_pkt_cnt=len(log.records), stat_msg_out_cnt=len(messages),
                              expected_seq=len(messages) + 1)
        expect["book"].update(stat_live_orders=feed.live, stat_peak_orders=feed.peak)

    rejected = sum(expect["decoder"].values())
    expect["decoder"]["stat_decoded_cnt"] = len(messages) - rejected
    if not hostile:
        expect["messages_by_type"] = dict(sorted(Counter(chr(message[0]) for message in messages).items()))
    return {
        "mode": args.mode,
        "seed": args.seed,
        "symbols": feed.symbols,
        "locates": {symbol: feed.locate[symbol] for symbol in feed.symbols},
        "session": SESSION.decode("ascii"),
        "dst_ip": ".".join(map(str, DST_IP)),
        "dst_port": DST_PORT,
        "messages": len(messages),
        "frames": len(log.records),
        "model_args": ["--symbols", ",".join(feed.symbols), *(Hostile.MODEL_ARGS if hostile else [])],
        "expect": expect,
        "final_top5": {symbol: {"bid": feed.ranked(symbol, "B")[:5], "ask": feed.ranked(symbol, "S")[:5]}
                       for symbol in feed.symbols},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mode", choices=("m1", "m2", "hostile"), required=True)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--msgs", type=int, help="total messages for m1 (default 2000) and m2 (default 50000)")
    parser.add_argument("--live-per-symbol", type=int, default=60,
                        help="m2: live orders per symbol to hover around (default 60)")
    parser.add_argument("--out-dir", type=Path, default=Path(__file__).resolve().parent.parent / "data" / "synthetic")
    parser.add_argument("--pcap", action="store_true", help="also write MODE.pcap")
    args = parser.parse_args()
    if args.mode == "hostile" and args.msgs is not None:
        parser.error("--msgs does not apply to hostile mode, which is fully scripted")
    msgs = args.msgs if args.msgs is not None else {"m1": 2_000, "m2": 50_000}.get(args.mode)
    if msgs is not None and msgs < 500:
        parser.error("--msgs must be at least 500 to fit the scripted part")

    rng = Rng(args.seed)
    feed = Feed(rng, ["AAPL"] if args.mode == "m1" else M2_SYMBOLS)
    log = FrameLog()
    hostile = None
    if args.mode == "hostile":
        hostile = Hostile(feed, log)
        hostile.run()
        messages = hostile.delivered
    else:
        if args.mode == "m1":
            generate_m1(feed, msgs)
        else:
            generate_m2(feed, msgs, args.live_per_symbol)
        messages = feed.take()
        packetize(messages, log, rng)

    args.out_dir.mkdir(parents=True, exist_ok=True)
    base = args.out_dir / args.mode
    with open(f"{base}.itch", "wb") as out:
        for message in messages:
            out.write(struct.pack(">H", len(message)) + message)
    log.write_jsonl(f"{base}.frames.jsonl")
    with open(f"{base}.manifest.json", "w", encoding="ascii") as out:
        json.dump(build_manifest(args, feed, messages, log, hostile), out, indent=1)
        out.write("\n")
    if args.pcap:
        log.write_pcap(f"{base}.pcap")
    print(f"{args.mode}: seed {args.seed}, {len(messages)} messages, {len(log.records)} frames -> {base}.*",
          file=sys.stderr)


if __name__ == "__main__":
    main()
