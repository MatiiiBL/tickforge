// Minimal JSON support for the CLI: a streaming writer and a scanner for one flat object per line.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tickforge::cli {

class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& begin_object(std::string_view key);
    JsonWriter& end_object();
    JsonWriter& begin_array(std::string_view key);
    JsonWriter& end_array();
    JsonWriter& field(std::string_view key, std::uint64_t value);
    JsonWriter& field(std::string_view key, std::int64_t value);
    JsonWriter& field(std::string_view key, std::string_view value);
    JsonWriter& null_field(std::string_view key);
    JsonWriter& element(std::uint64_t value);

    const std::string& str() const { return out_; }
    void clear() {
        out_.clear();
        need_comma_ = false;
    }

private:
    void key(std::string_view name);
    void quoted(std::string_view text);
    void separate();

    std::string out_;
    bool need_comma_ = false;
};

// Raw text of a top-level member of the JSON object in `line`: the contents between the quotes for
// a string, the literal token otherwise. Returns nullopt when the key is absent. Throws
// std::runtime_error when the line is not a JSON object.
std::optional<std::string_view> json_member(std::string_view line, std::string_view key);

}  // namespace tickforge::cli
