#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>

namespace net {
// Client-side connected socket.  Manages the raw connected fd.  Socket
// interaction layer; byte movement is done through net::Stream.
class Client {
	int fd_ = -1;
public:
	Client(const std::string& host, int port) {
		fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
		if (fd_ == -1)
			throw std::runtime_error(std::string("Socket failed: ") +
			                         std::strerror(errno));

		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(static_cast<uint16_t>(port));
		if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) <= 0) {
			::close(fd_);
			throw std::runtime_error("Invalid address");
		}
		if (::connect(fd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
			int e = errno;
			::close(fd_);
			fd_ = -1;
			throw std::runtime_error(std::string("Connect failed: ") +
			                         std::strerror(e));
		}
		int one = 1;
		::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	}
	~Client() { if (fd_ >= 0) ::close(fd_); }

	Client(const Client&) = delete;
	Client& operator=(const Client&) = delete;
	Client(Client&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
	Client& operator=(Client&& o) noexcept {
		if (this != &o) {
			if (fd_ >= 0) ::close(fd_);
			fd_ = o.fd_;
			o.fd_ = -1;
		}
		return *this;
	}

	int fd() const { return fd_; }
	bool connected() const { return fd_ >= 0; }

	// Transfer fd ownership to the caller (e.g. to net::Stream) so the fd is
	// not closed twice. After this, Client no longer owns or closes it.
	int release() {
		int fd = fd_;
		fd_ = -1;
		return fd;
	}
};

}