#pragma once

#include "chat/sqlite_store.hpp"
#include "chat/types.hpp"

#include <asio.hpp>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chat {

struct ServerConfig {
    std::string bind_host = "127.0.0.1";
    std::uint16_t port = 25000;
    bool enable_web = false;
    std::uint16_t web_port = 8080;
    std::string db_path = "chatroom.db";
    std::size_t max_event_log = 500;
    std::size_t history_replay_limit = 100;
    std::uint32_t heartbeat_interval_ms = 5000;
    std::size_t max_rooms = 256;
    std::size_t max_write_queue = 256;
    std::size_t max_write_queue_bytes = 2 * 1024 * 1024;
    std::size_t max_connections = 1024;
    std::size_t max_temp_sessions = 128;
};

class ChatServer {
public:
    using EventCallback = std::function<void(const PacketEvent&)>;

    explicit ChatServer(ServerConfig config = {});
    ~ChatServer();

    ChatServer(const ChatServer&) = delete;
    ChatServer& operator=(const ChatServer&) = delete;
    ChatServer(ChatServer&&) = delete;
    ChatServer& operator=(ChatServer&&) = delete;

    // Starts TCP acceptor and background Asio event loop. Throws on bind/open error.
    void start();

    // Stops accepting, disconnects all clients cleanly, and joins background thread.
    void stop();

    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint16_t listen_port() const noexcept { return actual_port_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint16_t web_listen_port() const noexcept { return actual_web_port_.load(std::memory_order_acquire); }
    [[nodiscard]] const ServerConfig& config() const noexcept { return config_; }

    // Thread-safe snapshot for 60 FPS Server Control Center UI and tests.
    [[nodiscard]] ServerSnapshot snapshot() const;

    // Optional real-time callback invoked for CLI logging or tests (called on IO thread).
    void set_event_callback(EventCallback cb);

    // Thread-safe server administration commands (marshaled onto Asio event loop):
    void create_room(std::string room_name, std::string topic = "");
    void broadcast_notice(std::string room_or_empty, std::string text, std::string severity = "admin");
    void send_admin_dm(std::uint64_t client_id, std::string text);
    void kick_client(std::uint64_t client_id, std::string reason = "Kicked by server admin");
    void set_muted(std::uint64_t client_id, bool muted);
    void ban_ip(std::string ip, std::string reason = "Banned by server admin");
    void unban_ip(std::string ip);
    void kick_all(std::string reason = "Server reset by admin");

    // Direct access to the persisted messages in a room (for Server UI room preview).
    [[nodiscard]] std::vector<ChatMessage> room_history(std::string_view room, std::size_t limit = 100) const;

private:
    class Session;
    friend class Session;

    void start_accept();
    void start_web_accept();
    void schedule_heartbeat();
    void schedule_metrics_tick();

    void on_session_frame(const std::shared_ptr<Session>& session, FrameType type, const std::vector<std::byte>& payload);
    void on_session_fields(const std::shared_ptr<Session>& session, FrameType type,
                           const std::vector<std::string>& fields, std::size_t raw_bytes);
    void on_ws_upgraded(const std::shared_ptr<Session>& session);
    void on_session_closed(std::uint64_t client_id, std::string_view reason);
    void on_temp_session_closed(const std::shared_ptr<Session>& session);

    void handle_hello(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_join_room(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_leave_room(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_chat_msg(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_direct_msg(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_typing(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_nick_change(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_ping(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);
    void handle_pong(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields);

    [[nodiscard]] std::string make_unique_username(std::string_view desired, std::uint64_t ignore_id = 0) const;
    [[nodiscard]] std::shared_ptr<Session> find_session_by_name(std::string_view username) const;
    void broadcast_to_room(std::string_view room, FrameType type, const std::vector<std::string>& fields, std::uint64_t exclude_id = 0);
    void broadcast_to_all(FrameType type, const std::vector<std::string>& fields);
    void broadcast_user_list_for_room(std::string_view room);
    void broadcast_room_list();
    void send_room_history(const std::shared_ptr<Session>& session, std::string_view room);

    void reload_store_caches();
    void record_event(PacketDirection dir, const ClientInfo& info, FrameType type, std::size_t bytes, std::string summary);
    void refresh_snapshot();

    ServerConfig config_;
    std::unique_ptr<SqliteStore> store_;

    mutable std::mutex lifecycle_mutex_;
    asio::io_context io_context_;
    std::unique_ptr<asio::ip::tcp::acceptor> acceptor_;
    std::unique_ptr<asio::ip::tcp::acceptor> web_acceptor_;
    std::unique_ptr<asio::steady_timer> accept_backoff_timer_;
    std::unique_ptr<asio::steady_timer> web_backoff_timer_;
    std::unique_ptr<asio::steady_timer> heartbeat_timer_;
    std::unique_ptr<asio::steady_timer> metrics_timer_;
    std::jthread io_thread_;

    std::atomic<bool> running_{false};
    std::atomic<std::thread::id> io_thread_id_{};
    std::atomic<std::uint16_t> actual_port_{0};
    std::atomic<std::uint16_t> actual_web_port_{0};
    std::string lan_ip_;

    // Owned exclusively by io_context_ thread while running:
    std::uint64_t next_client_id_ = 1;
    std::uint64_t next_event_seq_ = 1;
    std::int64_t started_at_ms_ = 0;
    std::uint64_t total_connections_ = 0;
    std::uint64_t total_frames_in_ = 0;
    std::uint64_t total_frames_out_ = 0;
    std::uint64_t total_bytes_in_ = 0;
    std::uint64_t total_bytes_out_ = 0;
    std::uint64_t persisted_messages_cache_ = 0;
    std::uint64_t current_sec_msgs_ = 0;
    std::deque<float> msgs_per_sec_buckets_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Session>> sessions_;
    std::unordered_set<std::shared_ptr<Session>> temp_sessions_;
    std::vector<RoomInfo> rooms_cache_;
    std::vector<BanEntry> bans_cache_;
    std::deque<PacketEvent> events_;

    mutable std::mutex snapshot_mutex_;
    ServerSnapshot snapshot_;

    mutable std::mutex callback_mutex_;
    EventCallback event_callback_;
};

} // namespace chat
