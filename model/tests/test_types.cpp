#include "test_util.hpp"

using namespace tickforge;

TEST(types, hash_matches_frozen_formula) {
    CHECK_EQ(hash_order_ref(0), 0u);
    CHECK_EQ(hash_order_ref(1), 1u);
    CHECK_EQ(hash_order_ref(std::uint64_t{1} << 17), (std::uint64_t{1} << 17) | 1u);
    // Bit 63 folds to bits 46, 30 and 14.
    CHECK_EQ(hash_order_ref(std::uint64_t{1} << 63),
             (std::uint64_t{1} << 63) | (std::uint64_t{1} << 46) | (std::uint64_t{1} << 30) | (std::uint64_t{1} << 14));
    const std::uint64_t ref = 0x0123'4567'89AB'CDEF;
    CHECK_EQ(hash_order_ref(ref), ref ^ (ref >> 17) ^ (ref >> 33) ^ (ref >> 49));
}

TEST(types, big_endian_round_trip) {
    test::ByteVec bytes(8);
    write_be<6>(bytes, 1, 0x0102'0304'0506);
    CHECK_EQ(bytes[0], 0);
    CHECK_EQ(bytes[1], 1);
    CHECK_EQ(bytes[6], 6);
    CHECK_EQ(read_be<6>(bytes, 1), 0x0102'0304'0506u);
}

TEST(types, symbol_packing) {
    CHECK_EQ(pack_symbol("AAPL"), 0x4141'504C'2020'2020u);
    CHECK(unpack_symbol(pack_symbol("AAPL")) == "AAPL");
    CHECK(unpack_symbol(pack_symbol("GOOGL")) == "GOOGL");
    CHECK(unpack_symbol(pack_symbol("ABCDEFGH")) == "ABCDEFGH");
}

TEST(types, all_23_spec_lengths) {
    CHECK_EQ(kItchTypes.size(), 23u);
    const std::vector<std::pair<char, std::size_t>> spec{
        {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
        {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
        {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
    CHECK_EQ(spec.size(), 23u);
    for (const auto& [type, length] : spec) {
        CHECK_EQ(itch_msg_len(type), length);
        CHECK(kItchTypes.find(type) != std::string_view::npos);
    }
    CHECK_EQ(itch_msg_len('Z'), 0u);
    CHECK_EQ(itch_msg_len('a'), 0u);
}
