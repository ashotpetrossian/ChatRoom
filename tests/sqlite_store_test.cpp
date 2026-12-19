#include "chat/sqlite_store.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace chat {
namespace {

class TempDbPath {
public:
    TempDbPath() {
        static std::atomic<std::uint64_t> seq{0};
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
        const auto pid = _getpid();
#else
        const auto pid = ::getpid();
#endif
        path_ = std::filesystem::temp_directory_path() /
                ("chatroom_test_" + std::to_string(pid) + "_" + std::to_string(ns) + "_" +
                 std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".db");
    }
    ~TempDbPath() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        std::filesystem::remove(path_.string() + "-wal", ec);
        std::filesystem::remove(path_.string() + "-shm", ec);
    }
    [[nodiscard]] std::string str() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

TEST(SqliteStoreTest, SeedsDefaultRoomsAndPreservesChronologicalOrder) {
    SqliteStore store(":memory:");
    const auto rooms = store.list_rooms();
    ASSERT_GE(rooms.size(), 2u);
    EXPECT_EQ(rooms[0].name, "#general");

    const auto id1 = store.append_room_message(1000, "#general", "Alice", "127.0.0.1:50001", "msg 1");
    const auto id2 = store.append_room_message(2000, "#general", "Bob", "127.0.0.1:50002", "msg 2");
    const auto id3 = store.append_room_message(3000, "#general", "Alice", "127.0.0.1:50001", "msg 3");
    EXPECT_LT(id1, id2);
    EXPECT_LT(id2, id3);

    const auto recent2 = store.recent_room_messages("#general", 2);
    ASSERT_EQ(recent2.size(), 2u);
    EXPECT_EQ(recent2[0].body, "msg 2");
    EXPECT_EQ(recent2[1].body, "msg 3");
    EXPECT_EQ(recent2[0].sender_endpoint, "127.0.0.1:50002");
}

TEST(SqliteStoreTest, PersistsRoomsMessagesDmsAndBansAcrossRestart) {
    TempDbPath db;
    const std::string sqli = "'); DROP TABLE messages; --";

    {
        SqliteStore store(db.str());
        store.ensure_room("#cpp23", "Modern C++ discussion");
        (void)store.append_room_message(101, "#cpp23", "Ashot", "127.0.0.1:51001", sqli);
        (void)store.append_direct_message(102, "Ashot", "127.0.0.1:51001", "Bob", "Private ping");
        store.ban_ip("10.0.0.99", "Spam bot", 5000);
        EXPECT_EQ(store.total_message_count(), 2u);
    }

    // Reopen fresh handle to verify WAL durability on disk
    {
        SqliteStore reopened(db.str());
        const auto msgs = reopened.recent_room_messages("#cpp23", 10);
        ASSERT_EQ(msgs.size(), 1u);
        EXPECT_EQ(msgs[0].body, sqli);
        EXPECT_EQ(msgs[0].sender_name, "Ashot");

        const auto dms = reopened.recent_direct_messages_for("Bob", 10);
        ASSERT_EQ(dms.size(), 1u);
        EXPECT_EQ(dms[0].body, "Private ping");
        EXPECT_EQ(dms[0].target_user, "Bob");

        const auto ban = reopened.find_ban("10.0.0.99");
        ASSERT_TRUE(ban.has_value());
        EXPECT_EQ(ban->reason, "Spam bot");

        EXPECT_TRUE(reopened.unban_ip("10.0.0.99"));
        EXPECT_FALSE(reopened.find_ban("10.0.0.99").has_value());
    }
}

} // namespace
} // namespace chat
