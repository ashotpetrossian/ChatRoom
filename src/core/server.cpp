#include "chat/server.hpp"

#include "chat/protocol.hpp"
#include "chat/websocket.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace chat {

namespace {

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// ChatServer::Session (owned by io_context_ thread, lifetime pinned by shared_ptr)
// ---------------------------------------------------------------------------
class ChatServer::Session : public std::enable_shared_from_this<Session> {
public:
    enum class Mode : std::uint8_t { BinaryTcp, HttpHandshake, WebSocket };

    Session(asio::ip::tcp::socket socket, std::uint64_t id, ChatServer& server,
            bool is_temp = false, Mode mode = Mode::BinaryTcp)
        : socket_(std::move(socket)), server_(server), is_temp_(is_temp), mode_(mode) {
        info_.id = id;
        info_.username = is_temp ? (mode == Mode::HttpHandshake ? "HTTP" : "BANNED")
                                 : ("client-" + std::to_string(id));
        info_.room = "#general";
        info_.connected_at_ms = now_epoch_ms();

        asio::error_code ec;
        const auto ep = socket_.remote_endpoint(ec);
        if (!ec) {
            info_.ip = ep.address().to_string();
            info_.port = ep.port();
            info_.endpoint = info_.ip + ":" + std::to_string(info_.port);
        } else {
            info_.ip = "unknown";
            info_.port = 0;
            info_.endpoint = "unknown:0";
        }
    }

    void start() { do_read(); }

    void promote_to_ws_client(std::uint64_t id) {
        is_temp_ = false;
        mode_ = Mode::WebSocket;
        info_.id = id;
        info_.username = "web-" + std::to_string(id);
    }

    void send_raw(std::vector<std::byte> bytes, bool close_after = false) {
        if (closed_ || close_after_flush_) {
            return;
        }
        if ((write_queue_.size() >= server_.config_.max_write_queue ||
             write_queue_bytes_ + bytes.size() > server_.config_.max_write_queue_bytes) && !close_after) {
            terminate("Outbound write queue overflow (slow reader)");
            return;
        }
        if (close_after) {
            close_after_flush_ = true;
        }
        write_queue_bytes_ += bytes.size();
        const bool writing = !write_queue_.empty();
        write_queue_.push_back(std::move(bytes));
        if (!writing) {
            do_write();
        }
    }

    void send_frame(FrameType type, const std::vector<std::string>& fields, bool close_after = false) {
        if (closed_ || close_after_flush_) {
            return;
        }
        std::vector<std::byte> wire_bytes;
        if (mode_ == Mode::WebSocket) {
            const std::string json = ws::encode_server_json(type, fields);
            wire_bytes = ws::encode_ws_frame(ws::Opcode::Text, json);
            if (close_after) {
                auto close_pkt = ws::encode_ws_frame(ws::Opcode::Close, "");
                wire_bytes.insert(wire_bytes.end(), close_pkt.begin(), close_pkt.end());
            }
        } else {
            auto wire = encode_frame_fields(type, fields);
            if (!wire) {
                if (close_after) {
                    terminate("Outbound frame encoding failed");
                }
                return;
            }
            wire_bytes = std::move(*wire);
        }
        if ((write_queue_.size() >= server_.config_.max_write_queue ||
             write_queue_bytes_ + wire_bytes.size() > server_.config_.max_write_queue_bytes) && !close_after) {
            terminate("Outbound write queue overflow (slow reader)");
            return;
        }

        const std::size_t wire_size = wire_bytes.size();
        info_.msgs_recv += 1;
        info_.bytes_out += wire_size;
        server_.total_frames_out_ += 1;
        server_.total_bytes_out_ += wire_size;

        if (close_after) {
            close_after_flush_ = true;
        }
        write_queue_bytes_ += wire_size;
        const bool writing = !write_queue_.empty();
        write_queue_.push_back(std::move(wire_bytes));
        if (!writing) {
            do_write();
        }
    }

    void close_now() {
        if (closed_) {
            return;
        }
        closed_ = true;
        asio::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
    }

    [[nodiscard]] ClientInfo& info() noexcept { return info_; }
    [[nodiscard]] const ClientInfo& info() const noexcept { return info_; }
    [[nodiscard]] bool welcomed() const noexcept { return welcomed_; }
    void set_welcomed(bool v) noexcept { welcomed_ = v; }
    [[nodiscard]] bool is_closed() const noexcept { return closed_; }

private:
    static std::string extract_http_header(std::string_view headers, std::string_view key_lower) {
        const std::size_t first_nl = headers.find("\r\n");
        if (first_nl == std::string_view::npos) {
            return {};
        }
        std::size_t pos = first_nl + 2;
        while (pos < headers.size()) {
            const std::size_t nl = headers.find("\r\n", pos);
            const std::string_view line = (nl == std::string_view::npos)
                                              ? headers.substr(pos)
                                              : headers.substr(pos, nl - pos);
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                std::string k(line.substr(0, colon));
                for (char& ch : k) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                if (k == key_lower) {
                    std::string_view val = line.substr(colon + 1);
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
                    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
                    return std::string(val);
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 2;
        }
        return {};
    }

    static bool header_has_token(std::string_view value, std::string_view token) {
        std::size_t pos = 0;
        while (pos < value.size()) {
            const std::size_t comma = value.find(',', pos);
            std::string_view part = (comma == std::string_view::npos)
                                        ? value.substr(pos)
                                        : value.substr(pos, comma - pos);
            while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
            while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
            if (iequals(part, token)) {
                return true;
            }
            if (comma == std::string_view::npos) break;
            pos = comma + 1;
        }
        return false;
    }

    static bool origin_matches_host(std::string_view origin, std::string_view host) {
        if (origin.empty() || host.empty()) {
            return true; // Non-browser WS clients omit Origin
        }
        const std::size_t scheme = origin.find("://");
        if (scheme == std::string_view::npos) {
            return false;
        }
        std::string_view authority = origin.substr(scheme + 3);
        const std::size_t slash = authority.find('/');
        if (slash != std::string_view::npos) {
            authority = authority.substr(0, slash);
        }
        return iequals(authority, host);
    }

    void handle_http_bytes(const std::shared_ptr<Session>& self, std::span<const std::byte> chunk) {
        http_buf_.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
        if (http_buf_.size() > 8192) {
            terminate("HTTP header too large");
            return;
        }
        const std::size_t header_end = http_buf_.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            return;
        }

        const std::string_view req(http_buf_.data(), header_end);
        const std::size_t first_nl = req.find("\r\n");
        const std::string_view req_line = (first_nl == std::string_view::npos) ? req : req.substr(0, first_nl);
        const std::string upgrade = extract_http_header(req, "upgrade");
        const std::string conn_hdr = extract_http_header(req, "connection");
        const std::string ws_ver = extract_http_header(req, "sec-websocket-version");
        const std::string ws_key = extract_http_header(req, "sec-websocket-key");
        const std::string host_hdr = extract_http_header(req, "host");
        const std::string origin_hdr = extract_http_header(req, "origin");

        const bool is_ws = req_line.starts_with("GET ") &&
                           req_line.find(" HTTP/1.1") != std::string_view::npos &&
                           !ws_key.empty() && ws_key.size() == 24 &&
                           ws_ver == "13" &&
                           header_has_token(upgrade, "websocket") &&
                           header_has_token(conn_hdr, "upgrade");

        if (is_ws) {
            if (!origin_matches_host(origin_hdr, host_hdr)) {
                const std::string forbid =
                    "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                std::vector<std::byte> raw(forbid.size());
                std::memcpy(raw.data(), forbid.data(), forbid.size());
                std::string().swap(http_buf_);
                send_raw(std::move(raw), true);
                return;
            }
            const std::string accept = ws::compute_accept_key(ws_key);
            const std::string resp =
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
            std::vector<std::byte> raw(resp.size());
            std::memcpy(raw.data(), resp.data(), resp.size());
            server_.on_ws_upgraded(self);
            if (closed_ || close_after_flush_) {
                std::string().swap(http_buf_);
                return;
            }
            send_raw(std::move(raw), false);

            const std::size_t leftover_off = header_end + 4;
            if (leftover_off < http_buf_.size()) {
                const auto* ptr = reinterpret_cast<const std::byte*>(http_buf_.data() + leftover_off);
                handle_ws_bytes(self, std::span<const std::byte>(ptr, http_buf_.size() - leftover_off));
            }
            std::string().swap(http_buf_);
            return;
        }

        const std::string_view html = ws::mobile_chat_html();
        const std::string resp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html; charset=utf-8\r\n"
            "Cache-Control: no-store\r\n"
            "Content-Length: " + std::to_string(html.size()) + "\r\n"
            "Connection: close\r\n\r\n";
        std::vector<std::byte> raw;
        raw.reserve(resp.size() + html.size());
        const auto* rptr = reinterpret_cast<const std::byte*>(resp.data());
        raw.insert(raw.end(), rptr, rptr + resp.size());
        const auto* hptr = reinterpret_cast<const std::byte*>(html.data());
        raw.insert(raw.end(), hptr, hptr + html.size());
        std::string().swap(http_buf_);
        send_raw(std::move(raw), true);
    }

    void handle_ws_bytes(const std::shared_ptr<Session>& self, std::span<const std::byte> chunk) {
        ws_parser_.feed(chunk);
        auto frames = ws_parser_.drain();
        if (!frames) {
            server_.record_event(PacketDirection::System, info_, FrameType::Error, chunk.size(),
                                 "WebSocket protocol error: " + frames.error());
            terminate("WebSocket protocol error");
            return;
        }
        for (const auto& wf : *frames) {
            if (wf.opcode == ws::Opcode::Close) {
                terminate("WebSocket client closed");
                return;
            }
            if (wf.opcode == ws::Opcode::Ping) {
                send_raw(ws::encode_ws_frame(ws::Opcode::Pong, wf.payload), false);
                continue;
            }
            if (wf.opcode != ws::Opcode::Text) {
                continue;
            }
            auto obj = ws::parse_flat_json_object(wf.payload);
            if (!obj) {
                send_frame(FrameType::Error, {"BAD_JSON", obj.error()});
                continue;
            }
            const auto& m = *obj;
            auto get = [&](const char* k) -> std::string {
                auto it = m.find(k);
                return (it != m.end()) ? it->second : std::string{};
            };
            const std::string t = get("type");
            info_.msgs_sent += 1;
            server_.total_frames_in_ += 1;
            const std::size_t raw_bytes = wf.payload.size() + 6;
            if (t == "hello") {
                server_.on_session_fields(self, FrameType::Hello, {get("name"), get("room")}, raw_bytes);
            } else if (t == "chat") {
                server_.on_session_fields(self, FrameType::ChatMsg, {get("room"), get("text")}, raw_bytes);
            } else if (t == "dm") {
                server_.on_session_fields(self, FrameType::DirectMsg, {get("target"), get("text")}, raw_bytes);
            } else if (t == "join") {
                server_.on_session_fields(self, FrameType::JoinRoom, {get("room")}, raw_bytes);
            } else if (t == "leave") {
                server_.on_session_fields(self, FrameType::LeaveRoom, {get("room")}, raw_bytes);
            } else if (t == "nick") {
                server_.on_session_fields(self, FrameType::NickChange, {get("name")}, raw_bytes);
            } else if (t == "typing") {
                server_.on_session_fields(self, FrameType::Typing, {get("room"), get("active")}, raw_bytes);
            } else if (t == "ping") {
                server_.on_session_fields(self, FrameType::Ping, {get("nonce")}, raw_bytes);
            } else if (t == "pong") {
                server_.on_session_fields(self, FrameType::Pong, {get("nonce")}, raw_bytes);
            } else {
                send_frame(FrameType::Error, {"UNSUPPORTED", "Unknown WebSocket message type"});
            }
            if (closed_ || close_after_flush_) {
                return;
            }
        }
    }

    void terminate(std::string_view reason) {
        if (closed_) {
            return;
        }
        close_now();
        if (is_temp_) {
            server_.on_temp_session_closed(shared_from_this());
        } else {
            server_.on_session_closed(info_.id, reason);
        }
    }

    void do_read() {
        auto self = shared_from_this();
        socket_.async_read_some(
            asio::buffer(read_buf_),
            [this, self](asio::error_code ec, std::size_t bytes_transferred) {
                if (closed_ || close_after_flush_) {
                    return;
                }
                if (ec) {
                    const std::string reason = (ec == asio::error::eof) ? "Disconnected cleanly" : ec.message();
                    terminate(reason);
                    return;
                }
                const auto chunk = std::span<const std::byte>(read_buf_.data(), bytes_transferred);
                if (mode_ == Mode::HttpHandshake) {
                    handle_http_bytes(self, chunk);
                    if (!closed_ && !close_after_flush_) {
                        do_read();
                    }
                    return;
                }

                info_.bytes_in += bytes_transferred;
                server_.total_bytes_in_ += bytes_transferred;

                if (mode_ == Mode::WebSocket) {
                    handle_ws_bytes(self, chunk);
                    if (!closed_ && !close_after_flush_) {
                        do_read();
                    }
                    return;
                }

                parser_.feed(chunk);
                auto frames = parser_.drain();
                if (!frames) {
                    server_.record_event(PacketDirection::System, info_, FrameType::Error, bytes_transferred,
                                         "Protocol violation: " + frames.error());
                    send_frame(FrameType::Error, {"PROTOCOL", frames.error()}, true);
                    return;
                }
                for (const auto& frame : *frames) {
                    info_.msgs_sent += 1;
                    server_.total_frames_in_ += 1;
                    server_.on_session_frame(self, frame.type, frame.payload);
                    if (closed_ || close_after_flush_) {
                        return;
                    }
                }
                if (!closed_ && !close_after_flush_) {
                    do_read();
                }
            });
    }

    void do_write() {
        auto self = shared_from_this();
        asio::async_write(
            socket_,
            asio::buffer(write_queue_.front()),
            [this, self](asio::error_code ec, std::size_t) {
                if (closed_) {
                    return;
                }
                if (ec) {
                    terminate("Write error: " + ec.message());
                    return;
                }
                if (write_queue_bytes_ >= write_queue_.front().size()) {
                    write_queue_bytes_ -= write_queue_.front().size();
                } else {
                    write_queue_bytes_ = 0;
                }
                write_queue_.pop_front();
                if (!write_queue_.empty()) {
                    do_write();
                } else if (close_after_flush_) {
                    terminate("Disconnected by server");
                }
            });
    }

    asio::ip::tcp::socket socket_;
    ChatServer& server_;
    bool is_temp_ = false;
    Mode mode_ = Mode::BinaryTcp;
    ClientInfo info_;
    bool welcomed_ = false;
    bool closed_ = false;
    bool close_after_flush_ = false;
    std::array<std::byte, 4096> read_buf_{};
    FrameParser parser_;
    ws::WsParser ws_parser_{true};
    std::string http_buf_;
    std::deque<std::vector<std::byte>> write_queue_;
    std::size_t write_queue_bytes_ = 0;
};

// ---------------------------------------------------------------------------
// ChatServer lifecycle
// ---------------------------------------------------------------------------
ChatServer::ChatServer(ServerConfig config)
    : config_(std::move(config)),
      msgs_per_sec_buckets_(60, 0.0f) {
    store_ = std::make_unique<SqliteStore>(config_.db_path);
    reload_store_caches();
}

ChatServer::~ChatServer() {
    stop();
}

void ChatServer::start() {
    std::lock_guard<std::mutex> lc_lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    if (io_thread_.joinable()) {
        io_thread_.join();
    }

    io_context_.restart();
    const auto addr = asio::ip::make_address(config_.bind_host);
    const asio::ip::tcp::endpoint endpoint(addr, config_.port);

    acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_context_);
    try {
        acceptor_->open(endpoint.protocol());
        acceptor_->set_option(asio::socket_base::reuse_address(true));
        acceptor_->bind(endpoint);
        acceptor_->listen(asio::socket_base::max_listen_connections);

        actual_port_.store(acceptor_->local_endpoint().port(), std::memory_order_release);
        lan_ip_ = ws::detect_lan_ipv4();

        if (config_.enable_web) {
            const asio::ip::tcp::endpoint web_ep(addr, config_.web_port);
            web_acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_context_);
            web_acceptor_->open(web_ep.protocol());
            web_acceptor_->set_option(asio::socket_base::reuse_address(true));
            web_acceptor_->bind(web_ep);
            web_acceptor_->listen(asio::socket_base::max_listen_connections);
            actual_web_port_.store(web_acceptor_->local_endpoint().port(), std::memory_order_release);
        } else {
            web_acceptor_.reset();
            actual_web_port_.store(0, std::memory_order_release);
        }
    } catch (...) {
        asio::error_code ec;
        if (web_acceptor_) { web_acceptor_->close(ec); web_acceptor_.reset(); }
        if (acceptor_) { acceptor_->close(ec); acceptor_.reset(); }
        actual_port_.store(0, std::memory_order_release);
        actual_web_port_.store(0, std::memory_order_release);
        throw;
    }

    started_at_ms_ = now_steady_ms();
    running_.store(true, std::memory_order_release);

    accept_backoff_timer_ = std::make_unique<asio::steady_timer>(io_context_);
    web_backoff_timer_ = std::make_unique<asio::steady_timer>(io_context_);
    heartbeat_timer_ = std::make_unique<asio::steady_timer>(io_context_);
    metrics_timer_ = std::make_unique<asio::steady_timer>(io_context_);

    reload_store_caches();

    ClientInfo sys_info;
    sys_info.username = "SERVER";
    sys_info.ip = config_.bind_host;
    sys_info.port = actual_port_.load(std::memory_order_relaxed);
    sys_info.endpoint = sys_info.ip + ":" + std::to_string(sys_info.port);
    std::string start_msg = "Listening on " + sys_info.endpoint + " (SQLite WAL: " + config_.db_path + ")";
    if (const auto wp = actual_web_port_.load(std::memory_order_relaxed); wp != 0) {
        const std::string display_ip = (config_.bind_host == "0.0.0.0") ? lan_ip_ : config_.bind_host;
        start_msg += " | Phone/Web: http://" + display_ip + ":" + std::to_string(wp);
    }
    record_event(PacketDirection::System, sys_info, FrameType::ServerNotice, 0, std::move(start_msg));
    refresh_snapshot();

    start_accept();
    if (web_acceptor_) {
        start_web_accept();
    }
    schedule_heartbeat();
    schedule_metrics_tick();

    io_thread_ = std::jthread([this]() {
        io_thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
        while (running_.load(std::memory_order_acquire)) {
            try {
                io_context_.run();
                break;
            } catch (const std::exception& ex) {
                ClientInfo sys;
                sys.username = "SERVER";
                sys.ip = config_.bind_host;
                sys.port = actual_port_.load(std::memory_order_relaxed);
                record_event(PacketDirection::System, sys, FrameType::Error, 0,
                             std::string("Recovered from IO error: ") + ex.what());
                refresh_snapshot();
                if (io_context_.stopped()) {
                    io_context_.restart();
                }
            }
        }
        io_thread_id_.store(std::thread::id{}, std::memory_order_release);
    });
}

void ChatServer::stop() {
    if (io_thread_id_.load(std::memory_order_acquire) == std::this_thread::get_id()) {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (accept_backoff_timer_) accept_backoff_timer_->cancel();
        if (web_backoff_timer_) web_backoff_timer_->cancel();
        if (heartbeat_timer_) heartbeat_timer_->cancel();
        if (metrics_timer_) metrics_timer_->cancel();
        if (acceptor_) {
            asio::error_code ec;
            acceptor_->close(ec);
        }
        if (web_acceptor_) {
            asio::error_code ec;
            web_acceptor_->close(ec);
        }
        for (auto& [id, session] : sessions_) session->close_now();
        sessions_.clear();
        for (const auto& s : temp_sessions_) s->close_now();
        temp_sessions_.clear();
        actual_port_.store(0, std::memory_order_release);
        actual_web_port_.store(0, std::memory_order_release);
        refresh_snapshot();
        return;
    }

    std::lock_guard<std::mutex> lc_lock(lifecycle_mutex_);
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (io_thread_.joinable()) {
            io_thread_.join();
        }
        return;
    }

    asio::post(io_context_, [this]() {
        if (accept_backoff_timer_) accept_backoff_timer_->cancel();
        if (web_backoff_timer_) web_backoff_timer_->cancel();
        if (heartbeat_timer_) heartbeat_timer_->cancel();
        if (metrics_timer_) metrics_timer_->cancel();
        if (acceptor_) {
            asio::error_code ec;
            acceptor_->close(ec);
        }
        if (web_acceptor_) {
            asio::error_code ec;
            web_acceptor_->close(ec);
        }
        for (auto& [id, session] : sessions_) {
            session->close_now();
        }
        sessions_.clear();
        for (const auto& s : temp_sessions_) {
            s->close_now();
        }
        temp_sessions_.clear();

        ClientInfo sys_info;
        sys_info.username = "SERVER";
        sys_info.ip = config_.bind_host;
        sys_info.port = actual_port_.load(std::memory_order_relaxed);
        record_event(PacketDirection::System, sys_info, FrameType::ServerNotice, 0, "Server stopped cleanly");
        refresh_snapshot();
    });

    if (io_thread_.joinable()) {
        io_thread_.join();
    }
    actual_port_.store(0, std::memory_order_release);
    actual_web_port_.store(0, std::memory_order_release);
}

ServerSnapshot ChatServer::snapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return snapshot_;
}

void ChatServer::set_event_callback(EventCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    event_callback_ = std::move(cb);
}

std::vector<ChatMessage> ChatServer::room_history(std::string_view room, std::size_t limit) const {
    return store_->recent_room_messages(room, limit);
}

void ChatServer::reload_store_caches() {
    rooms_cache_ = store_->list_rooms();
    bans_cache_ = store_->list_bans();
    persisted_messages_cache_ = store_->total_message_count();
}

// ---------------------------------------------------------------------------
// Accept, Heartbeat & Throughput Buckets
// ---------------------------------------------------------------------------
void ChatServer::start_accept() {
    acceptor_->async_accept([this](asio::error_code ec, asio::ip::tcp::socket socket) {
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }
        if (!ec) {
            try {
                asio::error_code ep_ec;
                const auto ep = socket.remote_endpoint(ep_ec);
                const std::string ip = ep_ec ? std::string("unknown") : ep.address().to_string();
                const std::uint16_t port = ep_ec ? 0 : ep.port();

                if (const auto ban = store_->find_ban(ip); ban.has_value()) {
                    if (temp_sessions_.size() < config_.max_temp_sessions) {
                        auto temp = std::make_shared<Session>(std::move(socket), 0, *this, true);
                        temp_sessions_.insert(temp);
                        record_event(PacketDirection::System, temp->info(), FrameType::Kicked, 0,
                                     "Rejected banned IP " + ip + ":" + std::to_string(port) + " (" + ban->reason + ")");
                        temp->send_frame(FrameType::Kicked, {"IP banned: " + ban->reason}, true);
                    } else {
                        asio::error_code cec;
                        socket.close(cec);
                    }
                } else if (sessions_.size() >= config_.max_connections) {
                    asio::error_code cec;
                    socket.close(cec);
                } else {
                    const std::uint64_t id = next_client_id_++;
                    total_connections_ += 1;
                    auto session = std::make_shared<Session>(std::move(socket), id, *this, false);
                    sessions_[id] = session;
                    record_event(PacketDirection::System, session->info(), FrameType::Hello, 0,
                                 "TCP connected from " + session->info().endpoint);
                    session->start();
                }
                refresh_snapshot();
            } catch (const std::exception& ex) {
                ClientInfo sys;
                sys.username = "SERVER";
                record_event(PacketDirection::System, sys, FrameType::Error, 0,
                             std::string("Accept error: ") + ex.what());
            }
            if (running_.load(std::memory_order_acquire) && acceptor_ && acceptor_->is_open()) {
                start_accept();
            }
        } else if (ec != asio::error::operation_aborted && acceptor_ && acceptor_->is_open()) {
            // Brief backoff avoids 100% CPU spin on persistent accept errors (e.g. EMFILE)
            accept_backoff_timer_->expires_after(std::chrono::milliseconds(50));
            accept_backoff_timer_->async_wait([this](asio::error_code tec) {
                if (!tec && running_.load(std::memory_order_acquire) && acceptor_ && acceptor_->is_open()) {
                    start_accept();
                }
            });
        }
    });
}

void ChatServer::start_web_accept() {
    web_acceptor_->async_accept([this](asio::error_code ec, asio::ip::tcp::socket socket) {
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }
        if (!ec) {
            try {
                asio::error_code ep_ec;
                const auto ep = socket.remote_endpoint(ep_ec);
                const std::string ip = ep_ec ? std::string("unknown") : ep.address().to_string();

                if (const auto ban = store_->find_ban(ip); ban.has_value() ||
                    temp_sessions_.size() >= config_.max_temp_sessions ||
                    sessions_.size() >= config_.max_connections) {
                    asio::error_code cec;
                    socket.close(cec);
                } else {
                    auto temp = std::make_shared<Session>(
                        std::move(socket), 0, *this, true, Session::Mode::HttpHandshake);
                    temp_sessions_.insert(temp);
                    temp->start();
                }
            } catch (...) {
                asio::error_code cec;
                socket.close(cec);
            }
            if (running_.load(std::memory_order_acquire) && web_acceptor_ && web_acceptor_->is_open()) {
                start_web_accept();
            }
        } else if (ec != asio::error::operation_aborted && web_acceptor_ && web_acceptor_->is_open()) {
            web_backoff_timer_->expires_after(std::chrono::milliseconds(50));
            web_backoff_timer_->async_wait([this](asio::error_code tec) {
                if (!tec && running_.load(std::memory_order_acquire) && web_acceptor_ && web_acceptor_->is_open()) {
                    start_web_accept();
                }
            });
        }
    });
}

void ChatServer::on_ws_upgraded(const std::shared_ptr<Session>& session) {
    temp_sessions_.erase(session);
    const std::uint64_t id = next_client_id_++;
    total_connections_ += 1;
    session->promote_to_ws_client(id);
    sessions_[id] = session;
    record_event(PacketDirection::System, session->info(), FrameType::Hello, 0,
                 "WebSocket connected from " + session->info().endpoint);
    refresh_snapshot();
}

void ChatServer::schedule_heartbeat() {
    if (!running_.load(std::memory_order_acquire) || config_.heartbeat_interval_ms == 0) {
        return;
    }
    heartbeat_timer_->expires_after(std::chrono::milliseconds(config_.heartbeat_interval_ms));
    heartbeat_timer_->async_wait([this](asio::error_code ec) {
        if (ec || !running_.load(std::memory_order_acquire)) {
            return;
        }
        const std::string nonce = std::to_string(now_steady_ms());
        std::vector<std::shared_ptr<Session>> targets;
        targets.reserve(sessions_.size());
        for (const auto& [id, session] : sessions_) {
            if (session->welcomed()) {
                targets.push_back(session);
            }
        }
        for (const auto& session : targets) {
            session->send_frame(FrameType::Ping, {nonce});
        }
        schedule_heartbeat();
    });
}

void ChatServer::schedule_metrics_tick() {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    metrics_timer_->expires_after(std::chrono::seconds(1));
    metrics_timer_->async_wait([this](asio::error_code ec) {
        if (ec || !running_.load(std::memory_order_acquire)) {
            return;
        }
        msgs_per_sec_buckets_.push_back(static_cast<float>(current_sec_msgs_));
        if (msgs_per_sec_buckets_.size() > 60) {
            msgs_per_sec_buckets_.pop_front();
        }
        current_sec_msgs_ = 0;
        refresh_snapshot();
        schedule_metrics_tick();
    });
}

// ---------------------------------------------------------------------------
// Inbound Frame Dispatch
// ---------------------------------------------------------------------------
void ChatServer::on_session_frame(
    const std::shared_ptr<Session>& session, FrameType type, const std::vector<std::byte>& payload) {
    auto fields_res = decode_fields(payload);
    if (!fields_res) {
        session->send_frame(FrameType::Error, {"BAD_PAYLOAD", fields_res.error()});
        record_event(PacketDirection::Inbound, session->info(), type, payload.size() + 5,
                     "Malformed fields: " + fields_res.error());
        refresh_snapshot();
        return;
    }
    on_session_fields(session, type, *fields_res, payload.size() + 5);
}

void ChatServer::on_session_fields(
    const std::shared_ptr<Session>& session, FrameType type,
    const std::vector<std::string>& fields, std::size_t raw_bytes) {
    if (!session->welcomed() && type != FrameType::Hello && type != FrameType::Ping) {
        session->send_frame(FrameType::Error, {"NOT_AUTHENTICATED", "Send HELLO first"});
        return;
    }
    if (session->welcomed() && type == FrameType::Hello) {
        session->send_frame(FrameType::Error, {"ALREADY_AUTHENTICATED", "HELLO already completed"});
        record_event(PacketDirection::Inbound, session->info(), type, raw_bytes,
                     "Rejected duplicate HELLO");
        refresh_snapshot();
        return;
    }

    bool should_refresh = true;
    switch (type) {
        case FrameType::Hello:      handle_hello(session, fields); break;
        case FrameType::JoinRoom:   handle_join_room(session, fields); break;
        case FrameType::LeaveRoom:  handle_leave_room(session, fields); break;
        case FrameType::ChatMsg:    handle_chat_msg(session, fields); break;
        case FrameType::DirectMsg:  handle_direct_msg(session, fields); break;
        case FrameType::Typing:     handle_typing(session, fields); should_refresh = false; break;
        case FrameType::NickChange: handle_nick_change(session, fields); break;
        case FrameType::Ping:       handle_ping(session, fields); should_refresh = false; break;
        case FrameType::Pong:       handle_pong(session, fields); break;
        default:
            session->send_frame(FrameType::Error, {"UNSUPPORTED", "Unsupported client frame type"});
            break;
    }
    if (should_refresh) {
        refresh_snapshot();
    }
}

void ChatServer::on_session_closed(std::uint64_t client_id, std::string_view reason) {
    auto it = sessions_.find(client_id);
    if (it == sessions_.end()) {
        return;
    }
    const ClientInfo info = it->second->info();
    const bool was_welcomed = it->second->welcomed();
    sessions_.erase(it);

    record_event(PacketDirection::System, info, FrameType::ServerNotice, 0,
                 "Disconnected (" + std::string(reason) + ")");

    if (was_welcomed) {
        broadcast_to_room(
            info.room,
            FrameType::ServerNotice,
            {std::to_string(now_epoch_ms()), info.room, "info",
             info.username + " (" + info.endpoint + ") left " + info.room});
        broadcast_user_list_for_room(info.room);
        broadcast_room_list();
    }
    refresh_snapshot();
}

void ChatServer::on_temp_session_closed(const std::shared_ptr<Session>& session) {
    temp_sessions_.erase(session);
}

void ChatServer::handle_hello(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    const std::string desired = fields.empty() ? "guest" : fields[0];
    std::string room = (fields.size() >= 2 && !fields[1].empty())
                           ? normalize_room_name(fields[1])
                           : std::string("#general");

    const bool room_exists = std::any_of(rooms_cache_.begin(), rooms_cache_.end(), [&](const RoomInfo& r) {
        return r.name == room;
    });
    if (!room_exists && rooms_cache_.size() >= config_.max_rooms) {
        room = "#general";
    }

    session->info().username = make_unique_username(desired, session->info().id);
    session->info().room = room;
    session->set_welcomed(true);
    store_->ensure_room(room);
    reload_store_caches();

    record_event(PacketDirection::Inbound, session->info(), FrameType::Hello,
                 desired.size() + room.size() + 11,
                 "Joined as '" + session->info().username + "' in " + room);

    session->send_frame(
        FrameType::Welcome,
        {std::to_string(session->info().id),
         session->info().username,
         room,
         "Connected to ChatRoom C++23 Server (" + session->info().endpoint + ")"});

    send_room_history(session, room);

    // Replay recent DMs involving this user (client_id "0" signals historical replay to UI)
    const auto dms = store_->recent_direct_messages_for(session->info().username, 50);
    for (const auto& dm : dms) {
        session->send_frame(
            FrameType::DirectMsg,
            {std::to_string(dm.id),
             std::to_string(dm.timestamp_ms),
             "0",
             dm.sender_name,
             dm.sender_endpoint,
             dm.target_user,
             dm.body});
    }

    broadcast_to_room(
        room,
        FrameType::ServerNotice,
        {std::to_string(now_epoch_ms()), room, "info",
         session->info().username + " (" + session->info().endpoint + ") joined " + room});

    broadcast_user_list_for_room(room);
    broadcast_room_list();
}

void ChatServer::handle_join_room(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    if (fields.empty()) {
        session->send_frame(FrameType::Error, {"BAD_ROOM", "Room name required"});
        return;
    }
    const std::string new_room = normalize_room_name(fields[0]);
    const std::string old_room = session->info().room;

    const bool room_exists = std::any_of(rooms_cache_.begin(), rooms_cache_.end(), [&](const RoomInfo& r) {
        return r.name == new_room;
    });
    if (!room_exists && rooms_cache_.size() >= config_.max_rooms) {
        session->send_frame(FrameType::Error, {"ROOM_LIMIT", "Maximum room count reached"});
        return;
    }

    store_->ensure_room(new_room);
    reload_store_caches();

    record_event(PacketDirection::Inbound, session->info(), FrameType::JoinRoom, new_room.size() + 7,
                 old_room + " -> " + new_room);

    if (new_room == old_room) {
        session->send_frame(FrameType::JoinRoom, {new_room, ""});
        broadcast_user_list_for_room(new_room);
        return;
    }

    session->info().room = new_room;
    session->send_frame(FrameType::JoinRoom, {new_room, ""});
    send_room_history(session, new_room);

    broadcast_to_room(
        old_room,
        FrameType::ServerNotice,
        {std::to_string(now_epoch_ms()), old_room, "info",
         session->info().username + " moved to " + new_room});
    broadcast_to_room(
        new_room,
        FrameType::ServerNotice,
        {std::to_string(now_epoch_ms()), new_room, "info",
         session->info().username + " (" + session->info().endpoint + ") joined " + new_room});

    broadcast_user_list_for_room(old_room);
    broadcast_user_list_for_room(new_room);
    broadcast_room_list();
}

void ChatServer::handle_leave_room(const std::shared_ptr<Session>& session, const std::vector<std::string>&) {
    if (session->info().room != "#general") {
        handle_join_room(session, {"#general"});
    }
}

void ChatServer::handle_chat_msg(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    if (fields.size() < 2) {
        session->send_frame(FrameType::Error, {"BAD_MSG", "Expected [room, text]"});
        return;
    }
    if (session->info().muted) {
        session->send_frame(
            FrameType::ServerNotice,
            {std::to_string(now_epoch_ms()), session->info().room, "warn",
             "You are muted by the server administrator."});
        record_event(PacketDirection::Inbound, session->info(), FrameType::ChatMsg, fields[1].size(),
                     "[BLOCKED - MUTED] " + truncate_utf8_preview(fields[1]));
        return;
    }

    const std::string room = fields[0].empty() ? session->info().room : normalize_room_name(fields[0]);
    if (room != session->info().room) {
        session->send_frame(FrameType::Error, {"NOT_IN_ROOM", "Join " + room + " before posting there"});
        record_event(PacketDirection::Inbound, session->info(), FrameType::ChatMsg, fields[1].size(),
                     "[BLOCKED - NOT IN " + room + "]");
        return;
    }

    const std::string text = sanitize_display_text(fields[1]);
    if (text.empty()) {
        return;
    }

    const std::int64_t ts = now_epoch_ms();
    const std::int64_t msg_id = store_->append_room_message(
        ts, room, session->info().username, session->info().endpoint, text);
    persisted_messages_cache_ += 1;
    for (auto& r : rooms_cache_) {
        if (r.name == room) {
            r.total_messages += 1;
            break;
        }
    }
    current_sec_msgs_ += 1;

    record_event(PacketDirection::Inbound, session->info(), FrameType::ChatMsg,
                 room.size() + text.size() + 15,
                 room + ": \"" + truncate_utf8_preview(text) + "\"");

    broadcast_to_room(
        room,
        FrameType::ChatMsg,
        {std::to_string(msg_id),
         std::to_string(ts),
         room,
         std::to_string(session->info().id),
         session->info().username,
         session->info().endpoint,
         text});
    broadcast_room_list();
}

void ChatServer::handle_direct_msg(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    if (fields.size() < 2) {
        session->send_frame(FrameType::Error, {"BAD_DM", "Expected [target_user, text]"});
        return;
    }
    if (session->info().muted) {
        session->send_frame(
            FrameType::ServerNotice,
            {std::to_string(now_epoch_ms()), "", "warn", "You are muted by the server administrator."});
        return;
    }
    const std::string target_name = normalize_username(fields[0]);
    const std::string text = sanitize_display_text(fields[1]);
    if (text.empty()) {
        return;
    }
    auto target = find_session_by_name(target_name);
    if (!target) {
        session->send_frame(FrameType::Error, {"USER_NOT_FOUND", "User '" + target_name + "' is not online"});
        record_event(PacketDirection::Inbound, session->info(), FrameType::DirectMsg, text.size(),
                     "DM to offline user @" + target_name);
        return;
    }

    const std::int64_t ts = now_epoch_ms();
    const std::int64_t msg_id = store_->append_direct_message(
        ts, session->info().username, session->info().endpoint, target->info().username, text);
    persisted_messages_cache_ += 1;
    current_sec_msgs_ += 1;

    record_event(PacketDirection::Inbound, session->info(), FrameType::DirectMsg,
                 target_name.size() + text.size() + 15,
                 "DM -> @" + target->info().username + " (" + target->info().endpoint + "): \"" +
                     truncate_utf8_preview(text) + "\"");

    const std::vector<std::string> out_fields = {
        std::to_string(msg_id),
        std::to_string(ts),
        std::to_string(session->info().id),
        session->info().username,
        session->info().endpoint,
        target->info().username,
        text};

    target->send_frame(FrameType::DirectMsg, out_fields);
    if (target->info().id != session->info().id) {
        session->send_frame(FrameType::DirectMsg, out_fields);
    }
}

void ChatServer::handle_typing(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    const std::string room = (!fields.empty() && !fields[0].empty())
                                 ? normalize_room_name(fields[0])
                                 : session->info().room;
    if (room != session->info().room) {
        return;
    }
    const std::string active = (fields.size() >= 2 && fields[1] == "1") ? "1" : "0";
    broadcast_to_room(room, FrameType::Typing, {room, session->info().username, active}, session->info().id);
}

void ChatServer::handle_nick_change(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    if (fields.empty()) {
        session->send_frame(FrameType::Error, {"BAD_NICK", "New nickname required"});
        return;
    }
    const std::string old_name = session->info().username;
    const std::string new_name = make_unique_username(fields[0], session->info().id);
    session->info().username = new_name;

    record_event(PacketDirection::Inbound, session->info(), FrameType::NickChange, new_name.size() + 7,
                 old_name + " -> " + new_name);

    broadcast_to_all(FrameType::NickChange, {std::to_string(session->info().id), old_name, new_name});
    broadcast_to_room(
        session->info().room,
        FrameType::ServerNotice,
        {std::to_string(now_epoch_ms()), session->info().room, "info",
         old_name + " is now known as " + new_name});
    broadcast_user_list_for_room(session->info().room);
}

void ChatServer::handle_ping(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    std::string nonce = fields.empty() ? std::to_string(now_steady_ms()) : fields[0];
    if (nonce.size() > 128) {
        nonce.resize(128);
    }
    session->send_frame(FrameType::Pong, {nonce});
}

void ChatServer::handle_pong(const std::shared_ptr<Session>& session, const std::vector<std::string>& fields) {
    if (fields.empty()) {
        return;
    }
    try {
        const std::int64_t sent_ms = std::stoll(fields[0]);
        const std::int64_t now_ms = now_steady_ms();
        if (sent_ms >= 0 && sent_ms <= now_ms) {
            const std::int64_t delta = now_ms - sent_ms;
            session->info().rtt_ms = static_cast<std::int32_t>(std::min<std::int64_t>(delta, 99999));
        }
    } catch (...) {
        // Ignore malformed nonce
    }
}

// ---------------------------------------------------------------------------
// Thread-Safe Admin Controls
// ---------------------------------------------------------------------------
void ChatServer::create_room(std::string room_name, std::string topic) {
    asio::post(io_context_, [this, room = normalize_room_name(room_name), t = sanitize_display_text(topic)]() {
        store_->ensure_room(room, t);
        reload_store_caches();
        ClientInfo sys;
        sys.username = "ADMIN";
        sys.ip = config_.bind_host;
        sys.port = actual_port_.load(std::memory_order_relaxed);
        sys.room = room;
        record_event(PacketDirection::System, sys, FrameType::RoomList, 0, "Created room " + room);
        broadcast_room_list();
        refresh_snapshot();
    });
}

void ChatServer::broadcast_notice(std::string room_or_empty, std::string text, std::string severity) {
    asio::post(io_context_, [this, room = std::move(room_or_empty), raw_msg = std::move(text), sev = std::move(severity)]() {
        const std::string msg = sanitize_display_text(raw_msg);
        if (msg.empty()) {
            return;
        }
        const std::string norm_room = room.empty() ? std::string{} : normalize_room_name(room);
        const std::vector<std::string> fields = {std::to_string(now_epoch_ms()), norm_room, sev, msg};

        ClientInfo sys;
        sys.username = "ADMIN";
        sys.ip = config_.bind_host;
        sys.port = actual_port_.load(std::memory_order_relaxed);
        sys.room = norm_room.empty() ? "ALL" : norm_room;
        record_event(PacketDirection::Outbound, sys, FrameType::ServerNotice, msg.size(),
                     (norm_room.empty() ? "[ALL] " : "[" + norm_room + "] ") + truncate_utf8_preview(msg));

        if (norm_room.empty()) {
            broadcast_to_all(FrameType::ServerNotice, fields);
        } else {
            broadcast_to_room(norm_room, FrameType::ServerNotice, fields);
        }
        refresh_snapshot();
    });
}

void ChatServer::send_admin_dm(std::uint64_t client_id, std::string text) {
    asio::post(io_context_, [this, client_id, raw_msg = std::move(text)]() {
        const std::string msg = sanitize_display_text(raw_msg);
        auto it = sessions_.find(client_id);
        if (it == sessions_.end() || msg.empty()) {
            return;
        }
        it->second->send_frame(
            FrameType::ServerNotice,
            {std::to_string(now_epoch_ms()), it->second->info().room, "warn", "[ADMIN WARNING] " + msg});
        record_event(PacketDirection::Outbound, it->second->info(), FrameType::ServerNotice, msg.size(),
                     "Admin warning -> " + it->second->info().username + ": " + truncate_utf8_preview(msg));
        refresh_snapshot();
    });
}

void ChatServer::kick_client(std::uint64_t client_id, std::string reason) {
    asio::post(io_context_, [this, client_id, raw_why = std::move(reason)]() {
        const std::string why = sanitize_display_text(raw_why);
        auto it = sessions_.find(client_id);
        if (it == sessions_.end()) {
            return;
        }
        auto session = it->second;
        record_event(PacketDirection::Outbound, session->info(), FrameType::Kicked, why.size(),
                     "Kicked " + session->info().username + " (" + session->info().endpoint + "): " + why);
        session->send_frame(FrameType::Kicked, {why}, true);
        refresh_snapshot();
    });
}

void ChatServer::set_muted(std::uint64_t client_id, bool muted) {
    asio::post(io_context_, [this, client_id, muted]() {
        auto it = sessions_.find(client_id);
        if (it == sessions_.end()) {
            return;
        }
        auto& session = it->second;
        session->info().muted = muted;
        session->send_frame(
            FrameType::ServerNotice,
            {std::to_string(now_epoch_ms()), session->info().room, "warn",
             muted ? "You have been muted by the server administrator."
                   : "You have been unmuted by the server administrator."});
        record_event(PacketDirection::System, session->info(), FrameType::ServerNotice, 0,
                     (muted ? "Muted " : "Unmuted ") + session->info().username + " (" + session->info().endpoint + ")");
        broadcast_user_list_for_room(session->info().room);
        refresh_snapshot();
    });
}

void ChatServer::ban_ip(std::string ip, std::string reason) {
    asio::post(io_context_, [this, target_ip = std::move(ip), raw_why = std::move(reason)]() {
        if (target_ip.empty()) {
            return;
        }
        const std::string why = sanitize_display_text(raw_why);
        store_->ban_ip(target_ip, why, now_epoch_ms());
        bans_cache_ = store_->list_bans();
        ClientInfo sys;
        sys.username = "ADMIN";
        sys.ip = target_ip;
        record_event(PacketDirection::System, sys, FrameType::Kicked, why.size(),
                     "Banned IP " + target_ip + ": " + why);
        std::vector<std::shared_ptr<Session>> to_kick;
        for (const auto& [id, session] : sessions_) {
            if (session->info().ip == target_ip) {
                to_kick.push_back(session);
            }
        }
        for (const auto& session : to_kick) {
            session->send_frame(FrameType::Kicked, {"IP banned: " + why}, true);
        }
        // Also evict any unupgraded HTTP sockets from the banned IP
        std::vector<std::shared_ptr<Session>> temp_evict;
        for (const auto& ts : temp_sessions_) {
            if (ts->info().ip == target_ip) {
                temp_evict.push_back(ts);
            }
        }
        for (const auto& ts : temp_evict) {
            ts->close_now();
            temp_sessions_.erase(ts);
        }
        refresh_snapshot();
    });
}

void ChatServer::unban_ip(std::string ip) {
    asio::post(io_context_, [this, target_ip = std::move(ip)]() {
        if (store_->unban_ip(target_ip)) {
            bans_cache_ = store_->list_bans();
            ClientInfo sys;
            sys.username = "ADMIN";
            sys.ip = target_ip;
            record_event(PacketDirection::System, sys, FrameType::ServerNotice, 0, "Unbanned IP " + target_ip);
            refresh_snapshot();
        }
    });
}

void ChatServer::kick_all(std::string reason) {
    asio::post(io_context_, [this, raw_why = std::move(reason)]() {
        const std::string why = sanitize_display_text(raw_why);
        std::vector<std::shared_ptr<Session>> targets;
        targets.reserve(sessions_.size());
        for (const auto& [id, session] : sessions_) {
            targets.push_back(session);
        }
        for (const auto& session : targets) {
            session->send_frame(FrameType::Kicked, {why}, true);
        }
        refresh_snapshot();
    });
}

// ---------------------------------------------------------------------------
// Helpers & Telemetry Snapshot
// ---------------------------------------------------------------------------
std::string ChatServer::make_unique_username(std::string_view desired, std::uint64_t ignore_id) const {
    const std::string base = normalize_username(desired);
    auto in_use = [&](std::string_view candidate) {
        for (const auto& [id, sess] : sessions_) {
            if (id != ignore_id && sess->welcomed() && iequals(sess->info().username, candidate)) {
                return true;
            }
        }
        return false;
    };

    if (!in_use(base)) {
        return base;
    }
    for (int suffix = 2; suffix < 10000; ++suffix) {
        std::string candidate = base + "_" + std::to_string(suffix);
        if (!in_use(candidate)) {
            return candidate;
        }
    }
    return base + "_" + std::to_string(ignore_id);
}

std::shared_ptr<ChatServer::Session> ChatServer::find_session_by_name(std::string_view username) const {
    for (const auto& [id, sess] : sessions_) {
        if (sess->welcomed() && iequals(sess->info().username, username)) {
            return sess;
        }
    }
    return nullptr;
}

void ChatServer::broadcast_to_room(
    std::string_view room, FrameType type, const std::vector<std::string>& fields, std::uint64_t exclude_id) {
    std::vector<std::shared_ptr<Session>> targets;
    targets.reserve(sessions_.size());
    for (const auto& [id, session] : sessions_) {
        if (id != exclude_id && session->welcomed() && session->info().room == room) {
            targets.push_back(session);
        }
    }
    for (const auto& session : targets) {
        session->send_frame(type, fields);
    }
}

void ChatServer::broadcast_to_all(FrameType type, const std::vector<std::string>& fields) {
    std::vector<std::shared_ptr<Session>> targets;
    targets.reserve(sessions_.size());
    for (const auto& [id, session] : sessions_) {
        if (session->welcomed()) {
            targets.push_back(session);
        }
    }
    for (const auto& session : targets) {
        session->send_frame(type, fields);
    }
}

void ChatServer::broadcast_user_list_for_room(std::string_view room) {
    std::vector<ClientInfo> sorted;
    sorted.reserve(sessions_.size());
    for (const auto& [id, sess] : sessions_) {
        if (sess->welcomed()) {
            sorted.push_back(sess->info());
        }
    }
    std::sort(sorted.begin(), sorted.end(), [](const ClientInfo& a, const ClientInfo& b) {
        return a.id < b.id;
    });

    constexpr std::size_t kSafePayloadBytes = 52 * 1024;
    std::vector<std::string> fields;
    fields.push_back(std::string(room));
    std::size_t approx = 8 + room.size();
    for (const auto& c : sorted) {
        const std::string id_s = std::to_string(c.id);
        const std::size_t entry = 20 + id_s.size() + c.username.size() + c.endpoint.size() + c.room.size() + 1;
        if (approx + entry > kSafePayloadBytes || fields.size() + 5 > kMaxFieldCount) {
            break;
        }
        fields.push_back(id_s);
        fields.push_back(c.username);
        fields.push_back(c.endpoint);
        fields.push_back(c.room);
        fields.push_back(c.muted ? "1" : "0");
        approx += entry;
    }
    broadcast_to_all(FrameType::UserList, fields);
}

void ChatServer::broadcast_room_list() {
    std::unordered_map<std::string, std::size_t> counts;
    for (const auto& [id, sess] : sessions_) {
        if (sess->welcomed()) {
            counts[sess->info().room] += 1;
        }
    }
    constexpr std::size_t kSafePayloadBytes = 52 * 1024;
    std::vector<std::string> fields;
    std::size_t approx = 4;
    for (const auto& r : rooms_cache_) {
        const std::string mem_s = std::to_string(counts[r.name]);
        const std::string msg_s = std::to_string(r.total_messages);
        const std::size_t entry = 12 + r.name.size() + mem_s.size() + msg_s.size();
        if (approx + entry > kSafePayloadBytes || fields.size() + 3 > kMaxFieldCount) {
            break;
        }
        fields.push_back(r.name);
        fields.push_back(mem_s);
        fields.push_back(msg_s);
        approx += entry;
    }
    broadcast_to_all(FrameType::RoomList, fields);
}

void ChatServer::send_room_history(const std::shared_ptr<Session>& session, std::string_view room) {
    const auto history = store_->recent_room_messages(room, config_.history_replay_limit);
    constexpr std::size_t kSafeBatchBytes = 48 * 1024;
    std::vector<std::string> fields;
    fields.push_back(std::string(room));
    std::size_t batch_bytes = 8 + room.size();
    bool sent_any = false;

    for (const auto& m : history) {
        const std::string id_s = std::to_string(m.id);
        const std::string ts_s = std::to_string(m.timestamp_ms);
        const std::size_t entry_bytes = 20 + id_s.size() + ts_s.size() +
                                        m.sender_name.size() + m.sender_endpoint.size() + m.body.size();
        if (fields.size() > 1 && (batch_bytes + entry_bytes > kSafeBatchBytes || fields.size() + 5 > kMaxFieldCount)) {
            session->send_frame(FrameType::HistoryBatch, fields);
            sent_any = true;
            fields.clear();
            fields.push_back(std::string(room));
            batch_bytes = 8 + room.size();
        }
        if (entry_bytes > kMaxFrameBodyBytes - 256) {
            continue;
        }
        fields.push_back(id_s);
        fields.push_back(ts_s);
        fields.push_back(m.sender_name);
        fields.push_back(m.sender_endpoint);
        fields.push_back(m.body);
        batch_bytes += entry_bytes;
    }

    if (fields.size() > 1 || !sent_any) {
        session->send_frame(FrameType::HistoryBatch, fields);
    }
}

void ChatServer::record_event(
    PacketDirection dir, const ClientInfo& info, FrameType type, std::size_t bytes, std::string summary) {
    PacketEvent ev;
    ev.seq = next_event_seq_++;
    ev.timestamp_ms = now_epoch_ms();
    ev.direction = dir;
    ev.client_id = info.id;
    ev.username = info.username;
    ev.ip = info.ip;
    ev.port = info.port;
    ev.room = info.room;
    ev.frame_type = type;
    ev.bytes = bytes;
    ev.summary = std::move(summary);

    events_.push_back(ev);
    while (events_.size() > config_.max_event_log) {
        events_.pop_front();
    }

    EventCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = event_callback_;
    }
    if (cb) {
        cb(ev);
    }
}

void ChatServer::refresh_snapshot() {
    ServerSnapshot next;
    next.running = running_.load(std::memory_order_acquire);
    next.bind_host = config_.bind_host;
    next.listen_port = actual_port_.load(std::memory_order_acquire);
    next.web_port = actual_web_port_.load(std::memory_order_acquire);
    next.lan_ip = lan_ip_;
    next.db_path = config_.db_path;
    next.started_at_ms = started_at_ms_;
    next.total_connections = total_connections_;
    next.total_frames_in = total_frames_in_;
    next.total_frames_out = total_frames_out_;
    next.total_bytes_in = total_bytes_in_;
    next.total_bytes_out = total_bytes_out_;
    next.persisted_messages = persisted_messages_cache_;

    std::unordered_map<std::string, std::size_t> room_counts;
    next.clients.reserve(sessions_.size());
    for (const auto& [id, sess] : sessions_) {
        next.clients.push_back(sess->info());
        if (sess->welcomed()) {
            room_counts[sess->info().room] += 1;
        }
    }
    std::sort(next.clients.begin(), next.clients.end(), [](const ClientInfo& a, const ClientInfo& b) {
        return a.id < b.id;
    });

    next.rooms = rooms_cache_;
    for (auto& r : next.rooms) {
        r.member_count = room_counts[r.name];
    }

    next.bans = bans_cache_;
    next.recent_events.assign(events_.begin(), events_.end());
    next.msgs_per_sec_history.assign(msgs_per_sec_buckets_.begin(), msgs_per_sec_buckets_.end());

    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshot_ = std::move(next);
}

} // namespace chat
