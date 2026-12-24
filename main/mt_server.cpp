// Multi-threaded TCP chat server.
// One thread per client; non-blocking sockets; shared ChatRoom (mutex-protected).
// Each client has a wake eventfd so broadcasts queued by other threads flush
// immediately instead of waiting for a polling timeout.
// Usage: ./bin/mt_server [port]

#include "protocol.hpp"

#include "net/net_server.hpp"
#include "net/net_stream.hpp"
#include "net/chat_room.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

static net::ChatRoom room;
static volatile sig_atomic_t running = 1;

static void handle_signal(int) { running = 0; }

// One connected client: socket stream + wake eventfd. Shared between the
// owner thread and broadcasters so the wake fd cannot be closed while another
// thread is still queuing a packet to it.
struct Conn {
    net::Stream stream;
    int wake_fd = -1;

    Conn(int cfd, int wfd) : stream(cfd, false), wake_fd(wfd) {}
    ~Conn() {
        if (wake_fd >= 0) ::close(wake_fd);
    }
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
};

static std::mutex conns_mtx;
static std::unordered_map<int, std::shared_ptr<Conn>> conns;

// Serializes join/leave roster broadcasts so clients see them in a consistent
// order when several clients connect or disconnect at once.
static std::mutex membership_mtx;

static std::shared_ptr<Conn> find_conn(int fd) {
    std::lock_guard<std::mutex> lock(conns_mtx);
    auto it = conns.find(fd);
    return it == conns.end() ? nullptr : it->second;
}

static void append_out(int fd, std::string_view packet) {
    auto conn = find_conn(fd);
    if (!conn) return;
    conn->stream.queue_raw(std::string(packet));
    uint64_t one = 1;
    while (::write(conn->wake_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    // EAGAIN on eventfd means its counter is saturated: the owner is already
    // marked readable, so ignoring it is safe.
}

static void drain_wake(int wake_fd) {
    uint64_t value = 0;
    while (::read(wake_fd, &value, sizeof(value)) > 0) {}
}

static bool flush_conn(Conn& conn) {
    // Stream::flush() returns 0 on EAGAIN; has_pending() keeps POLLOUT armed.
    return conn.stream.flush() >= 0;
}

static void client_thread(int cfd, std::shared_ptr<Conn> conn,
                          std::shared_ptr<std::atomic<bool>> done) {
    struct DoneGuard {
        std::atomic<bool>* flag;
        ~DoneGuard() { flag->store(true, std::memory_order_release); }
    } guard{done.get()};

    int my_id = -1;
    std::string my_name;

    try {
        bool alive = true;
        while (running && alive) {
            short events = POLLIN;
            if (conn->stream.has_pending()) events |= POLLOUT;

            struct pollfd pfds[2]{};
            pfds[0].fd = cfd;
            pfds[0].events = events;
            pfds[1].fd = conn->wake_fd;
            pfds[1].events = POLLIN;

            int pr = ::poll(pfds, 2, 100); // timeout only bounds shutdown delay
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) continue;

            if (pfds[1].revents & POLLIN) drain_wake(conn->wake_fd);
            if (pfds[0].revents & (POLLERR | POLLNVAL)) {
                alive = false;
                break;
            }

            if (pfds[0].revents & POLLIN) {
                while (alive) {
                    ssize_t n = conn->stream.fill();
                    if (n == 0) { // EOF
                        alive = false;
                        break;
                    }
                    if (n < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        alive = false;
                        break;
                    }

                    while (alive) {
                        auto msg = conn->stream.try_read();
                        if (!msg) break;

                        if (auto h = dynamic_cast<
                                protocol::ChatProtocolHello*>(msg.get())) {
                            std::lock_guard<std::mutex> ml(membership_mtx);
                            my_id = room.join(cfd, h->name);
                            my_name = h->name;

                            protocol::ChatProtocolOK ok;
                            ok.id = my_id;
                            append_out(cfd, ok.packet());

                            // Push the updated roster to every client so old
                            // clients can private-message newly joined users.
                            auto [roster, rtargets] = room.roster();
                            for (int tfd : rtargets) append_out(tfd, roster);

                            auto [packet, targets] = room.broadcast(
                                my_id, my_name + " joined the chat");
                            for (int tfd : targets) append_out(tfd, packet);

                        } else if (auto s = dynamic_cast<
                                       protocol::ChatProtocolSend*>(
                                       msg.get())) {
                            if (s->target == protocol::BROADCAST) {
                                auto [packet, targets] =
                                    room.broadcast(my_id, s->msg);
                                for (int tfd : targets)
                                    append_out(tfd, packet);
                            } else {
                                auto [tfd, packet] =
                                    room.private_msg(my_id, s->target, s->msg);
                                if (tfd >= 0) append_out(tfd, packet);
                            }
                        }
                    }
                }
            }

            if (!alive) break;
            if (!flush_conn(*conn)) {
                alive = false;
                break;
            }
            if (pfds[0].revents & (POLLHUP | POLLERR)) {
                alive = false;
                break;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[client_thread cfd=" << cfd << "] exception: "
                  << e.what() << std::endl;
    }

    // Stop new deliveries before leaving the room.
    {
        std::lock_guard<std::mutex> lock(conns_mtx);
        conns.erase(cfd);
    }
    if (my_id >= 0) {
        std::lock_guard<std::mutex> ml(membership_mtx);
        room.leave_id(my_id);
        auto [packet, targets] =
            room.broadcast(my_id, my_name + " left the chat");
        for (int tfd : targets) append_out(tfd, packet);
        auto [roster, rtargets] = room.roster();
        for (int tfd : rtargets) append_out(tfd, roster);
    }
    // conn (and therefore cfd + wake_fd) is released when this thread exits,
    // after all borrowed shared_ptrs are gone.
}

struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
};

static void reap_workers(std::list<Worker>& workers) {
    for (auto it = workers.begin(); it != workers.end();) {
        if (it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) it->thread.join();
            it = workers.erase(it);
        } else {
            ++it;
        }
    }
}

int main(int argc, char** argv) {
    int port = (argc > 1) ? std::stoi(argv[1]) : 8080;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    std::list<Worker> workers;
    int exit_code = 0;

    try {
        net::Server server(port);
        int lfd = server.fd();

        int flags = ::fcntl(lfd, F_GETFL, 0);
        if (flags == -1 || ::fcntl(lfd, F_SETFL, flags | O_NONBLOCK) == -1)
            throw std::runtime_error("cannot set listening socket nonblocking");

        std::cout << "[mt_server] listening on port " << port << std::endl;

        while (running) {
            struct pollfd pfd{};
            pfd.fd = lfd;
            pfd.events = POLLIN;
            int pr = ::poll(&pfd, 1, 100); // 100 ms bound for SIGINT shutdown
            if (pr < 0) {
                if (errno == EINTR) continue;
                std::cerr << "poll failed: " << std::strerror(errno)
                          << std::endl;
                exit_code = 1;
                running = 0;
                break;
            }
            if (pr > 0 && (pfd.revents & POLLIN)) {
                while (running) {
                    int cfd = server.accept_client();
                    if (cfd < 0) {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        std::cerr << "accept failed: " << std::strerror(errno)
                                  << std::endl;
                        exit_code = 1;
                        running = 0;
                        break;
                    }

                    int wfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                    if (wfd < 0) {
                        std::cerr << "eventfd failed: "
                                  << std::strerror(errno) << std::endl;
                        ::close(cfd);
                        continue;
                    }

                    std::shared_ptr<Conn> conn;
                    try {
                        conn = std::make_shared<Conn>(cfd, wfd);
                    } catch (const std::exception& e) {
                        std::cerr << "connection setup failed: " << e.what()
                                  << std::endl;
                        ::close(cfd);
                        ::close(wfd);
                        continue;
                    }

                    {
                        std::lock_guard<std::mutex> lock(conns_mtx);
                        conns[cfd] = conn;
                    }
                    auto done = std::make_shared<std::atomic<bool>>(false);

                    workers.emplace_back();
                    try {
                        workers.back().done = done;
                        workers.back().thread = std::thread(
                            client_thread, cfd, conn, done);
                    } catch (const std::exception& e) {
                        workers.pop_back();
                        {
                            std::lock_guard<std::mutex> lock(conns_mtx);
                            conns.erase(cfd);
                        }
                        conn.reset(); // closes cfd + wfd
                        std::cerr << "thread creation failed: " << e.what()
                                  << std::endl;
                        continue;
                    }
                }
            }
            reap_workers(workers);
        }
    } catch (const std::exception& e) {
        std::cerr << "server error: " << e.what() << std::endl;
        exit_code = 1;
        running = 0;
    }

    // Wait for all client threads (each poll() wakes at least every 100 ms).
    for (auto& w : workers) {
        if (w.thread.joinable()) w.thread.join();
    }
    if (exit_code == 0)
        std::cout << "[mt_server] shutting down" << std::endl;
    return exit_code;
}
