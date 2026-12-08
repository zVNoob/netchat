#pragma once

#include "protocol.hpp"

#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace net {
class Stream {
	int fd;
	std::string buffer;
	uint32_t expected_read;
public:
	Stream(int fd, bool blocking = true) {
		this->fd = fd;
		if (!blocking) {
			int flags = fcntl(fd, F_GETFL, 0);
			if (flags == -1) std::runtime_error("fcntl F_GETFL");
			if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)
				throw std::runtime_error("fcntl F_SETFL");
		}
		buffer.reserve(8192);
	}
	std::unique_ptr<protocol::ChatProtocol> try_read() {
	}

};
} 
