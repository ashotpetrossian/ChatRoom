#include "chat/client.hpp"
#include "chat/server.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace chat {
namespace {

using namespace std::chrono_literals;

TEST(StressTest, SixteenConcurrentClientsBurstMessagingAndCleanTeardown) {
    ServerConfig cfg;
    cfg.port = 0;
    cfg.db_path = ":memory:";
    cfg.heartbeat_interval_ms = 0;

    ChatServer server(cfg);
    server.start();
    const std::uint16_t port = server.listen_port();

    constexpr int kClients = 16;
    constexpr int kMsgsPerClient = 5;
    constexpr int kExpectedPerClient = (kClients / 2) * kMsgsPerClient; // 8 peers per room * 5 msgs = 40
    std::vector<std::unique_ptr<ChatClient>> clients;
    clients.reserve(kClients);
    std::atomic<int> connected_count{0};
    std::array<std::atomic<int>, kClients> recv_counts{};
    for (auto& c : recv_counts) {
        c.store(0, std::memory_order_relaxed);
    }

    for (int i = 0; i < kClients; ++i) {
        auto c = std::make_unique<ChatClient>();
        c->set_event_callback([&, idx = static_cast<std::size_t>(i)](const ClientEvent& e) {
            if (e.kind == ClientEventKind::Connected) {
                connected_count.fetch_add(1, std::memory_order_relaxed);
            } else if (e.kind == ClientEventKind::RoomMessage) {
                recv_counts[idx].fetch_add(1, std::memory_order_relaxed);
            }
        });
        const std::string room = (i % 2 == 0) ? "#general" : "#loadtest";
        c->connect("127.0.0.1", port, "bot_" + std::to_string(i), room);
        clients.push_back(std::move(c));
    }

    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    while (connected_count.load(std::memory_order_relaxed) < kClients &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_EQ(connected_count.load(), kClients);

    // Burst messages from all 16 clients simultaneously
    for (int m = 0; m < kMsgsPerClient; ++m) {
        for (int i = 0; i < kClients; ++i) {
            const std::string room = (i % 2 == 0) ? "#general" : "#loadtest";
            clients[static_cast<std::size_t>(i)]->send_room_message(
                room, "burst_" + std::to_string(i) + "_" + std::to_string(m));
        }
    }

    const auto all_received = [&]() {
        for (const auto& cnt : recv_counts) {
            if (cnt.load(std::memory_order_relaxed) < kExpectedPerClient) {
                return false;
            }
        }
        return true;
    };

    const auto msg_deadline = std::chrono::steady_clock::now() + 6000ms;
    while ((server.snapshot().persisted_messages < static_cast<std::uint64_t>(kClients * kMsgsPerClient) ||
            !all_received()) &&
           std::chrono::steady_clock::now() < msg_deadline) {
        std::this_thread::sleep_for(15ms);
    }
    EXPECT_EQ(server.snapshot().persisted_messages,
              static_cast<std::uint64_t>(kClients * kMsgsPerClient));
    for (std::size_t i = 0; i < kClients; ++i) {
        EXPECT_EQ(recv_counts[i].load(std::memory_order_relaxed), kExpectedPerClient)
            << "Client bot_" << i << " missed room broadcast messages";
    }

    // Concurrent disconnect & clean shutdown
    for (auto& c : clients) {
        c->disconnect();
    }
    const auto dc_deadline = std::chrono::steady_clock::now() + 4000ms;
    while (!server.snapshot().clients.empty() && std::chrono::steady_clock::now() < dc_deadline) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(server.snapshot().clients.empty());
    server.stop();
}

} // namespace
} // namespace chat
