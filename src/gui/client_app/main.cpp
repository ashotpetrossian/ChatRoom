#include "client_view.hpp"
#include "gui_window.hpp"

#include <charconv>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

namespace {

bool parse_port(std::string_view s, std::uint16_t& out) {
    unsigned int val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size() || val < 1 || val > 65535) {
        return false;
    }
    out = static_cast<std::uint16_t>(val);
    return true;
}

bool parse_nonneg_int(std::string_view s, int& out) {
    int val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size() || val < 0) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 25000;
    std::string name = "Alice";
    std::string room = "#general";
    int cascade_idx = 0;
    bool auto_connect = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            if (!parse_port(argv[++i], port)) {
                std::cerr << "Invalid --port value (expected 1..65535)\n";
                return 2;
            }
        } else if (arg == "--name" && i + 1 < argc) {
            name = argv[++i];
        } else if (arg == "--room" && i + 1 < argc) {
            room = argv[++i];
        } else if (arg == "--cascade" && i + 1 < argc) {
            if (!parse_nonneg_int(argv[++i], cascade_idx)) {
                std::cerr << "Invalid --cascade value (expected non-negative integer)\n";
                return 2;
            }
        } else if (arg == "--autoconnect") {
            auto_connect = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: chat_client_gui [--host 127.0.0.1] [--port 25000] [--name Alice] "
                         "[--room #general] [--cascade N] [--autoconnect]\n";
            return 0;
        }
    }

    try {
        chat::gui::GuiWindow window(1120, 740, "ChatRoom Client", 36 * (cascade_idx + 1));
        chat::gui::ClientView view(host, port, name, room, auto_connect);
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
        std::cerr << "ChatRoom Client GUI fatal error: " << ex.what() << '\n';
        return 1;
    }
}
