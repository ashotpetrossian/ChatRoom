#include "server_view.hpp"

#include "process_launcher.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace chat::gui {

namespace {

void copy_to_buf(char* dst, std::size_t cap, std::string_view src) {
    if (cap == 0) {
        return;
    }
    const std::size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

std::string trim_copy(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

std::string format_web_url(std::string_view bind_host, std::string_view lan_ip, std::uint16_t web_port) {
    std::string host = (bind_host == "0.0.0.0" || bind_host == "::")
                           ? std::string(lan_ip)
                           : std::string(bind_host);
    if (host.find(':') != std::string::npos && !host.starts_with('[')) {
        host = "[" + host + "]";
    }
    return "http://" + host + ":" + std::to_string(web_port);
}

bool icontains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != haystack.end();
}

std::string format_bytes(std::uint64_t b) {
    char buf[32];
    if (b < 1024) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
    } else if (b < 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(b) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(b) / (1024.0 * 1024.0));
    }
    return buf;
}

std::string format_uptime(std::int64_t started_steady_ms) {
    if (started_steady_ms <= 0) {
        return "00:00:00";
    }
    const std::int64_t sec = std::max<std::int64_t>(0, (now_steady_ms() - started_steady_ms) / 1000);
    const std::int64_t h = sec / 3600;
    const std::int64_t m = (sec % 3600) / 60;
    const std::int64_t s = sec % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld",
                  static_cast<long long>(h), static_cast<long long>(m), static_cast<long long>(s));
    return buf;
}

ImVec4 color_for_frame(FrameType t) {
    switch (t) {
        case FrameType::ChatMsg:      return ImVec4(0.35f, 0.85f, 0.60f, 1.0f);
        case FrameType::DirectMsg:    return ImVec4(0.82f, 0.56f, 0.98f, 1.0f);
        case FrameType::Hello:
        case FrameType::Welcome:      return ImVec4(0.35f, 0.78f, 0.98f, 1.0f);
        case FrameType::JoinRoom:
        case FrameType::LeaveRoom:    return ImVec4(0.45f, 0.70f, 0.98f, 1.0f);
        case FrameType::Kicked:
        case FrameType::Error:        return ImVec4(0.98f, 0.38f, 0.42f, 1.0f);
        case FrameType::ServerNotice: return ImVec4(0.98f, 0.76f, 0.32f, 1.0f);
        default:                      return ImVec4(0.70f, 0.76f, 0.85f, 1.0f);
    }
}

const char* next_sample_name(int index) {
    static constexpr std::array<const char*, 8> kNames = {
        "Alice", "Bob", "Charlie", "Diana", "Ethan", "Maya", "Leo", "Sofia"};
    return kNames[static_cast<std::size_t>(std::max(0, index)) % kNames.size()];
}

} // namespace

ServerView::ServerView(std::string initial_host, std::uint16_t initial_port,
                       std::uint16_t initial_web_port, std::string initial_db, bool auto_start)
    : port_input_(initial_port), web_port_input_(initial_web_port) {
    copy_to_buf(host_buf_.data(), host_buf_.size(), initial_host);
    copy_to_buf(db_buf_.data(), db_buf_.size(), initial_db);
    copy_to_buf(launch_name_buf_.data(), launch_name_buf_.size(), "Alice");
    copy_to_buf(manual_ban_reason_buf_.data(), manual_ban_reason_buf_.size(), "Blocked by server admin");
    if (auto_start) {
        start_server();
    }
}

ServerView::~ServerView() {
    stop_demo_bots();
    stop_server();
}

std::string ServerView::window_title() const {
    if (server_ && server_->is_running()) {
        return "ChatRoom Server Control Center — ONLINE (" +
               server_->config().bind_host + ":" + std::to_string(server_->listen_port()) +
               ", " + std::to_string(cached_snap_.clients.size()) + " clients)";
    }
    return "ChatRoom Server Control Center — OFFLINE";
}

void ServerView::start_server() {
    stop_demo_bots();
    stop_server();
    try {
        port_input_ = std::clamp(port_input_, 1, 65535);
        web_port_input_ = std::clamp(web_port_input_, 0, 65535);
        const std::string host_clean = trim_copy(host_buf_.data());
        const std::string db_clean = trim_copy(db_buf_.data());
        ServerConfig cfg;
        cfg.bind_host = host_clean.empty() ? std::string("0.0.0.0") : host_clean;
        cfg.port = static_cast<std::uint16_t>(port_input_);
        cfg.enable_web = (web_port_input_ > 0);
        cfg.web_port = static_cast<std::uint16_t>(web_port_input_);
        cfg.db_path = db_clean.empty() ? std::string("chatroom.db") : db_clean;
        server_ = std::make_unique<ChatServer>(cfg);
        server_->start();
        cached_snap_ = server_->snapshot();
        selected_room_history_ = server_->room_history(selected_room_, 80);
        status_banner_ = "TCP: " + cfg.bind_host + ":" + std::to_string(server_->listen_port());
        if (cached_snap_.web_port > 0) {
            status_banner_ += "  |  Open on your Phone (Wi-Fi): " +
                              format_web_url(cfg.bind_host, cached_snap_.lan_ip, cached_snap_.web_port);
        }
        status_banner_ += "  |  SQLite: " + cfg.db_path;
        status_is_error_ = false;
    } catch (const std::exception& ex) {
        server_.reset();
        status_banner_ = std::string("Start failed: ") + ex.what();
        status_is_error_ = true;
    }
}

void ServerView::stop_server() {
    stop_demo_bots();
    if (server_) {
        server_->stop();
        cached_snap_ = server_->snapshot();
        selected_room_history_.clear();
        server_.reset();
        status_banner_ = "Server stopped cleanly. All messages remain saved in SQLite.";
        status_is_error_ = false;
    }
}

void ServerView::stop_demo_bots() {
    for (auto& b : demo_bots_.bots) {
        if (b) {
            b->disconnect();
        }
    }
    demo_bots_.bots.clear();
    demo_bots_.active = false;
    demo_bots_.elapsed = 0.0f;
    demo_bots_.stage = 0;
}

void ServerView::start_demo_bots() {
    if (!server_ || !server_->is_running()) {
        return;
    }
    stop_demo_bots();
    const std::string connect_host =
        (cached_snap_.bind_host == "0.0.0.0") ? "127.0.0.1"
                                              : (cached_snap_.bind_host == "::" ? "::1" : cached_snap_.bind_host);
    const std::uint16_t port = cached_snap_.listen_port;

    const std::array<std::pair<const char*, const char*>, 3> specs = {{
        {"BotAlice", "#general"},
        {"BotBob", "#general"},
        {"BotCharlie", "#random"},
    }};
    for (const auto& [name, room] : specs) {
        auto c = std::make_unique<ChatClient>();
        c->connect(connect_host, port, name, room);
        demo_bots_.bots.push_back(std::move(c));
    }
    demo_bots_.active = true;
    demo_bots_.elapsed = 0.0f;
    demo_bots_.stage = 0;
    status_banner_ = "Demo bots (BotAlice, BotBob, BotCharlie) connected on 3 separate TCP ports! Watch them chat below.";
    status_is_error_ = false;
}

void ServerView::tick_demo_bots(float dt) {
    if (!demo_bots_.active) {
        return;
    }
    if (!server_ || !server_->is_running()) {
        stop_demo_bots();
        return;
    }
    demo_bots_.elapsed += dt;
    bool any_alive = false;
    for (auto& b : demo_bots_.bots) {
        (void)b->drain_events();
        if (b->is_connected() || b->is_connecting()) {
            any_alive = true;
        }
    }
    if (!any_alive && demo_bots_.elapsed >= 1.5f) {
        stop_demo_bots();
        status_banner_ = "Demo bots disconnected.";
        status_is_error_ = false;
        return;
    }
    auto send_if_welcomed = [&](std::size_t idx, auto&& fn) -> bool {
        if (idx < demo_bots_.bots.size() &&
            demo_bots_.bots[idx]->is_connected() &&
            demo_bots_.bots[idx]->client_id() != 0) {
            fn(*demo_bots_.bots[idx]);
            return true;
        }
        return false;
    };

    if (demo_bots_.stage == 0 && demo_bots_.elapsed >= 0.7f) {
        if (send_if_welcomed(0, [](ChatClient& c) { c.send_room_message("#general", "Hello everyone! Check out my TCP port in the table above."); })) {
            demo_bots_.stage = 1;
        }
    } else if (demo_bots_.stage == 1 && demo_bots_.elapsed >= 1.9f) {
        send_if_welcomed(1, [](ChatClient& c) { c.send_room_message("#general", "Hi BotAlice! Loud and clear from my own port."); });
        demo_bots_.stage = 2;
    } else if (demo_bots_.stage == 2 && demo_bots_.elapsed >= 3.1f) {
        send_if_welcomed(2, [](ChatClient& c) { c.send_room_message("#random", "Testing room isolation over in #random!"); });
        demo_bots_.stage = 3;
    } else if (demo_bots_.stage == 3 && demo_bots_.elapsed >= 4.4f) {
        send_if_welcomed(0, [](ChatClient& c) { c.send_direct_message("BotBob", "Private DM: click my cyan port to filter all my packets!"); });
        demo_bots_.stage = 4;
    } else if (demo_bots_.stage == 4 && demo_bots_.elapsed >= 5.7f) {
        send_if_welcomed(2, [](ChatClient& c) { c.join_room("#general"); });
        demo_bots_.stage = 5;
    } else if (demo_bots_.stage == 5 && demo_bots_.elapsed >= 6.8f) {
        send_if_welcomed(2, [](ChatClient& c) { c.send_room_message("#general", "Just joined #general — SQLite history replayed automatically!"); });
        demo_bots_.stage = 6;
    } else if (demo_bots_.stage == 6 && demo_bots_.elapsed >= 16.0f) {
        stop_demo_bots();
        status_banner_ = "Demo bots finished cleanly. Click 'Run 3 Demo Bots' anytime to replay.";
        status_is_error_ = false;
    }
}

bool ServerView::launch_named_client(const std::string& name) {
    if (!server_ || !server_->is_running()) {
        return false;
    }
    const std::string clean_name = name.empty() ? std::string(next_sample_name(spawned_client_count_)) : name;
    std::string err;
    if (launch_client_window(cached_snap_.bind_host, cached_snap_.listen_port, clean_name, spawned_client_count_, err)) {
        spawned_client_count_ += 1;
        copy_to_buf(launch_name_buf_.data(), launch_name_buf_.size(), next_sample_name(spawned_client_count_));
        status_banner_ = "Opened new chat window for '" + clean_name + "' -> " +
                         cached_snap_.bind_host + ":" + std::to_string(cached_snap_.listen_port);
        status_is_error_ = false;
        return true;
    }
    status_banner_ = err;
    status_is_error_ = true;
    return false;
}

void ServerView::render(float dt, ImFont* mono_font, float ui_scale) {
    const float s = std::max(1.0f, ui_scale);
    tick_demo_bots(dt);

    if (server_) {
        cached_snap_ = server_->snapshot();
        history_refresh_accum_ += dt;
        if (history_refresh_accum_ >= 0.4f) {
            history_refresh_accum_ = 0.0f;
            selected_room_history_ = server_->room_history(selected_room_, 80);
        }
    }

    render_control_bar(cached_snap_, s);
    render_metrics_strip(cached_snap_, s);

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float left_w = std::max(540.0f * s, avail.x * 0.67f);

    ImGui::BeginChild("##LeftMainColumn", ImVec2(left_w, avail.y), ImGuiChildFlags_None);
    {
        const float col_h = ImGui::GetContentRegionAvail().y;
        const float clients_h = std::max(190.0f * s, col_h * 0.42f);

        ImGui::BeginChild("##ClientsCard", ImVec2(0.0f, clients_h), ImGuiChildFlags_Borders);
        render_clients_panel(cached_snap_, mono_font, s);
        ImGui::EndChild();

        ImGui::BeginChild("##InspectorCard", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
        render_packet_inspector(cached_snap_, mono_font, s);
        ImGui::EndChild();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("##RightOpsColumn", ImVec2(0.0f, avail.y), ImGuiChildFlags_Borders);
    render_right_ops_panel(cached_snap_, mono_font, s);
    ImGui::EndChild();
}

void ServerView::render_control_bar(const ServerSnapshot& snap, float s) {
    const float bar_h = ImGui::GetFrameHeightWithSpacing() * 3.1f + 16.0f * s;
    ImGui::BeginChild("##ControlBar", ImVec2(0.0f, bar_h), ImGuiChildFlags_Borders);

    const bool running = server_ && server_->is_running();

    // Row 1: Clean Online Socket Status OR Offline Bind Config (no cluttered disabled boxes!)
    if (running) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.24f, 0.88f, 0.54f, 1.0f), "● ONLINE");
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("TCP :%u", static_cast<unsigned>(snap.listen_port));
        if (snap.web_port > 0) {
            const std::string url = format_web_url(snap.bind_host, snap.lan_ip, snap.web_port);
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.32f, 0.90f, 1.00f, 1.0f), "Phone Browser: %s", url.c_str());
        }
        ImGui::SameLine();
        ImGui::TextDisabled("|  DB: %s", snap.db_path.c_str());

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.64f, 0.18f, 0.22f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.78f, 0.24f, 0.28f, 1.0f));
        if (ImGui::Button("Stop Server")) {
            stop_server();
        }
        ImGui::PopStyleColor(2);

        ImGui::SameLine();
        ImGui::BeginDisabled(snap.clients.empty());
        if (ImGui::Button("Kick All") && server_) {
            server_->kick_all("All clients disconnected by server admin");
        }
        ImGui::EndDisabled();
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.92f, 0.42f, 0.42f, 1.0f), "● OFFLINE");
        ImGui::SameLine();
        ImGui::TextDisabled("| Host:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(115.0f * s);
        ImGui::InputText("##Host", host_buf_.data(), host_buf_.size());

        ImGui::SameLine();
        ImGui::TextDisabled("TCP:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(76.0f * s);
        ImGui::InputInt("##Port", &port_input_, 0, 0);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            port_input_ = std::clamp(port_input_, 1, 65535);
        }

        ImGui::SameLine();
        ImGui::TextDisabled("Web:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(72.0f * s);
        ImGui::InputInt("##WebPort", &web_port_input_, 0, 0);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            web_port_input_ = std::clamp(web_port_input_, 0, 65535);
        }

        ImGui::SameLine();
        ImGui::TextDisabled("DB:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(135.0f * s);
        ImGui::InputText("##DbPath", db_buf_.data(), db_buf_.size());

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.54f, 0.34f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18f, 0.68f, 0.42f, 1.0f));
        if (ImGui::Button("Start Server")) {
            start_server();
        }
        ImGui::PopStyleColor(2);
    }

    // Row 2: Dedicated Quick Client Launcher Bar (super clear & impossible to miss!)
    ImGui::BeginDisabled(!running);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImVec4(0.45f, 0.82f, 1.0f, 1.0f), "NEW CLIENT:");
    ImGui::SameLine();
    ImGui::TextDisabled("Name:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f * s);
    const bool enter_launch = ImGui::InputText("##LaunchName", launch_name_buf_.data(), launch_name_buf_.size(),
                                               ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.46f, 0.78f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.58f, 0.92f, 1.0f));
    if (ImGui::Button("+ New Client Window") || enter_launch) {
        launch_named_client(launch_name_buf_.data());
    }
    ImGui::PopStyleColor(2);

    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.52f, 0.42f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.66f, 0.52f, 1.0f));
    if (ImGui::Button("+ Open Alice & Bob (2 Sockets)")) {
        const bool ok_a = launch_named_client("Alice");
        const bool ok_b = ok_a && launch_named_client("Bob");
        if (ok_a && ok_b) {
            status_banner_ = "Opened 2 separate client windows (Alice & Bob) — each opens its own TCP socket & :Port!";
            status_is_error_ = false;
        }
    }
    ImGui::PopStyleColor(2);

    ImGui::SameLine();
    if (!demo_bots_.active) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.44f, 0.28f, 0.64f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.56f, 0.36f, 0.80f, 1.0f));
        if (ImGui::Button("Run 3 Demo Bots")) {
            start_demo_bots();
        }
        ImGui::PopStyleColor(2);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.40f, 0.14f, 1.0f));
        if (ImGui::Button("Stop Demo Bots")) {
            stop_demo_bots();
            status_banner_ = "Demo bots stopped.";
            status_is_error_ = false;
        }
        ImGui::PopStyleColor();
    }
    ImGui::EndDisabled();

    // Row 3: Live status banner
    if (!status_banner_.empty()) {
        const ImVec4 col = status_is_error_
                               ? ImVec4(0.98f, 0.44f, 0.44f, 1.0f)
                               : ImVec4(0.70f, 0.84f, 0.96f, 1.0f);
        ImGui::TextColored(col, "%s", status_banner_.c_str());
    }

    ImGui::EndChild();
}

void ServerView::render_metrics_strip(const ServerSnapshot& snap, float s) {
    const float strip_h = ImGui::GetTextLineHeightWithSpacing() * 2.5f + 22.0f * s;
    ImGui::BeginChild("##MetricsStrip", ImVec2(0.0f, strip_h), ImGuiChildFlags_Borders);
    if (ImGui::BeginTable("##MetricsTbl", 6, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableNextRow();

        ImGui::TableSetColumnIndex(0);
        ImGui::TextDisabled("ONLINE CLIENTS");
        ImGui::TextColored(ImVec4(0.32f, 0.86f, 0.62f, 1.0f), "%zu (total: %llu)",
                           snap.clients.size(), static_cast<unsigned long long>(snap.total_connections));

        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("UPTIME");
        ImGui::Text("%s", snap.running ? format_uptime(snap.started_at_ms).c_str() : "--:--:--");

        ImGui::TableSetColumnIndex(2);
        ImGui::TextDisabled("SQLITE MESSAGES");
        ImGui::TextColored(ImVec4(0.42f, 0.78f, 0.98f, 1.0f), "%llu saved",
                           static_cast<unsigned long long>(snap.persisted_messages));

        ImGui::TableSetColumnIndex(3);
        ImGui::TextDisabled("FRAMES IN / OUT");
        ImGui::Text("%llu / %llu",
                    static_cast<unsigned long long>(snap.total_frames_in),
                    static_cast<unsigned long long>(snap.total_frames_out));

        ImGui::TableSetColumnIndex(4);
        ImGui::TextDisabled("BYTES IN / OUT");
        ImGui::Text("%s / %s",
                    format_bytes(snap.total_bytes_in).c_str(),
                    format_bytes(snap.total_bytes_out).c_str());

        ImGui::TableSetColumnIndex(5);
        ImGui::TextDisabled("MSGS / SEC (60s)");
        if (!snap.msgs_per_sec_history.empty()) {
            const float peak = std::max(5.0f, *std::max_element(
                snap.msgs_per_sec_history.begin(), snap.msgs_per_sec_history.end()));
            ImGui::PlotHistogram("##MpsPlot",
                                 snap.msgs_per_sec_history.data(),
                                 static_cast<int>(snap.msgs_per_sec_history.size()),
                                 0, nullptr, 0.0f, peak, ImVec2(-1.0f, 28.0f * s));
        }

        ImGui::EndTable();
    }
    ImGui::EndChild();
}

void ServerView::render_clients_panel(const ServerSnapshot& snap, ImFont* mono_font, float s) {
    ImGui::TextColored(ImVec4(0.45f, 0.80f, 1.0f, 1.0f),
                       "ACTIVE CLIENT SOCKETS (%zu) — each client opens its own TCP socket",
                       snap.clients.size());
    ImGui::SameLine();
    ImGui::TextDisabled("(click any :Port to filter logs)");

    if (snap.clients.empty()) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.15f, 0.22f, 1.0f));
        ImGui::BeginChild("##EmptyGuide", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
        ImGui::TextColored(ImVec4(0.42f, 0.86f, 0.98f, 1.0f), "Quick Start — How to Try ChatRoom in 10 Seconds:");
        ImGui::Spacing();
        ImGui::Bullet();
        ImGui::TextWrapped("Click [+ Open Alice & Bob (2 Sockets)] above to launch two independent chat windows already connected to this server.");
        ImGui::Bullet();
        ImGui::TextWrapped("Or type any custom username in 'Name:' above and click [+ New Client Window] to add as many windows as you want.");
        ImGui::Bullet();
        ImGui::TextWrapped("Want instant live traffic? Click [Run 3 Demo Bots] above to watch 3 bots connect on separate TCP ports and exchange room messages & DMs!");
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##ClientsTable", 9, flags, ImVec2(0.0f, 0.0f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 36.0f * s);
        ImGui::TableSetupColumn("User", ImGuiTableColumnFlags_WidthFixed, 82.0f * s);
        ImGui::TableSetupColumn("IP", ImGuiTableColumnFlags_WidthFixed, 92.0f * s);
        ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_WidthFixed, 62.0f * s);
        ImGui::TableSetupColumn("Room", ImGuiTableColumnFlags_WidthFixed, 80.0f * s);
        ImGui::TableSetupColumn("In/Out", ImGuiTableColumnFlags_WidthFixed, 62.0f * s);
        ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, 50.0f * s);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 56.0f * s);
        ImGui::TableSetupColumn("Admin Actions", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        for (const auto& c : snap.clients) {
            ImGui::TableNextRow();
            const std::string row_id = "cli_" + std::to_string(c.id);
            ImGui::PushID(row_id.c_str());

            ImGui::TableSetColumnIndex(0);
            ImGui::Text("#%llu", static_cast<unsigned long long>(c.id));

            ImGui::TableSetColumnIndex(1);
            const bool is_sel = (selected_client_id_ == c.id);
            if (ImGui::Selectable((c.username + "###user").c_str(), is_sel)) {
                selected_client_id_ = c.id;
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::PushFont(mono_font);
            ImGui::TextDisabled("%s", c.ip.c_str());
            ImGui::PopFont();

            ImGui::TableSetColumnIndex(3);
            ImGui::PushFont(mono_font);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.32f, 0.90f, 1.00f, 1.0f));
            const std::string port_lbl = ":" + std::to_string(c.port);
            if (ImGui::Selectable((port_lbl + "###port").c_str(), false)) {
                copy_to_buf(filter_buf_.data(), filter_buf_.size(), std::to_string(c.port));
            }
            ImGui::PopStyleColor();
            ImGui::PopFont();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Client endpoint %s — click to filter Packet Inspector by port %u",
                                  c.endpoint.c_str(), static_cast<unsigned>(c.port));
            }

            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%s", c.room.c_str());

            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%llu/%llu",
                        static_cast<unsigned long long>(c.msgs_sent),
                        static_cast<unsigned long long>(c.msgs_recv));

            ImGui::TableSetColumnIndex(6);
            if (c.rtt_ms >= 0) {
                ImGui::Text("%dms", c.rtt_ms);
            } else {
                ImGui::TextDisabled("--");
            }

            ImGui::TableSetColumnIndex(7);
            if (c.muted) {
                ImGui::TextColored(ImVec4(0.98f, 0.68f, 0.25f, 1.0f), "MUTED");
            } else {
                ImGui::TextColored(ImVec4(0.28f, 0.88f, 0.56f, 1.0f), "Active");
            }

            ImGui::TableSetColumnIndex(8);
            if (server_) {
                if (ImGui::SmallButton(c.muted ? "Unmute" : "Mute")) {
                    server_->set_muted(c.id, !c.muted);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Warn")) {
                    selected_client_id_ = c.id;
                    server_->send_admin_dm(c.id, "Please follow chat room rules.");
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.20f, 0.22f, 1.0f));
                if (ImGui::SmallButton("Kick")) {
                    server_->kick_client(c.id, "Kicked from Server Control Center");
                }
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.50f, 0.14f, 0.34f, 1.0f));
                if (ImGui::SmallButton("Ban")) {
                    server_->ban_ip(c.ip, "Banned from Server Control Center");
                }
                ImGui::PopStyleColor();
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void ServerView::render_packet_inspector(const ServerSnapshot& snap, ImFont* mono_font, float s) {
    ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.34f, 1.0f), "LIVE PACKET & PORT INSPECTOR (%zu events)",
                       snap.recent_events.size());

    ImGui::SetNextItemWidth(220.0f * s);
    ImGui::InputTextWithHint("##Filter", "Filter port, user, room, text...",
                             filter_buf_.data(), filter_buf_.size());
    ImGui::SameLine();
    ImGui::Checkbox("IN", &filter_in_);
    ImGui::SameLine();
    ImGui::Checkbox("OUT", &filter_out_);
    ImGui::SameLine();
    ImGui::Checkbox("SYS", &filter_sys_);
    ImGui::SameLine();
    static constexpr const char* kTypeLabels[] = {
        "All Types", "CHAT_MSG", "DIRECT_MSG", "JOIN_ROOM", "HELLO", "NICK_CHANGE",
        "SERVER_NOTICE", "KICKED", "ERROR"};
    ImGui::SetNextItemWidth(138.0f * s);
    ImGui::Combo("##TypeFilter", &filter_type_idx_, kTypeLabels, IM_ARRAYSIZE(kTypeLabels));
    ImGui::SameLine();
    ImGui::Checkbox("Auto-scroll", &auto_scroll_log_);
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear")) {
        filter_buf_[0] = '\0';
        filter_type_idx_ = 0;
        filter_in_ = filter_out_ = filter_sys_ = true;
    }

    const std::string_view q(filter_buf_.data());

    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##PacketTable", 7, flags, ImVec2(0.0f, 0.0f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 72.0f * s);
        ImGui::TableSetupColumn("Dir", ImGuiTableColumnFlags_WidthFixed, 34.0f * s);
        ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_WidthFixed, 62.0f * s);
        ImGui::TableSetupColumn("User", ImGuiTableColumnFlags_WidthFixed, 82.0f * s);
        ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed, 106.0f * s);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 44.0f * s);
        ImGui::TableSetupColumn("Payload / Message Details", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        ImGui::PushFont(mono_font);
        for (const auto& ev : snap.recent_events) {
            if (ev.direction == PacketDirection::Inbound && !filter_in_) continue;
            if (ev.direction == PacketDirection::Outbound && !filter_out_) continue;
            if (ev.direction == PacketDirection::System && !filter_sys_) continue;

            const std::string_view fname = frame_type_name(ev.frame_type);
            if (filter_type_idx_ > 0 && fname != kTypeLabels[filter_type_idx_]) {
                continue;
            }

            const std::string ep = ev.ip + ":" + std::to_string(ev.port);
            if (!q.empty()) {
                if (!icontains(ep, q) && !icontains(ev.username, q) &&
                    !icontains(ev.room, q) && !icontains(fname, q) && !icontains(ev.summary, q)) {
                    continue;
                }
            }

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextDisabled("%s", format_time_hms(ev.timestamp_ms).c_str());

            ImGui::TableSetColumnIndex(1);
            if (ev.direction == PacketDirection::Inbound) {
                ImGui::TextColored(ImVec4(0.32f, 0.78f, 0.98f, 1.0f), "IN");
            } else if (ev.direction == PacketDirection::Outbound) {
                ImGui::TextColored(ImVec4(0.98f, 0.74f, 0.30f, 1.0f), "OUT");
            } else {
                ImGui::TextColored(ImVec4(0.74f, 0.60f, 0.98f, 1.0f), "SYS");
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(ImVec4(0.36f, 0.90f, 1.00f, 1.0f), ":%u", static_cast<unsigned>(ev.port));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Full endpoint: %s", ep.c_str());
            }

            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%s", ev.username.c_str());

            ImGui::TableSetColumnIndex(4);
            ImGui::TextColored(color_for_frame(ev.frame_type), "%.*s",
                               static_cast<int>(fname.size()), fname.data());

            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%zuB", ev.bytes);

            ImGui::TableSetColumnIndex(6);
            ImGui::TextWrapped("%s", ev.summary.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("[%s] %s (%s): %s",
                                  format_time_hms_ms(ev.timestamp_ms).c_str(),
                                  ev.username.c_str(), ep.c_str(), ev.summary.c_str());
            }
        }
        ImGui::PopFont();

        if (auto_scroll_log_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 24.0f * s) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndTable();
    }
}

void ServerView::render_right_ops_panel(const ServerSnapshot& snap, ImFont* mono_font, float s) {
    if (!ImGui::BeginTabBar("##ServerOpsTabs")) {
        return;
    }

    // Tab 1: Rooms & SQLite History Preview
    if (ImGui::BeginTabItem("Rooms & History")) {
        ImGui::TextColored(ImVec4(0.45f, 0.80f, 1.0f, 1.0f), "ROOMS (%zu)", snap.rooms.size());

        ImGui::BeginDisabled(!server_);
        ImGui::SetNextItemWidth(120.0f * s);
        ImGui::InputTextWithHint("##NewRoom", "#new-room", new_room_buf_.data(), new_room_buf_.size());
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-76.0f * s);
        ImGui::InputTextWithHint("##Topic", "Topic (optional)", new_room_topic_buf_.data(), new_room_topic_buf_.size());
        ImGui::SameLine();
        if (ImGui::Button("Create") && new_room_buf_[0] != '\0' && server_) {
            const std::string created = normalize_room_name(new_room_buf_.data());
            server_->create_room(created, new_room_topic_buf_.data());
            selected_room_ = created;
            selected_room_history_ = server_->room_history(selected_room_, 80);
            history_refresh_accum_ = 0.0f;
            new_room_buf_[0] = '\0';
            new_room_topic_buf_[0] = '\0';
        }
        ImGui::EndDisabled();

        ImGui::BeginChild("##RoomListBox", ImVec2(0.0f, 150.0f * s), ImGuiChildFlags_Borders);
        for (const auto& r : snap.rooms) {
            const bool active = (r.name == selected_room_);
            const std::string label = r.name + "   [" + std::to_string(r.member_count) + " online | " +
                                      std::to_string(r.total_messages) + " saved]###room_" + r.name;
            if (ImGui::Selectable(label.c_str(), active)) {
                selected_room_ = r.name;
                if (server_) {
                    selected_room_history_ = server_->room_history(selected_room_, 80);
                }
            }
        }
        ImGui::EndChild();

        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.62f, 1.0f),
                           "SQLite History: %s (%zu msgs)",
                           selected_room_.c_str(), selected_room_history_.size());

        ImGui::BeginChild("##RoomHistoryPreview", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
        if (selected_room_history_.empty()) {
            ImGui::TextWrapped("No persisted messages in %s yet. Send a message from any client window or click [Run 3 Demo Bots].",
                               selected_room_.c_str());
        } else {
            for (const auto& m : selected_room_history_) {
                ImGui::TextDisabled("[%s]", format_time_hms(m.timestamp_ms).c_str());
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.45f, 0.82f, 1.0f, 1.0f), "%s", m.sender_name.c_str());
                ImGui::SameLine();
                ImGui::PushFont(mono_font);
                ImGui::TextDisabled("(%s)", m.sender_endpoint.c_str());
                ImGui::PopFont();
                ImGui::TextWrapped("  %s", m.body.c_str());
            }
        }
        ImGui::EndChild();

        ImGui::EndTabItem();
    }

    // Tab 2: Server Broadcast & Targeted Admin Warning
    if (ImGui::BeginTabItem("Broadcast")) {
        ImGui::TextColored(ImVec4(0.98f, 0.76f, 0.32f, 1.0f), "SERVER ANNOUNCEMENT");

        const std::string current_label = broadcast_target_room_.empty()
                                              ? std::string("All Connected Clients")
                                              : broadcast_target_room_;
        ImGui::TextDisabled("Target:");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##TargetCombo", current_label.c_str())) {
            if (ImGui::Selectable("All Connected Clients", broadcast_target_room_.empty())) {
                broadcast_target_room_.clear();
            }
            for (const auto& r : snap.rooms) {
                const bool sel = (broadcast_target_room_ == r.name);
                if (ImGui::Selectable(r.name.c_str(), sel)) {
                    broadcast_target_room_ = r.name;
                }
            }
            ImGui::EndCombo();
        }

        static constexpr const char* kSeverities[] = {"admin", "info", "warn"};
        ImGui::TextDisabled("Severity:");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::Combo("##SeverityCombo", &broadcast_severity_idx_, kSeverities, IM_ARRAYSIZE(kSeverities));

        ImGui::InputTextMultiline("##BroadcastMsg", broadcast_buf_.data(), broadcast_buf_.size(),
                                  ImVec2(-1.0f, 95.0f * s));
        ImGui::BeginDisabled(!server_ || !server_->is_running() || broadcast_buf_[0] == '\0');
        if (ImGui::Button("Send Server Announcement", ImVec2(-1.0f, 0.0f)) && server_) {
            server_->broadcast_notice(broadcast_target_room_, broadcast_buf_.data(), kSeverities[broadcast_severity_idx_]);
            broadcast_buf_[0] = '\0';
        }
        ImGui::EndDisabled();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const bool selected_online = std::any_of(snap.clients.begin(), snap.clients.end(), [&](const ClientInfo& c) {
            return c.id == selected_client_id_;
        });
        ImGui::TextColored(ImVec4(0.98f, 0.50f, 0.44f, 1.0f), "DIRECT ADMIN WARNING");
        if (selected_online) {
            ImGui::TextDisabled("Target client ID: #%llu (online)",
                                static_cast<unsigned long long>(selected_client_id_));
        } else {
            ImGui::TextWrapped("Click any username in the Clients table on the left to send them a private warning.");
        }
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##WarnInput", "Private warning message...",
                                 warn_buf_.data(), warn_buf_.size());
        ImGui::BeginDisabled(!server_ || !selected_online || warn_buf_[0] == '\0');
        if (ImGui::Button("Send Direct Warning", ImVec2(-1.0f, 0.0f)) && server_) {
            server_->send_admin_dm(selected_client_id_, warn_buf_.data());
            warn_buf_[0] = '\0';
        }
        ImGui::EndDisabled();

        ImGui::EndTabItem();
    }

    // Tab 3: Persisted IP Ban List
    if (ImGui::BeginTabItem("IP Bans")) {
        ImGui::TextColored(ImVec4(0.98f, 0.44f, 0.48f, 1.0f), "BANNED IPs (%zu persisted)", snap.bans.size());
        ImGui::BeginDisabled(!server_);
        ImGui::TextDisabled("IP Address:");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##BanIp", "e.g. 192.168.1.50", manual_ban_ip_buf_.data(), manual_ban_ip_buf_.size());
        ImGui::TextDisabled("Reason:");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##BanReason", "Reason for ban", manual_ban_reason_buf_.data(), manual_ban_reason_buf_.size());
        if (ImGui::Button("Ban IP", ImVec2(-1.0f, 0.0f)) && manual_ban_ip_buf_[0] != '\0' && server_) {
            const std::string clean_ip = trim_copy(manual_ban_ip_buf_.data());
            if (!clean_ip.empty()) {
                server_->ban_ip(clean_ip, manual_ban_reason_buf_.data());
            }
            manual_ban_ip_buf_[0] = '\0';
        }
        ImGui::EndDisabled();

        ImGui::Spacing();
        ImGui::BeginChild("##BanTableWrap", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
        if (snap.bans.empty()) {
            ImGui::TextDisabled("No banned IP addresses.");
        } else if (ImGui::BeginTable("##BanTbl", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("IP", ImGuiTableColumnFlags_WidthFixed, 120.0f * s);
            ImGui::TableSetupColumn("Reason", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 72.0f * s);
            ImGui::TableHeadersRow();
            for (const auto& b : snap.bans) {
                ImGui::TableNextRow();
                ImGui::PushID(b.ip.c_str());
                ImGui::TableSetColumnIndex(0);
                ImGui::PushFont(mono_font);
                ImGui::Text("%s", b.ip.c_str());
                ImGui::PopFont();
                ImGui::TableSetColumnIndex(1);
                ImGui::TextWrapped("%s", b.reason.c_str());
                ImGui::TableSetColumnIndex(2);
                if (server_ && ImGui::SmallButton("Unban")) {
                    server_->unban_ip(b.ip);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();

        ImGui::EndTabItem();
    }

    // Tab 4: Built-in How-To Guide
    if (ImGui::BeginTabItem("Guide")) {
        ImGui::TextColored(ImVec4(0.42f, 0.86f, 0.98f, 1.0f), "HOW TO USE CHATROOM");
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "1. Open Chat Windows");
        ImGui::TextWrapped("Click [+ Open Alice & Bob (2 Sockets)] at the top, or type a custom name and click [+ New Client Window]. Each client opens its own OS window on a unique TCP port.");
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "2. Watch Live Ports & Packets");
        ImGui::TextWrapped("Every message appears in the Packet Inspector with the sender's exact :Port and byte count. Click any cyan :Port in the Clients table to filter packets from that user.");
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "3. Rooms, DMs & Slash Commands");
        ImGui::TextWrapped("In any client window: switch/create rooms on the left, click [DM] next to a user on the right, or type /join #room, /dm user msg, /nick newname.");
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "4. SQLite3 Persistence");
        ImGui::TextWrapped("Messages and IP bans are saved in SQLite WAL (chatroom.db). Click [Stop Server] then [Start Server], reconnect a client, and watch room history replay!");
        ImGui::Spacing();
        ImGui::TextDisabled("Zoom shortcut: Ctrl + / Ctrl - / Ctrl 0");
        ImGui::EndTabItem();
    }

    ImGui::EndTabBar();
}

} // namespace chat::gui
