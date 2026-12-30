# Official Protocol Specifications (Verified)

All packet and message layouts in `tickforge` were read directly from the official Nasdaq PDF specifications below (verified live on 2026-12-29). Never modify a field offset, width, or endianness without re-checking these documents.

| Protocol | Official URL | Metadata Verified |
|---|---|---|
| TotalView-ITCH 5.0 | <https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf> | 36 pages, 1,200,722 bytes, HTTP `Last-Modified: 2026-09-21`; latest Appendix A entry: April 28, 2023 |
| MoldUDP64 V1.00 | <https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf> | 6 pages, 86,837 bytes, HTTP `Last-Modified: 2026-09-21`; latest revision entry: `8/2/24` |
| OUCH 5.0 | <https://www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/ouch5.0.pdf> | 26 pages, 430,754 bytes, "Updated October, 2025", HTTP `Last-Modified: 2026-10-23` |
| OUCH 4.2 (checked for comparison; not used) | <https://www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/OUCH4.2.pdf> | 18 pages, 261,630 bytes, "Updated October, 2025", HTTP `Last-Modified: 2026-09-21` |

## Public Sample ITCH Data Availability & Terms

- Directory checked on 2026-12-29: <https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/> (HTTP 200).
- All full ITCH 5.0 sample files are larger than 2 GB:
  - Smallest: `12302019.NASDAQ_ITCH50.gz` (3,524,013,057 bytes; remote `.md5sum` returned HTTP 404 when downloaded on 2026-12-29)
  - Next smallest: `07302019.NASDAQ_ITCH50.gz` (3,662,140,094 bytes, with `.md5sum`)
  - Latest: `S061226-v50.txt.gz` (17,894,268,560 bytes)
- No `LICENSE` or terms-of-use file exists in the directory. Nasdaq market data is proprietary; downloaded files live strictly in gitignored `data/` and must never be committed or redistributed. All tests must also pass using the synthetic generator without downloaded market data.

---

## Common Wire Conventions

- All numeric fields in Ethernet, IPv4, UDP, MoldUDP64, ITCH 5.0, and OUCH 5.0 are **unsigned big-endian** (network byte order) unless noted otherwise.
- Alpha fields are ASCII, left-justified, right-padded with space (`0x20`).
- `Price(4)`: unsigned 4-byte integer in ITCH 5.0 (8-byte in OUCH 5.0) with 4 implied decimal places (`$123.4500` = `1234500`). Max ITCH `Price(4)` is `$200,000.0000` (`0x77359400`); max OUCH 5.0 limit price is `$199,999.9900` (`0x7735939C`).
- `Price(8)`: unsigned 8-byte integer with 8 implied decimal places (used only in ITCH `'V'`).
- ITCH Timestamp: 6-byte unsigned integer, nanoseconds since midnight.

---

## MoldUDP64 V1.00

### Downstream Packet Header (20 bytes)
| Field | Offset | Length | Type | Notes |
|---|---|---|---|---|
| Session | 0 | 10 | ANUM | Session identifier |
| Sequence Number | 10 | 8 | NUM | Seq number of first message block (or next expected seq for heartbeat/EOS) |
| Message Count | 18 | 2 | NUM | `0` = Heartbeat, `0xFFFF` = End of Session, else block count |

### Downstream Message Block (follows header at offset 20)
| Field | Offset | Length | Type | Notes |
|---|---|---|---|---|
| Message Length | 0 | 2 | NUM | Payload length in bytes (excludes these 2 bytes) |
| Message Data | 2 | `Message Length` | ANUM | Higher-level message payload (ITCH 5.0) |

### Request Packet (20 bytes, emitted on gap detection)
| Field | Offset | Length | Type | Notes |
|---|---|---|---|---|
| Session | 0 | 10 | ANUM | Session identifier |
| Sequence Number | 10 | 8 | NUM | First requested sequence number |
| Requested Message Count | 18 | 2 | NUM | Number of messages requested |

---

## TotalView-ITCH 5.0 Message Length Table

Every ITCH 5.0 message starts with:
- Offset `0`, Length `1`: Message Type (ASCII)
- Offset `1`, Length `2`: Stock Locate (unsigned 16-bit; `0` for non-stock messages)
- Offset `3`, Length `2`: Tracking Number (unsigned 16-bit)
- Offset `5`, Length `6`: Timestamp (unsigned 48-bit, ns since midnight)

| Type | Name | Length (B) | Book Effect |
|---|---|---|---|
| `'S'` | System Event | 12 | Session control (`O`,`S`,`Q`,`M`,`E`,`C`) |
| `'R'` | Stock Directory | 39 | Maps `Stock Locate` <-> 8B `Stock` symbol |
| `'H'` | Stock Trading Action | 25 | Tracks halt/pause/quote/trading state (`H`,`P`,`Q`,`T`) |
| `'Y'` | Reg SHO Restriction | 20 | None (length-checked & counted) |
| `'L'` | Market Participant Position | 26 | None (length-checked & counted) |
| `'V'` | MWCB Decline Level | 35 | None (length-checked & counted) |
| `'W'` | MWCB Status | 12 | None (length-checked & counted) |
| `'K'` | IPO Quoting Period Update | 28 | None (length-checked & counted) |
| `'J'` | LULD Auction Collar | 35 | None (length-checked & counted) |
| `'h'` | Operational Halt | 21 | None (length-checked & counted) |
| `'A'` | Add Order – No MPID | 36 | Add order |
| `'F'` | Add Order – MPID | 40 | Add order |
| `'E'` | Order Executed | 31 | Reduce shares by `Executed Shares` (remove at 0) |
| `'C'` | Order Executed With Price | 36 | Reduce shares at resting display price (remove at 0) |
| `'X'` | Order Cancel | 23 | Reduce shares by `Cancelled Shares` (remove at 0) |
| `'D'` | Order Delete | 19 | Remove all remaining shares |
| `'U'` | Order Replace | 35 | Remove original order; add new ref/shares/price inheriting side & symbol |
| `'P'` | Trade (Non-Cross) | 44 | None (`OrderRef=0`, `Side='B'` per spec notes) |
| `'Q'` | Cross Trade | 40 | None (length-checked & counted) |
| `'B'` | Broken Trade | 19 | None (length-checked & counted) |
| `'I'` | NOII | 50 | None (length-checked & counted) — **max ITCH length = 50 B** |
| `'N'` | RPII | 20 | None (length-checked & counted) |
| `'O'` | DLCR Price Discovery | 48 | None (length-checked & counted) |

### Key Decoded Message Layouts

#### `'S'` System Event (12 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Event Code | 11 | 1 | Alpha (`O`,`S`,`Q`,`M`,`E`,`C`) |

#### `'R'` Stock Directory (39 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Stock | 11 | 8 | Alpha |
| Market Category | 19 | 1 | Alpha |
| Financial Status Indicator | 20 | 1 | Alpha |
| Round Lot Size | 21 | 4 | Integer |
| Round Lots Only | 25 | 1 | Alpha |
| Issue Classification | 26 | 1 | Alpha |
| Issue Sub-Type | 27 | 2 | Alpha |
| Authenticity | 29 | 1 | Alpha |
| Short Sale Threshold | 30 | 1 | Alpha |
| IPO Flag | 31 | 1 | Alpha |
| LULD Ref Price Tier | 32 | 1 | Alpha |
| ETP Flag | 33 | 1 | Alpha |
| ETP Leverage Factor | 34 | 4 | Integer |
| Inverse Indicator | 38 | 1 | Alpha |

#### `'H'` Stock Trading Action (25 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Stock | 11 | 8 | Alpha |
| Trading State | 19 | 1 | Alpha (`H`,`P`,`Q`,`T`) |
| Reserved | 20 | 1 | Alpha |
| Reason | 21 | 4 | Alpha |

#### `'A'` Add Order – No MPID (36 B) / `'F'` Add Order – MPID (40 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Order Reference Number | 11 | 8 | Integer |
| Buy/Sell Indicator | 19 | 1 | Alpha (`B`/`S`) |
| Shares | 20 | 4 | Integer |
| Stock | 24 | 8 | Alpha |
| Price | 32 | 4 | Price(4) |
| Attribution (`'F'` only) | 36 | 4 | Alpha |

#### `'E'` Order Executed (31 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Order Reference Number | 11 | 8 | Integer |
| Executed Shares | 19 | 4 | Integer |
| Match Number | 23 | 8 | Integer |

#### `'C'` Order Executed With Price (36 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Order Reference Number | 11 | 8 | Integer |
| Executed Shares | 19 | 4 | Integer |
| Match Number | 23 | 8 | Integer |
| Printable | 31 | 1 | Alpha (`N`/`Y`) |
| Execution Price | 32 | 4 | Price(4) |

#### `'X'` Order Cancel (23 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Order Reference Number | 11 | 8 | Integer |
| Cancelled Shares | 19 | 4 | Integer |

#### `'D'` Order Delete (19 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Order Reference Number | 11 | 8 | Integer |

#### `'U'` Order Replace (35 B)
| Field | Offset | Len | Type |
|---|---|---|---|
| Original Order Reference Number | 11 | 8 | Integer |
| New Order Reference Number | 19 | 8 | Integer |
| Shares | 27 | 4 | Integer |
| Price | 31 | 4 | Price(4) |

Note: `'U'` omits `Side`, `Stock`, and `Attribution`; these are inherited from the original order.

---

## OUCH 5.0 Outbound Enter Order (`'O'`, 47 B with empty appendage)

From `ouch5.0.pdf` Section 2.1 (Inbound to Exchange / Outbound from `tickforge`):

| Field | Offset | Len | Type | Value Used by `tickforge` |
|---|---|---|---|---|
| Type | 0 | 1 | Alpha | `'O'` (`0x4F`) |
| UserRefNum | 1 | 4 | Integer | Strictly increasing unsigned int starting at `1` |
| Side | 5 | 1 | Alpha | `'B'` (buy) or `'S'` (sell) |
| Quantity | 6 | 4 | Integer | `1 .. 999,999` (enforced by risk check) |
| Symbol | 10 | 8 | Alpha | 8-byte ASCII symbol, right space-padded |
| Price | 18 | 8 | Price(4) | 64-bit unsigned big-endian (upper 32 bits 0, lower 32 bits ITCH `Price(4)`) |
| Time In Force | 26 | 1 | Alpha | Configurable (`'0'` = Day default, `'3'` = IOC) |
| Display | 27 | 1 | Alpha | `'Y'` (visible) |
| Capacity | 28 | 1 | Alpha | `'P'` (principal) |
| InterMarket Sweep Eligibility | 29 | 1 | Alpha | `'N'` |
| CrossType | 30 | 1 | Alpha | `'N'` (continuous market) |
| ClOrdID | 31 | 14 | Alpha | `"TF"` + 12 uppercase hex digits of `UserRefNum` |
| Appendage Length | 45 | 2 | Integer | `0x0000` (no optional TagValue appendage) |

Total message length: **47 bytes** (`0..46`). Note: `tickforge` is a simulation-only portfolio project and never sends orders to any exchange or broker.
