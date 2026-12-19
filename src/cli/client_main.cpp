#include "chat/client.hpp"

#include <atomic>
#include <charconv>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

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

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 25000;
    std::string name = "guest";
    std::string room = "#general";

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
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: chat_client [--host 127.0.0.1] [--port 25000] [--name Alice] [--room #general]\n";
            return 0;
        }
    }

    // Declare callback-referenced state BEFORE ChatClient so destructor order is UAF-free
    std::mutex cout_mutex;
    std::vector<chat::ClientInfo> last_users;
    std::vector<chat::RoomInfo> last_rooms;
    std::atomic<bool> done{false};
    chat::ChatClient client;

    client.set_event_callback([&](const chat::ClientEvent& ev) {
        std::lock_guard<std::mutex> lock(cout_mutex);
        const std::string ts = chat::format_time_hms(ev.timestamp_ms);
        switch (ev.kind) {
            case chat::ClientEventKind::Connected:
                std::cout << "[" << ts << "] * Connected as " << ev.sender
                          << " (ID #" << ev.client_id << ", local port " << client.local_port()
                          << ") in " << ev.room << "\n"
                          << "Commands: /join #room | /dm <user> <msg> | /nick <name> | /who | /rooms | /quit\n"
                          << std::flush;
                break;
            case chat::ClientEventKind::HistoryLoaded:
                if (!ev.history.empty()) {
                    std::cout << "--- History for " << ev.room << " (" << ev.history.size() << " msgs) ---\n";
                    for (const auto& m : ev.history) {
                        std::cout << "[" << chat::format_time_hms(m.timestamp_ms) << "] "
                                  << m.sender_name << " (" << m.sender_endpoint << "): " << m.body << '\n';
                    }
                    std::cout << "--- End of history ---\n" << std::flush;
                }
                break;
            case chat::ClientEventKind::RoomJoined:
                std::cout << "[" << ts << "] * Switched to room " << ev.room << '\n' << std::flush;
                break;
            case chat::ClientEventKind::RoomMessage:
                std::cout << "[" << ts << "] [" << ev.room << "] " << ev.sender
                          << " (" << ev.endpoint << "): " << ev.text << '\n' << std::flush;
                break;
            case chat::ClientEventKind::DirectMessage:
                std::cout << "[" << ts << "] [DM " << ev.sender << " -> " << ev.target << "]: "
                          << ev.text << '\n' << std::flush;
                break;
            case chat::ClientEventKind::ServerNotice:
                std::cout << "[" << ts << "] [SERVER/" << ev.code << "] " << ev.text << '\n' << std::flush;
                break;
            case chat::ClientEventKind::NickChanged:
                std::cout << "[" << ts << "] * " << ev.sender << " -> " << ev.target << '\n' << std::flush;
                break;
            case chat::ClientEventKind::UserListUpdated:
                last_users = ev.users;
                break;
            case chat::ClientEventKind::RoomListUpdated:
                last_rooms = ev.rooms;
                break;
            case chat::ClientEventKind::Kicked:
                std::cout << "[" << ts << "] ! KICKED: " << ev.text << '\n' << std::flush;
                done.store(true, std::memory_order_release);
                break;
            case chat::ClientEventKind::Error:
                std::cout << "[" << ts << "] ! ERROR (" << ev.code << "): " << ev.text << '\n' << std::flush;
                break;
            case chat::ClientEventKind::Disconnected:
                std::cout << "[" << ts << "] * Disconnected: " << ev.text << '\n' << std::flush;
                done.store(true, std::memory_order_release);
                break;
            case chat::ClientEventKind::TypingUpdate:
                break;
        }
    });

    client.connect(host, port, name, room);

    std::string line;
    while (!done.load(std::memory_order_acquire) && std::getline(std::cin, line)) {
        if (line.empty()) {
            continue;
        }
        if (line[0] == '/') {
            std::istringstream iss(line);
            std::string cmd;
            iss >> cmd;
            if (cmd == "/quit" || cmd == "/exit") {
                break;
            } else if (cmd == "/join") {
                std::string target_room;
                if (iss >> target_room) {
                    client.join_room(target_room);
                }
            } else if (cmd == "/dm" || cmd == "/w") {
                std::string target_user, msg;
                if (iss >> target_user) {
                    std::getline(iss >> std::ws, msg);
                    if (!msg.empty()) {
                        client.send_direct_message(target_user, msg);
                    }
                }
            } else if (cmd == "/nick") {
                std::string new_name;
                if (iss >> new_name) {
                    client.change_nick(new_name);
                }
            } else if (cmd == "/who") {
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "--- Online Users (" << last_users.size() << ") ---\n";
                for (const auto& u : last_users) {
                    std::cout << "  #" << u.id << " " << u.username << " (" << u.endpoint
                              << ") in " << u.room << (u.muted ? " [MUTED]" : "") << '\n';
                }
            } else if (cmd == "/rooms") {
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "--- Rooms (" << last_rooms.size() << ") ---\n";
                for (const auto& r : last_rooms) {
                    std::cout << "  " << r.name << " (" << r.member_count << " online, "
                              << r.total_messages << " msgs)\n";
                }
            } else {
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "Unknown command. Try /join, /dm, /nick, /who, /rooms, /quit.\n";
            }
        } else {
            client.send_room_message(client.active_room(), line);
        }
    }

    client.disconnect();
    return 0;
}
