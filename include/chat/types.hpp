#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace chat {

enum class FrameType : std::uint8_t {
    Hello = 1,
    Welcome = 2,
    JoinRoom = 3,
    LeaveRoom = 4,
    ChatMsg = 5,
    DirectMsg = 6,
    Typing = 7,
    UserList = 8,
    RoomList = 9,
    NickChange = 10,
    ServerNotice = 11,
    HistoryBatch = 12,
    Kicked = 13,
    Error = 14,
    Ping = 15,
    Pong = 16,
};

[[nodiscard]] std::string_view frame_type_name(FrameType type) noexcept;

enum class PacketDirection : std::uint8_t {
    Inbound = 0,
    Outbound = 1,
    System = 2,
};

struct ClientInfo {
    std::uint64_t id = 0;
    std::string username;
    std::string ip;
    std::uint16_t port = 0;
    std::string endpoint; // "ip:port"
    std::string room;
    std::int64_t connected_at_ms = 0;
    std::uint64_t msgs_sent = 0;
    std::uint64_t msgs_recv = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_out = 0;
    std::int32_t rtt_ms = -1; // -1 until first Pong received
    bool muted = false;
};

struct RoomInfo {
    std::string name;
    std::string topic;
    std::size_t member_count = 0;
    std::uint64_t total_messages = 0;
};

struct ChatMessage {
    std::int64_t id = 0;
    std::int64_t timestamp_ms = 0;
    std::string room;
    std::uint64_t sender_id = 0;
    std::string sender_name;
    std::string sender_endpoint;
    std::string body;
};

struct DirectMessage {
    std::int64_t id = 0;
    std::int64_t timestamp_ms = 0;
    std::uint64_t sender_id = 0;
    std::string sender_name;
    std::string sender_endpoint;
    std::string target_user;
    std::string body;
};

struct BanEntry {
    std::string ip;
    std::string reason;
    std::int64_t banned_at_ms = 0;
};

struct PacketEvent {
    std::uint64_t seq = 0;
    std::int64_t timestamp_ms = 0;
    PacketDirection direction = PacketDirection::System;
    std::uint64_t client_id = 0;
    std::string username;
    std::string ip;
    std::uint16_t port = 0;
    std::string room;
    FrameType frame_type = FrameType::ServerNotice;
    std::size_t bytes = 0;
    std::string summary;
};

struct ServerSnapshot {
    bool running = false;
    std::string bind_host;
    std::uint16_t listen_port = 0;
    std::uint16_t web_port = 0;
    std::string lan_ip;
    std::string db_path;
    std::int64_t started_at_ms = 0;
    std::uint64_t total_connections = 0;
    std::uint64_t total_frames_in = 0;
    std::uint64_t total_frames_out = 0;
    std::uint64_t total_bytes_in = 0;
    std::uint64_t total_bytes_out = 0;
    std::uint64_t persisted_messages = 0;

    std::vector<ClientInfo> clients;
    std::vector<RoomInfo> rooms;
    std::vector<BanEntry> bans;
    std::vector<PacketEvent> recent_events;
    std::vector<float> msgs_per_sec_history; // 60 one-second buckets
};

enum class ClientEventKind : std::uint8_t {
    Connected,
    Disconnected,
    RoomJoined,
    RoomMessage,
    HistoryLoaded,
    DirectMessage,
    TypingUpdate,
    UserListUpdated,
    RoomListUpdated,
    NickChanged,
    ServerNotice,
    Kicked,
    Error,
};

struct ClientEvent {
    ClientEventKind kind = ClientEventKind::ServerNotice;
    std::int64_t msg_id = 0;
    std::int64_t timestamp_ms = 0;
    std::uint64_t client_id = 0;
    std::string room;
    std::string sender;
    std::string endpoint;
    std::string target;
    std::string text;
    std::string code; // severity or error code
    bool flag = false; // e.g., typing active or is_history replay
    std::vector<ChatMessage> history;
    std::vector<ClientInfo> users;
    std::vector<RoomInfo> rooms;
};

[[nodiscard]] std::int64_t now_epoch_ms() noexcept;
[[nodiscard]] std::int64_t now_steady_ms() noexcept;
[[nodiscard]] std::string format_time_hms(std::int64_t epoch_ms);
[[nodiscard]] std::string format_time_hms_ms(std::int64_t epoch_ms);
[[nodiscard]] std::string normalize_room_name(std::string_view raw);
[[nodiscard]] std::string normalize_username(std::string_view raw);
[[nodiscard]] std::string sanitize_display_text(std::string_view raw);
[[nodiscard]] std::string truncate_utf8_preview(std::string_view raw, std::size_t max_bytes = 80);

} // namespace chat
