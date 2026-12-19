#include "chat/server.hpp"

#include <atomic>
#include <charconv>
#include <csignal>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void handle_signal(int) {
    g_stop_requested = 1;
}

bool parse_port(std::string_view s, std::uint16_t& out) {
    unsigned int val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size() || val > 65535) {
        return false;
    }
    out = static_cast<std::uint16_t>(val);
    return true;
}

void print_help() {
    std::cout << "Admin commands:\n"
              << "  /clients                List connected clients (ID, user, IP:port, room, RTT)\n"
              << "  /rooms                  List rooms & persisted message counts\n"
              << "  /say <message>          Broadcast server notice to all clients\n"
              << "  /kick <id> [reason]     Kick a client by ID\n"
              << "  /mute <id>              Mute a client by ID\n"
              << "  /unmute <id>            Unmute a client by ID\n"
              << "  /ban <ip> [reason]      Ban IP and disconnect matching clients\n"
              << "  /unban <ip>             Remove IP from ban list\n"
              << "  /quit                   Stop server cleanly\n";
}

} // namespace

int main(int argc, char* argv[]) {
    chat::ServerConfig config;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            config.bind_host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            if (!parse_port(argv[++i], config.port)) {
                std::cerr << "Invalid --port value (expected 0..65535)\n";
                return 2;
            }
        } else if (arg == "--web-port" && i + 1 < argc) {
            if (!parse_port(argv[++i], config.web_port)) {
                std::cerr << "Invalid --web-port value (expected 0..65535)\n";
                return 2;
            }
            config.enable_web = (config.web_port > 0);
        } else if (arg == "--db" && i + 1 < argc) {
            config.db_path = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: chat_server [--host 127.0.0.1] [--port 25000] [--web-port 8080] [--db chatroom.db]\n";
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        std::mutex cout_mutex;
        chat::ChatServer server(config);
        server.set_event_callback([&cout_mutex](const chat::PacketEvent& ev) {
            std::lock_guard<std::mutex> lock(cout_mutex);
            const char* dir = (ev.direction == chat::PacketDirection::Inbound)
                                  ? "IN "
                                  : (ev.direction == chat::PacketDirection::Outbound ? "OUT" : "SYS");
            std::cout << "[" << chat::format_time_hms_ms(ev.timestamp_ms) << "] "
                      << dir << " " << ev.ip << ":" << ev.port
                      << " (" << ev.username << ") "
                      << chat::frame_type_name(ev.frame_type)
                      << " [" << ev.bytes << "B] " << ev.summary << '\n'
                      << std::flush;
        });

        server.start();
        {
            std::lock_guard<std::mutex> lock(cout_mutex);
            std::cout << "====================================================\n"
                      << "  ChatRoom Server (C++23 + Standalone Asio + SQLite)\n"
                      << "  Listening : " << config.bind_host << ":" << server.listen_port() << "\n";
            if (server.web_listen_port() > 0) {
                std::cout << "  WebSocket : http://" << config.bind_host << ":" << server.web_listen_port() << "\n";
            }
            std::cout << "  Database  : " << config.db_path << "\n"
                      << "  Type /help for admin commands or /quit to stop.\n"
                      << "====================================================\n";
        }

        std::string line;
        while (g_stop_requested == 0 && std::getline(std::cin, line)) {
            if (line.empty()) {
                continue;
            }
            std::istringstream iss(line);
            std::string cmd;
            iss >> cmd;
            if (cmd == "/quit" || cmd == "/exit") {
                break;
            } else if (cmd == "/help") {
                std::lock_guard<std::mutex> lock(cout_mutex);
                print_help();
            } else if (cmd == "/clients") {
                const auto snap = server.snapshot();
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "--- Connected Clients (" << snap.clients.size() << ") ---\n";
                for (const auto& c : snap.clients) {
                    std::cout << "  #" << c.id << " " << c.username << "  " << c.endpoint
                              << "  room=" << c.room << "  sent=" << c.msgs_sent
                              << "  rtt=" << (c.rtt_ms >= 0 ? std::to_string(c.rtt_ms) + "ms" : "--")
                              << (c.muted ? "  [MUTED]" : "") << '\n';
                }
            } else if (cmd == "/rooms") {
                const auto snap = server.snapshot();
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "--- Rooms (" << snap.rooms.size() << ") ---\n";
                for (const auto& r : snap.rooms) {
                    std::cout << "  " << r.name << "  members=" << r.member_count
                              << "  persisted_msgs=" << r.total_messages << '\n';
                }
            } else if (cmd == "/say") {
                std::string msg;
                std::getline(iss >> std::ws, msg);
                server.broadcast_notice("", msg, "admin");
            } else if (cmd == "/kick") {
                std::uint64_t id = 0;
                std::string reason;
                if (iss >> id) {
                    std::getline(iss >> std::ws, reason);
                    server.kick_client(id, reason.empty() ? "Kicked by admin" : reason);
                }
            } else if (cmd == "/mute") {
                std::uint64_t id = 0;
                if (iss >> id) {
                    server.set_muted(id, true);
                }
            } else if (cmd == "/unmute") {
                std::uint64_t id = 0;
                if (iss >> id) {
                    server.set_muted(id, false);
                }
            } else if (cmd == "/ban") {
                std::string ip, reason;
                if (iss >> ip) {
                    std::getline(iss >> std::ws, reason);
                    server.ban_ip(ip, reason.empty() ? "Banned by admin" : reason);
                }
            } else if (cmd == "/unban") {
                std::string ip;
                if (iss >> ip) {
                    server.unban_ip(ip);
                }
            } else {
                std::lock_guard<std::mutex> lock(cout_mutex);
                std::cout << "Unknown command. Type /help.\n";
            }
        }

        server.stop();
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Fatal server error: " << ex.what() << '\n';
        return 1;
    }
}
