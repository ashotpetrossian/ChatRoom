#pragma once

#include "chat/types.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace chat {

// Thread-safe SQLite3 WAL persistence layer for ChatRoom rooms, messages, DMs, and IP bans.
class SqliteStore {
public:
    explicit SqliteStore(std::string db_path = "chatroom.db");
    ~SqliteStore();

    SqliteStore(const SqliteStore&) = delete;
    SqliteStore& operator=(const SqliteStore&) = delete;
    SqliteStore(SqliteStore&&) = delete;
    SqliteStore& operator=(SqliteStore&&) = delete;

    [[nodiscard]] const std::string& path() const noexcept { return db_path_; }

    // Rooms
    void ensure_room(std::string_view name, std::string_view topic = "");
    [[nodiscard]] std::vector<RoomInfo> list_rooms() const;

    // Room messages
    [[nodiscard]] std::int64_t append_room_message(
        std::int64_t timestamp_ms,
        std::string_view room,
        std::string_view sender_name,
        std::string_view sender_endpoint,
        std::string_view body);

    [[nodiscard]] std::vector<ChatMessage> recent_room_messages(
        std::string_view room, std::size_t limit = 200) const;

    // Direct messages
    [[nodiscard]] std::int64_t append_direct_message(
        std::int64_t timestamp_ms,
        std::string_view sender_name,
        std::string_view sender_endpoint,
        std::string_view target_user,
        std::string_view body);

    [[nodiscard]] std::vector<DirectMessage> recent_direct_messages_for(
        std::string_view username, std::size_t limit = 100) const;

    [[nodiscard]] std::uint64_t total_message_count() const;

    // IP Ban list
    void ban_ip(std::string_view ip, std::string_view reason, std::int64_t banned_at_ms);
    bool unban_ip(std::string_view ip);
    [[nodiscard]] std::optional<BanEntry> find_ban(std::string_view ip) const;
    [[nodiscard]] std::vector<BanEntry> list_bans() const;

private:
    void init_schema();
    void exec_sql(const char* sql);

    std::string db_path_;
    sqlite3* db_ = nullptr;
    mutable std::mutex mutex_;
};

} // namespace chat
