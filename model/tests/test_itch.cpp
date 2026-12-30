#include "test_util.hpp"
#include "tickforge/itch_decoder.hpp"

using namespace tickforge;
using namespace test;

TEST(itch, accepts_all_23_types) {
    ItchDecoder decoder;
    for (const char type : kItchTypes) {
        ByteVec raw = itch(type, 0x1234, 0x0102'0304'0506);
        if (type == 'A' || type == 'F') raw[19] = 'B';
        if (type == 'C') raw[31] = 'N';
        const auto msg = decoder.decode(raw, 99);
        CHECK(msg.has_value());
        if (!msg) continue;
        CHECK_EQ(msg->msg_type, type);
        CHECK_EQ(msg->stock_locate, 0x1234);
        CHECK_EQ(msg->tracking_num, 7);
        CHECK_EQ(msg->timestamp_ns, 0x0102'0304'0506u);
        CHECK_EQ(msg->seq, 99u);
        CHECK_EQ(decoder.type_count(type), 1u);
    }
    CHECK_EQ(decoder.stats().decoded, 23u);
    CHECK_EQ(decoder.stats().book_msg, 7u);
    CHECK_EQ(decoder.stats().nonbook, 13u);
}

TEST(itch, rejects_every_wrong_length) {
    ItchDecoder decoder;
    std::uint64_t expected = 0;
    for (const char type : kItchTypes) {
        for (std::size_t length = 1; length <= 64; ++length) {
            if (length == itch_msg_len(type)) continue;
            ByteVec raw(length, 'B');
            raw[0] = static_cast<std::uint8_t>(type);
            CHECK(!decoder.decode(raw, 1));
            CHECK_EQ(decoder.stats().bad_len, ++expected);
        }
    }
    CHECK(!decoder.decode({}, 1));
    CHECK_EQ(decoder.stats().bad_len, expected + 1);
    CHECK_EQ(decoder.stats().decoded, 0u);
    CHECK_EQ(decoder.stats().unknown_type, 0u);
}

TEST(itch, rejects_every_unknown_type) {
    ItchDecoder decoder;
    for (int type = 0; type < 256; ++type) {
        if (itch_msg_len(static_cast<char>(type)) != 0) continue;
        ByteVec raw(36);
        raw[0] = static_cast<std::uint8_t>(type);
        CHECK(!decoder.decode(raw, 1));
    }
    CHECK_EQ(decoder.stats().unknown_type, 256u - 23u);
    CHECK_EQ(decoder.stats().bad_len, 0u);
}

TEST(itch, add_fields) {
    ItchDecoder decoder;
    const auto buy = decoder.decode(itch_add(0x1122'3344'5566'7788, 'B', 300, 1'234'500), 1);
    CHECK(buy && buy->kind == ItchKind::Add);
    CHECK_EQ(buy->order_ref, 0x1122'3344'5566'7788u);
    CHECK_EQ(buy->new_order_ref, 0u);
    CHECK(buy->side == Side::Buy);
    CHECK_EQ(buy->shares, 300u);
    CHECK_EQ(buy->price, 1'234'500u);
    CHECK_EQ(buy->stock_symbol, pack_symbol("AAPL"));
    CHECK(!buy->has_mpid);

    const auto sell = decoder.decode(itch_add(5, 'S', 1, 2, "MSFT    ", 2, 'F'), 2);
    CHECK(sell && sell->kind == ItchKind::Add);
    CHECK(sell->side == Side::Sell);
    CHECK(sell->has_mpid);
}

TEST(itch, add_side_must_be_b_or_s) {
    ItchDecoder decoder;
    std::uint64_t expected = 0;
    for (const char type : {'A', 'F'}) {
        for (const char side : {'X', 'b', 's', ' ', '\0'}) {
            CHECK(!decoder.decode(itch_add(1, side, 1, 1, "AAPL    ", 1, type), 1));
            CHECK_EQ(decoder.stats().bad_field, ++expected);
        }
    }
    CHECK_EQ(decoder.stats().decoded, 0u);
}

TEST(itch, exec_with_price_fields) {
    ItchDecoder decoder;
    ByteVec raw = itch('C');
    put_be<8>(raw, 11, 42);
    put_be<4>(raw, 19, 70);
    put_be<8>(raw, 23, 0xDEAD);
    put_be<4>(raw, 32, 555);
    for (const char printable : {'Y', 'N'}) {
        raw[31] = static_cast<std::uint8_t>(printable);
        const auto msg = decoder.decode(raw, 1);
        CHECK(msg && msg->kind == ItchKind::ExecPx);
        CHECK_EQ(msg->order_ref, 42u);
        CHECK_EQ(msg->shares, 70u);
        CHECK_EQ(msg->price, 555u);
        CHECK_EQ(msg->printable, printable == 'Y');
    }
    raw[31] = 'y';
    CHECK(!decoder.decode(raw, 1));
    CHECK_EQ(decoder.stats().bad_field, 1u);
}

TEST(itch, exec_cancel_delete_replace_fields) {
    ItchDecoder decoder;
    ByteVec exec = itch('E');
    put_be<8>(exec, 11, 10);
    put_be<4>(exec, 19, 20);
    const auto e = decoder.decode(exec, 1);
    CHECK(e && e->kind == ItchKind::Exec && e->order_ref == 10 && e->shares == 20);

    ByteVec cancel = itch('X');
    put_be<8>(cancel, 11, 11);
    put_be<4>(cancel, 19, 21);
    const auto x = decoder.decode(cancel, 1);
    CHECK(x && x->kind == ItchKind::Cancel && x->order_ref == 11 && x->shares == 21);

    ByteVec del = itch('D');
    put_be<8>(del, 11, 12);
    const auto d = decoder.decode(del, 1);
    CHECK(d && d->kind == ItchKind::Delete && d->order_ref == 12);

    ByteVec replace = itch('U');
    put_be<8>(replace, 11, 13);
    put_be<8>(replace, 19, 14);
    put_be<4>(replace, 27, 22);
    put_be<4>(replace, 31, 23);
    const auto u = decoder.decode(replace, 1);
    CHECK(u && u->kind == ItchKind::Replace);
    CHECK_EQ(u->order_ref, 13u);
    CHECK_EQ(u->new_order_ref, 14u);
    CHECK_EQ(u->shares, 22u);
    CHECK_EQ(u->price, 23u);
}

TEST(itch, administrative_fields) {
    ItchDecoder decoder;
    ByteVec sys = itch('S', 0);
    sys[11] = 'Q';
    const auto s = decoder.decode(sys, 1);
    CHECK(s && s->kind == ItchKind::Sys && s->event_code == 'Q');
    const auto r = decoder.decode(itch_dir("NVDA    ", 9), 1);
    CHECK(r && r->kind == ItchKind::Dir && r->stock_symbol == pack_symbol("NVDA"));
    const auto h = decoder.decode(itch_action("NVDA    ", 9, 'P'), 1);
    CHECK(h && h->kind == ItchKind::TradingAction && h->event_code == 'P' && h->stock_symbol == pack_symbol("NVDA"));
}
