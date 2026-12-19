#include "chat/sqlite_store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>

namespace chat {

namespace {

struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() {
        if (stmt != nullptr) {
            sqlite3_finalize(stmt);
        }
    }
    StmtGuard(const StmtGuard&) = delete;
    StmtGuard& operator=(const StmtGuard&) = delete;
    explicit StmtGuard(sqlite3_stmt* s = nullptr) : stmt(s) {}
};

void bind_text(sqlite3_stmt* stmt, int idx, std::string_view sv) {
    if (sv.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("SQLite bind_text length exceeds INT_MAX");
    }
    const char* data = sv.empty() ? "" : sv.data();
    if (sqlite3_bind_text(stmt, idx, data, static_cast<int>(sv.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_text failed");
    }
}

std::int64_t clamp_limit(std::size_t limit) noexcept {
    constexpr std::size_t kMaxQueryLimit = 10000;
    return static_cast<std::int64_t>(std::min(limit, kMaxQueryLimit));
}

std::string col_text(sqlite3_stmt* stmt, int col) {
    const unsigned char* raw = sqlite3_column_text(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (raw == nullptr || len <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(len));
}

} // namespace

SqliteStore::SqliteStore(std::string db_path) : db_path_(std::move(db_path)) {
    const int rc = sqlite3_open_v2(
        db_path_.c_str(),
        &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK || db_ == nullptr) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "Out of memory";
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        throw std::runtime_error("Failed to open SQLite database '" + db_path_ + "': " + msg);
    }

    try {
        sqlite3_busy_timeout(db_, 5000);
        exec_sql("PRAGMA journal_mode=WAL;");
        exec_sql("PRAGMA synchronous=NORMAL;");
        init_schema();
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

SqliteStore::~SqliteStore() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void SqliteStore::exec_sql(const char* sql) {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        std::string msg = errmsg ? errmsg : sqlite3_errmsg(db_);
        sqlite3_free(errmsg);
        throw std::runtime_error("SQLite error: " + msg);
    }
}

void SqliteStore::init_schema() {
    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS rooms (
            name TEXT PRIMARY KEY,
            created_at_ms INTEGER NOT NULL,
            topic TEXT NOT NULL DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS messages (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp_ms INTEGER NOT NULL,
            kind TEXT NOT NULL,
            room TEXT NOT NULL,
            sender_name TEXT NOT NULL,
            sender_endpoint TEXT NOT NULL,
            target_user TEXT NOT NULL DEFAULT '',
            body TEXT NOT NULL
        );

        CREATE INDEX IF NOT EXISTS idx_messages_room_id
            ON messages(kind, room, id);

        CREATE INDEX IF NOT EXISTS idx_messages_dm_sender
            ON messages(kind, sender_name COLLATE NOCASE, id);

        CREATE INDEX IF NOT EXISTS idx_messages_dm_target
            ON messages(kind, target_user COLLATE NOCASE, id);

        CREATE TABLE IF NOT EXISTS banned_ips (
            ip TEXT PRIMARY KEY,
            reason TEXT NOT NULL,
            banned_at_ms INTEGER NOT NULL
        );

        INSERT OR IGNORE INTO rooms(name, created_at_ms, topic)
            VALUES('#general', 0, 'Main lobby for everyone');
        INSERT OR IGNORE INTO rooms(name, created_at_ms, topic)
            VALUES('#random', 0, 'Off-topic chat and experiments');
    )SQL");
}

void SqliteStore::ensure_room(std::string_view name, std::string_view topic) {
    const std::string room = normalize_room_name(name);
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "INSERT INTO rooms(name, created_at_ms, topic) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(name) DO UPDATE SET topic = CASE WHEN excluded.topic <> '' THEN excluded.topic ELSE rooms.topic END;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, room);
    sqlite3_bind_int64(guard.stmt, 2, now_epoch_ms());
    bind_text(guard.stmt, 3, topic);
    if (sqlite3_step(guard.stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

std::vector<RoomInfo> SqliteStore::list_rooms() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql = R"SQL(
        SELECT r.name, r.topic,
               (SELECT COUNT(*) FROM messages m WHERE m.kind = 'room' AND m.room = r.name) AS msg_count
        FROM rooms r
        ORDER BY CASE WHEN r.name = '#general' THEN 0 ELSE 1 END, r.name ASC;
    )SQL";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

    std::vector<RoomInfo> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(guard.stmt)) == SQLITE_ROW) {
        RoomInfo info;
        info.name = col_text(guard.stmt, 0);
        info.topic = col_text(guard.stmt, 1);
        info.total_messages = static_cast<std::uint64_t>(sqlite3_column_int64(guard.stmt, 2));
        out.push_back(std::move(info));
    }
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return out;
}

std::int64_t SqliteStore::append_room_message(
    std::int64_t timestamp_ms,
    std::string_view room,
    std::string_view sender_name,
    std::string_view sender_endpoint,
    std::string_view body) {
    const std::string norm_room = normalize_room_name(room);
    ensure_room(norm_room);

    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "INSERT INTO messages(timestamp_ms, kind, room, sender_name, sender_endpoint, target_user, body) "
        "VALUES(?1, 'room', ?2, ?3, ?4, '', ?5);";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    sqlite3_bind_int64(guard.stmt, 1, timestamp_ms);
    bind_text(guard.stmt, 2, norm_room);
    bind_text(guard.stmt, 3, sender_name);
    bind_text(guard.stmt, 4, sender_endpoint);
    bind_text(guard.stmt, 5, body);
    if (sqlite3_step(guard.stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return sqlite3_last_insert_rowid(db_);
}

std::vector<ChatMessage> SqliteStore::recent_room_messages(
    std::string_view room, std::size_t limit) const {
    const std::string norm_room = normalize_room_name(room);
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "SELECT id, timestamp_ms, room, sender_name, sender_endpoint, body "
        "FROM messages WHERE kind = 'room' AND room = ?1 "
        "ORDER BY id DESC LIMIT ?2;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, norm_room);
    sqlite3_bind_int64(guard.stmt, 2, clamp_limit(limit));

    std::vector<ChatMessage> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(guard.stmt)) == SQLITE_ROW) {
        ChatMessage m;
        m.id = sqlite3_column_int64(guard.stmt, 0);
        m.timestamp_ms = sqlite3_column_int64(guard.stmt, 1);
        m.room = col_text(guard.stmt, 2);
        m.sender_name = col_text(guard.stmt, 3);
        m.sender_endpoint = col_text(guard.stmt, 4);
        m.body = col_text(guard.stmt, 5);
        out.push_back(std::move(m));
    }
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::int64_t SqliteStore::append_direct_message(
    std::int64_t timestamp_ms,
    std::string_view sender_name,
    std::string_view sender_endpoint,
    std::string_view target_user,
    std::string_view body) {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "INSERT INTO messages(timestamp_ms, kind, room, sender_name, sender_endpoint, target_user, body) "
        "VALUES(?1, 'dm', '', ?2, ?3, ?4, ?5);";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    sqlite3_bind_int64(guard.stmt, 1, timestamp_ms);
    bind_text(guard.stmt, 2, sender_name);
    bind_text(guard.stmt, 3, sender_endpoint);
    bind_text(guard.stmt, 4, target_user);
    bind_text(guard.stmt, 5, body);
    if (sqlite3_step(guard.stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return sqlite3_last_insert_rowid(db_);
}

std::vector<DirectMessage> SqliteStore::recent_direct_messages_for(
    std::string_view username, std::size_t limit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "SELECT id, timestamp_ms, sender_name, sender_endpoint, target_user, body "
        "FROM messages WHERE kind = 'dm' AND (sender_name = ?1 COLLATE NOCASE OR target_user = ?1 COLLATE NOCASE) "
        "ORDER BY id DESC LIMIT ?2;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, username);
    sqlite3_bind_int64(guard.stmt, 2, clamp_limit(limit));

    std::vector<DirectMessage> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(guard.stmt)) == SQLITE_ROW) {
        DirectMessage dm;
        dm.id = sqlite3_column_int64(guard.stmt, 0);
        dm.timestamp_ms = sqlite3_column_int64(guard.stmt, 1);
        dm.sender_name = col_text(guard.stmt, 2);
        dm.sender_endpoint = col_text(guard.stmt, 3);
        dm.target_user = col_text(guard.stmt, 4);
        dm.body = col_text(guard.stmt, 5);
        out.push_back(std::move(dm));
    }
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::uint64_t SqliteStore::total_message_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM messages;", -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    const int rc = sqlite3_step(guard.stmt);
    if (rc == SQLITE_ROW) {
        return static_cast<std::uint64_t>(sqlite3_column_int64(guard.stmt, 0));
    }
    throw std::runtime_error(sqlite3_errmsg(db_));
}

void SqliteStore::ban_ip(std::string_view ip, std::string_view reason, std::int64_t banned_at_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql =
        "INSERT INTO banned_ips(ip, reason, banned_at_ms) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(ip) DO UPDATE SET reason = excluded.reason, banned_at_ms = excluded.banned_at_ms;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, ip);
    bind_text(guard.stmt, 2, reason);
    sqlite3_bind_int64(guard.stmt, 3, banned_at_ms);
    if (sqlite3_step(guard.stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

bool SqliteStore::unban_ip(std::string_view ip) {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql = "DELETE FROM banned_ips WHERE ip = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, ip);
    if (sqlite3_step(guard.stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return sqlite3_changes(db_) > 0;
}

std::optional<BanEntry> SqliteStore::find_ban(std::string_view ip) const {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql = "SELECT ip, reason, banned_at_ms FROM banned_ips WHERE ip = ?1;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    bind_text(guard.stmt, 1, ip);
    const int rc = sqlite3_step(guard.stmt);
    if (rc == SQLITE_ROW) {
        BanEntry entry;
        entry.ip = col_text(guard.stmt, 0);
        entry.reason = col_text(guard.stmt, 1);
        entry.banned_at_ms = sqlite3_column_int64(guard.stmt, 2);
        return entry;
    }
    if (rc == SQLITE_DONE) {
        return std::nullopt;
    }
    throw std::runtime_error(sqlite3_errmsg(db_));
}

std::vector<BanEntry> SqliteStore::list_bans() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StmtGuard guard;
    const char* sql = "SELECT ip, reason, banned_at_ms FROM banned_ips ORDER BY banned_at_ms DESC;";
    if (sqlite3_prepare_v2(db_, sql, -1, &guard.stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    std::vector<BanEntry> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(guard.stmt)) == SQLITE_ROW) {
        BanEntry entry;
        entry.ip = col_text(guard.stmt, 0);
        entry.reason = col_text(guard.stmt, 1);
        entry.banned_at_ms = sqlite3_column_int64(guard.stmt, 2);
        out.push_back(std::move(entry));
    }
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return out;
}

} // namespace chat
