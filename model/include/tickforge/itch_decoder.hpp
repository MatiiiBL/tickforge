// ITCH 5.0 decoder. Mirrors tf_itch_decoder (docs/architecture.md 4.5).
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "tickforge/types.hpp"

namespace tickforge {

class ItchDecoder {
public:
    struct Stats {
        std::uint64_t decoded = 0;
        std::uint64_t book_msg = 0;  // A F E C X D U
        std::uint64_t nonbook = 0;   // kind == NonBook, so S, R and H are in neither bucket
        std::uint64_t unknown_type = 0;
        std::uint64_t bad_len = 0;
        std::uint64_t bad_field = 0;

        template <class F>
        void visit(F&& f) const {
            f("stat_decoded_cnt", decoded);
            f("stat_book_msg_cnt", book_msg);
            f("stat_nonbook_cnt", nonbook);
            f("stat_unknown_type_cnt", unknown_type);
            f("stat_bad_len_cnt", bad_len);
            f("stat_bad_field_cnt", bad_field);
        }
    };

    // Returns the decoded message, or nullopt after counting exactly one rejection reason
    // (checked in this order: unknown type, wrong length, bad field).
    std::optional<ItchMsg> decode(Bytes raw, std::uint64_t seq);

    const Stats& stats() const { return stats_; }
    // Messages accepted so far for one ASCII type.
    std::uint64_t type_count(char type) const { return by_type_[static_cast<std::uint8_t>(type)]; }

private:
    Stats stats_;
    std::array<std::uint64_t, 256> by_type_{};
};

}  // namespace tickforge
