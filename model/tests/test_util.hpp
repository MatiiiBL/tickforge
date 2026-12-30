// Tiny offline test harness plus ITCH / MoldUDP64 / Ethernet builders shared by the suites.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "tickforge/types.hpp"

namespace test {

struct Case {
    std::string suite;
    std::string name;
    void (*run)();
};

std::vector<Case>& registry();
void report_failure(const char* file, int line, const std::string& message);

struct Registrar {
    Registrar(const char* suite, const char* name, void (*run)()) { registry().push_back({suite, name, run}); }
};

template <class T>
std::string show(const T& value) {
    if constexpr (requires { std::to_string(value); }) {
        return std::to_string(value);
    } else if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<int>(value));
    } else {
        return "<value>";
    }
}

template <class A, class B>
void check_eq(const A& actual, const B& expected, const char* text, const char* file, int line) {
    bool equal = false;
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B> && !std::is_same_v<A, bool> &&
                  !std::is_same_v<B, bool> && !std::is_same_v<A, char> && !std::is_same_v<B, char>) {
        equal = std::cmp_equal(actual, expected);
    } else {
        equal = actual == expected;
    }
    if (!equal) {
        report_failure(file, line, std::string(text) + ": got " + show(actual) + ", expected " + show(expected));
    }
}

using ByteVec = std::vector<std::uint8_t>;

template <std::size_t N>
void put_be(ByteVec& out, std::size_t offset, std::uint64_t value) {
    tickforge::write_be<N>(out, offset, value);
}

inline void put_text(ByteVec& out, std::size_t offset, std::string_view text) {
    std::copy(text.begin(), text.end(), out.begin() + static_cast<std::ptrdiff_t>(offset));
}

// A message of the exact spec length with the common header filled in and a zero body.
inline ByteVec itch(char type, std::uint16_t locate = 1, std::uint64_t ts = 0) {
    ByteVec out(tickforge::itch_msg_len(type));
    out[0] = static_cast<std::uint8_t>(type);
    put_be<2>(out, 1, locate);
    put_be<2>(out, 3, 7);
    put_be<6>(out, 5, ts);
    return out;
}

inline ByteVec itch_add(std::uint64_t ref, char side, std::uint32_t shares, std::uint32_t price,
                        std::string_view stock = "AAPL    ", std::uint16_t locate = 1, char type = 'A',
                        std::uint64_t ts = 0) {
    ByteVec out = itch(type, locate, ts);
    put_be<8>(out, 11, ref);
    out[19] = static_cast<std::uint8_t>(side);
    put_be<4>(out, 20, shares);
    put_text(out, 24, stock);
    put_be<4>(out, 32, price);
    if (type == 'F') put_text(out, 36, "NSDQ");
    return out;
}

inline ByteVec itch_dir(std::string_view stock, std::uint16_t locate) {
    ByteVec out = itch('R', locate);
    put_text(out, 11, stock);
    return out;
}

inline ByteVec itch_action(std::string_view stock, std::uint16_t locate, char state) {
    ByteVec out = itch('H', locate);
    put_text(out, 11, stock);
    out[19] = static_cast<std::uint8_t>(state);
    return out;
}

// MoldUDP64 packet. `count` defaults to the number of blocks.
inline ByteVec mold(std::uint64_t seq, const std::vector<ByteVec>& blocks, int count = -1,
                    std::string_view session = "SESSION001") {
    ByteVec out(20);
    put_text(out, 0, session);
    put_be<8>(out, 10, seq);
    put_be<2>(out, 18, count < 0 ? blocks.size() : static_cast<std::uint64_t>(count));
    for (const ByteVec& block : blocks) {
        const std::size_t offset = out.size();
        out.resize(offset + 2);
        put_be<2>(out, offset, block.size());
        out.insert(out.end(), block.begin(), block.end());
    }
    return out;
}

}  // namespace test

#define TEST(suite, name)                                                      \
    static void test_##suite##_##name();                                       \
    static const test::Registrar reg_##suite##_##name(#suite, #name, test_##suite##_##name); \
    static void test_##suite##_##name()

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) test::report_failure(__FILE__, __LINE__, #condition); \
    } while (false)

#define CHECK_EQ(actual, expected) test::check_eq((actual), (expected), #actual, __FILE__, __LINE__)
