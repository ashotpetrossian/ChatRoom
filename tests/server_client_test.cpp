#include "chat/client.hpp"
#include "chat/protocol.hpp"
#include "chat/server.hpp"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <winsock2.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace chat {
namespace {

using namespace std::chrono_literals;

std::filesystem::path unique_temp_db(const char* prefix) {
    static std::atomic<std::uint64_t> seq{0};
    const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    const auto pid = _getpid();
#else
    const auto pid = ::getpid();
#endif
    return std::filesystem::temp_directory_path() /
           (std::string(prefix) + "_" + std::to_string(pid) + "_" +
            std::to_string(ns) + "_" + std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".db");
}

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = 4000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

struct EventCollector {
    ChatClient& client;
    std::vector<ClientEvent> all;

    void pump() {
        auto batch = client.drain_events();
        for (auto& e : batch) {
            all.push_back(std::move(e));
        }
    }

    bool wait_for(const std::function<bool(const ClientEvent&)>& pred,
                  std::chrono::milliseconds timeout = 4000ms) {
        return wait_until([&]() {
            pump();
            for (const auto& e : all) {
                if (pred(e)) {
                    return true;
                }
            }
            return false;
        }, timeout);
    }
};

TEST(ServerClientTest, MultiClientRoomsDirectMessagesEndpointTelemetryAndNickDedup) {
    ServerConfig cfg;
    cfg.port = 0; // Ephemeral port
    cfg.db_path = ":memory:";
    cfg.heartbeat_interval_ms = 100;

    ChatServer server(cfg);
    server.start();
    const std::uint16_t port = server.listen_port();
    ASSERT_NE(port, 0);

    ChatClient alice;
    ChatClient alice_dup;
    ChatClient bob;
    EventCollector ca{alice, {}};
    EventCollector cad{alice_dup, {}};
    EventCollector cb{bob, {}};

    alice.connect("127.0.0.1", port, "Alice", "#general");
    ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));
    EXPECT_EQ(alice.username(), "Alice");

    // Duplicate username gets suffixed cleanly
    alice_dup.connect("127.0.0.1", port, "Alice", "#general");
    ASSERT_TRUE(cad.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));
    EXPECT_EQ(alice_dup.username(), "Alice_2");

    bob.connect("127.0.0.1", port, "Bob", "#general");
    ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));

    // Room broadcast carries exact sender IP:port
    const std::uint16_t alice_port = alice.local_port();
    ASSERT_NE(alice_port, 0);
    alice.send_room_message("#general", "Hello from Alice!");

    ASSERT_TRUE(cb.wait_for([&](const ClientEvent& e) {
        return e.kind == ClientEventKind::RoomMessage &&
               e.sender == "Alice" &&
               e.text == "Hello from Alice!" &&
               e.endpoint == "127.0.0.1:" + std::to_string(alice_port);
    }));

    // Verify Server Control Center snapshot exposes client port, RTT, and packet telemetry
    ASSERT_TRUE(wait_until([&]() {
        const auto snap = server.snapshot();
        if (snap.clients.size() != 3) {
            return false;
        }
        bool found_alice_port = false;
        bool found_packet_with_port = false;
        for (const auto& c : snap.clients) {
            if (c.username == "Alice" && c.port == alice_port && c.rtt_ms >= 0) {
                found_alice_port = true;
            }
        }
        for (const auto& ev : snap.recent_events) {
            if (ev.frame_type == FrameType::ChatMsg && ev.port == alice_port &&
                ev.summary.find("Hello from Alice!") != std::string::npos) {
                found_packet_with_port = true;
            }
        }
        return found_alice_port && found_packet_with_port;
    }));

    // Room isolation: Bob switches to #dev, Alice stays in #general
    bob.join_room("#dev");
    ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::RoomJoined && e.room == "#dev";
    }));
    bob.send_room_message("#dev", "Only in dev");
    ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::RoomMessage && e.room == "#dev" && e.text == "Only in dev";
    }));
    std::this_thread::sleep_for(80ms);
    ca.pump();
    for (const auto& e : ca.all) {
        if (e.kind == ClientEventKind::RoomMessage) {
            EXPECT_NE(e.text, "Only in dev");
        }
    }

    // Direct message reaches Bob & Alice across rooms, NOT Alice_2
    alice.send_direct_message("Bob", "Secret cross-room DM");
    ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::DirectMessage &&
               e.sender == "Alice" && e.target == "Bob" && e.text == "Secret cross-room DM";
    }));
    ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::DirectMessage &&
               e.sender == "Alice" && e.target == "Bob" && e.text == "Secret cross-room DM";
    }));
    std::this_thread::sleep_for(60ms);
    cad.pump();
    for (const auto& e : cad.all) {
        EXPECT_NE(e.kind, ClientEventKind::DirectMessage);
    }

    alice.disconnect();
    alice_dup.disconnect();
    bob.disconnect();
    server.stop();
}

TEST(ServerClientTest, ModerationMuteKickBanAndSqliteRestartHistoryReplay) {
    const auto db_path = unique_temp_db("chatroom_restart");

    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(p, ec);
            std::filesystem::remove(p.string() + "-wal", ec);
            std::filesystem::remove(p.string() + "-shm", ec);
        }
    } cleanup{db_path};

    // Phase 1: Send persisted message, test Mute, Kick, and Ban/Unban
    {
        ServerConfig cfg;
        cfg.port = 0;
        cfg.db_path = db_path.string();
        cfg.heartbeat_interval_ms = 0;

        ChatServer server(cfg);
        server.start();
        const std::uint16_t port = server.listen_port();

        ChatClient alice;
        ChatClient bob;
        EventCollector ca{alice, {}};
        EventCollector cb{bob, {}};

        alice.connect("127.0.0.1", port, "Alice", "#general");
        bob.connect("127.0.0.1", port, "Bob", "#general");
        ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));
        ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));

        alice.send_room_message("#general", "Persisted before restart");
        ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::RoomMessage && e.text == "Persisted before restart";
        }));

        // Mute Alice -> her next message is blocked and she gets a warning notice
        server.set_muted(alice.client_id(), true);
        ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::ServerNotice && e.text.find("muted") != std::string::npos;
        }));
        alice.send_room_message("#general", "Should be blocked");
        std::this_thread::sleep_for(80ms);
        cb.pump();
        for (const auto& e : cb.all) {
            if (e.kind == ClientEventKind::RoomMessage) {
                EXPECT_NE(e.text, "Should be blocked");
            }
        }

        // Kick Bob -> Bob receives Kicked event with reason and disconnects
        server.kick_client(bob.client_id(), "Testing kick");
        ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::Kicked && e.text == "Testing kick";
        }));
        ASSERT_TRUE(wait_until([&]() { return !bob.is_connected(); }));

        // Ban 127.0.0.1 -> new client is immediately rejected with Kicked
        server.ban_ip("127.0.0.1", "Temporary test ban");
        ASSERT_TRUE(wait_until([&]() { return !alice.is_connected(); }));

        ChatClient blocked;
        EventCollector cblk{blocked, {}};
        blocked.connect("127.0.0.1", port, "Intruder", "#general");
        ASSERT_TRUE(cblk.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::Kicked && e.text.find("IP banned") != std::string::npos;
        }));

        // Unban before restart
        server.unban_ip("127.0.0.1");
        ASSERT_TRUE(wait_until([&]() { return server.snapshot().bans.empty(); }));

        blocked.disconnect();
        alice.disconnect();
        bob.disconnect();
        server.stop();
    }

    // Phase 2: Fresh server instance on same SQLite file replays previous message on join!
    {
        ServerConfig cfg;
        cfg.port = 0;
        cfg.db_path = db_path.string();
        cfg.heartbeat_interval_ms = 0;

        ChatServer restarted(cfg);
        restarted.start();

        ChatClient newcomer;
        EventCollector cn{newcomer, {}};
        newcomer.connect("127.0.0.1", restarted.listen_port(), "Newcomer", "#general");
        ASSERT_TRUE(cn.wait_for([](const ClientEvent& e) {
            if (e.kind != ClientEventKind::HistoryLoaded || e.room != "#general") {
                return false;
            }
            for (const auto& m : e.history) {
                if (m.body == "Persisted before restart" && m.sender_name == "Alice") {
                    return true;
                }
            }
            return false;
        }));

        newcomer.disconnect();
        restarted.stop();
    }
}

TEST(ServerClientTest, SecurityAndLifecycleRegressions) {
    ServerConfig cfg;
    cfg.port = 0;
    cfg.db_path = ":memory:";
    cfg.heartbeat_interval_ms = 0;
    cfg.history_replay_limit = 100;

    ChatServer server(cfg);
    server.start();
    const std::uint16_t port = server.listen_port();

    // 1. Posting to a non-joined room is rejected with NOT_IN_ROOM
    ChatClient alice;
    EventCollector ca{alice, {}};
    alice.connect("127.0.0.1", port, "Alice", "#general");
    ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));

    alice.send_room_message("#unauthorized", "Inject attempt");
    ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::Error && e.code == "NOT_IN_ROOM";
    }));

    // 2. ANSI escape sequences are stripped cleanly from chat messages
    alice.send_room_message("#general", "Safe \x1b[31mRED\x1b[0m text");
    ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
        return e.kind == ClientEventKind::RoomMessage && e.text == "Safe RED text";
    }));

    // 3. Multi-batch HistoryBatch (> 48 KiB total) splits cleanly across multiple batches
    const std::string big_msg(1800, 'X');
    for (int i = 0; i < 35; ++i) {
        alice.send_room_message("#general", std::to_string(i) + ":" + big_msg);
    }
    ASSERT_TRUE(wait_until([&]() { return server.snapshot().persisted_messages >= 36; }));

    ChatClient reader;
    EventCollector cr{reader, {}};
    reader.connect("127.0.0.1", port, "Reader", "#general");
    ASSERT_TRUE(wait_until([&]() {
        cr.pump();
        std::size_t batches = 0;
        std::size_t total_msgs = 0;
        for (const auto& e : cr.all) {
            if (e.kind == ClientEventKind::HistoryLoaded && e.room == "#general") {
                ++batches;
                total_msgs += e.history.size();
            }
        }
        return batches >= 2 && total_msgs >= 36;
    }));

    // 4. Calling disconnect() from inside an EventCallback does not deadlock or crash
    std::atomic<bool> callback_disconnected{false};
    {
        ChatClient self_dc;
        self_dc.set_event_callback([&](const ClientEvent& e) {
            if (e.kind == ClientEventKind::Connected) {
                self_dc.disconnect();
                callback_disconnected.store(true, std::memory_order_release);
            }
        });
        self_dc.connect("127.0.0.1", port, "SelfDC", "#general");
        ASSERT_TRUE(wait_until([&]() { return callback_disconnected.load(std::memory_order_acquire); }));
    } // ~ChatClient cleanly joins io_thread_ without UAF or leak

    reader.disconnect();
    alice.disconnect();
    server.stop();
}

TEST(ServerClientTest, NickChangeErrorPathsAndPersistedBanAcrossRestart) {
    const auto db_path = unique_temp_db("chatroom_ban_restart");
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(p, ec);
            std::filesystem::remove(p.string() + "-wal", ec);
            std::filesystem::remove(p.string() + "-shm", ec);
        }
    } cleanup{db_path};

    {
        ServerConfig cfg;
        cfg.port = 0;
        cfg.db_path = db_path.string();
        cfg.heartbeat_interval_ms = 0;

        ChatServer server(cfg);
        server.start();
        const std::uint16_t port = server.listen_port();

        ChatClient alice;
        ChatClient bob;
        EventCollector ca{alice, {}};
        EventCollector cb{bob, {}};

        alice.connect("127.0.0.1", port, "Alice", "#general");
        bob.connect("127.0.0.1", port, "Bob", "#general");
        ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));
        ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) { return e.kind == ClientEventKind::Connected; }));

        // 1. NickChange propagates to both clients and updates Alice's username
        alice.change_nick("AliceRenamed");
        ASSERT_TRUE(cb.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::NickChanged &&
                   e.sender == "Alice" && e.target == "AliceRenamed";
        }));
        ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::NickChanged && e.target == "AliceRenamed";
        }));
        EXPECT_EQ(alice.username(), "AliceRenamed");

        // 2. Direct message to non-existent user returns USER_NOT_FOUND
        alice.send_direct_message("GhostUser", "Are you there?");
        ASSERT_TRUE(ca.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::Error && e.code == "USER_NOT_FOUND";
        }));

        // 3. Duplicate HELLO on an already-authenticated socket returns ALREADY_AUTHENTICATED
        {
            asio::io_context ioc;
            asio::ip::tcp::socket raw(ioc);
            raw.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
#ifdef _WIN32
            const DWORD tv = 3000;
            ::setsockopt(raw.native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                         reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
            struct timeval tv {3, 0};
            ::setsockopt(raw.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
            const auto h1 = encode_frame_fields(FrameType::Hello, {"DupHello", "#general"});
            const auto h2 = encode_frame_fields(FrameType::Hello, {"DupHello2", "#general"});
            ASSERT_TRUE(h1.has_value());
            ASSERT_TRUE(h2.has_value());
            asio::write(raw, asio::buffer(*h1));
            asio::write(raw, asio::buffer(*h2));

            FrameParser parser;
            bool got_already_auth = false;
            const auto dl = std::chrono::steady_clock::now() + 3000ms;
            std::array<std::byte, 2048> buf{};
            while (!got_already_auth && std::chrono::steady_clock::now() < dl) {
                asio::error_code ec;
                const std::size_t n = raw.read_some(asio::buffer(buf), ec);
                if (n > 0) {
                    parser.feed(std::span<const std::byte>(buf.data(), n));
                    auto frames = parser.drain();
                    ASSERT_TRUE(frames.has_value());
                    for (const auto& f : *frames) {
                        if (f.type == FrameType::Error) {
                            auto fields = decode_fields(f.payload);
                            if (fields && !fields->empty() && (*fields)[0] == "ALREADY_AUTHENTICATED") {
                                got_already_auth = true;
                            }
                        }
                    }
                }
                if (ec) break;
            }
            EXPECT_TRUE(got_already_auth);
            raw.close();
        }

        // 4. Ban 127.0.0.1 and stop server WITHOUT unbanning
        server.ban_ip("127.0.0.1", "Persistent ban test");
        ASSERT_TRUE(wait_until([&]() { return !alice.is_connected() && !bob.is_connected(); }));

        alice.disconnect();
        bob.disconnect();
        server.stop();
    }

    // 5. Restart server on same SQLite DB -> ban persists and still rejects 127.0.0.1
    {
        ServerConfig cfg;
        cfg.port = 0;
        cfg.db_path = db_path.string();
        cfg.heartbeat_interval_ms = 0;

        ChatServer restarted(cfg);
        restarted.start();

        ChatClient blocked;
        EventCollector cblk{blocked, {}};
        blocked.connect("127.0.0.1", restarted.listen_port(), "BannedUser", "#general");
        ASSERT_TRUE(cblk.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::Kicked &&
                   e.text.find("Persistent ban test") != std::string::npos;
        }));
        blocked.disconnect();

        // Unban and verify reconnection succeeds
        restarted.unban_ip("127.0.0.1");
        ASSERT_TRUE(wait_until([&]() { return restarted.snapshot().bans.empty(); }));

        ChatClient allowed;
        EventCollector callow{allowed, {}};
        allowed.connect("127.0.0.1", restarted.listen_port(), "AllowedUser", "#general");
        ASSERT_TRUE(callow.wait_for([](const ClientEvent& e) {
            return e.kind == ClientEventKind::Connected;
        }));

        allowed.disconnect();
        restarted.stop();
    }
}

} // namespace
} // namespace chat
