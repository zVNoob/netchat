// Command-line chat client.
// Usage: ./bin/chat_client [host] [port] [name]
//
// Ctrl-C exits at any time.
// Commands:
//   <text>          broadcast to the public room
//   /pm <name> <text>  send a private message
//   @<name> <text>    shorthand for /pm
//   /list           show currently connected users
//   /quit           exit

#include "protocol.hpp"

#include "net/net_client.hpp"
#include "net/net_stream.hpp"

#include <csignal>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t running = 1;
static void handle_signal(int) { running = 0; }

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? std::stoi(argv[2]) : 8080;
    const char* name = argc > 3 ? argv[3] : "user";
    std::signal(SIGINT, handle_signal);

    net::Client client(host, port);
    net::Stream stream(client.release(), true); // Stream now owns the fd

    std::map<std::string, int> user_list; // name -> id
    std::mutex list_mtx;
    int my_id = -1;
    bool got_ok = false;
    bool printed_connected = false;

    auto handle_server_message = [&](const protocol::ChatProtocol& msg) {
        if (auto ok = dynamic_cast<const protocol::ChatProtocolOK*>(&msg)) {
            my_id = ok->id;
            got_ok = true;
            if (!printed_connected) {
                std::cout << "Connected as " << name
                          << ". Commands: /pm <name> <text>, @<name> <text>, /list, /quit"
                          << std::endl;
                printed_connected = true;
            }
        } else if (auto r =
                       dynamic_cast<const protocol::ChatProtocolRecv*>(&msg)) {
            std::cout << "[" << r->source << "] " << r->msg << std::endl;
        } else if (auto l =
                       dynamic_cast<const protocol::ChatProtocolList*>(&msg)) {
            std::lock_guard<std::mutex> lock(list_mtx);
            user_list.clear();
            for (auto& [id, nm] : l->list) {
                user_list[nm] = id;
                std::cout << "* " << id << " " << nm << std::endl;
            }
        }
    };

    // Parse every complete message currently buffered in Stream. This must be
    // called even when poll() reports no new socket event, because a previous
    // recv() may have delivered several messages (e.g. OK + List + join).
    auto drain_server = [&]() {
        while (true) {
            auto msg = stream.try_read();
            if (!msg) break;
            handle_server_message(*msg);
        }
    };

    // ---- handshake: send Hello, wait for OK ------------------------------
    {
        protocol::ChatProtocolHello hello;
        hello.name = name;
        stream.queue(hello);
        if (stream.flush() < 0) {
            std::cerr << "failed to send hello" << std::endl;
            return 1;
        }

        while (running && !got_ok) {
            drain_server();
            if (got_ok) break;

            struct pollfd pfd{stream.fd(), POLLIN, 0};
            int pr = ::poll(&pfd, 1, 100);
            if (pr <= 0) continue;
            ssize_t n = stream.fill();
            if (n == 0) break;
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK ||
                    errno == EINTR)
                    continue;
                break;
            }
        }
        if (!got_ok) {
            std::cerr << "no OK from server" << std::endl;
            return 1;
        }
        // Drain any List/join messages that arrived in the same TCP read.
        drain_server();
    }

    // ---- main event loop: poll stdin + socket ----------------------------
    while (running) {
        // Always process complete messages already buffered before sleeping.
        drain_server();

        struct pollfd fds[2];
        fds[0].fd = STDIN_FILENO;
        fds[0].events = POLLIN;
        fds[1].fd = stream.fd();
        fds[1].events = POLLIN;

        int pr = ::poll(fds, 2, 100); // 100 ms so we can observe running
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        // ---- stdin: read a command line --------------------------------
        if (fds[0].revents & POLLIN) {
            std::string line;
            if (!std::getline(std::cin, line)) {
                running = 0;
                break;
            }

            int target = protocol::BROADCAST;
            std::string text = line;

            if (line == "/quit" || line == "/exit") {
                running = 0;
                break;
            }
            if (line == "/list") {
                std::lock_guard<std::mutex> lock(list_mtx);
                std::cout << "Users:";
                for (auto& [n, id] : user_list)
                    std::cout << " " << n << "(" << id << ")";
                std::cout << std::endl;
                continue;
            }

            if (line.rfind("/pm ", 0) == 0) {
                size_t sp = line.find(' ', 4);
                if (sp == std::string::npos) {
                    std::cout << "usage: /pm <name> <text>" << std::endl;
                    continue;
                }
                std::string tname = line.substr(4, sp - 4);
                text = line.substr(sp + 1);
                std::lock_guard<std::mutex> lock(list_mtx);
                auto it = user_list.find(tname);
                if (it == user_list.end()) {
                    std::cout << "unknown user: " << tname << std::endl;
                    continue;
                }
                target = it->second;
            } else if (line.rfind("@", 0) == 0) {
                size_t sp = line.find(' ', 1);
                if (sp != std::string::npos) {
                    std::string tname = line.substr(1, sp - 1);
                    text = line.substr(sp + 1);
                    std::lock_guard<std::mutex> lock(list_mtx);
                    auto it = user_list.find(tname);
                    if (it == user_list.end()) {
                        std::cout << "unknown user: " << tname << std::endl;
                        continue;
                    }
                    target = it->second;
                }
            }

            protocol::ChatProtocolSend s;
            s.target = target;
            s.msg = text;
            stream.queue(s);
            if (stream.flush() < 0) {
                std::cerr << "send failed" << std::endl;
                break;
            }
        }

        // ---- socket: read server messages ------------------------------
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = stream.fill();
            if (n == 0) break; // EOF / server gone
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK ||
                    errno == EINTR)
                    continue;
                break;
            }
            drain_server();
        }
    }

    std::cout << "Disconnected." << std::endl;
    return 0;
}
