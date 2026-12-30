#include "json.hpp"

#include <cstdio>
#include <stdexcept>

namespace tickforge::cli {

void JsonWriter::separate() {
    if (need_comma_) {
        out_.push_back(',');
    }
    need_comma_ = true;
}

void JsonWriter::quoted(std::string_view text) {
    out_.push_back('"');
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out_.push_back('\\');
            out_.push_back(c);
        } else if (byte < 0x20 || byte > 0x7E) {  // Keep the output pure ASCII.
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned>(byte));
            out_ += escaped;
        } else {
            out_.push_back(c);
        }
    }
    out_.push_back('"');
}

void JsonWriter::key(std::string_view name) {
    separate();
    quoted(name);
    out_.push_back(':');
}

JsonWriter& JsonWriter::begin_object() {
    separate();
    out_.push_back('{');
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::begin_object(std::string_view name) {
    key(name);
    out_.push_back('{');
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::end_object() {
    out_.push_back('}');
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::begin_array(std::string_view name) {
    key(name);
    out_.push_back('[');
    need_comma_ = false;
    return *this;
}

JsonWriter& JsonWriter::end_array() {
    out_.push_back(']');
    need_comma_ = true;
    return *this;
}

JsonWriter& JsonWriter::field(std::string_view name, std::uint64_t value) {
    key(name);
    out_ += std::to_string(value);
    return *this;
}

JsonWriter& JsonWriter::field(std::string_view name, std::int64_t value) {
    key(name);
    out_ += std::to_string(value);
    return *this;
}

JsonWriter& JsonWriter::field(std::string_view name, std::string_view value) {
    key(name);
    quoted(value);
    return *this;
}

JsonWriter& JsonWriter::null_field(std::string_view name) {
    key(name);
    out_ += "null";
    return *this;
}

JsonWriter& JsonWriter::element(std::uint64_t value) {
    separate();
    out_ += std::to_string(value);
    return *this;
}

namespace {

class Scanner {
public:
    explicit Scanner(std::string_view text) : text_(text) {}

    char next() {
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\r')) {
            ++pos_;
        }
        return pos_ < text_.size() ? text_[pos_] : '\0';
    }

    void expect(char c) {
        if (next() != c) {
            throw std::runtime_error("malformed JSON object");
        }
        ++pos_;
    }

    std::string_view string() {
        expect('"');
        const std::size_t start = pos_;
        while (pos_ < text_.size() && text_[pos_] != '"') {
            pos_ += text_[pos_] == '\\' ? 2 : 1;
        }
        if (pos_ >= text_.size()) {
            throw std::runtime_error("unterminated JSON string");
        }
        return text_.substr(start, pos_++ - start);
    }

    std::string_view value() {
        const char first = next();
        if (first == '"') {
            return string();
        }
        const std::size_t start = pos_;
        int depth = 0;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == '"') {
                string();
                continue;
            }
            if (depth == 0 && (c == ',' || c == '}')) {
                break;
            }
            depth += (c == '{' || c == '[') ? 1 : (c == '}' || c == ']') ? -1 : 0;
            ++pos_;
        }
        return text_.substr(start, pos_ - start);
    }

    void advance() { ++pos_; }

private:
    std::string_view text_;
    std::size_t pos_ = 0;
};

}  // namespace

std::optional<std::string_view> json_member(std::string_view line, std::string_view key) {
    Scanner scanner(line);
    std::optional<std::string_view> found;
    scanner.expect('{');
    if (scanner.next() == '}') {
        return found;
    }
    while (true) {
        const std::string_view name = scanner.string();
        scanner.expect(':');
        const std::string_view value = scanner.value();
        if (name == key) {
            found = value;
        }
        if (scanner.next() != ',') {
            break;
        }
        scanner.advance();
    }
    scanner.expect('}');
    return found;
}

}  // namespace tickforge::cli
