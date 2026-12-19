#include "chat/protocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>

namespace chat {

namespace {

constexpr void write_u16_be(std::vector<std::byte>& out, std::uint16_t v) {
    out.push_back(static_cast<std::byte>((v >> 8) & 0xFFU));
    out.push_back(static_cast<std::byte>(v & 0xFFU));
}

constexpr void write_u32_be(std::vector<std::byte>& out, std::uint32_t v) {
    out.push_back(static_cast<std::byte>((v >> 24) & 0xFFU));
    out.push_back(static_cast<std::byte>((v >> 16) & 0xFFU));
    out.push_back(static_cast<std::byte>((v >> 8) & 0xFFU));
    out.push_back(static_cast<std::byte>(v & 0xFFU));
}

[[nodiscard]] constexpr std::uint16_t read_u16_be(std::span<const std::byte> buf, std::size_t off) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(buf[off])) << 8) |
        static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(buf[off + 1])));
}

[[nodiscard]] constexpr std::uint32_t read_u32_be(std::span<const std::byte> buf, std::size_t off) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(buf[off])) << 24) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(buf[off + 1])) << 16) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(buf[off + 2])) << 8) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(buf[off + 3]));
}

[[nodiscard]] bool is_known_frame_type(std::uint8_t raw) noexcept {
    return raw >= static_cast<std::uint8_t>(FrameType::Hello) &&
           raw <= static_cast<std::uint8_t>(FrameType::Pong);
}

[[nodiscard]] bool is_ascii_alnum(unsigned char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

[[nodiscard]] char to_ascii_lower(unsigned char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch + ('a' - 'A'));
    }
    return static_cast<char>(ch);
}

[[nodiscard]] bool to_local_tm(std::time_t tt, std::tm& out) noexcept {
    out = std::tm{};
#if defined(_WIN32)
    return localtime_s(&out, &tt) == 0;
#else
    return localtime_r(&tt, &out) != nullptr;
#endif
}

template <typename Range>
std::expected<std::vector<std::byte>, std::string> encode_fields_impl(const Range& fields) {
    if (fields.size() > kMaxFieldCount) {
        return std::unexpected("Field count exceeds protocol limit");
    }
    std::size_t total = 2;
    for (const auto& f : fields) {
        if (f.size() > std::numeric_limits<std::uint32_t>::max() ||
            f.size() > kMaxFrameBodyBytes ||
            total + 4 + f.size() > kMaxFrameBodyBytes - 1) {
            return std::unexpected("Encoded fields exceed 64 KiB frame limit");
        }
        total += 4 + f.size();
    }

    std::vector<std::byte> out;
    out.reserve(total);
    write_u16_be(out, static_cast<std::uint16_t>(fields.size()));
    for (const auto& f : fields) {
        write_u32_be(out, static_cast<std::uint32_t>(f.size()));
        const auto* ptr = reinterpret_cast<const std::byte*>(f.data());
        out.insert(out.end(), ptr, ptr + f.size());
    }
    return out;
}

} // namespace

std::string_view frame_type_name(FrameType type) noexcept {
    switch (type) {
        case FrameType::Hello:        return "HELLO";
        case FrameType::Welcome:      return "WELCOME";
        case FrameType::JoinRoom:     return "JOIN_ROOM";
        case FrameType::LeaveRoom:    return "LEAVE_ROOM";
        case FrameType::ChatMsg:      return "CHAT_MSG";
        case FrameType::DirectMsg:    return "DIRECT_MSG";
        case FrameType::Typing:       return "TYPING";
        case FrameType::UserList:     return "USER_LIST";
        case FrameType::RoomList:     return "ROOM_LIST";
        case FrameType::NickChange:   return "NICK_CHANGE";
        case FrameType::ServerNotice: return "SERVER_NOTICE";
        case FrameType::HistoryBatch: return "HISTORY_BATCH";
        case FrameType::Kicked:       return "KICKED";
        case FrameType::Error:        return "ERROR";
        case FrameType::Ping:         return "PING";
        case FrameType::Pong:         return "PONG";
    }
    return "UNKNOWN";
}

std::int64_t now_epoch_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t now_steady_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string format_time_hms(std::int64_t epoch_ms) {
    const auto sec = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm_val{};
    if (!to_local_tm(sec, tm_val)) {
        return "--:--:--";
    }
    std::array<char, 16> buf{};
    std::snprintf(buf.data(), buf.size(), "%02d:%02d:%02d", tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
    return std::string(buf.data());
}

std::string format_time_hms_ms(std::int64_t epoch_ms) {
    const auto sec = static_cast<std::time_t>(epoch_ms / 1000);
    const int ms = static_cast<int>(epoch_ms >= 0 ? (epoch_ms % 1000) : 0);
    std::tm tm_val{};
    if (!to_local_tm(sec, tm_val)) {
        return "--:--:--.---";
    }
    std::array<char, 24> buf{};
    std::snprintf(buf.data(), buf.size(), "%02d:%02d:%02d.%03d",
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, ms);
    return std::string(buf.data());
}

std::string normalize_room_name(std::string_view raw) {
    std::string out;
    out.reserve(32);
    for (unsigned char ch : raw) {
        if (ch == '#' && out.empty()) {
            continue;
        }
        if (is_ascii_alnum(ch) || ch == '-' || ch == '_') {
            out.push_back(to_ascii_lower(ch));
            if (out.size() >= 30) {
                break;
            }
        }
    }
    if (out.empty()) {
        return "#general";
    }
    return "#" + out;
}

std::string normalize_username(std::string_view raw) {
    std::string out;
    out.reserve(24);
    for (unsigned char ch : raw) {
        if (ch < 32 || ch == 127) {
            continue;
        }
        if (out.empty() && (ch == ' ' || ch == '\t' || ch == '@' || ch == '#')) {
            continue;
        }
        if (is_ascii_alnum(ch) || ch == '_' || ch == '-' || ch == '.') {
            out.push_back(static_cast<char>(ch));
            if (out.size() >= 24) {
                break;
            }
        }
    }
    if (out.empty()) {
        return "guest";
    }
    return out;
}

std::string sanitize_display_text(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto ch = static_cast<unsigned char>(raw[i]);
        if (ch == 0x1B) {
            // Strip ANSI CSI escape sequences (\x1b[...letter) to prevent terminal escape injection
            if (i + 1 < raw.size() && raw[i + 1] == '[') {
                i += 2;
                while (i < raw.size()) {
                    const auto c = static_cast<unsigned char>(raw[i]);
                    if (c >= 0x40 && c <= 0x7E) {
                        break;
                    }
                    ++i;
                }
            }
            continue;
        }
        if (ch == '\0' || ch == 0x7F) {
            continue;
        }
        if (ch < 0x20) {
            if (ch == '\t' || ch == '\n') {
                out.push_back(' ');
            }
            continue;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::string truncate_utf8_preview(std::string_view raw, std::size_t max_bytes) {
    const std::string clean = sanitize_display_text(raw);
    if (clean.size() <= max_bytes) {
        return clean;
    }
    std::size_t cut = max_bytes;
    // Step back across UTF-8 continuation bytes (10xxxxxx) so we never split a codepoint
    while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    return clean.substr(0, cut) + "...";
}

std::expected<std::vector<std::byte>, std::string> encode_fields(
    std::initializer_list<std::string_view> fields) {
    return encode_fields_impl(fields);
}

std::expected<std::vector<std::byte>, std::string> encode_fields(
    const std::vector<std::string>& fields) {
    return encode_fields_impl(fields);
}

std::expected<std::vector<std::string>, std::string> decode_fields(std::span<const std::byte> payload) {
    if (payload.empty()) {
        return std::vector<std::string>{};
    }
    if (payload.size() < 2) {
        return std::unexpected("Truncated field count header");
    }
    const std::uint16_t count = read_u16_be(payload, 0);
    if (count > kMaxFieldCount) {
        return std::unexpected("Field count exceeds protocol limit");
    }
    if (static_cast<std::size_t>(count) * 4u > payload.size() - 2u) {
        return std::unexpected("Field count exceeds payload bounds");
    }
    std::size_t pos = 2;
    std::vector<std::string> out;
    out.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        if (pos + 4 > payload.size()) {
            return std::unexpected("Truncated field length header");
        }
        const std::uint32_t len = read_u32_be(payload, pos);
        pos += 4;
        if (len > payload.size() - pos) {
            return std::unexpected("Truncated field body");
        }
        std::string s(len, '\0');
        if (len > 0) {
            std::memcpy(s.data(), payload.data() + pos, len);
        }
        out.push_back(std::move(s));
        pos += len;
    }
    if (pos != payload.size()) {
        return std::unexpected("Unexpected trailing bytes in field payload");
    }
    return out;
}

std::expected<std::vector<std::byte>, std::string> encode_frame(
    FrameType type, std::span<const std::byte> payload) {
    if (payload.size() > kMaxFrameBodyBytes - 1) {
        return std::unexpected("Frame payload exceeds 64 KiB maximum");
    }
    const auto body_len = static_cast<std::uint32_t>(1 + payload.size());
    std::vector<std::byte> wire;
    wire.reserve(kFrameHeaderBytes + body_len);
    write_u32_be(wire, body_len);
    wire.push_back(static_cast<std::byte>(type));
    wire.insert(wire.end(), payload.begin(), payload.end());
    return wire;
}

std::expected<std::vector<std::byte>, std::string> encode_frame_fields(
    FrameType type, std::initializer_list<std::string_view> fields) {
    auto body = encode_fields(fields);
    if (!body) {
        return std::unexpected(body.error());
    }
    return encode_frame(type, *body);
}

std::expected<std::vector<std::byte>, std::string> encode_frame_fields(
    FrameType type, const std::vector<std::string>& fields) {
    auto body = encode_fields(fields);
    if (!body) {
        return std::unexpected(body.error());
    }
    return encode_frame(type, *body);
}

void FrameParser::feed(std::span<const std::byte> chunk) {
    if (chunk.empty()) {
        return;
    }
    if (read_offset_ > 0 && read_offset_ == buffer_.size()) {
        buffer_.clear();
        read_offset_ = 0;
    }
    buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
}

std::expected<std::vector<Frame>, std::string> FrameParser::drain() {
    std::vector<Frame> frames;
    while (buffer_.size() - read_offset_ >= kFrameHeaderBytes) {
        const std::span<const std::byte> avail(buffer_.data() + read_offset_, buffer_.size() - read_offset_);
        const std::uint32_t body_len = read_u32_be(avail, 0);
        if (body_len == 0 || body_len > kMaxFrameBodyBytes) {
            clear();
            return std::unexpected("Invalid frame body length: " + std::to_string(body_len));
        }
        if (avail.size() < kFrameHeaderBytes + body_len) {
            break;
        }
        const std::uint8_t raw_type = std::to_integer<std::uint8_t>(avail[kFrameHeaderBytes]);
        if (!is_known_frame_type(raw_type)) {
            clear();
            return std::unexpected("Unknown frame type: " + std::to_string(raw_type));
        }
        Frame frame;
        frame.type = static_cast<FrameType>(raw_type);
        const std::size_t payload_len = body_len - 1;
        frame.payload.assign(
            avail.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes + 1),
            avail.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes + 1 + payload_len));
        frames.push_back(std::move(frame));
        read_offset_ += kFrameHeaderBytes + body_len;
    }

    if (read_offset_ == buffer_.size()) {
        buffer_.clear();
        read_offset_ = 0;
    } else if (read_offset_ >= 4096) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
        read_offset_ = 0;
    }
    return frames;
}

} // namespace chat
