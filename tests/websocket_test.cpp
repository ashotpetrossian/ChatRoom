#include "chat/client.hpp"
#include "chat/server.hpp"
#include "chat/websocket.hpp"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#endif

namespace chat::ws {
namespace {

using namespace std::chrono_literals;

void set_recv_timeout(asio::ip::tcp::socket& sock, int timeout_ms = 3000) {
#ifdef _WIN32
    const DWORD tv = static_cast<DWORD>(timeout_ms);
    ::setsockopt(sock.native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv {};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(sock.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

std::vector<std::byte> make_masked_ws_frame(Opcode op, std::string_view payload, bool fin = true) {
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>((fin ? 0x80u : 0x00u) | static_cast<std::uint8_t>(op)));
    const std::size_t n = payload.size();
    if (n < 126) {
        out.push_back(static_cast<std::byte>(0x80u | n));
    } else {
        out.push_back(static_cast<std::byte>(0x80u | 126u));
        out.push_back(static_cast<std::byte>((n >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(n & 0xFFu));
    }
    const std::array<std::uint8_t, 4> mask = {0x37, 0xFA, 0x21, 0x3D};
    for (auto m : mask) out.push_back(static_cast<std::byte>(m));
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(payload[i]) ^ mask[i & 3u]));
    }
    return out;
}

TEST(WebSocketTest, Rfc6455HandshakeVectorAndMaskedFragmentedFrames) {
    // Official RFC 6455 Section 1.3 test vector
    EXPECT_EQ(compute_accept_key("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    // Fragmented masked text message (two frames) fed 1 byte at a time
    const auto p1 = make_masked_ws_frame(Opcode::Text, "{\"type\":\"chat\",", false);
    const auto p2 = make_masked_ws_frame(Opcode::Continuation, "\"text\":\"hi\"}", true);
    std::vector<std::byte> stream;
    stream.insert(stream.end(), p1.begin(), p1.end());
    stream.insert(stream.end(), p2.begin(), p2.end());

    WsParser parser;
    std::vector<WsFrame> got;
    for (std::byte b : stream) {
        parser.feed(std::span<const std::byte>(&b, 1));
        auto res = parser.drain();
        ASSERT_TRUE(res.has_value()) << res.error();
        for (auto& f : *res) got.push_back(std::move(f));
    }
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].opcode, Opcode::Text);
    EXPECT_EQ(got[0].payload, "{\"type\":\"chat\",\"text\":\"hi\"}");

    // Flat JSON parser handles escapes and UTF-16 emoji surrogate pair (\uD83D\uDE80 -> rocket)
    auto parsed = parse_flat_json_object(R"({"type":"chat","text":"Hello \"phone\" \uD83D\uDE80"})");
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ((*parsed)["type"], "chat");
    EXPECT_EQ((*parsed)["text"], "Hello \"phone\" \xF0\x9F\x9A\x80");
}

TEST(WebSocketTest, RejectsInvalidRfc6455FramesAndMalformedJson) {
    // 1. Server parser rejects unmasked client frames (RFC 6455 Section 5.1)
    {
        WsParser server_parser; // require_masked = true by default
        const auto unmasked = encode_ws_frame(Opcode::Text, "hello");
        server_parser.feed(unmasked);
        auto res = server_parser.drain();
        EXPECT_FALSE(res.has_value());
    }

    // 2. Non-zero RSV bits are rejected
    {
        WsParser parser;
        auto frame = make_masked_ws_frame(Opcode::Text, "rsv");
        frame[0] = static_cast<std::byte>(std::to_integer<std::uint8_t>(frame[0]) | 0x40u);
        parser.feed(frame);
        EXPECT_FALSE(parser.drain().has_value());
    }

    // 3. Oversized (>125 bytes) and fragmented control frames are rejected
    {
        WsParser parser;
        const auto big_ping = make_masked_ws_frame(Opcode::Ping, std::string(126, 'p'), true);
        parser.feed(big_ping);
        EXPECT_FALSE(parser.drain().has_value());
    }
    {
        WsParser parser;
        const auto frag_ping = make_masked_ws_frame(Opcode::Ping, "hi", false);
        parser.feed(frag_ping);
        EXPECT_FALSE(parser.drain().has_value());
    }

    // 4. JSON lone high surrogate is replaced with U+FFFD without swallowing next \u escape
    {
        auto parsed = parse_flat_json_object(R"({"text":"\uD83D\u0041"})");
        ASSERT_TRUE(parsed.has_value()) << parsed.error();
        EXPECT_EQ((*parsed)["text"], "\xEF\xBF\xBD" "A");
    }

    // 5. JSON rejects trailing garbage and unescaped control characters
    EXPECT_FALSE(parse_flat_json_object(R"({"a":"b"} trailing)").has_value());
    EXPECT_FALSE(parse_flat_json_object("{\"a\":\"line1\nline2\"}").has_value());
}

TEST(WebSocketTest, HttpMobilePageAndLiveWebSocketToNativeClientChat) {
    ServerConfig cfg;
    cfg.port = 0;
    cfg.enable_web = true;
    cfg.web_port = 0; // Ephemeral HTTP/WebSocket port
    cfg.db_path = ":memory:";
    cfg.heartbeat_interval_ms = 0;

    ChatServer server(cfg);
    server.start();
    const std::uint16_t tcp_port = server.listen_port();
    const std::uint16_t web_port = server.web_listen_port();
    ASSERT_NE(tcp_port, 0);
    ASSERT_NE(web_port, 0);

    // 1. Verify GET / returns the embedded mobile HTML5 app
    {
        asio::io_context ioc;
        asio::ip::tcp::socket s(ioc);
        s.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), web_port));
        set_recv_timeout(s);
        const std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        asio::write(s, asio::buffer(req));
        std::string resp;
        std::array<char, 4096> buf{};
        asio::error_code ec;
        while (true) {
            const std::size_t n = s.read_some(asio::buffer(buf), ec);
            if (n > 0) resp.append(buf.data(), n);
            if (ec) break;
        }
        EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos);
        EXPECT_NE(resp.find("ChatRoom Mobile"), std::string::npos);
    }

    // 1b. Verify cross-origin WebSocket upgrade (CSWSH) is rejected with 403 Forbidden
    {
        asio::io_context ioc;
        asio::ip::tcp::socket s(ioc);
        s.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), web_port));
        set_recv_timeout(s);
        const std::string bad_hs =
            "GET /ws HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Origin: http://evil.example\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        asio::write(s, asio::buffer(bad_hs));
        std::string resp;
        std::array<char, 512> buf{};
        asio::error_code ec;
        const std::size_t n = s.read_some(asio::buffer(buf), ec);
        if (n > 0) resp.append(buf.data(), n);
        EXPECT_NE(resp.find("403 Forbidden"), std::string::npos);
    }

    // 2. Connect a native C++ ChatClient AND a raw RFC 6455 WebSocket client
    ChatClient desktop;
    desktop.connect("127.0.0.1", tcp_port, "DesktopAlice", "#general");
    const auto d_deadline = std::chrono::steady_clock::now() + 3000ms;
    bool desktop_ready = false;
    while (!desktop_ready && std::chrono::steady_clock::now() < d_deadline) {
        for (const auto& ev : desktop.drain_events()) {
            if (ev.kind == ClientEventKind::Connected) desktop_ready = true;
        }
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(desktop_ready);

    asio::io_context ioc;
    asio::ip::tcp::socket ws_sock(ioc);
    ws_sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), web_port));
    set_recv_timeout(ws_sock);
    const std::uint16_t phone_port = ws_sock.local_endpoint().port();

    const std::string hs =
        "GET /ws HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    asio::write(ws_sock, asio::buffer(hs));

    std::string hs_resp;
    std::array<char, 1024> hbuf{};
    while (hs_resp.find("\r\n\r\n") == std::string::npos) {
        const std::size_t n = ws_sock.read_some(asio::buffer(hbuf));
        hs_resp.append(hbuf.data(), n);
    }
    ASSERT_NE(hs_resp.find("101 Switching Protocols"), std::string::npos);
    ASSERT_NE(hs_resp.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), std::string::npos);

    // Send HELLO + CHAT from WebSocket "Phone" client
    auto hello = make_masked_ws_frame(Opcode::Text, R"({"type":"hello","name":"MyPhone","room":"#general"})");
    auto chat = make_masked_ws_frame(Opcode::Text, R"({"type":"chat","room":"#general","text":"Hi from Wi-Fi phone!"})");
    asio::write(ws_sock, asio::buffer(hello));
    asio::write(ws_sock, asio::buffer(chat));

    // Native C++ Desktop client receives phone's message with phone's real IP:port!
    bool desktop_got_phone_msg = false;
    const auto m_deadline = std::chrono::steady_clock::now() + 3000ms;
    while (!desktop_got_phone_msg && std::chrono::steady_clock::now() < m_deadline) {
        for (const auto& ev : desktop.drain_events()) {
            if (ev.kind == ClientEventKind::RoomMessage &&
                ev.sender == "MyPhone" &&
                ev.text == "Hi from Wi-Fi phone!" &&
                ev.endpoint == "127.0.0.1:" + std::to_string(phone_port)) {
                desktop_got_phone_msg = true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(desktop_got_phone_msg);

    // Native C++ Desktop client replies -> WebSocket "Phone" receives JSON CHAT_MSG frame!
    desktop.send_room_message("#general", "Hello back from Windows PC!");
    WsParser ws_in(false); // Server->client frames are unmasked per RFC 6455 Section 5.1
    const std::size_t leftover = hs_resp.find("\r\n\r\n") + 4;
    if (leftover < hs_resp.size()) {
        ws_in.feed(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(hs_resp.data() + leftover), hs_resp.size() - leftover));
    }

    bool phone_got_pc_msg = false;
    const auto p_deadline = std::chrono::steady_clock::now() + 3000ms;
    while (!phone_got_pc_msg && std::chrono::steady_clock::now() < p_deadline) {
        auto frames = ws_in.drain();
        ASSERT_TRUE(frames.has_value()) << frames.error();
        for (const auto& f : *frames) {
            if (f.payload.find("Hello back from Windows PC!") != std::string::npos &&
                f.payload.find("DesktopAlice") != std::string::npos) {
                phone_got_pc_msg = true;
            }
        }
        if (phone_got_pc_msg) {
            break;
        }
        std::array<std::byte, 4096> rbuf{};
        asio::error_code ec;
        const std::size_t n = ws_sock.read_some(asio::buffer(rbuf), ec);
        if (n > 0) {
            ws_in.feed(std::span<const std::byte>(rbuf.data(), n));
        }
        if (ec) {
            break;
        }
    }
    EXPECT_TRUE(phone_got_pc_msg);

    ws_sock.close();
    desktop.disconnect();
    server.stop();
}

} // namespace
} // namespace chat::ws
