// greenbank2/venue/socket_io.hpp — AF_UNIX stream socket helpers.
//
// Header-only because there's nothing here a venue can't inline. Three
// concerns:
//   * connect a SOCK_STREAM to a path,
//   * read a single framed record (tag byte + N payload bytes, N from a
//     per-tag static table in wire.hpp::payload_size),
//   * write a single framed record (the buffer is already tag + payload).
//
// All blocking. Venues call `poll()` themselves to multiplex many sockets in
// one thread; this header just provides the raw read/write primitives.
//
// No exceptions in the hot path: read_frame / write_all return std::errc-like
// results via the int* errno_out parameter; the venue decides whether to
// reconnect or shut down.
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "wire.hpp"

namespace gb::venue::sockio {

// Connect to an AF_UNIX SOCK_STREAM at `path`. Returns fd ≥ 0 on success,
// -1 with errno set on failure.
inline int connect_unix(const std::string& path) noexcept {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    addr.sun_path[path.size()] = '\0';
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

// Blocking read of exactly n bytes. Returns 0 on success, -1 on error / EOF.
// On EOF returns -1 with errno=0; on partial-then-error returns -1 with the
// errno from recv.
inline int read_exact(int fd, void* dst, std::size_t n) noexcept {
    auto* p = static_cast<std::uint8_t*>(dst);
    std::size_t got = 0;
    while (got < n) {
        ssize_t r = ::recv(fd, p + got, n - got, 0);
        if (r > 0) { got += static_cast<std::size_t>(r); continue; }
        if (r == 0) { errno = 0; return -1; }   // clean EOF
        if (errno == EINTR) continue;
        return -1;
    }
    return 0;
}

// Read one framed record into `out`. On success returns the tag byte and
// resizes `out` to the payload length. On EOF / unknown tag / short read
// returns -1.
inline int read_frame(int fd, std::vector<std::byte>& out) noexcept {
    std::uint8_t tag = 0;
    if (read_exact(fd, &tag, 1) != 0) return -1;
    const std::size_t n = wire::payload_size(tag);
    if (n == 0) return -1;       // unknown tag — desync, caller should close
    out.resize(n);
    if (read_exact(fd, out.data(), n) != 0) return -1;
    return static_cast<int>(tag);
}

// Blocking write-all. Returns 0 on success; -1 on error (errno set).
inline int write_all(int fd, const void* src, std::size_t n) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(src);
    std::size_t sent = 0;
    while (sent < n) {
        ssize_t r = ::send(fd, p + sent, n - sent, 0);
        if (r > 0) { sent += static_cast<std::size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

// Convenience: write a framed record built into a contiguous buffer that
// already contains the tag byte at byte 0.
inline int write_frame(int fd, std::span<const std::byte> buf) noexcept {
    return write_all(fd, buf.data(), buf.size());
}

// Self-pipe shutdown helper: returns (read_fd, write_fd) or (-1, -1).
struct SelfPipe {
    int rd = -1;
    int wr = -1;
    bool valid() const noexcept { return rd >= 0 && wr >= 0; }
    void close() noexcept {
        if (rd >= 0) { ::close(rd); rd = -1; }
        if (wr >= 0) { ::close(wr); wr = -1; }
    }
    void wake() const noexcept {
        if (wr >= 0) {
            const char b = 1;
            ssize_t r = ::write(wr, &b, 1);
            (void)r;
        }
    }
};

inline SelfPipe make_self_pipe() noexcept {
    int fds[2];
    if (::pipe(fds) < 0) return {};
    return {fds[0], fds[1]};
}

} // namespace gb::venue::sockio
