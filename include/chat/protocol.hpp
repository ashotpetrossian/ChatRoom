#pragma once

#include "chat/types.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace chat {

inline constexpr std::size_t kFrameHeaderBytes = 4;
inline constexpr std::uint32_t kMaxFrameBodyBytes = 65536; // 64 KiB cap (prevents OOM DoS)
inline constexpr std::uint16_t kMaxFieldCount = 2048;

struct Frame {
    FrameType type = FrameType::Error;
    std::vector<std::byte> payload;
};

// Binary-safe length-prefixed field list: [uint16 count] + count * ([uint32 len][bytes]).
[[nodiscard]] std::expected<std::vector<std::byte>, std::string> encode_fields(
    std::initializer_list<std::string_view> fields);
[[nodiscard]] std::expected<std::vector<std::byte>, std::string> encode_fields(
    const std::vector<std::string>& fields);
[[nodiscard]] std::expected<std::vector<std::string>, std::string> decode_fields(
    std::span<const std::byte> payload);

// Encodes a full wire frame: [uint32 big-endian body_len][uint8 FrameType][payload].
[[nodiscard]] std::expected<std::vector<std::byte>, std::string> encode_frame(
    FrameType type, std::span<const std::byte> payload);

[[nodiscard]] std::expected<std::vector<std::byte>, std::string> encode_frame_fields(
    FrameType type, std::initializer_list<std::string_view> fields);

[[nodiscard]] std::expected<std::vector<std::byte>, std::string> encode_frame_fields(
    FrameType type, const std::vector<std::string>& fields);

// Streaming TCP frame parser resilient to arbitrary chunk fragmentation and coalesced frames.
class FrameParser {
public:
    void feed(std::span<const std::byte> chunk);

    // Extracts all complete frames currently buffered. Returns an error on malformed header/size.
    [[nodiscard]] std::expected<std::vector<Frame>, std::string> drain();

    [[nodiscard]] std::size_t buffered_bytes() const noexcept { return buffer_.size() - read_offset_; }
    void clear() noexcept {
        buffer_.clear();
        read_offset_ = 0;
    }

private:
    std::vector<std::byte> buffer_;
    std::size_t read_offset_ = 0;
};

} // namespace chat
