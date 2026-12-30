// Buffered input for the CLI: plain files, gzip files (when built with zlib) and stdin.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tickforge/types.hpp"

namespace tickforge::cli {

class ByteSource {
public:
    // "-" reads stdin. Throws std::runtime_error when the input cannot be opened.
    explicit ByteSource(const std::string& path);
    ~ByteSource();

    // First byte without consuming it, or nullopt at end of input.
    std::optional<std::uint8_t> peek();
    // The next `count` bytes, valid until the next call. Fewer are returned only at end of input.
    Bytes take(std::size_t count);
    // Next line without its newline, or nullopt at end of input.
    std::optional<std::string> line();

private:
    struct Stream;
    bool fill(std::size_t count);

    std::unique_ptr<Stream> stream_;
    std::vector<std::uint8_t> buffer_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    bool eof_ = false;
};

}  // namespace tickforge::cli
