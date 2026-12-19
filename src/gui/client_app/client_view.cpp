#include "client_view.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <functional>
#include <sstream>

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

std::string canonical_key(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_copy(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

ImVec4 color_for_user(const std::string& name) {
    static constexpr std::array<ImVec4, 8> kPalette = {{
        {0.38f, 0.82f, 1.00f, 1.0f},
        {0.34f, 0.90f, 0.62f, 1.0f},
        {0.98f, 0.74f, 0.34f, 1.0f},
        {0.84f, 0.58f, 0.98f, 1.0f},
        {0.98f, 0.52f, 0.64f, 1.0f},
        {0.46f, 0.92f, 0.88f, 1.0f},
        {0.98f, 0.86f, 0.44f, 1.0f},
        {0.62f, 0.76f, 1.00f, 1.0f},
    }};
    const std::size_t h = std::hash<std::string>{}(name);
    return kPalette[h % kPalette.size()];
}

} // namespace

ClientView::ClientView(
    std::string host, std::uint16_t port, std::string username, std::string room, bool auto_connect)
    : port_input_(port), active_room_(normalize_room_name(room)) {
    copy_to_buf(host_buf_.data(), host_buf_.size(), host);
    copy_to_buf(name_buf_.data(), name_buf_.size(), username);
    if (auto_connect) {
        connect_now();
    }
}

ClientView::~ClientView() {
    client_.disconnect();
}

std::string ClientView::window_title() const {
    if (client_.is_connected()) {
        const std::string who = my_name_.empty() ? client_.username() : my_name_;
        std::string where = active_room_;
        if (viewing_dm_) {
            auto it = dm_display_names_.find(active_dm_key_);
            where = "DM @" + (it != dm_display_names_.end() ? it->second : active_dm_key_);
        }
        return "ChatRoom Client — " + who + " (" + where + " | port :" +
               std::to_string(client_.local_port()) + ")";
    }
    if (client_.is_connecting()) {
        return "ChatRoom Client — Connecting...";
    }
    return "ChatRoom Client — Disconnected";
}

void ClientView::connect_now() {
    port_input_ = std::clamp(port_input_, 1, 65535);
    const std::string host = trim_copy(host_buf_.data()).empty() ? std::string("127.0.0.1") : trim_copy(host_buf_.data());
    const auto port = static_cast<std::uint16_t>(port_input_);
    const std::string user = trim_copy(name_buf_.data()).empty() ? std::string("guest") : trim_copy(name_buf_.data());

    const std::string server_key = host + ":" + std::to_string(port);
    if (!last_server_key_.empty() && last_server_key_ != server_key) {
        room_logs_.clear();
        dm_logs_.clear();
        dm_display_names_.clear();
        seen_room_ids_.clear();
        seen_dm_ids_.clear();
        unread_rooms_.clear();
        unread_dms_.clear();
        viewing_dm_ = false;
        active_dm_key_.clear();
    }
    last_server_key_ = server_key;
    my_name_ = user;

    banner_text_ = "Connecting to " + host + ":" + std::to_string(port) + " as " + user + "...";
    banner_is_error_ = false;
    banner_is_admin_ = false;
    client_.connect(host, port, user, active_room_);
}

void ClientView::reset_connection_ui_state(const std::string& banner, bool is_error) {
    banner_text_ = banner;
    banner_is_error_ = is_error;
    banner_is_admin_ = false;
    users_.clear();
    rooms_.clear();
    typing_timers_.clear();
    local_typing_sent_ = false;
    local_typing_idle_ = 0.0f;
    local_typing_refresh_ = 0.0f;
}

void ClientView::disconnect_now(const std::string& reason) {
    stop_local_typing();
    client_.disconnect();
    reset_connection_ui_state(reason, false);
}

void ClientView::stop_local_typing() {
    if (local_typing_sent_) {
        local_typing_sent_ = false;
        local_typing_idle_ = 0.0f;
        local_typing_refresh_ = 0.0f;
        if (client_.is_connected()) {
            client_.send_typing(active_room_, false);
        }
    }
}

bool ClientView::append_room_msg(const std::string& room, UiMessage msg) {
    if (msg.msg_id > 0) {
        auto& seen = seen_room_ids_[room];
        if (!seen.insert(msg.msg_id).second) {
            return false;
        }
    }
    auto& log = room_logs_[room];
    log.push_back(std::move(msg));
    while (log.size() > kMaxMessagesPerThread) {
        if (log.front().msg_id > 0) {
            seen_room_ids_[room].erase(log.front().msg_id);
        }
        log.erase(log.begin());
    }
    return true;
}

bool ClientView::append_dm_msg(const std::string& peer_display, UiMessage msg) {
    const std::string key = canonical_key(peer_display);
    if (key.empty()) {
        return false;
    }
    dm_display_names_[key] = peer_display;
    if (msg.msg_id > 0) {
        auto& seen = seen_dm_ids_[key];
        if (!seen.insert(msg.msg_id).second) {
            return false;
        }
    }
    auto& log = dm_logs_[key];
    log.push_back(std::move(msg));
    while (log.size() > kMaxMessagesPerThread) {
        if (log.front().msg_id > 0) {
            seen_dm_ids_[key].erase(log.front().msg_id);
        }
        log.erase(log.begin());
    }
    return true;
}

void ClientView::poll_events(float dt) {
    for (auto& [room, map] : typing_timers_) {
        for (auto it = map.begin(); it != map.end();) {
            it->second -= dt;
            if (it->second <= 0.0f) {
                it = map.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (local_typing_sent_) {
        local_typing_idle_ += dt;
        local_typing_refresh_ += dt;
        if (local_typing_idle_ >= 2.5f || input_buf_[0] == '\0' || input_buf_[0] == '/' ||
            viewing_dm_ || !client_.is_connected()) {
            stop_local_typing();
        } else if (local_typing_refresh_ >= 2.0f) {
            local_typing_refresh_ = 0.0f;
            client_.send_typing(active_room_, true);
        }
    }

    const auto events = client_.drain_events();

    for (const auto& ev : events) {
        switch (ev.kind) {
            case ClientEventKind::Connected:
                my_name_ = ev.sender;
                active_room_ = ev.room;
                copy_to_buf(name_buf_.data(), name_buf_.size(), ev.sender);
                banner_text_ = "Connected as " + ev.sender + " (#" + std::to_string(ev.client_id) +
                               ", local port :" + std::to_string(client_.local_port()) + ")";
                banner_is_error_ = false;
                banner_is_admin_ = false;
                focus_input_next_ = true;
                break;

            case ClientEventKind::Disconnected:
                reset_connection_ui_state("Disconnected: " + ev.text, true);
                break;

            case ClientEventKind::RoomJoined:
                active_room_ = ev.room;
                viewing_dm_ = false;
                unread_rooms_[ev.room] = 0;
                scroll_to_bottom_ = true;
                break;

            case ClientEventKind::HistoryLoaded: {
                for (const auto& m : ev.history) {
                    UiMessage ui;
                    ui.msg_id = m.id;
                    ui.timestamp_ms = m.timestamp_ms;
                    ui.sender = m.sender_name;
                    ui.endpoint = m.sender_endpoint;
                    ui.body = m.body;
                    ui.is_history = true;
                    append_room_msg(ev.room, std::move(ui));
                }
                scroll_to_bottom_ = true;
                break;
            }

            case ClientEventKind::RoomMessage: {
                UiMessage ui;
                ui.msg_id = ev.msg_id;
                ui.timestamp_ms = ev.timestamp_ms;
                ui.sender = ev.sender;
                ui.endpoint = ev.endpoint;
                ui.body = ev.text;
                const bool added = append_room_msg(ev.room, std::move(ui));
                typing_timers_[ev.room].erase(ev.sender);
                if (added) {
                    if (viewing_dm_ || ev.room != active_room_) {
                        unread_rooms_[ev.room] += 1;
                    } else {
                        scroll_to_bottom_ = true;
                    }
                }
                break;
            }

            case ClientEventKind::DirectMessage: {
                const bool sent_by_me = iequals(ev.sender, my_name_);
                const std::string peer = sent_by_me ? ev.target : ev.sender;
                const std::string peer_key = canonical_key(peer);
                UiMessage ui;
                ui.msg_id = ev.msg_id;
                ui.timestamp_ms = ev.timestamp_ms;
                ui.sender = ev.sender;
                ui.endpoint = ev.endpoint;
                ui.body = ev.text;
                ui.severity = "dm";
                ui.is_history = ev.flag;
                const bool added = append_dm_msg(peer, std::move(ui));
                if (added && !ev.flag) {
                    if (!viewing_dm_ || active_dm_key_ != peer_key) {
                        unread_dms_[peer_key] += 1;
                    } else {
                        scroll_to_bottom_ = true;
                    }
                }
                break;
            }

            case ClientEventKind::TypingUpdate:
                if (ev.flag) {
                    typing_timers_[ev.room][ev.sender] = 3.5f;
                } else {
                    typing_timers_[ev.room].erase(ev.sender);
                }
                break;

            case ClientEventKind::UserListUpdated:
                users_ = ev.users;
                break;

            case ClientEventKind::RoomListUpdated:
                rooms_ = ev.rooms;
                break;

            case ClientEventKind::NickChanged: {
                if (ev.client_id == client_.client_id()) {
                    my_name_ = ev.target;
                    copy_to_buf(name_buf_.data(), name_buf_.size(), ev.target);
                }
                const std::string old_key = canonical_key(ev.sender);
                const std::string new_key = canonical_key(ev.target);
                if (!new_key.empty()) {
                    dm_display_names_[new_key] = ev.target;
                }
                if (!old_key.empty() && !new_key.empty() && old_key != new_key) {
                    if (auto it = dm_logs_.find(old_key); it != dm_logs_.end()) {
                        auto& dst = dm_logs_[new_key];
                        auto& dst_seen = seen_dm_ids_[new_key];
                        for (auto& msg : it->second) {
                            if (msg.msg_id <= 0 || dst_seen.insert(msg.msg_id).second) {
                                dst.push_back(std::move(msg));
                            }
                        }
                        std::stable_sort(dst.begin(), dst.end(), [](const UiMessage& a, const UiMessage& b) {
                            if (a.msg_id > 0 && b.msg_id > 0 && a.msg_id != b.msg_id) return a.msg_id < b.msg_id;
                            return a.timestamp_ms < b.timestamp_ms;
                        });
                        while (dst.size() > kMaxMessagesPerThread) {
                            if (dst.front().msg_id > 0) dst_seen.erase(dst.front().msg_id);
                            dst.erase(dst.begin());
                        }
                        dm_logs_.erase(it);
                        seen_dm_ids_.erase(old_key);
                    }
                    if (auto it = unread_dms_.find(old_key); it != unread_dms_.end()) {
                        unread_dms_[new_key] += it->second;
                        unread_dms_.erase(it);
                    }
                    if (active_dm_key_ == old_key) {
                        active_dm_key_ = new_key;
                    }
                    dm_display_names_.erase(old_key);
                }
                if (ev.sender != ev.target) {
                    for (auto& [r, tmap] : typing_timers_) {
                        if (auto tit = tmap.find(ev.sender); tit != tmap.end()) {
                            tmap[ev.target] = tit->second;
                            tmap.erase(tit);
                        }
                    }
                }
                break;
            }

            case ClientEventKind::ServerNotice: {
                UiMessage ui;
                ui.timestamp_ms = ev.timestamp_ms;
                ui.sender = (ev.code == "admin") ? "SERVER ADMIN" : "SERVER";
                ui.body = ev.text;
                ui.severity = ev.code.empty() ? "info" : ev.code;
                const std::string target_room = ev.room.empty() ? active_room_ : ev.room;
                append_room_msg(target_room, std::move(ui));
                if (ev.code == "admin" || ev.code == "warn") {
                    banner_text_ = "[" + ui.sender + "] " + ev.text;
                    banner_is_error_ = (ev.code == "warn");
                    banner_is_admin_ = (ev.code == "admin");
                }
                if (!viewing_dm_ && target_room == active_room_) {
                    scroll_to_bottom_ = true;
                }
                break;
            }

            case ClientEventKind::Kicked: {
                UiMessage ui;
                ui.timestamp_ms = ev.timestamp_ms;
                ui.sender = "KICKED";
                ui.body = ev.text;
                ui.severity = "error";
                if (viewing_dm_ && !active_dm_key_.empty()) {
                    const auto dit = dm_display_names_.find(active_dm_key_);
                    append_dm_msg(dit != dm_display_names_.end() ? dit->second : active_dm_key_, ui);
                }
                append_room_msg(active_room_, std::move(ui));
                banner_text_ = "KICKED BY SERVER: " + ev.text;
                banner_is_error_ = true;
                banner_is_admin_ = false;
                scroll_to_bottom_ = true;
                break;
            }

            case ClientEventKind::Error: {
                UiMessage ui;
                ui.timestamp_ms = ev.timestamp_ms;
                ui.sender = "ERROR (" + ev.code + ")";
                ui.body = ev.text;
                ui.severity = "error";
                if (viewing_dm_ && !active_dm_key_.empty()) {
                    const auto dit = dm_display_names_.find(active_dm_key_);
                    append_dm_msg(dit != dm_display_names_.end() ? dit->second : active_dm_key_, std::move(ui));
                } else {
                    append_room_msg(active_room_, std::move(ui));
                }
                banner_text_ = "Error (" + ev.code + "): " + ev.text;
                banner_is_error_ = true;
                banner_is_admin_ = false;
                scroll_to_bottom_ = true;
                break;
            }
        }
    }
}

void ClientView::submit_input() {
    std::string line(input_buf_.data());
    input_buf_[0] = '\0';
    focus_input_next_ = true;
    stop_local_typing();

    while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    if (line.empty()) {
        return;
    }

    if (line[0] == '/') {
        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;
        if (cmd == "/clear") {
            if (viewing_dm_) {
                dm_logs_[active_dm_key_].clear();
                seen_dm_ids_[active_dm_key_].clear();
            } else {
                room_logs_[active_room_].clear();
                seen_room_ids_[active_room_].clear();
            }
            return;
        }
        if (cmd == "/quit") {
            disconnect_now("Disconnected cleanly.");
            return;
        }
        if (!client_.is_connected()) {
            banner_text_ = "Not connected — click Connect first.";
            banner_is_error_ = true;
            return;
        }
        if (cmd == "/join") {
            std::string r;
            if (iss >> r) {
                stop_local_typing();
                client_.join_room(r);
            }
            return;
        }
        if (cmd == "/dm" || cmd == "/w") {
            std::string target, msg;
            if (iss >> target) {
                std::getline(iss >> std::ws, msg);
                if (!msg.empty()) {
                    const std::string norm = normalize_username(target);
                    const std::string key = canonical_key(norm);
                    // Preserve exact online user casing if available
                    std::string display = norm;
                    for (const auto& u : users_) {
                        if (iequals(u.username, norm)) { display = u.username; break; }
                    }
                    dm_display_names_[key] = display;
                    viewing_dm_ = true;
                    active_dm_key_ = key;
                    unread_dms_[key] = 0;
                    client_.send_direct_message(display, msg);
                }
            }
            return;
        }
        if (cmd == "/nick") {
            std::string nn;
            if (iss >> nn) {
                client_.change_nick(nn);
            }
            return;
        }
    }

    if (!client_.is_connected()) {
        banner_text_ = "Not connected — click Connect first.";
        banner_is_error_ = true;
        return;
    }

    if (viewing_dm_ && !active_dm_key_.empty()) {
        const auto dit = dm_display_names_.find(active_dm_key_);
        client_.send_direct_message(dit != dm_display_names_.end() ? dit->second : active_dm_key_, line);
    } else {
        client_.send_room_message(active_room_, line);
    }
}

void ClientView::render(float dt, ImFont* mono_font, float ui_scale) {
    const float s = std::max(1.0f, ui_scale);
    poll_events(dt);

    render_connection_bar(mono_font, s);

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float left_w = 240.0f * s;
    const float right_w = 265.0f * s;
    const float center_w = std::max(300.0f * s, avail.x - left_w - right_w - 16.0f * s);

    ImGui::BeginChild("##LeftRooms", ImVec2(left_w, avail.y), ImGuiChildFlags_Borders);
    render_left_sidebar(s);
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("##CenterChat", ImVec2(center_w, avail.y), ImGuiChildFlags_Borders);
    render_chat_center(mono_font, s);
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("##RightUsers", ImVec2(0.0f, avail.y), ImGuiChildFlags_Borders);
    render_users_sidebar(mono_font);
    ImGui::EndChild();
}

void ClientView::render_connection_bar(ImFont* mono_font, float s) {
    const bool connected = client_.is_connected();
    const bool connecting = client_.is_connecting();
    const float bar_h = connected
                            ? (ImGui::GetFrameHeightWithSpacing() + 20.0f * s)
                            : (ImGui::GetFrameHeightWithSpacing() * 2.1f + 16.0f * s);
    ImGui::BeginChild("##ClientConnBar", ImVec2(0.0f, bar_h), ImGuiChildFlags_Borders);

    if (connected) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.24f, 0.88f, 0.56f, 1.0f), "● ONLINE");
        ImGui::SameLine();
        ImGui::TextColored(color_for_user(client_.username()), "%s", client_.username().c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::PushFont(mono_font);
        ImGui::TextColored(ImVec4(0.38f, 0.88f, 1.00f, 1.0f),
                           "My Socket: %s:%u (#%llu)",
                           host_buf_.data(),
                           static_cast<unsigned>(client_.local_port()),
                           static_cast<unsigned long long>(client_.client_id()));
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        if (ImGui::Button("Rename")) {
            copy_to_buf(nick_buf_.data(), nick_buf_.size(), client_.username());
            ImGui::OpenPopup("RenamePopup");
        }
        if (ImGui::BeginPopup("RenamePopup")) {
            ImGui::SetNextItemWidth(160.0f * s);
            const bool enter_nick = ImGui::InputText("##NickField", nick_buf_.data(), nick_buf_.size(),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            const bool valid_nick = nick_buf_[0] != '\0';
            ImGui::BeginDisabled(!valid_nick);
            if ((ImGui::Button("Apply") || enter_nick) && valid_nick) {
                client_.change_nick(nick_buf_.data());
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.20f, 0.22f, 1.0f));
        if (ImGui::Button("Disconnect")) {
            disconnect_now("Disconnected cleanly.");
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::Checkbox("Show Ports", &show_endpoints_);

        if (!banner_text_.empty() && (banner_is_error_ || banner_is_admin_)) {
            ImGui::SameLine();
            const ImVec4 bcol = banner_is_error_
                                    ? ImVec4(0.98f, 0.44f, 0.44f, 1.0f)
                                    : ImVec4(0.98f, 0.78f, 0.30f, 1.0f);
            ImGui::TextColored(bcol, "  |  %s", banner_text_.c_str());
        }
    } else {
        ImGui::AlignTextToFramePadding();
        if (connecting) {
            ImGui::TextColored(ImVec4(0.98f, 0.76f, 0.30f, 1.0f), "● CONNECTING");
        } else {
            ImGui::TextColored(ImVec4(0.92f, 0.42f, 0.42f, 1.0f), "● OFFLINE");
        }
        ImGui::SameLine();

        ImGui::BeginDisabled(connecting);
        ImGui::TextDisabled("Host:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f * s);
        ImGui::InputText("##Host", host_buf_.data(), host_buf_.size());
        ImGui::SameLine();
        ImGui::TextDisabled("Port:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0f * s);
        ImGui::InputInt("##Port", &port_input_, 0, 0);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            port_input_ = std::clamp(port_input_, 1, 65535);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Your Name:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130.0f * s);
        const bool enter_conn = ImGui::InputText("##Name", name_buf_.data(), name_buf_.size(),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.54f, 0.34f, 1.0f));
        if (ImGui::Button("Connect") || enter_conn) {
            connect_now();
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();

        if (!banner_text_.empty()) {
            ImGui::TextColored(
                banner_is_error_ ? ImVec4(0.98f, 0.44f, 0.44f, 1.0f) : ImVec4(0.72f, 0.82f, 0.94f, 1.0f),
                "%s", banner_text_.c_str());
        }
    }

    ImGui::EndChild();
}

void ClientView::render_left_sidebar(float s) {
    ImGui::TextColored(ImVec4(0.45f, 0.80f, 1.0f, 1.0f), "CHAT ROOMS");
    ImGui::TextDisabled("Click a room to move there:");
    ImGui::Separator();

    const float dm_section_h = 185.0f * s;
    const float rooms_h = std::max(120.0f * s, ImGui::GetContentRegionAvail().y - dm_section_h - 56.0f * s);

    ImGui::BeginChild("##RoomListSide", ImVec2(0.0f, rooms_h), ImGuiChildFlags_None);
    for (const auto& r : rooms_) {
        const bool selected = (!viewing_dm_ && active_room_ == r.name);
        const auto uit = unread_rooms_.find(r.name);
        const int unread = (uit != unread_rooms_.end()) ? uit->second : 0;
        std::string label = (selected ? "● " : "   ") + r.name + "  (" + std::to_string(r.member_count) + ")";
        if (unread > 0) {
            label += "  [" + std::to_string(unread) + " new]";
        }
        label += "###room_" + r.name;
        if (ImGui::Selectable(label.c_str(), selected)) {
            viewing_dm_ = false;
            unread_rooms_[r.name] = 0;
            if (active_room_ != r.name && client_.is_connected()) {
                stop_local_typing();
                client_.join_room(r.name);
            } else {
                active_room_ = r.name;
            }
            scroll_to_bottom_ = true;
        }
        if (r.name == "#general") {
            ImGui::TextDisabled("     Main lobby room");
        } else if (r.name == "#random") {
            ImGui::TextDisabled("     Separate 2nd room");
        }
    }
    ImGui::EndChild();

    ImGui::BeginDisabled(!client_.is_connected());
    ImGui::SetNextItemWidth(-64.0f * s);
    const bool enter_room = ImGui::InputTextWithHint(
        "##JoinRoomIn", "#join-room", new_room_buf_.data(), new_room_buf_.size(),
        ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((ImGui::Button("Join") || enter_room) && new_room_buf_[0] != '\0') {
        stop_local_typing();
        client_.join_room(new_room_buf_.data());
        new_room_buf_[0] = '\0';
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.84f, 0.58f, 0.98f, 1.0f), "DIRECT MESSAGES");
    ImGui::Separator();

    ImGui::BeginChild("##DmListSide", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    if (dm_logs_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.62f, 0.72f, 1.0f));
        ImGui::TextWrapped("Click [DM] next to any online user on the right to start a private chat.");
        ImGui::PopStyleColor();
    } else {
        for (const auto& [peer_key, msgs] : dm_logs_) {
            const bool selected = (viewing_dm_ && active_dm_key_ == peer_key);
            const auto uit = unread_dms_.find(peer_key);
            const int unread = (uit != unread_dms_.end()) ? uit->second : 0;
            const auto dit = dm_display_names_.find(peer_key);
            const std::string& peer_disp = (dit != dm_display_names_.end()) ? dit->second : peer_key;
            std::string label = "@ " + peer_disp;
            if (unread > 0) {
                label += "  [" + std::to_string(unread) + "]";
            }
            label += "###dm_" + peer_key;
            if (ImGui::Selectable(label.c_str(), selected)) {
                stop_local_typing();
                viewing_dm_ = true;
                active_dm_key_ = peer_key;
                unread_dms_[peer_key] = 0;
                scroll_to_bottom_ = true;
            }
        }
    }
    ImGui::EndChild();
}

void ClientView::render_chat_center(ImFont* mono_font, float s) {
    const auto dit_hdr = dm_display_names_.find(active_dm_key_);
    const std::string dm_disp = (dit_hdr != dm_display_names_.end()) ? dit_hdr->second : active_dm_key_;

    if (viewing_dm_) {
        ImGui::TextColored(ImVec4(0.84f, 0.58f, 0.98f, 1.0f), "Private Chat with @%s", dm_disp.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("— only you & @%s see this", dm_disp.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(("Back to " + active_room_).c_str())) {
            viewing_dm_ = false;
            scroll_to_bottom_ = true;
        }
    } else {
        int in_this_room = 0;
        for (const auto& u : users_) {
            if (u.room == active_room_) ++in_this_room;
        }
        ImGui::TextColored(ImVec4(0.45f, 0.82f, 1.0f, 1.0f), "Room: %s", active_room_.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("— %d %s here (only people in %s see messages sent here)",
                            in_this_room, in_this_room == 1 ? "person" : "people", active_room_.c_str());
    }
    ImGui::Separator();

    const float footer_h = ImGui::GetFrameHeightWithSpacing() * 2.1f + 12.0f * s;
    ImGui::BeginChild("##MsgScroll", ImVec2(0.0f, -footer_h), ImGuiChildFlags_None);

    const std::vector<UiMessage>* messages_ptr = nullptr;
    if (viewing_dm_) {
        if (auto it = dm_logs_.find(active_dm_key_); it != dm_logs_.end()) {
            messages_ptr = &it->second;
        }
    } else {
        if (auto it = room_logs_.find(active_room_); it != room_logs_.end()) {
            messages_ptr = &it->second;
        }
    }

    if (messages_ptr == nullptr || messages_ptr->empty()) {
        ImGui::Spacing();
        if (!client_.is_connected()) {
            ImGui::TextColored(ImVec4(0.98f, 0.76f, 0.34f, 1.0f), "Not connected to a server yet.");
            ImGui::TextWrapped("Make sure ChatRoom Server is running (chat_server_gui.exe), enter your Name at the top, and click [Connect].");
        } else if (viewing_dm_) {
            ImGui::TextColored(ImVec4(0.84f, 0.58f, 0.98f, 1.0f), "Private conversation with @%s", dm_disp.c_str());
            ImGui::TextWrapped("Type a message below and press Enter. Only you and @%s can see this DM.", dm_disp.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.42f, 0.86f, 0.98f, 1.0f), "Welcome to %s!", active_room_.c_str());
            ImGui::TextWrapped("Type a message below and press Enter to chat. Your messages are persisted in SQLite3 and your TCP port (:%u) appears live in the Server Control Center.",
                               static_cast<unsigned>(client_.local_port()));
        }
    } else {
        bool in_history = false;
        for (const auto& m : *messages_ptr) {
            if (m.is_history && !in_history) {
                ImGui::SeparatorText("Persisted SQLite History");
                in_history = true;
            } else if (!m.is_history && in_history) {
                ImGui::SeparatorText("Live Session");
                in_history = false;
            }

            if (m.severity == "admin" || m.severity == "warn" || m.severity == "error") {
                const ImVec4 col = (m.severity == "error")
                                       ? ImVec4(0.98f, 0.40f, 0.44f, 1.0f)
                                       : ImVec4(0.98f, 0.78f, 0.30f, 1.0f);
                ImGui::TextDisabled("[%s]", format_time_hms(m.timestamp_ms).c_str());
                ImGui::SameLine();
                ImGui::TextColored(col, "[%s] %s", m.sender.c_str(), m.body.c_str());
            } else if (m.severity == "info") {
                ImGui::TextDisabled("[%s] * %s", format_time_hms(m.timestamp_ms).c_str(), m.body.c_str());
            } else {
                ImGui::TextDisabled("[%s]", format_time_hms(m.timestamp_ms).c_str());
                ImGui::SameLine();
                ImGui::TextColored(color_for_user(m.sender), "%s", m.sender.c_str());
                if (show_endpoints_ && !m.endpoint.empty()) {
                    ImGui::SameLine();
                    ImGui::PushFont(mono_font);
                    ImGui::TextDisabled("(%s)", m.endpoint.c_str());
                    ImGui::PopFont();
                }
                ImGui::SameLine();
                ImGui::TextWrapped(": %s", m.body.c_str());
            }
        }
    }

    if (scroll_to_bottom_) {
        ImGui::SetScrollHereY(1.0f);
        scroll_to_bottom_ = false;
    }
    ImGui::EndChild();

    std::string typing_line;
    if (!viewing_dm_) {
        const auto it = typing_timers_.find(active_room_);
        if (it != typing_timers_.end() && !it->second.empty()) {
            bool first = true;
            for (const auto& [who, _] : it->second) {
                if (!first) typing_line += ", ";
                typing_line += who;
                first = false;
            }
            typing_line += (it->second.size() == 1 ? " is typing..." : " are typing...");
        }
    }
    if (!typing_line.empty()) {
        ImGui::TextColored(ImVec4(0.45f, 0.84f, 0.98f, 1.0f), "%s", typing_line.c_str());
    } else {
        ImGui::TextDisabled("Commands: /join #room  |  /dm user msg  |  /nick name  |  /clear");
    }

    if (focus_input_next_) {
        ImGui::SetKeyboardFocusHere();
        focus_input_next_ = false;
    }
    const std::string hint = viewing_dm_ ? ("Message @" + dm_disp + "...") : ("Message " + active_room_ + "...");
    ImGui::SetNextItemWidth(-86.0f * s);
    const bool submitted = ImGui::InputTextWithHint(
        "##ChatInput", hint.c_str(), input_buf_.data(), input_buf_.size(),
        ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::IsItemEdited() && client_.is_connected() && !viewing_dm_) {
        local_typing_idle_ = 0.0f;
        if (!local_typing_sent_ && input_buf_[0] != '\0' && input_buf_[0] != '/') {
            local_typing_sent_ = true;
            local_typing_refresh_ = 0.0f;
            client_.send_typing(active_room_, true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Send", ImVec2(76.0f * s, 0.0f)) || submitted) {
        submit_input();
    }
}

void ClientView::render_users_sidebar(ImFont* mono_font) {
    ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "ONLINE USERS (%zu)", users_.size());
    ImGui::Separator();

    const std::string me = client_.username();

    auto render_user_row = [&](const ClientInfo& u) {
        const std::string uid = "u_" + std::to_string(u.id);
        ImGui::PushID(uid.c_str());
        ImGui::TextColored(u.muted ? ImVec4(0.98f, 0.68f, 0.24f, 1.0f) : ImVec4(0.28f, 0.88f, 0.56f, 1.0f), "●");
        ImGui::SameLine();
        ImGui::TextColored(color_for_user(u.username), "%s", u.username.c_str());
        if (iequals(u.username, me)) {
            ImGui::SameLine();
            ImGui::TextDisabled("(you)");
        } else {
            ImGui::SameLine();
            if (ImGui::SmallButton("DM")) {
                stop_local_typing();
                const std::string key = canonical_key(u.username);
                dm_display_names_[key] = u.username;
                viewing_dm_ = true;
                active_dm_key_ = key;
                dm_logs_[key];
                unread_dms_[key] = 0;
                scroll_to_bottom_ = true;
                focus_input_next_ = true;
            }
        }
        if (show_endpoints_ && !u.endpoint.empty()) {
            const auto colon = u.endpoint.rfind(':');
            const std::string short_port = (colon != std::string::npos) ? u.endpoint.substr(colon) : u.endpoint;
            ImGui::PushFont(mono_font);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.65f, 0.78f, 1.0f));
            ImGui::TextWrapped("  Port %s • %s%s", short_port.c_str(), u.room.c_str(), u.muted ? " [MUTED]" : "");
            ImGui::PopStyleColor();
            ImGui::PopFont();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Full endpoint: %s", u.endpoint.c_str());
            }
        }
        ImGui::PopID();
    };

    ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.62f, 1.0f), "In %s (can hear you)", active_room_.c_str());
    for (const auto& u : users_) {
        if (u.room == active_room_) {
            render_user_row(u);
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("In Other Rooms (click DM)");
    for (const auto& u : users_) {
        if (u.room != active_room_) {
            render_user_row(u);
        }
    }
}

} // namespace chat::gui
