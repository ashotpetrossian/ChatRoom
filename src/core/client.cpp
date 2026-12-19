#include "chat/client.hpp"

#include <asio.hpp>

#include <array>
#include <atomic>
#include <deque>
#include <utility>

namespace chat {

struct ChatClient::ConnectionState {
    asio::io_context io_context;
    asio::ip::tcp::resolver resolver;
    asio::ip::tcp::socket socket;
    std::array<std::byte, 4096> read_buf{};
    FrameParser parser;
    std::deque<std::vector<std::byte>> write_queue;
    std::atomic<bool> closed{false};
    std::string desired_user;
    std::string initial_room;

    ConnectionState() : resolver(io_context), socket(io_context) {}

    void abort_io() {
        asio::error_code ec;
        resolver.cancel();
        socket.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket.close(ec);
    }
};

struct ChatClient::Core : public std::enable_shared_from_this<Core> {
    static constexpr std::size_t kMaxPendingEvents = 1024;

    std::atomic<bool> connected{false};
    std::atomic<bool> connecting{false};
    std::atomic<std::uint64_t> client_id{0};
    std::atomic<std::uint16_t> local_port{0};
    std::atomic<std::thread::id> io_thread_id{};

    mutable std::mutex state_mutex;
    std::string username;
    std::string active_room = "#general";
    std::shared_ptr<ConnectionState> conn;

    mutable std::mutex events_mutex;
    std::deque<ClientEvent> pending_events;

    mutable std::mutex callback_mutex;
    EventCallback event_callback;

    bool is_active(const std::shared_ptr<ConnectionState>& state) const {
        std::lock_guard<std::mutex> lock(state_mutex);
        return conn == state;
    }

    void emit_event(ClientEvent ev) {
        EventCallback cb;
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            cb = event_callback;
        }
        {
            std::lock_guard<std::mutex> lock(events_mutex);
            pending_events.push_back(ev);
            while (pending_events.size() > kMaxPendingEvents) {
                pending_events.pop_front();
            }
        }
        if (cb) {
            cb(ev);
        }
    }

    void start_read(const std::shared_ptr<ConnectionState>& state) {
        std::weak_ptr<Core> weak_core = shared_from_this();
        state->socket.async_read_some(
            asio::buffer(state->read_buf),
            [weak_core, state](asio::error_code ec, std::size_t bytes) {
                if (state->closed.load(std::memory_order_acquire)) {
                    return;
                }
                auto core = weak_core.lock();
                if (!core) {
                    state->abort_io();
                    return;
                }
                if (ec) {
                    const std::string reason = (ec == asio::error::eof) ? "Server closed connection" : ec.message();
                    core->handle_disconnect(state, reason);
                    return;
                }
                state->parser.feed(std::span<const std::byte>(state->read_buf.data(), bytes));
                auto frames = state->parser.drain();
                if (!frames) {
                    core->handle_disconnect(state, "Protocol error: " + frames.error());
                    return;
                }
                for (const auto& frame : *frames) {
                    core->handle_frame(state, frame);
                    if (state->closed.load(std::memory_order_acquire)) {
                        return;
                    }
                }
                core->start_read(state);
            });
    }

    void start_write(const std::shared_ptr<ConnectionState>& state) {
        std::weak_ptr<Core> weak_core = shared_from_this();
        asio::async_write(
            state->socket,
            asio::buffer(state->write_queue.front()),
            [weak_core, state](asio::error_code ec, std::size_t) {
                if (state->closed.load(std::memory_order_acquire)) {
                    return;
                }
                auto core = weak_core.lock();
                if (!core) {
                    state->abort_io();
                    return;
                }
                if (ec) {
                    core->handle_disconnect(state, "Write error: " + ec.message());
                    return;
                }
                state->write_queue.pop_front();
                if (!state->write_queue.empty()) {
                    core->start_write(state);
                }
            });
    }

    void handle_frame(const std::shared_ptr<ConnectionState>& state, const Frame& frame) {
        auto fields_res = decode_fields(frame.payload);
        if (!fields_res) {
            return;
        }
        const auto& f = *fields_res;

        switch (frame.type) {
            case FrameType::Welcome: {
                if (f.size() >= 4) {
                    std::uint64_t parsed_id = 0;
                    try {
                        parsed_id = std::stoull(f[0]);
                    } catch (...) {}
                    {
                        std::lock_guard<std::mutex> lock(state_mutex);
                        if (conn == state && !state->closed.load(std::memory_order_acquire)) {
                            client_id.store(parsed_id, std::memory_order_release);
                            username = f[1];
                            active_room = f[2];
                        } else {
                            return;
                        }
                    }
                    ClientEvent ev;
                    ev.kind = ClientEventKind::Connected;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.client_id = parsed_id;
                    ev.sender = f[1];
                    ev.room = f[2];
                    ev.text = f[3];
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::JoinRoom: {
                if (!f.empty()) {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex);
                        if (conn == state) {
                            active_room = f[0];
                        }
                    }
                    ClientEvent ev;
                    ev.kind = ClientEventKind::RoomJoined;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.room = f[0];
                    ev.text = f.size() >= 2 ? f[1] : "";
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::ChatMsg: {
                if (f.size() >= 7) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::RoomMessage;
                    try {
                        ev.msg_id = std::stoll(f[0]);
                        ev.timestamp_ms = std::stoll(f[1]);
                        ev.client_id = std::stoull(f[3]);
                    } catch (...) {
                        ev.timestamp_ms = now_epoch_ms();
                    }
                    ev.room = f[2];
                    ev.sender = f[4];
                    ev.endpoint = f[5];
                    ev.text = f[6];
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::HistoryBatch: {
                if (!f.empty()) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::HistoryLoaded;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.room = f[0];
                    for (std::size_t i = 1; i + 4 < f.size(); i += 5) {
                        ChatMessage m;
                        try {
                            m.id = std::stoll(f[i]);
                            m.timestamp_ms = std::stoll(f[i + 1]);
                        } catch (...) {}
                        m.room = f[0];
                        m.sender_name = f[i + 2];
                        m.sender_endpoint = f[i + 3];
                        m.body = f[i + 4];
                        ev.history.push_back(std::move(m));
                    }
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::DirectMsg: {
                if (f.size() >= 7) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::DirectMessage;
                    try {
                        ev.msg_id = std::stoll(f[0]);
                        ev.timestamp_ms = std::stoll(f[1]);
                        ev.client_id = std::stoull(f[2]);
                    } catch (...) {
                        ev.timestamp_ms = now_epoch_ms();
                    }
                    ev.flag = (ev.client_id == 0); // Historical replay from SQLite on reconnect
                    ev.sender = f[3];
                    ev.endpoint = f[4];
                    ev.target = f[5];
                    ev.text = f[6];
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::Typing: {
                if (f.size() >= 3) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::TypingUpdate;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.room = f[0];
                    ev.sender = f[1];
                    ev.flag = (f[2] == "1");
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::UserList: {
                if (!f.empty()) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::UserListUpdated;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.room = f[0];
                    for (std::size_t i = 1; i + 4 < f.size(); i += 5) {
                        ClientInfo c;
                        try {
                            c.id = std::stoull(f[i]);
                        } catch (...) {}
                        c.username = f[i + 1];
                        c.endpoint = f[i + 2];
                        c.room = f[i + 3];
                        c.muted = (f[i + 4] == "1");
                        ev.users.push_back(std::move(c));
                    }
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::RoomList: {
                ClientEvent ev;
                ev.kind = ClientEventKind::RoomListUpdated;
                ev.timestamp_ms = now_epoch_ms();
                for (std::size_t i = 0; i + 2 < f.size(); i += 3) {
                    RoomInfo r;
                    r.name = f[i];
                    try {
                        r.member_count = static_cast<std::size_t>(std::stoull(f[i + 1]));
                        r.total_messages = std::stoull(f[i + 2]);
                    } catch (...) {}
                    ev.rooms.push_back(std::move(r));
                }
                emit_event(std::move(ev));
                break;
            }
            case FrameType::NickChange: {
                if (f.size() >= 3) {
                    std::uint64_t cid = 0;
                    try {
                        cid = std::stoull(f[0]);
                    } catch (...) {}
                    if (cid == client_id.load(std::memory_order_relaxed)) {
                        std::lock_guard<std::mutex> lock(state_mutex);
                        if (conn == state) {
                            username = f[2];
                        }
                    }
                    ClientEvent ev;
                    ev.kind = ClientEventKind::NickChanged;
                    ev.timestamp_ms = now_epoch_ms();
                    ev.client_id = cid;
                    ev.sender = f[1];
                    ev.target = f[2];
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::ServerNotice: {
                if (f.size() >= 4) {
                    ClientEvent ev;
                    ev.kind = ClientEventKind::ServerNotice;
                    try {
                        ev.timestamp_ms = std::stoll(f[0]);
                    } catch (...) {
                        ev.timestamp_ms = now_epoch_ms();
                    }
                    ev.room = f[1];
                    ev.code = f[2];
                    ev.text = f[3];
                    emit_event(std::move(ev));
                }
                break;
            }
            case FrameType::Kicked: {
                ClientEvent ev;
                ev.kind = ClientEventKind::Kicked;
                ev.timestamp_ms = now_epoch_ms();
                ev.text = f.empty() ? "Disconnected by server" : f[0];
                emit_event(std::move(ev));
                handle_disconnect(state, "Kicked: " + ev.text);
                break;
            }
            case FrameType::Error: {
                ClientEvent ev;
                ev.kind = ClientEventKind::Error;
                ev.timestamp_ms = now_epoch_ms();
                ev.code = f.empty() ? "ERROR" : f[0];
                ev.text = f.size() >= 2 ? f[1] : "Server error";
                emit_event(std::move(ev));
                break;
            }
            case FrameType::Ping: {
                const std::string nonce = f.empty() ? std::to_string(now_steady_ms()) : f[0];
                auto wire = encode_frame_fields(FrameType::Pong, {nonce});
                if (wire) {
                    const bool writing = !state->write_queue.empty();
                    state->write_queue.push_back(std::move(*wire));
                    if (!writing) {
                        start_write(state);
                    }
                }
                break;
            }
            case FrameType::Pong:
            default:
                break;
        }
    }

    void handle_disconnect(const std::shared_ptr<ConnectionState>& state, std::string reason) {
        if (state->closed.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        state->abort_io();
        if (is_active(state)) {
            connected.store(false, std::memory_order_release);
            connecting.store(false, std::memory_order_release);
            client_id.store(0, std::memory_order_release);
            local_port.store(0, std::memory_order_release);
        }

        ClientEvent ev;
        ev.kind = ClientEventKind::Disconnected;
        ev.timestamp_ms = now_epoch_ms();
        ev.text = std::move(reason);
        emit_event(std::move(ev));
    }
};

ChatClient::ChatClient() : core_(std::make_shared<Core>()) {}

ChatClient::~ChatClient() {
    disconnect();
}

void ChatClient::connect(std::string host, std::uint16_t port, std::string username, std::string initial_room) {
    std::lock_guard<std::mutex> lc_lock(lifecycle_mutex_);

    // Cleanly tear down any prior connection while holding lifecycle_mutex_
    {
        std::shared_ptr<ConnectionState> prev;
        {
            std::lock_guard<std::mutex> lock(core_->state_mutex);
            prev = std::move(core_->conn);
            core_->connected.store(false, std::memory_order_release);
            core_->connecting.store(false, std::memory_order_release);
            core_->client_id.store(0, std::memory_order_release);
            core_->local_port.store(0, std::memory_order_release);
        }
        if (prev) {
            prev->closed.store(true, std::memory_order_release);
            std::weak_ptr<ConnectionState> wp = prev;
            asio::post(prev->io_context, [wp]() {
                if (auto s = wp.lock()) {
                    s->abort_io();
                }
            });
        }
        if (io_thread_.joinable()) {
            io_thread_.join();
        }
    }

    auto state = std::make_shared<ConnectionState>();
    state->desired_user = normalize_username(username);
    state->initial_room = normalize_room_name(initial_room);

    {
        std::lock_guard<std::mutex> lock(core_->state_mutex);
        core_->username = state->desired_user;
        core_->active_room = state->initial_room;
        core_->conn = state;
        core_->connecting.store(true, std::memory_order_release);
        core_->connected.store(false, std::memory_order_release);
        core_->client_id.store(0, std::memory_order_release);
        core_->local_port.store(0, std::memory_order_release);
    }

    std::weak_ptr<Core> weak_core = core_;
    const std::string port_str = std::to_string(port);
    state->resolver.async_resolve(
        host,
        port_str,
        [weak_core, state, host, port](asio::error_code ec, const asio::ip::tcp::resolver::results_type& endpoints) {
            if (state->closed.load(std::memory_order_acquire)) {
                return;
            }
            auto core = weak_core.lock();
            if (!core) {
                state->abort_io();
                return;
            }
            if (ec) {
                core->handle_disconnect(state, "Resolve failed for " + host + ":" + std::to_string(port) + " (" + ec.message() + ")");
                return;
            }
            asio::async_connect(
                state->socket,
                endpoints,
                [weak_core, state, host, port](asio::error_code conn_ec, const asio::ip::tcp::endpoint&) {
                    if (state->closed.load(std::memory_order_acquire)) {
                        return;
                    }
                    auto core_inner = weak_core.lock();
                    if (!core_inner) {
                        state->abort_io();
                        return;
                    }
                    if (conn_ec) {
                        core_inner->handle_disconnect(
                            state, "Could not connect to " + host + ":" + std::to_string(port) + " (" + conn_ec.message() + ")");
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(core_inner->state_mutex);
                        if (core_inner->conn != state || state->closed.load(std::memory_order_acquire)) {
                            state->abort_io();
                            return;
                        }
                        asio::error_code lp_ec;
                        const auto local_ep = state->socket.local_endpoint(lp_ec);
                        if (!lp_ec) {
                            core_inner->local_port.store(local_ep.port(), std::memory_order_release);
                        }
                        core_inner->connected.store(true, std::memory_order_release);
                        core_inner->connecting.store(false, std::memory_order_release);
                    }

                    auto wire = encode_frame_fields(FrameType::Hello, {state->desired_user, state->initial_room});
                    if (wire) {
                        const bool writing = !state->write_queue.empty();
                        state->write_queue.push_back(std::move(*wire));
                        if (!writing) {
                            core_inner->start_write(state);
                        }
                    }
                    core_inner->start_read(state);
                });
        });

    try {
        io_thread_ = std::jthread([core = core_, state]() {
            core->io_thread_id.store(std::this_thread::get_id(), std::memory_order_release);
            state->io_context.run();
            core->io_thread_id.store(std::thread::id{}, std::memory_order_release);
        });
    } catch (...) {
        state->closed.store(true, std::memory_order_release);
        state->abort_io();
        state->io_context.run();
        throw;
    }
}

void ChatClient::disconnect() {
    std::shared_ptr<ConnectionState> old_state;
    {
        std::lock_guard<std::mutex> lock(core_->state_mutex);
        old_state = std::move(core_->conn);
        core_->connected.store(false, std::memory_order_release);
        core_->connecting.store(false, std::memory_order_release);
        core_->client_id.store(0, std::memory_order_release);
        core_->local_port.store(0, std::memory_order_release);
    }

    if (old_state) {
        old_state->closed.store(true, std::memory_order_release);
        std::weak_ptr<ConnectionState> weak_state = old_state;
        asio::post(old_state->io_context, [weak_state]() {
            if (auto s = weak_state.lock()) {
                s->abort_io();
            }
        });
    }

    if (core_->io_thread_id.load(std::memory_order_acquire) == std::this_thread::get_id()) {
        if (old_state) {
            old_state->abort_io();
        }
        return;
    }

    std::lock_guard<std::mutex> lc_lock(lifecycle_mutex_);
    if (io_thread_.joinable()) {
        io_thread_.join();
    }
}

bool ChatClient::is_connected() const noexcept {
    return core_->connected.load(std::memory_order_acquire);
}

bool ChatClient::is_connecting() const noexcept {
    return core_->connecting.load(std::memory_order_acquire);
}

std::uint64_t ChatClient::client_id() const noexcept {
    return core_->client_id.load(std::memory_order_acquire);
}

std::uint16_t ChatClient::local_port() const noexcept {
    return core_->local_port.load(std::memory_order_acquire);
}

std::string ChatClient::username() const {
    std::lock_guard<std::mutex> lock(core_->state_mutex);
    return core_->username;
}

std::string ChatClient::active_room() const {
    std::lock_guard<std::mutex> lock(core_->state_mutex);
    return core_->active_room;
}

void ChatClient::send_room_message(std::string room, std::string text) {
    enqueue_frame(FrameType::ChatMsg, {std::move(room), std::move(text)});
}

void ChatClient::send_direct_message(std::string target_user, std::string text) {
    enqueue_frame(FrameType::DirectMsg, {std::move(target_user), std::move(text)});
}

void ChatClient::join_room(std::string room) {
    enqueue_frame(FrameType::JoinRoom, {std::move(room)});
}

void ChatClient::leave_room(std::string room) {
    enqueue_frame(FrameType::LeaveRoom, {std::move(room)});
}

void ChatClient::change_nick(std::string new_name) {
    enqueue_frame(FrameType::NickChange, {std::move(new_name)});
}

void ChatClient::send_typing(std::string room, bool is_typing) {
    enqueue_frame(FrameType::Typing, {std::move(room), is_typing ? "1" : "0"});
}

void ChatClient::send_ping() {
    enqueue_frame(FrameType::Ping, {std::to_string(now_steady_ms())});
}

void ChatClient::enqueue_frame(FrameType type, std::vector<std::string> fields) {
    std::shared_ptr<ConnectionState> state;
    {
        std::lock_guard<std::mutex> lock(core_->state_mutex);
        state = core_->conn;
    }
    if (!state || state->closed.load(std::memory_order_acquire)) {
        return;
    }
    auto wire = encode_frame_fields(type, fields);
    if (!wire) {
        ClientEvent ev;
        ev.kind = ClientEventKind::Error;
        ev.timestamp_ms = now_epoch_ms();
        ev.code = "ENCODE";
        ev.text = wire.error();
        core_->emit_event(std::move(ev));
        return;
    }

    std::weak_ptr<Core> weak_core = core_;
    std::weak_ptr<ConnectionState> weak_state = state;
    asio::post(state->io_context, [weak_core, weak_state, buf = std::move(*wire)]() mutable {
        auto s = weak_state.lock();
        auto c = weak_core.lock();
        if (!s || !c || s->closed.load(std::memory_order_acquire) ||
            !c->connected.load(std::memory_order_acquire)) {
            return;
        }
        const bool writing = !s->write_queue.empty();
        s->write_queue.push_back(std::move(buf));
        if (!writing) {
            c->start_write(s);
        }
    });
}

std::vector<ClientEvent> ChatClient::drain_events() {
    std::lock_guard<std::mutex> lock(core_->events_mutex);
    std::vector<ClientEvent> out;
    out.reserve(core_->pending_events.size());
    while (!core_->pending_events.empty()) {
        out.push_back(std::move(core_->pending_events.front()));
        core_->pending_events.pop_front();
    }
    return out;
}

void ChatClient::set_event_callback(EventCallback cb) {
    std::lock_guard<std::mutex> lock(core_->callback_mutex);
    core_->event_callback = std::move(cb);
}

} // namespace chat
