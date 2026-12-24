// Select-based TCP chat server.
// Single-threaded event loop using select(); non-blocking sockets.
// Usage: ./bin/select_server [port]

#include "protocol.hpp"

#include "net/net_server.hpp"
#include "net/net_stream.hpp"
#include "net/chat_room.hpp"

#include <csignal>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unordered_map>
#include <unistd.h>

static net::ChatRoom room;
static volatile sig_atomic_t running = 1;

static void handle_signal(int) { running = 0; }

int main(int argc, char** argv) {
    int port = (argc > 1) ? std::stoi(argv[1]) : 8081;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    try {
        net::Server server(port);
        int lfd = server.fd();
        if (lfd >= FD_SETSIZE)
            throw std::runtime_error("listening fd exceeds FD_SETSIZE");

        int flags = ::fcntl(lfd, F_GETFL, 0);
        ::fcntl(lfd, F_SETFL, flags | O_NONBLOCK);

        std::unordered_map<int, net::Stream> streams; // fd -> Stream (holds in_buf)
        std::unordered_map<int, int> fd_to_id;        // fd -> client id

        auto append_out = [&](int fd, std::string_view packet) {
            auto it = streams.find(fd);
            if (it != streams.end()) it->second.queue_raw(std::string(packet));
        };

        auto flush_out = [&](int fd) -> bool {
            auto it = streams.find(fd);
            if (it == streams.end()) return true;
            return it->second.flush() >= 0;
        };

        auto drop_client = [&](int fd) {
            auto pit = fd_to_id.find(fd);
            if (pit != fd_to_id.end()) {
                int id = pit->second;
                if (id >= 0) {
                    std::string name = room.name_of(id);
                    room.leave_id(id);
                    auto [packet, targets] =
                        room.broadcast(id, name + " left the chat");
                    for (int tfd : targets) append_out(tfd, packet);
                    auto [roster, rtargets] = room.roster();
                    for (int tfd : rtargets) append_out(tfd, roster);
                }
                fd_to_id.erase(pit);
            }
            // NOTE: streams.erase(fd) is done by the caller via the iterator,
            // so we do NOT erase here (avoids double-erase / iterator invalidation).
        };

        std::cout << "[select_server] listening on port " << port << std::endl;

        while (running) {
            fd_set readfds, writefds, exceptfds;
            FD_ZERO(&readfds);
            FD_ZERO(&writefds);
            FD_ZERO(&exceptfds);

            int max_fd = lfd;
            FD_SET(lfd, &readfds);
            FD_SET(lfd, &exceptfds);

            for (auto& [fd, stream] : streams) {
                FD_SET(fd, &readfds);
                FD_SET(fd, &exceptfds);
                if (stream.has_pending()) FD_SET(fd, &writefds);
                if (fd > max_fd) max_fd = fd;
            }

            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 1000; // 1 ms — drain accept backlog promptly

            int n = ::select(max_fd + 1, &readfds, &writefds, &exceptfds,
                             &timeout);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }

            // ---- listen socket: accept all pending connections -----------
            if (FD_ISSET(lfd, &readfds)) {
                while (running) {
                    int cfd = server.accept_client();
                    if (cfd < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (cfd >= FD_SETSIZE) {
                        // select() cannot monitor fds >= FD_SETSIZE.
                        ::close(cfd);
                        continue;
                    }
                    int cf = ::fcntl(cfd, F_GETFL, 0);
                    ::fcntl(cfd, F_SETFL, cf | O_NONBLOCK);
                    streams.emplace(cfd, net::Stream(cfd, false));
                    fd_to_id[cfd] = -1;
                }
            }

            // ---- client sockets ------------------------------------------
            for (auto it = streams.begin(); it != streams.end();) {
                int fd = it->first;
                net::Stream& stream = it->second;
                bool remove = false;

                if (FD_ISSET(fd, &exceptfds)) {
                    remove = true;
                } else if (FD_ISSET(fd, &readfds)) {
                    while (running) {
                        ssize_t nr = stream.fill();
                        if (nr == 0) { remove = true; break; }  // EOF
                        if (nr < 0) {
                            if (errno != EAGAIN && errno != EWOULDBLOCK)
                                remove = true;
                            break;
                        }

                        while (true) {
                            auto msg = stream.try_read();
                            if (!msg) break;

                            int id = fd_to_id[fd];

                            if (auto h =
                                    dynamic_cast<protocol::ChatProtocolHello*>(
                                        msg.get())) {
                                id = room.join(fd, h->name);
                                fd_to_id[fd] = id;

                                protocol::ChatProtocolOK ok;
                                ok.id = id;
                                append_out(fd, ok.packet());

                                // Push the updated roster to everyone so
                                // existing clients can private-message new users.
                                auto [roster, rtargets] = room.roster();
                                for (int tfd : rtargets)
                                    append_out(tfd, roster);

                                auto [packet, targets] =
                                    room.broadcast(id, h->name + " joined the chat");
                                for (int tfd : targets)
                                    append_out(tfd, packet);

                            } else if (auto s =
                                           dynamic_cast<
                                               protocol::ChatProtocolSend*>(
                                               msg.get())) {
                                if (s->target == protocol::BROADCAST) {
                                    auto [packet, targets] =
                                        room.broadcast(id, s->msg);
                                    for (int tfd : targets)
                                        append_out(tfd, packet);
                                } else {
                                    auto [tfd, packet] =
                                        room.private_msg(id, s->target, s->msg);
                                    if (tfd >= 0) append_out(tfd, packet);
                                }
                            }
                        }
                    }
                }

                if (remove) {
                    drop_client(fd);
                    it = streams.erase(it);
                    continue;
                }

                if (FD_ISSET(fd, &writefds)) {
                    if (!flush_out(fd)) {
                        drop_client(fd);
                        it = streams.erase(it);
                        continue;
                    }
                }

                ++it;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "server error: " << e.what() << std::endl;
        return 1;
    }
    std::cout << "[select_server] shutting down" << std::endl;
    return 0;
}
