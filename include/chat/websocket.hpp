#pragma once

#include "chat/types.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace chat::ws {

inline constexpr std::size_t kMaxWsPayloadBytes = 65536;

enum class Opcode : std::uint8_t {
    Continuation = 0x0,
    Text = 0x1,
    Binary = 0x2,
    Close = 0x8,
    Ping = 0x9,
    Pong = 0xA,
};

struct WsFrame {
    Opcode opcode = Opcode::Text;
    std::string payload;
};

// RFC 6455 Section 1.3 handshake key derivation: Base64(SHA1(client_key + GUID))
[[nodiscard]] std::string compute_accept_key(std::string_view client_key);

// Server-to-client unmasked WebSocket frame encoders
[[nodiscard]] std::vector<std::byte> encode_ws_frame(Opcode op, std::string_view payload);

// Streaming RFC 6455 WebSocket frame parser (enforces masking on server-side by default)
class WsParser {
public:
    explicit WsParser(bool require_masked = true) noexcept : require_masked_(require_masked) {}

    void feed(std::span<const std::byte> chunk);
    [[nodiscard]] std::expected<std::vector<WsFrame>, std::string> drain();
    void clear() noexcept {
        buffer_.clear();
        read_offset_ = 0;
        frag_active_ = false;
        frag_buf_.clear();
    }

private:
    bool require_masked_ = true;
    std::vector<std::byte> buffer_;
    std::size_t read_offset_ = 0;
    bool frag_active_ = false;
    Opcode frag_opcode_ = Opcode::Text;
    std::string frag_buf_;
};

// Minimal JSON utilities for browser WebSocket messages
[[nodiscard]] std::string json_escape(std::string_view s);
[[nodiscard]] std::string encode_server_json(FrameType type, const std::vector<std::string>& fields);
[[nodiscard]] std::expected<std::unordered_map<std::string, std::string>, std::string>
parse_flat_json_object(std::string_view json);

// Embedded zero-dependency mobile-first HTML5 chat app served on GET /
[[nodiscard]] std::string_view mobile_chat_html() noexcept;

// Detects this host's primary non-loopback LAN IPv4 (for displaying the phone Wi-Fi URL)
[[nodiscard]] std::string detect_lan_ipv4();

} // namespace chat::ws
