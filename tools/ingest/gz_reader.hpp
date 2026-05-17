// tools/ingest/gz_reader.hpp — streaming gzip line reader.
//
// Reads UTF-8 lines from a .gz file into an internal buffer; hands out
// string_views valid until the next next_line() call. Used by gb_ingest to
// stream Tardis CSV.gz files without loading the whole day into memory.
#pragma once

#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <zlib.h>

namespace gb::tools::ingest {

class GzLineReader {
public:
    explicit GzLineReader(const char* path) : gz_(gzopen(path, "rb")) {
        if (!gz_) throw std::runtime_error(std::string("gzopen failed: ") + path);
        gzbuffer(gz_, 1 << 20);  // 1 MiB inflate buffer
    }
    GzLineReader(const GzLineReader&)            = delete;
    GzLineReader& operator=(const GzLineReader&) = delete;
    ~GzLineReader() { if (gz_) gzclose(gz_); }

    // True iff a line was returned. Trailing \r is stripped; \n is the delimiter.
    bool next_line(std::string_view& out) {
        line_.clear();
        for (;;) {
            if (cursor_ >= filled_) {
                int n = gzread(gz_, buf_.data(), static_cast<unsigned>(buf_.size()));
                if (n < 0) {
                    int errnum = 0;
                    const char* msg = gzerror(gz_, &errnum);
                    throw std::runtime_error(std::string("gzread failed: ") + msg);
                }
                if (n == 0) {
                    if (line_.empty()) return false;
                    out = line_;
                    return true;
                }
                filled_ = static_cast<std::size_t>(n);
                cursor_ = 0;
            }
            const char c = buf_[cursor_++];
            if (c == '\n') { out = line_; return true; }
            if (c != '\r') line_.push_back(c);
        }
    }

private:
    gzFile                      gz_{};
    std::array<char, 1 << 16>   buf_{};
    std::size_t                 cursor_ = 0;
    std::size_t                 filled_ = 0;
    std::string                 line_;
};

} // namespace gb::tools::ingest
