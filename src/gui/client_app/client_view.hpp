#pragma once

#include "chat/client.hpp"

#include <imgui.h>

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chat::gui {

struct UiMessage {
    std::int64_t msg_id = 0;
    std::int64_t timestamp_ms = 0;
    std::string sender;
    std::string endpoint;
    std::string body;
    std::string severity; // empty for regular chat; "info"|"warn"|"admin"|"error"|"dm"
    bool is_history = false;
};

class ClientView {
public:
    ClientView(std::string host, std::uint16_t port, std::string username, std::string room, bool auto_connect);
    ~ClientView();

    void render(float dt, ImFont* mono_font, float ui_scale);
    [[nodiscard]] std::string window_title() const;

private:
    static constexpr std::size_t kMaxMessagesPerThread = 1000;

    void poll_events(float dt);
    void connect_now();
    void disconnect_now(const std::string& reason);
    void reset_connection_ui_state(const std::string& banner, bool is_error);
    void stop_local_typing();
    bool append_room_msg(const std::string& room, UiMessage msg);
    bool append_dm_msg(const std::string& peer_display, UiMessage msg);
    void submit_input();

    void render_connection_bar(ImFont* mono_font, float s);
    void render_left_sidebar(float s);
    void render_chat_center(ImFont* mono_font, float s);
    void render_users_sidebar(ImFont* mono_font);

    ChatClient client_;

    std::array<char, 64> host_buf_{};
    int port_input_ = 25000;
    std::array<char, 32> name_buf_{};
    std::array<char, 32> nick_buf_{};
    std::array<char, 40> new_room_buf_{};
    std::array<char, 1024> input_buf_{};

    bool viewing_dm_ = false;
    std::string my_name_;
    std::string last_server_key_;
    std::string active_room_ = "#general";
    std::string active_dm_key_;

    std::vector<RoomInfo> rooms_;
    std::vector<ClientInfo> users_;
    std::map<std::string, std::vector<UiMessage>> room_logs_;
    std::map<std::string, std::vector<UiMessage>> dm_logs_;
    std::unordered_map<std::string, std::string> dm_display_names_;
    std::unordered_map<std::string, std::unordered_set<std::int64_t>> seen_room_ids_;
    std::unordered_map<std::string, std::unordered_set<std::int64_t>> seen_dm_ids_;
    std::unordered_map<std::string, int> unread_rooms_;
    std::unordered_map<std::string, int> unread_dms_;

    std::unordered_map<std::string, std::unordered_map<std::string, float>> typing_timers_;
    bool local_typing_sent_ = false;
    float local_typing_idle_ = 0.0f;
    float local_typing_refresh_ = 0.0f;

    bool scroll_to_bottom_ = false;
    bool focus_input_next_ = false;
    bool show_endpoints_ = true;
    std::string banner_text_;
    bool banner_is_error_ = false;
    bool banner_is_admin_ = false;
};

} // namespace chat::gui
