#include "gui_window.hpp"
#include "server_view.hpp"

#include <charconv>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

namespace {

bool parse_port(std::string_view s, std::uint16_t& out, bool allow_zero = false) {
    unsigned int val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size() || val > 65535 || (!allow_zero && val == 0)) {
        return false;
    }
    out = static_cast<std::uint16_t>(val);
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "0.0.0.0"; // Accepts both local PC clients and Wi-Fi phone browsers!
    std::uint16_t port = 25000;
    std::uint16_t web_port = 8080;
    std::string db_path = "chatroom.db";
    bool auto_start = true;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            if (!parse_port(argv[++i], port)) {
                std::cerr << "Invalid --port value (expected 1..65535)\n";
                return 2;
            }
        } else if (arg == "--web-port" && i + 1 < argc) {
            if (!parse_port(argv[++i], web_port, true)) {
                std::cerr << "Invalid --web-port value (expected 0..65535)\n";
                return 2;
            }
        } else if (arg == "--db" && i + 1 < argc) {
            db_path = argv[++i];
        } else if (arg == "--no-autostart") {
            auto_start = false;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: chat_server_gui [--host 0.0.0.0] [--port 25000] [--web-port 8080] "
                         "[--db chatroom.db] [--no-autostart]\n";
            return 0;
        }
    }

    try {
        chat::gui::GuiWindow window(1440, 860, "ChatRoom Server Control Center");
        chat::gui::ServerView view(host, port, web_port, db_path, auto_start);
        std::string last_title;
        window.run([&](float dt) {
            view.render(dt, window.mono_font(), window.ui_scale());
            const std::string title = view.window_title();
            if (title != last_title) {
                window.set_title(title);
                last_title = title;
            }
        });
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "ChatRoom Server GUI fatal error: " << ex.what() << '\n';
        return 1;
    }
}
