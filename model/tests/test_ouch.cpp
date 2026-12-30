#include "test_util.hpp"
#include "tickforge/strategy_risk_ouch.hpp"

using namespace tickforge;

namespace {

OrderReq sample() {
    OrderReq req;
    req.stock_symbol = pack_symbol("AAPL");
    req.side = Side::Buy;
    req.qty = 100;
    req.price = 1'234'500;
    return req;
}

}  // namespace

TEST(ouch, enter_order_is_byte_exact) {
    OuchEncoder encoder;
    const auto out = encoder.encode(sample());
    const OuchBytes expected{
        0x4F,                                            //  0 Type 'O'
        0x00, 0x00, 0x00, 0x01,                          //  1 UserRefNum
        0x42,                                            //  5 Side 'B'
        0x00, 0x00, 0x00, 0x64,                          //  6 Quantity
        0x41, 0x41, 0x50, 0x4C, 0x20, 0x20, 0x20, 0x20,  // 10 Symbol
        0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0xD6, 0x44,  // 18 Price
        0x30, 0x59, 0x50, 0x4E, 0x4E,                    // 26 TIF, Display, Capacity, ISO, CrossType
        0x54, 0x46, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31,  // 31 ClOrdID
        0x00, 0x00};                                     // 45 Appendage Length
    CHECK_EQ(out->size(), 47u);
    CHECK(out == expected);
}

TEST(ouch, sell_with_ioc_and_hex_order_id) {
    OuchEncoder encoder('3', 0xDEAD'BEEF);
    OrderReq req = sample();
    req.side = Side::Sell;
    req.price = kOuchMaxPrice;
    const auto out = encoder.encode(req);
    CHECK_EQ((*out)[5], 'S');
    CHECK_EQ((*out)[26], '3');
    CHECK_EQ(read_be<8>(*out, 18), 0x7735'939Cu);
    CHECK(std::string(out->begin() + 31, out->begin() + 45) == "TF0000DEADBEEF");
}

TEST(ouch, user_ref_increments_and_never_wraps) {
    OuchEncoder encoder;
    for (std::uint32_t ref = 1; ref <= 3; ++ref) CHECK_EQ(read_be<4>(*encoder.encode(sample()), 1), ref);
    CHECK_EQ(encoder.stats().tx_order, 3u);

    OuchEncoder last('0', 0xFFFF'FFFE);
    CHECK(last.encode(sample()).has_value());
    CHECK(!last.stats().flag_ref_exhausted);
    CHECK(!last.encode(sample()).has_value());
    CHECK(!last.encode(sample()).has_value());
    CHECK(last.stats().flag_ref_exhausted);
    CHECK_EQ(last.stats().last_user_ref, 0xFFFF'FFFEu);
    CHECK_EQ(last.stats().tx_order, 1u);

    // hw_exact mode latches flag_ref_exhausted immediately when 0xFFFFFFFE is accepted.
    OuchEncoder hw('0', 0xFFFF'FFFE, true);
    CHECK(hw.encode(sample()).has_value());
    CHECK(hw.stats().flag_ref_exhausted);
    CHECK_EQ(hw.stats().last_user_ref, 0xFFFF'FFFEu);
    CHECK(!hw.encode(sample()).has_value());
    CHECK_EQ(hw.stats().tx_order, 1u);
}
