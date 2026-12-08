#pragma once

#include <array>
#include <bit>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace protocol {

template <std::integral T> struct __attribute__((packed)) le_val {
  uint8_t bytes[sizeof(T)]{};

  constexpr le_val() = default;
  constexpr le_val(T val) noexcept {
    using U = std::make_unsigned_t<T>;
    U uval = static_cast<U>(val);
    for (size_t i = 0; i < sizeof(T); ++i) {
      bytes[i] = static_cast<uint8_t>((uval >> (i * 8)) & 0xFF);
    }
  }

  // Deserialize little-endian bytes back into T.
  constexpr operator T() const noexcept {
    using U = std::make_unsigned_t<T>;
    U uval = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      uval |= static_cast<U>(bytes[i]) << (i * 8);
    }
    return static_cast<T>(uval);
  }
};

constexpr int32_t BROADCAST = -1;

enum class MessageType : uint16_t {
  Hello = 0,
  OK    = 1,
  List  = 2,
  Send  = 3,
  Recv  = 4
};

class ChatProtocol {
public:
  virtual ~ChatProtocol() = default;
  virtual std::string packet() const = 0;

  // Add this struct and update `parse` inside `class ChatProtocol`:
  struct ParseResult {
    std::unique_ptr<ChatProtocol> msg; // Non-null on success
    size_t bytes_consumed = 0;         // Bytes to erase from front of buffer on success
    size_t bytes_needed = 0;           // Additional bytes needed if msg == nullptr (0 = invalid/corrupt packet)
  };

static ParseResult parse(std::string_view buffer);

protected:
  template <std::integral T>
  static void append_val(std::string& out, T val) {
    auto arr = std::bit_cast<std::array<uint8_t, sizeof(T)>>(le_val<T>(val));
    out.insert(out.end(), arr.begin(), arr.end());
  }

  static void append_str(std::string& out, std::string_view str) {
    append_val<uint32_t>(out, static_cast<uint32_t>(str.size()));
    out.insert(out.end(), str.begin(), str.end());
  }

  template <std::integral T>
  static bool read_val(std::string_view& view, T& out) {
    if (view.size() < sizeof(T)) return false;
    le_val<T> raw;
    std::memcpy(raw.bytes, view.data(), sizeof(T));
    out = static_cast<T>(raw);
    view.remove_prefix(sizeof(T));
    return true;
  }

  static bool read_str(std::string_view& view, std::string& out) {
    uint32_t len = 0;
    if (!read_val(view, len)) return false;
    if (view.size() < len) return false;
    out.assign(view.data(), len);
    view.remove_prefix(len);
    return true;
  }
};

class ChatProtocolHello : public ChatProtocol {
public:
  std::string name;

  std::string packet() const override {
    std::string output;
    append_val(output, static_cast<uint16_t>(MessageType::Hello));
    append_str(output, name);
    return output;
  }
};

class ChatProtocolOK : public ChatProtocol {
public:
  int32_t id = 0;

  std::string packet() const override {
    std::string output;
    append_val(output, static_cast<uint16_t>(MessageType::OK));
    append_val(output, id);
    return output;
  }
};

class ChatProtocolList : public ChatProtocol {
public:
  std::vector<std::pair<int32_t, std::string>> list;

  std::string packet() const override {
    std::string output;
    append_val(output, static_cast<uint16_t>(MessageType::List));
    append_val<uint32_t>(output, static_cast<uint32_t>(list.size()));
    for (const auto& [id, name] : list) {
      append_val(output, id);
      append_str(output, name);
    }
    return output;
  }
};

class ChatProtocolSend : public ChatProtocol {
public:
  int32_t target = BROADCAST;
  std::string msg;

  std::string packet() const override {
    std::string output;
    append_val(output, static_cast<uint16_t>(MessageType::Send));
    append_val(output, target);
    append_str(output, msg);
    return output;
  }
};

class ChatProtocolRecv : public ChatProtocol {
public: // Note: added `public:` here (was private in the snippet)
  int32_t source = 0;
  std::string msg;

  std::string packet() const override {
    std::string output;
    append_val(output, static_cast<uint16_t>(MessageType::Recv));
    append_val(output, source);
    append_str(output, msg);
    return output;
  }
};

inline ChatProtocol::ParseResult ChatProtocol::parse(std::string_view buffer) {
  std::string_view cursor = buffer;

  // Helper to return how many MORE bytes are needed from the socket
  auto need_more = [&](size_t required_for_next_step) -> ParseResult {
    size_t missing = required_for_next_step - cursor.size();
    return {nullptr, 0, missing};
  };

  uint16_t raw_type = 0;
  if (cursor.size() < sizeof(uint16_t)) {
    return need_more(sizeof(uint16_t));
  }
  read_val(cursor, raw_type);

  switch (static_cast<MessageType>(raw_type)) {
    case MessageType::Hello: {
      uint32_t len = 0;
      if (cursor.size() < sizeof(uint32_t)) return need_more(sizeof(uint32_t));
      read_val(cursor, len);

      if (cursor.size() < len) return need_more(len);

      auto msg = std::make_unique<ChatProtocolHello>();
      msg->name.assign(cursor.data(), len);
      cursor.remove_prefix(len);
      return {std::move(msg), buffer.size() - cursor.size(), 0};
    }

    case MessageType::OK: {
      if (cursor.size() < sizeof(int32_t)) return need_more(sizeof(int32_t));

      auto msg = std::make_unique<ChatProtocolOK>();
      read_val(cursor, msg->id);
      return {std::move(msg), buffer.size() - cursor.size(), 0};
    }

    case MessageType::List: {
      uint32_t count = 0;
      if (cursor.size() < sizeof(uint32_t)) return need_more(sizeof(uint32_t));
      read_val(cursor, count);

      auto msg = std::make_unique<ChatProtocolList>();
      msg->list.reserve(count);

      for (uint32_t i = 0; i < count; ++i) {
        // Need at least id (4 bytes) + name_len (4 bytes) for this entry
        if (cursor.size() < sizeof(int32_t) + sizeof(uint32_t)) {
          return need_more(sizeof(int32_t) + sizeof(uint32_t));
        }
        int32_t id = 0;
        uint32_t len = 0;
        read_val(cursor, id);
        read_val(cursor, len);

        if (cursor.size() < len) return need_more(len);

        std::string name(cursor.data(), len);
        cursor.remove_prefix(len);
        msg->list.emplace_back(id, std::move(name));
      }
      return {std::move(msg), buffer.size() - cursor.size(), 0};
    }

    case MessageType::Send: {
      // Need target (4 bytes) + msg_len (4 bytes)
      if (cursor.size() < sizeof(int32_t) + sizeof(uint32_t)) {
        return need_more(sizeof(int32_t) + sizeof(uint32_t));
      }
      int32_t target = 0;
      uint32_t len = 0;
      read_val(cursor, target);
      read_val(cursor, len);

      if (cursor.size() < len) return need_more(len);

      auto msg = std::make_unique<ChatProtocolSend>();
      msg->target = target;
      msg->msg.assign(cursor.data(), len);
      cursor.remove_prefix(len);
      return {std::move(msg), buffer.size() - cursor.size(), 0};
    }

    case MessageType::Recv: {
      // Need source (4 bytes) + msg_len (4 bytes)
      if (cursor.size() < sizeof(int32_t) + sizeof(uint32_t)) {
        return need_more(sizeof(int32_t) + sizeof(uint32_t));
      }
      int32_t source = 0;
      uint32_t len = 0;
      read_val(cursor, source);
      read_val(cursor, len);

      if (cursor.size() < len) return need_more(len);

      auto msg = std::make_unique<ChatProtocolRecv>();
      msg->source = source;
      msg->msg.assign(cursor.data(), len);
      cursor.remove_prefix(len);
      return {std::move(msg), buffer.size() - cursor.size(), 0};
    }

    default:
      // Unknown message type: msg is nullptr and bytes_needed is 0 (error state)
      return {nullptr, 0, 0};
  }
}


} // namespace protocol
