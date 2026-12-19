#include "chat/protocol.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <vector>

namespace chat {
namespace {

TEST(ProtocolTest, BinarySafeFieldsRoundTripIncludingNulAndUtf8) {
    std::string embedded_nul("hello\0world\nline2|pipe", 22);
    const std::vector<std::string> input = {
        "",
        "Alice",
        embedded_nul,
        "UTF8: cafe\xCC\x81 / \xF0\x9F\x9A\x80",
    };

    auto wire = encode_frame_fields(FrameType::ChatMsg, input);
    ASSERT_TRUE(wire.has_value()) << wire.error();

    FrameParser parser;
    parser.feed(*wire);
    auto frames = parser.drain();
    ASSERT_TRUE(frames.has_value()) << frames.error();
    ASSERT_EQ(frames->size(), 1u);
    EXPECT_EQ((*frames)[0].type, FrameType::ChatMsg);

    auto decoded = decode_fields((*frames)[0].payload);
    ASSERT_TRUE(decoded.has_value()) << decoded.error();
    EXPECT_EQ(*decoded, input);
}

TEST(ProtocolTest, SingleByteFragmentationAndCoalescedMultiFrameStream) {
    auto f1 = encode_frame_fields(FrameType::Hello, {"Alice", "#general"});
    auto f2 = encode_frame_fields(FrameType::ChatMsg, {"#general", "First message"});
    auto f3 = encode_frame_fields(FrameType::DirectMsg, {"Bob", "Secret hello"});
    ASSERT_TRUE(f1 && f2 && f3);

    std::vector<std::byte> stream;
    stream.insert(stream.end(), f1->begin(), f1->end());
    stream.insert(stream.end(), f2->begin(), f2->end());
    stream.insert(stream.end(), f3->begin(), f3->end());

    // Feed 1 byte at a time to stress TCP fragmentation handling
    FrameParser parser;
    std::vector<Frame> collected;
    for (std::byte b : stream) {
        parser.feed(std::span<const std::byte>(&b, 1));
        auto out = parser.drain();
        ASSERT_TRUE(out.has_value()) << out.error();
        for (auto& frame : *out) {
            collected.push_back(std::move(frame));
        }
    }

    ASSERT_EQ(collected.size(), 3u);
    EXPECT_EQ(parser.buffered_bytes(), 0u);
    EXPECT_EQ(collected[0].type, FrameType::Hello);
    EXPECT_EQ(collected[1].type, FrameType::ChatMsg);
    EXPECT_EQ(collected[2].type, FrameType::DirectMsg);

    auto d3 = decode_fields(collected[2].payload);
    ASSERT_TRUE(d3.has_value());
    ASSERT_EQ(d3->size(), 2u);
    EXPECT_EQ((*d3)[0], "Bob");
    EXPECT_EQ((*d3)[1], "Secret hello");
}

TEST(ProtocolTest, RejectsInvalidHeadersOversizeAndUnknownFrameTypes) {
    // 1. Zero-length body
    {
        FrameParser p;
        const std::vector<std::byte> bad = {
            std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
        p.feed(bad);
        EXPECT_FALSE(p.drain().has_value());
    }
    // 2. Oversize frame body (> 64 KiB)
    {
        FrameParser p;
        const std::vector<std::byte> bad = {
            std::byte{0x00}, std::byte{0x02}, std::byte{0x00}, std::byte{0x00}, std::byte{1}};
        p.feed(bad);
        EXPECT_FALSE(p.drain().has_value());
    }
    // 3. Unknown FrameType 0xFF
    {
        FrameParser p;
        const std::vector<std::byte> bad = {
            std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xFF}};
        p.feed(bad);
        EXPECT_FALSE(p.drain().has_value());
    }
    // 4. Encode rejects oversized payload
    {
        std::vector<std::byte> huge(kMaxFrameBodyBytes + 10, std::byte{0x41});
        EXPECT_FALSE(encode_frame(FrameType::ChatMsg, huge).has_value());
    }
    // 5. Truncated field payload
    {
        const std::vector<std::byte> bad = {std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0}};
        EXPECT_FALSE(decode_fields(bad).has_value());
    }
}

TEST(ProtocolTest, NormalizationHelpers) {
    EXPECT_EQ(normalize_room_name("Dev-Ops"), "#dev-ops");
    EXPECT_EQ(normalize_room_name("###Space Room!"), "#spaceroom");
    EXPECT_EQ(normalize_room_name("   "), "#general");

    EXPECT_EQ(normalize_username("  @Alice_1 "), "Alice_1");
    EXPECT_EQ(normalize_username("#Bob-2.0"), "Bob-2.0");
    EXPECT_EQ(normalize_username("   "), "guest");
}

} // namespace
} // namespace chat
