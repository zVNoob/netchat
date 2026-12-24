// Load generator for the chat server.
// Simulates N clients each sending M broadcast messages and measures
// round-trip latency (send -> receive own broadcast echo).
//
// Usage: ./bin/load_gen [host] [port] [num_clients] [msgs_per_client] [server_pid]
//
// Example:
//   ./bin/select_server 8080 &   pid=$!
//   ./bin/load_gen 127.0.0.1 8080 200 10 $pid
//
// Connections are observed at any time with:  ss -tnp

#include "protocol.hpp"

#include "net/net_client.hpp"
#include "net/net_stream.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;

// ----- CPU sampling -------------------------------------------------------

struct CpuSample {
    long double total = 0;
    long double busy = 0;
};

static CpuSample read_system_cpu() {
    std::ifstream f("/proc/stat");
    std::string line;
    std::getline(f, line);
    std::istringstream iss(line);
    std::string label;
    iss >> label;
    long double u, n, s, i, w, irq, sr, st;
    iss >> u >> n >> s >> i >> w >> irq >> sr >> st;
    CpuSample c;
    c.total = u + n + s + i + w + irq + sr + st;
    c.busy = u + n + s + irq + sr + st;
    return c;
}

static CpuSample read_process_cpu(pid_t pid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    std::ifstream f(path);
    CpuSample c;
    if (!f) return c;
    std::string dummy;
    for (int i = 0; i < 13; ++i) f >> dummy;
    long double utime, stime;
    f >> utime >> stime;
    c.total = utime + stime;
    c.busy = utime + stime;
    return c;
}

// Wait up to 'timeout_ms' for the socket to become readable.
static bool wait_readable(int fd, int timeout_ms) {
    struct pollfd pfd{fd, POLLIN, 0};
    int pr = ::poll(&pfd, 1, timeout_ms);
    return pr > 0;
}

// ----- client worker ------------------------------------------------------

static std::mutex mtx;
static std::vector<double> latencies_us;
static std::atomic<int> connected{0};

static void _client_worker(int idx, const char* host, int port,
                           int msgs_per_client) {
    net::Client client(host, port);
    net::Stream stream(client.release(), true); // Stream now owns the fd

    // 10 s timeout so a stalled client cannot hang the generator.
    struct timeval tv{10, 0};
    ::setsockopt(stream.fd(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(stream.fd(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    int my_id = -1;
    bool got_ok = false;

    // Parse every complete message currently in Stream. If 'token' is set,
    // return true when this client's own Recv echo for that exact payload is
    // seen. Matching the payload (not just source == my_id) avoids confusing
    // the server's "... joined the chat" broadcast with a message echo.
    auto drain = [&](const std::string* token) -> bool {
        bool got_echo = false;
        while (true) {
            auto msg = stream.try_read();
            if (!msg) break;
            if (auto ok = dynamic_cast<protocol::ChatProtocolOK*>(msg.get())) {
                my_id = ok->id;
                got_ok = true;
            } else if (auto r =
                           dynamic_cast<protocol::ChatProtocolRecv*>(msg.get())) {
                if (token && r->source == my_id && r->msg == *token)
                    got_echo = true;
            }
        }
        return got_echo;
    };

    // Handshake: Hello -> OK (also fully drains List / join notifications).
    {
        protocol::ChatProtocolHello hello;
        hello.name = "load_" + std::to_string(idx);
        stream.queue(hello);
        if (stream.flush() < 0) return;

        while (!got_ok) {
            drain(nullptr);
            if (got_ok) break;
            if (!wait_readable(stream.fd(), 10000)) {
                std::cerr << "[load client " << idx
                          << "] handshake timeout" << std::endl;
                return;
            }
            ssize_t n = stream.fill();
            if (n == 0) {
                std::cerr << "[load client " << idx
                          << "] server closed during handshake" << std::endl;
                return;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                    continue;
                std::cerr << "[load client " << idx << "] handshake recv: "
                          << std::strerror(errno) << std::endl;
                return;
            }
        }
    }
    connected.fetch_add(1);

    for (int m = 0; m < msgs_per_client; ++m) {
        const std::string token =
            "load client " + std::to_string(idx) + " msg " + std::to_string(m);

        auto t_send = Clock::now();

        protocol::ChatProtocolSend s;
        s.target = protocol::BROADCAST;
        s.msg = token;
        stream.queue(s);
        if (stream.flush() < 0) break;

        // Wait for our own broadcast echo (broadcast includes sender).
        // Always drain already-buffered complete messages before polling, so
        // trailing messages from an earlier recv() can never stall this round.
        bool got_echo = drain(&token);
        while (!got_echo) {
            if (!wait_readable(stream.fd(), 10000)) {
                std::cerr << "[load client " << idx << "] echo timeout msg "
                          << m << std::endl;
                break;
            }
            ssize_t n = stream.fill();
            if (n == 0) {
                std::cerr << "[load client " << idx << "] server closed msg "
                          << m << std::endl;
                break;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                    continue;
                std::cerr << "[load client " << idx << "] recv: "
                          << std::strerror(errno) << std::endl;
                break;
            }
            got_echo = drain(&token);
        }
        if (!got_echo) break;

        auto t_recv = Clock::now();
        double us =
            std::chrono::duration<double, std::micro>(t_recv - t_send).count();
        {
            std::lock_guard<std::mutex> lock(mtx);
            latencies_us.push_back(us);
        }
    }
}

static void client_worker(int idx, const char* host, int port,
                          int msgs_per_client) {
    try {
        _client_worker(idx, host, port, msgs_per_client);
    } catch (const std::exception& e) {
        std::cerr << "[load client " << idx << "] " << e.what() << std::endl;
    }
}

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? std::stoi(argv[2]) : 8080;
    int num_clients = argc > 3 ? std::stoi(argv[3]) : 200;
    int msgs_per_client = argc > 4 ? std::stoi(argv[4]) : 10;
    pid_t server_pid = argc > 5 ? static_cast<pid_t>(std::stoi(argv[5])) : 0;

    const size_t expected =
        static_cast<size_t>(num_clients) * static_cast<size_t>(msgs_per_client);
    latencies_us.reserve(expected);

    auto t0 = Clock::now();
    CpuSample sys_start = read_system_cpu();
    CpuSample proc_start = server_pid ? read_process_cpu(server_pid)
                                      : CpuSample{0, 0};

    std::vector<std::thread> threads;
    threads.reserve(num_clients);
    try {
        for (int i = 0; i < num_clients; ++i)
            threads.emplace_back(client_worker, i, host, port, msgs_per_client);
    } catch (const std::exception& e) {
        std::cerr << "failed to start load threads: " << e.what() << std::endl;
        for (auto& t : threads) t.join();
        return 1;
    }
    for (auto& t : threads) t.join();

    auto t1 = Clock::now();
    CpuSample sys_end = read_system_cpu();
    CpuSample proc_end = server_pid ? read_process_cpu(server_pid)
                                    : CpuSample{0, 0};

    std::sort(latencies_us.begin(), latencies_us.end());
    double avg = 0.0;
    for (double v : latencies_us) avg += v;
    if (!latencies_us.empty()) avg /= latencies_us.size();

    auto percentile = [&](double p) -> double {
        if (latencies_us.empty()) return 0.0;
        double pos = p * static_cast<double>(latencies_us.size() - 1);
        size_t idx = static_cast<size_t>(pos + 0.5);
        if (idx >= latencies_us.size()) idx = latencies_us.size() - 1;
        return latencies_us[idx];
    };

    double wall = std::chrono::duration<double>(t1 - t0).count();
    long ticks = sysconf(_SC_CLK_TCK);

    std::cout << "=== Load Test ===" << std::endl;
    std::cout << "clients:          " << num_clients << std::endl;
    std::cout << "clients ready:    " << connected.load() << std::endl;
    std::cout << "msgs/client:      " << msgs_per_client << std::endl;
    std::cout << "completed rtt:    " << latencies_us.size() << " / "
              << expected << std::endl;
    if (!latencies_us.empty()) {
        std::cout << "latency us (min/avg/max): "
                  << latencies_us.front() << " / " << avg << " / "
                  << latencies_us.back() << std::endl;
        std::cout << "latency us (p50/p95/p99): "
                  << percentile(0.50) << " / " << percentile(0.95) << " / "
                  << percentile(0.99) << std::endl;
    }
    std::cout << "wall time s:      " << wall << std::endl;

    long double dt_sys = sys_end.total - sys_start.total;
    long double db_sys = sys_end.busy - sys_start.busy;
    std::cout << "system CPU %:     "
              << (dt_sys > 0 ? (db_sys / dt_sys) * 100.0L : 0.0L) << std::endl;

    if (server_pid && ticks > 0) {
        long double dp = proc_end.busy - proc_start.busy;
        std::cout << "server CPU %:     "
                  << (wall > 0 ? (dp / static_cast<long double>(ticks)) / wall *
                                      100.0L
                               : 0.0L)
                  << std::endl;
    }

    return 0;
}
