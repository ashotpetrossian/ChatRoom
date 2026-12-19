#pragma once

#include "chat/client.hpp"
#include "chat/server.hpp"

#include <imgui.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace chat::gui {

class ServerView {
public:
    ServerView(std::string initial_host, std::uint16_t initial_port,
               std::uint16_t initial_web_port, std::string initial_db, bool auto_start);
    ~ServerView();

    void render(float dt, ImFont* mono_font, float ui_scale);
    [[nodiscard]] std::string window_title() const;

private:
    struct DemoBotRunner {
        bool active = false;
        float elapsed = 0.0f;
        int stage = 0;
        std::vector<std::unique_ptr<ChatClient>> bots;
    };

    void start_server();
    void stop_server();
    void stop_demo_bots();
    void tick_demo_bots(float dt);
    void start_demo_bots();
    bool launch_named_client(const std::string& name);

    void render_control_bar(const ServerSnapshot& snap, float s);
    void render_metrics_strip(const ServerSnapshot& snap, float s);
    void render_clients_panel(const ServerSnapshot& snap, ImFont* mono_font, float s);
    void render_packet_inspector(const ServerSnapshot& snap, ImFont* mono_font, float s);
    void render_right_ops_panel(const ServerSnapshot& snap, ImFont* mono_font, float s);

    std::unique_ptr<ChatServer> server_;
    ServerSnapshot cached_snap_;
    float history_refresh_accum_ = 0.0f;

    std::array<char, 64> host_buf_{};
    int port_input_ = 25000;
    int web_port_input_ = 8080;
    std::array<char, 256> db_buf_{};

    // Dedicated Quick Client Launcher inputs
    std::array<char, 32> launch_name_buf_{};
    DemoBotRunner demo_bots_;

    std::array<char, 128> filter_buf_{};
    bool filter_in_ = true;
    bool filter_out_ = true;
    bool filter_sys_ = true;
    int filter_type_idx_ = 0;
    bool auto_scroll_log_ = true;

    std::string selected_room_ = "#general";
    std::vector<ChatMessage> selected_room_history_;
    std::array<char, 64> new_room_buf_{};
    std::array<char, 128> new_room_topic_buf_{};

    std::string broadcast_target_room_; // empty = All Connected Clients
    int broadcast_severity_idx_ = 0;
    std::array<char, 512> broadcast_buf_{};

    std::uint64_t selected_client_id_ = 0;
    std::array<char, 256> warn_buf_{};

    std::array<char, 64> manual_ban_ip_buf_{};
    std::array<char, 128> manual_ban_reason_buf_{};

    int spawned_client_count_ = 0;
    std::string status_banner_;
    bool status_is_error_ = false;
};

} // namespace chat::gui
