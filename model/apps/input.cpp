#include "input.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#ifdef TICKFORGE_HAVE_ZLIB
#include <unistd.h>
#include <zlib.h>
#endif

namespace tickforge::cli {

namespace {
constexpr std::size_t kChunk = std::size_t{1} << 20;
}

#ifdef TICKFORGE_HAVE_ZLIB

// gzread() passes data that is not gzip through unchanged, so one path serves every input.
struct ByteSource::Stream {
    gzFile file;

    explicit Stream(const std::string& path)
        : file(path == "-" ? gzdopen(dup(STDIN_FILENO), "rb") : gzopen(path.c_str(), "rb")) {
        if (!file) {
            throw std::runtime_error("cannot open " + path);
        }
        gzbuffer(file, kChunk);
    }
    ~Stream() { gzclose(file); }

    std::size_t read(std::uint8_t* out, std::size_t size) {
        const int got = gzread(file, out, static_cast<unsigned>(size));
        int code = Z_OK;
        const char* message = gzerror(file, &code);
        if (got < 0 || (code != Z_OK && code != Z_STREAM_END)) {
            throw std::runtime_error(std::string("read error: ") + message);
        }
        return static_cast<std::size_t>(got);
    }
};

#else

struct ByteSource::Stream {
    std::FILE* file;

    explicit Stream(const std::string& path) : file(path == "-" ? stdin : std::fopen(path.c_str(), "rb")) {
        if (!file) {
            throw std::runtime_error("cannot open " + path);
        }
    }
    ~Stream() {
        if (file != stdin) {
            std::fclose(file);
        }
    }

    std::size_t read(std::uint8_t* out, std::size_t size) {
        const std::size_t got = std::fread(out, 1, size, file);
        if (std::ferror(file)) {
            throw std::runtime_error("read error");
        }
        return got;
    }
};

#endif

ByteSource::ByteSource(const std::string& path) : stream_(std::make_unique<Stream>(path)), buffer_(2 * kChunk) {
#ifndef TICKFORGE_HAVE_ZLIB
    if (fill(2) && buffer_[0] == 0x1F && buffer_[1] == 0x8B) {
        throw std::runtime_error("gzip input needs a zlib build; use: gzip -dc FILE | tickforge_model -");
    }
#endif
}

ByteSource::~ByteSource() = default;

// Makes at least `count` bytes available; returns false when the input ends first.
bool ByteSource::fill(std::size_t count) {
    while (end_ - begin_ < count && !eof_) {
        if (buffer_.size() - begin_ < count + kChunk) {
            std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
            end_ -= begin_;
            begin_ = 0;
            buffer_.resize(std::max(buffer_.size(), count + kChunk));
        }
        const std::size_t got = stream_->read(buffer_.data() + end_, buffer_.size() - end_);
        end_ += got;
        eof_ = got == 0;
    }
    return end_ - begin_ >= count;
}

std::optional<std::uint8_t> ByteSource::peek() {
    return fill(1) ? std::optional(buffer_[begin_]) : std::nullopt;
}

Bytes ByteSource::take(std::size_t count) {
    fill(count);
    const std::size_t size = std::min(count, end_ - begin_);
    const Bytes out = Bytes(buffer_).subspan(begin_, size);
    begin_ += size;
    return out;
}

std::optional<std::string> ByteSource::line() {
    std::size_t scanned = 0;
    while (fill(scanned + 1)) {
        const auto* start = buffer_.data() + begin_;
        const std::size_t available = end_ - begin_;
        if (const void* newline = std::memchr(start + scanned, '\n', available - scanned)) {
            const auto length = static_cast<std::size_t>(static_cast<const std::uint8_t*>(newline) - start);
            std::string out(reinterpret_cast<const char*>(start), length);
            begin_ += length + 1;
            return out;
        }
        scanned = available;
    }
    if (scanned == 0) {
        return std::nullopt;
    }
    std::string out(reinterpret_cast<const char*>(buffer_.data() + begin_), scanned);
    begin_ = end_;
    return out;
}

}  // namespace tickforge::cli
