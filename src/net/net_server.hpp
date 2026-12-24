#pragma once 

#include <stdexcept>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>

namespace net {
// Server-side listening socket.  Manages the raw listen fd and hands out
// accepted client fds.  Socket-interaction layer; byte movement is done
// through net::Stream.
class Server {
	int server_fd = -1;
public:
	Server(int port) {
		server_fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (server_fd == -1) throw std::runtime_error("Socket failed");

		int opt = 1;
		if (::setsockopt(
			server_fd, 
			SOL_SOCKET, 
			SO_REUSEADDR | SO_REUSEPORT, 
			&opt, 
			sizeof(opt)) < 0) {
			::close(server_fd);
			throw std::runtime_error("setsockopt failed");
		}
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = INADDR_ANY;
		address.sin_port = htons(port);

		if (bind(server_fd, 
			(struct sockaddr*)&address, 
			sizeof(address)) < 0) {
			::close(server_fd);
			throw std::runtime_error("bind failed");
		}

		if (listen(server_fd, 1024) < 0) {
			::close(server_fd);
			throw std::runtime_error("listen failed");
		}
	}
	~Server() { if (server_fd >= 0) ::close(server_fd); }
	int fd() { return server_fd; }

	// Accept one client connection.  Returns the new client fd, or -1 if none
	// is immediately available (EAGAIN/EWOULDBLOCK) or on error.
	int accept_client() const {
		int cfd = ::accept(server_fd, nullptr, nullptr);
		if (cfd >= 0) {
			// Chat packets are small; disable Nagle to avoid 40 ms
			// delayed-ACK stalls when multiple packets are sent in a row.
			int one = 1;
			::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		}
		return cfd;
	}
};
}