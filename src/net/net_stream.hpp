#pragma once

// net::Stream wraps a raw socket fd and holds the parsing buffer.
//
// fill()     – read available bytes from the socket into in_buf.
// try_read() – parse one complete framed protocol::ChatProtocol from in_buf
//              (incremental, handles split packets via protocol::parse).
// queue()    – serialize + append a message to out_buf (thread-safe).
// flush()    – drain out_buf to the socket (owner thread).
//
// chat_room.hpp does NOT depend on net_stream; it owns routing and returns
// (packet, target_fd) pairs.  The server/client write those bytes through
// Stream, which is why Stream lives here with the buffer + parse logic.
#include "protocol.hpp"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace net {

class Stream {
    int fd_;
    std::string in_buf;   // unparsed bytes read from the socket
    std::string out_buf;  // serialized bytes waiting to be written
    mutable std::mutex out_mtx_;  // mutable so const has_pending() can lock

public:
    explicit Stream(int fd, bool blocking = true) : fd_(fd) {
        if (fd_ < 0) throw std::runtime_error("Stream: invalid fd");
        if (!blocking) {
            int flags = ::fcntl(fd_, F_GETFL, 0);
            if (flags == -1) throw std::runtime_error("fcntl F_GETFL failed");
            if (::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) == -1)
                throw std::runtime_error("fcntl F_SETFL failed");
        }
        in_buf.reserve(8192);
        out_buf.reserve(8192);
    }

    ~Stream() { if (fd_ >= 0) ::close(fd_); }

    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    Stream(Stream&& o) noexcept
        : fd_(o.fd_), in_buf(std::move(o.in_buf)), out_buf(std::move(o.out_buf)) {
        o.fd_ = -1;
    }
    Stream& operator=(Stream&& o) noexcept {
        if (this != &o) {
            if (fd_ >= 0) ::close(fd_);
            fd_ = o.fd_;
            in_buf = std::move(o.in_buf);
            out_buf = std::move(o.out_buf);
            o.fd_ = -1;
        }
        return *this;
    }

    int fd() const { return fd_; }

    // Read available bytes from the socket into in_buf.
    // >0 bytes read, 0 on EOF, -1 on error/EAGAIN (try later).
    ssize_t fill() {
        char tmp[8192];
        for (;;) {
            ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
            if (n > 0) {
                in_buf.append(tmp, static_cast<size_t>(n));
                return n;
            }
            if (n == 0) return 0;                 // EOF
            if (errno == EINTR) continue;          // retry
            if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
            return -1;                             // real error
        }
    }

    // Try to parse one complete framed message from in_buf.
    // Returns nullptr when no complete message is buffered yet.
    // On success erases the consumed bytes from in_buf.
    std::unique_ptr<protocol::ChatProtocol> try_read() {
        auto result = protocol::ChatProtocol::parse(in_buf);
        if (result.msg) {
            in_buf.erase(0, result.bytes_consumed);
            return std::move(result.msg);
        }
        return nullptr;
    }

    // Serialize + append a message to the outbound buffer (thread-safe).
    void queue(const protocol::ChatProtocol& msg) {
        std::string packet = msg.packet();
        queue_raw(packet);
    }

    // Append an already-serialized packet to the outbound buffer (thread-safe).
    void queue_raw(const std::string& packet) {
        std::lock_guard<std::mutex> lock(out_mtx_);
        out_buf.append(packet);
    }

    // Flush outbound buffer to the socket (owner thread).
    // Returns bytes written, 0 if nothing to send or the socket would block
    // (EAGAIN), and -1 on a real error. A non-blocking socket may leave bytes
    // pending when this returns >= 0; check has_pending() and wait for POLLOUT.
    ssize_t flush() {
        std::lock_guard<std::mutex> lock(out_mtx_);
        if (out_buf.empty()) return 0;
        ssize_t total = 0;
        while (!out_buf.empty()) {
            ssize_t n = ::send(fd_, out_buf.data(), out_buf.size(),
                               MSG_NOSIGNAL);
            if (n > 0) {
                out_buf.erase(0, static_cast<size_t>(n));
                total += n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            return -1; // includes send() == 0 and real socket errors
        }
        return total;
    }

    bool has_pending() const {
        std::lock_guard<std::mutex> lock(out_mtx_);
        return !out_buf.empty();
    }
};

} // namespace net
