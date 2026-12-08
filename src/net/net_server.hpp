#pragma once 

#include <stdexcept>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include "net_stream.hpp"

namespace net {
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
			close(server_fd);
			throw std::runtime_error("bind failed");
		}

		if (listen(server_fd, 10) < 0) {
			close(server_fd);
			throw std::runtime_error("listen failed");
		}
	}
	int fd() {return server_fd;}

};
}
