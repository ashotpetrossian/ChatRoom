#pragma once

#include "chat/protocol.hpp"
#include "chat/types.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace chat {

class ChatClient {
public:
    using EventCallback = std::function<void(const ClientEvent&)>;

    ChatClient();
    ~ChatClient();

    ChatClient(const ChatClient&) = delete;
    ChatClient& operator=(const ChatClient&) = delete;
    ChatClient(ChatClient&&) = delete;
    ChatClient& operator=(ChatClient&&) = delete;

    // Starts async connection + HELLO handshake. Result arrives as Connected/Error/Disconnected event.
    void connect(std::string host, std::uint16_t port, std::string username, std::string initial_room = "#general");

    // Thread-safe disconnect; safe to invoke from UI/main threads OR from inside an EventCallback.
    void disconnect();

    [[nodiscard]] bool is_connected() const noexcept;
    [[nodiscard]] bool is_connecting() const noexcept;
    [[nodiscard]] std::uint64_t client_id() const noexcept;
    [[nodiscard]] std::uint16_t local_port() const noexcept;
    [[nodiscard]] std::string username() const;
    [[nodiscard]] std::string active_room() const;

    // Outbound chat commands (thread-safe, queued onto Asio IO thread):
    void send_room_message(std::string room, std::string text);
    void send_direct_message(std::string target_user, std::string text);
    void join_room(std::string room);
    void leave_room(std::string room);
    void change_nick(std::string new_name);
    void send_typing(std::string room, bool is_typing);
    void send_ping();

    // Event consumption for 60 FPS GUI polling (FIFO ring-bounded).
    [[nodiscard]] std::vector<ClientEvent> drain_events();

    // Optional push callback (invoked on IO thread).
    void set_event_callback(EventCallback cb);

private:
    struct ConnectionState;
    struct Core;

    void enqueue_frame(FrameType type, std::vector<std::string> fields);

    std::shared_ptr<Core> core_;
    mutable std::mutex lifecycle_mutex_;
    std::jthread io_thread_;
};

} // namespace chat
