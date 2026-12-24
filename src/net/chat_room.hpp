#pragma once

// chat_room depends on the socket layer (net_server / net_client, which manage
// raw fds) rather than on net_stream (a char-dev-like fd byte pipe).  It owns
// the chat-room *routing logic* (ids, names, fan-out targets) and returns
// serialized packets plus target fds; the server writes those bytes with Stream.
#include "protocol.hpp"

#include "net/net_server.hpp"
#include "net/net_client.hpp"

#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace net {

class ChatRoom {
    mutable std::mutex mtx_;
    int next_id_ = 1;

    // A connected chat-room participant (distinct from net::Client, which is
    // the connected socket wrapper).
    struct Peer {
        int id = 0;
        std::string name;
        int fd = -1;
    };

    std::map<int, Peer> by_id_;   // id   -> peer
    std::map<int, int> fd_to_id_; // fd   -> id

public:
    // Register a client fd with a name; returns the assigned id.
    int join(int fd, std::string name);

    // Remove a participant by fd or by id.
    void leave_fd(int fd);
    void leave_id(int id);

    int id_of_fd(int fd) const;
    std::string name_of(int id) const;

    // Snapshot of (id, name) for every connected client.
    std::vector<std::pair<int, std::string>> list() const;

    // Serialize a List packet and return {packet, target_fds} for every
    // connected client, all from one consistent snapshot of the room.
    std::pair<std::string, std::vector<int>> roster() const;

    // Serialize a broadcast Recv packet.  Returns {packet, target_fds}
    // where target_fds includes every connected client (source included, so a
    // client sees its own broadcast echoed back).
    std::pair<std::string, std::vector<int>> broadcast(int source_id,
                                                       std::string_view msg);

    // Serialize a private Recv packet.  Returns {target_fd, packet}, or
    // {-1, ""} when the target id is unknown.
    std::pair<int, std::string> private_msg(int source_id, int target_id,
                                            std::string_view msg);
};

inline int ChatRoom::join(int fd, std::string name) {
    std::lock_guard<std::mutex> lock(mtx_);
    int id = next_id_++;
    by_id_[id] = {id, std::move(name), fd};
    fd_to_id_[fd] = id;
    return id;
}

inline void ChatRoom::leave_fd(int fd) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto fit = fd_to_id_.find(fd);
    if (fit == fd_to_id_.end()) return;
    by_id_.erase(fit->second);
    fd_to_id_.erase(fit);
}

inline void ChatRoom::leave_id(int id) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = by_id_.find(id);
    if (it == by_id_.end()) return;
    fd_to_id_.erase(it->second.fd);
    by_id_.erase(it);
}

inline int ChatRoom::id_of_fd(int fd) const {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = fd_to_id_.find(fd);
    return it == fd_to_id_.end() ? -1 : it->second;
}

inline std::string ChatRoom::name_of(int id) const {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = by_id_.find(id);
    return it == by_id_.end() ? std::string{} : it->second.name;
}

inline std::vector<std::pair<int, std::string>> ChatRoom::list() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<std::pair<int, std::string>> out;
    out.reserve(by_id_.size());
    for (const auto& [id, c] : by_id_) out.emplace_back(id, c.name);
    return out;
}

inline std::pair<std::string, std::vector<int>> ChatRoom::roster() const {
    protocol::ChatProtocolList out;
    std::vector<int> targets;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        out.list.reserve(by_id_.size());
        targets.reserve(by_id_.size());
        for (const auto& [id, c] : by_id_) {
            out.list.emplace_back(id, c.name);
            targets.push_back(c.fd);
        }
    }
    return {out.packet(), std::move(targets)};
}

inline std::pair<std::string, std::vector<int>> ChatRoom::broadcast(
    int source_id, std::string_view msg) {
    protocol::ChatProtocolRecv out;
    out.source = source_id;
    out.msg = msg;
    std::string packet = out.packet();
    std::vector<int> targets;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        for (const auto& [id, c] : by_id_) targets.push_back(c.fd);
    }
    return {packet, targets};
}

inline std::pair<int, std::string> ChatRoom::private_msg(
    int source_id, int target_id, std::string_view msg) {
    int target_fd = -1;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        auto it = by_id_.find(target_id);
        if (it != by_id_.end()) target_fd = it->second.fd;
    }
    if (target_fd < 0) return {-1, ""};
    protocol::ChatProtocolRecv out;
    out.source = source_id;
    out.msg = msg;
    return {target_fd, out.packet()};
}

} // namespace net
