#include "test_util.hpp"
#include "tickforge/moldudp64_parser.hpp"

using namespace tickforge;
using namespace test;

namespace {

const ByteVec kA = itch_add(1, 'B', 100, 1000);
const ByteVec kD = itch('D');
const ByteVec kS = itch('S');

MoldUdp64Parser make_parser() {
    return MoldUdp64Parser({});
}

std::vector<std::uint64_t> seqs(const MoldUdp64Parser::Result& result) {
    std::vector<std::uint64_t> out;
    for (const auto& message : result.messages) out.push_back(message.seq);
    return out;
}

using Seqs = std::vector<std::uint64_t>;

}  // namespace

TEST(mold, unpacks_blocks_in_order) {
    auto parser = make_parser();
    const ByteVec packet = mold(1, {kA, kD, kS});
    const auto result = parser.parse(packet);
    CHECK(seqs(result) == (Seqs{1, 2, 3}));
    CHECK(ByteVec(result.messages[0].data.begin(), result.messages[0].data.end()) == kA);
    CHECK(ByteVec(result.messages[1].data.begin(), result.messages[1].data.end()) == kD);
    CHECK(ByteVec(result.messages[2].data.begin(), result.messages[2].data.end()) == kS);
    CHECK(!result.request);
    CHECK_EQ(parser.stats().expected_seq, 4u);
    CHECK_EQ(parser.stats().msg_out, 3u);
    CHECK_EQ(parser.stats().trailing_byte, 0u);
}

TEST(mold, gap_requests_missing_range_and_continues) {
    auto parser = make_parser();
    parser.parse(mold(1, {kD, kD}));
    const auto result = parser.parse(mold(8, {kD}));
    CHECK(seqs(result) == (Seqs{8}));
    CHECK(result.request.has_value());
    CHECK_EQ(result.request->seq, 3u);
    CHECK_EQ(result.request->count, 5);
    CHECK_EQ(parser.stats().gap, 1u);
    CHECK(parser.stats().flag_gap_seen);
    CHECK_EQ(parser.stats().expected_seq, 9u);

    const auto bytes = result.request->encode();
    CHECK(std::string(bytes.begin(), bytes.begin() + 10) == "SESSION001");
    CHECK_EQ(read_be<8>(bytes, 10), 3u);
    CHECK_EQ(read_be<2>(bytes, 18), 5u);
}

TEST(mold, gap_request_count_saturates) {
    auto parser = make_parser();
    CHECK_EQ(parser.parse(mold(1 + 65'535, {kD})).request->count, 65'535);
    CHECK_EQ(parser.parse(mold(1'000'000, {kD})).request->count, 65'535);
}

TEST(mold, drop_on_gap_waits_for_expected_seq) {
    MoldUdp64Parser parser({.session = std::nullopt, .seq_init = 1, .drop_on_gap = true});
    const auto early = parser.parse(mold(3, {kD}));
    CHECK(early.messages.empty());
    CHECK(early.request && early.request->seq == 1 && early.request->count == 2);
    CHECK_EQ(parser.stats().expected_seq, 1u);
    CHECK(seqs(parser.parse(mold(1, {kD, kD}))) == (Seqs{1, 2}));
    CHECK(seqs(parser.parse(mold(3, {kD}))) == (Seqs{3}));
    CHECK_EQ(parser.stats().gap, 1u);
}

TEST(mold, full_duplicate_is_dropped) {
    auto parser = make_parser();
    parser.parse(mold(1, {kD, kD, kD}));
    CHECK(parser.parse(mold(1, {kD, kD, kD})).messages.empty());
    CHECK(parser.parse(mold(2, {kD})).messages.empty());
    CHECK_EQ(parser.stats().dup_pkt, 2u);
    CHECK_EQ(parser.stats().dup_msg, 4u);
    CHECK_EQ(parser.stats().expected_seq, 4u);
    CHECK_EQ(parser.stats().gap, 0u);
}

TEST(mold, partial_overlap_emits_only_the_new_tail) {
    auto parser = make_parser();
    parser.parse(mold(1, {kD, kD, kD}));
    CHECK(seqs(parser.parse(mold(2, {kD, kD, kA, kS}))) == (Seqs{4, 5}));
    CHECK_EQ(parser.stats().dup_msg, 2u);
    CHECK_EQ(parser.stats().dup_pkt, 0u);
    CHECK_EQ(parser.stats().expected_seq, 6u);
}

TEST(mold, heartbeat) {
    auto parser = make_parser();
    parser.parse(mold(1, {kD}));
    CHECK(!parser.parse(mold(2, {})).request);
    CHECK_EQ(parser.stats().hb, 1u);
    CHECK_EQ(parser.stats().gap, 0u);
    const auto ahead = parser.parse(mold(5, {}));  // The sender is already at 5: 2, 3, 4 were lost.
    CHECK(ahead.request && ahead.request->seq == 2 && ahead.request->count == 3);
    CHECK_EQ(parser.stats().hb, 2u);
    CHECK_EQ(parser.stats().gap, 1u);
    CHECK(!parser.parse(mold(1, {})).request);  // A stale heartbeat is harmless.
    CHECK_EQ(parser.stats().dup_pkt, 0u);
    CHECK_EQ(parser.stats().expected_seq, 5u);
}

TEST(mold, end_of_session) {
    auto parser = make_parser();
    parser.parse(mold(1, {kD}));
    CHECK(!parser.stats().flag_eos_seen);
    const auto eos = parser.parse(mold(2, {}, 0xFFFF));
    CHECK(eos.messages.empty() && !eos.request);
    CHECK(parser.stats().flag_eos_seen);
    CHECK_EQ(parser.stats().eos, 1u);
    CHECK_EQ(parser.stats().hb, 0u);
    CHECK_EQ(parser.stats().truncated, 0u);
    const auto late = parser.parse(mold(4, {}, 0xFFFF));
    CHECK(late.request && late.request->seq == 2 && late.request->count == 2);
    CHECK_EQ(parser.stats().expected_seq, 4u);
}

TEST(mold, bad_block_length_aborts_the_packet) {
    for (const std::size_t length : {std::size_t{0}, std::size_t{51}}) {
        auto parser = make_parser();
        const auto result = parser.parse(mold(1, {kD, ByteVec(length, 'D'), kD}));
        CHECK(seqs(result) == (Seqs{1}));
        CHECK_EQ(parser.stats().bad_len, 1u);
        CHECK_EQ(parser.stats().truncated, 0u);
        CHECK_EQ(parser.stats().trailing_byte, 0u);
        CHECK_EQ(parser.stats().expected_seq, 2u);
    }
    auto parser = make_parser();
    CHECK(seqs(parser.parse(mold(1, {ByteVec(50, 'I')}))) == (Seqs{1}));  // 50 is the longest legal block.
}

TEST(mold, truncated_block) {
    auto parser = make_parser();
    ByteVec cut_body = mold(1, {kD, kD});
    cut_body.pop_back();
    CHECK(seqs(parser.parse(cut_body)) == (Seqs{1}));
    CHECK_EQ(parser.stats().truncated, 1u);

    ByteVec cut_length = mold(3, {kD, kD});
    cut_length.resize(20 + 21 + 1);  // One byte of the second length field.
    CHECK(seqs(parser.parse(cut_length)) == (Seqs{3}));
    CHECK_EQ(parser.stats().truncated, 2u);

    CHECK(seqs(parser.parse(mold(5, {kD}, 2))) == (Seqs{5}));  // Count promises one block too many.
    CHECK_EQ(parser.stats().truncated, 3u);
}

TEST(mold, trailing_bytes_after_last_block) {
    auto parser = make_parser();
    ByteVec packet = mold(1, {kD, kD});
    packet.insert(packet.end(), 7, 0xEE);
    CHECK(seqs(parser.parse(packet)) == (Seqs{1, 2}));
    CHECK_EQ(parser.stats().trailing_byte, 7u);
}

TEST(mold, short_header_is_malformed) {
    auto parser = make_parser();
    parser.parse(ByteVec(19));
    parser.parse(ByteVec{});
    CHECK_EQ(parser.stats().malformed_pkt, 2u);
    CHECK_EQ(parser.stats().pkt, 2u);
    CHECK_EQ(parser.stats().expected_seq, 1u);
}

TEST(mold, session_latch_and_lock) {
    auto latching = make_parser();
    latching.parse(mold(1, {kD}, -1, "FIRST     "));
    CHECK(latching.parse(mold(2, {kD}, -1, "SECOND    ")).messages.empty());
    CHECK_EQ(latching.stats().session_err, 1u);
    CHECK_EQ(latching.stats().expected_seq, 2u);

    Session session{};
    std::copy_n("LOCKED    ", 10, session.begin());
    MoldUdp64Parser locked({.session = session, .seq_init = 1, .drop_on_gap = false});
    CHECK(locked.parse(mold(1, {kD}, -1, "OTHER     ")).messages.empty());
    CHECK(seqs(locked.parse(mold(1, {kD}, -1, "LOCKED    "))) == (Seqs{1}));
    CHECK_EQ(locked.stats().session_err, 1u);
}

TEST(mold, initial_sequence) {
    MoldUdp64Parser parser({.session = std::nullopt, .seq_init = 500, .drop_on_gap = false});
    CHECK(!parser.parse(mold(500, {kD})).request);
    CHECK_EQ(parser.stats().gap, 0u);
}

TEST(mold, errored_packet_keeps_complete_blocks) {
    auto parser = make_parser();
    ByteVec packet = mold(1, {kD, kD});
    packet.resize(packet.size() - 5);
    CHECK(seqs(parser.parse(packet, true)) == (Seqs{1}));
    CHECK_EQ(parser.stats().pkt_err, 1u);
    CHECK_EQ(parser.stats().truncated, 0u);
    parser.parse(ByteVec(10), true);
    CHECK_EQ(parser.stats().pkt_err, 2u);
    CHECK_EQ(parser.stats().malformed_pkt, 0u);
}

TEST(mold, parse_beats_drops_errored_and_later_beats) {
    // Packet layout: [0..19] 20 B header, [20..40] msg 1 (2B len + 19B 'D'), [41..61] msg 2 (2B len + 19B 'D').
    const ByteVec pkt = mold(1, {kD, kD});  // 62 B -> 8 beats (0..7)
    {
        // Error on beat 2 (bytes 16..23) damages the header (< 20 usable bytes): pkt_err only.
        auto parser = make_parser();
        const auto res = parser.parse_beats(pkt, std::vector<std::uint8_t>{0, 0, 1});
        CHECK(res.messages.empty());
        CHECK(!res.request);
        CHECK_EQ(parser.stats().pkt_err, 1u);
        CHECK_EQ(parser.stats().malformed_pkt, 0u);
        CHECK_EQ(parser.stats().gap, 0u);
        CHECK_EQ(parser.stats().session_err, 0u);
        CHECK_EQ(parser.stats().expected_seq, 1u);
    }
    {
        // Error on beat 5 (bytes 40..47) touches msg 1's last byte (offset 40): msg 1 discarded.
        auto parser = make_parser();
        const auto res = parser.parse_beats(pkt, std::vector<std::uint8_t>{0, 0, 0, 0, 0, 1});
        CHECK(res.messages.empty());
        CHECK_EQ(parser.stats().pkt_err, 1u);
        CHECK_EQ(parser.stats().truncated, 0u);
        CHECK_EQ(parser.stats().expected_seq, 1u);
    }
    {
        // Error on beat 6 (bytes 48..55) spares msg 1 [20..40] and discards msg 2 [41..61].
        auto parser = make_parser();
        const auto res = parser.parse_beats(pkt, std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 1});
        CHECK(seqs(res) == (Seqs{1}));
        CHECK_EQ(parser.stats().pkt_err, 1u);
        CHECK_EQ(parser.stats().truncated, 0u);
        CHECK_EQ(parser.stats().expected_seq, 2u);
    }
    {
        // Trailing garbage on an errored beat is suppressed from trailing_byte.
        ByteVec with_trail = mold(1, {kD});  // 41 B
        with_trail.resize(52, 0xEE);         // Trailing bytes span beats 5..6
        auto parser = make_parser();
        const auto res = parser.parse_beats(with_trail, std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 1});
        CHECK(seqs(res) == (Seqs{1}));
        CHECK_EQ(parser.stats().pkt_err, 1u);
        CHECK_EQ(parser.stats().trailing_byte, 0u);
    }
}
