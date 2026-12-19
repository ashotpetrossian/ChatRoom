#include "chat/websocket.hpp"

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace chat::ws {

namespace {

// ---------------------------------------------------------------------------
// Compact RFC 3174 SHA-1 (used strictly for RFC 6455 WebSocket handshake)
// ---------------------------------------------------------------------------
constexpr std::uint32_t rotl32(std::uint32_t v, unsigned bits) noexcept {
    return (v << bits) | (v >> (32u - bits));
}

std::array<std::uint8_t, 20> sha1_digest(std::string_view input) {
    std::uint32_t h0 = 0x67452301u;
    std::uint32_t h1 = 0xEFCDAB89u;
    std::uint32_t h2 = 0x98BADCFEu;
    std::uint32_t h3 = 0x10325476u;
    std::uint32_t h4 = 0xC3D2E1F0u;

    std::vector<std::uint8_t> msg(input.begin(), input.end());
    const std::uint64_t bit_len = static_cast<std::uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) {
        msg.push_back(0x00u);
    }
    for (int shift = 56; shift >= 0; shift -= 8) {
        msg.push_back(static_cast<std::uint8_t>((bit_len >> shift) & 0xFFu));
    }

    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64u) {
        std::array<std::uint32_t, 80> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            const std::size_t o = chunk + i * 4;
            w[i] = (static_cast<std::uint32_t>(msg[o]) << 24) |
                   (static_cast<std::uint32_t>(msg[o + 1]) << 16) |
                   (static_cast<std::uint32_t>(msg[o + 2]) << 8) |
                   static_cast<std::uint32_t>(msg[o + 3]);
        }
        for (std::size_t i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (std::size_t i = 0; i < 80; ++i) {
            std::uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    std::array<std::uint8_t, 20> out{};
    const std::array<std::uint32_t, 5> hs = {h0, h1, h2, h3, h4};
    for (std::size_t i = 0; i < 5; ++i) {
        out[i * 4 + 0] = static_cast<std::uint8_t>((hs[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<std::uint8_t>((hs[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<std::uint8_t>((hs[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<std::uint8_t>(hs[i] & 0xFFu);
    }
    return out;
}

std::string base64_encode(std::span<const std::uint8_t> data) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::uint32_t b0 = data[i];
        const std::uint32_t b1 = (i + 1 < data.size()) ? data[i + 1] : 0u;
        const std::uint32_t b2 = (i + 2 < data.size()) ? data[i + 2] : 0u;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(triple >> 18) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12) & 0x3Fu]);
        out.push_back((i + 1 < data.size()) ? kTable[(triple >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < data.size()) ? kTable[triple & 0x3Fu] : '=');
    }
    return out;
}

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::expected<std::string, std::string> parse_json_string(std::string_view s, std::size_t& pos) {
    if (pos >= s.size() || s[pos] != '"') {
        return std::unexpected("Expected opening quote");
    }
    ++pos;
    std::string out;
    while (pos < s.size()) {
        const char ch = s[pos++];
        if (ch == '"') {
            return out;
        }
        if (ch == '\\') {
            if (pos >= s.size()) {
                return std::unexpected("Truncated JSON escape");
            }
            const char esc = s[pos++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    if (pos + 4 > s.size()) {
                        return std::unexpected("Truncated \\u escape");
                    }
                    std::uint32_t cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        const int v = hex_val(s[pos++]);
                        if (v < 0) return std::unexpected("Invalid hex in \\u escape");
                        cp = (cp << 4) | static_cast<std::uint32_t>(v);
                    }
                    // Peek UTF-16 low surrogate before advancing pos; replace lone surrogates with U+FFFD
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        bool paired = false;
                        if (pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                            std::uint32_t low = 0;
                            bool ok = true;
                            for (int k = 0; k < 4; ++k) {
                                const int v = hex_val(s[pos + 2 + static_cast<std::size_t>(k)]);
                                if (v < 0) { ok = false; break; }
                                low = (low << 4) | static_cast<std::uint32_t>(v);
                            }
                            if (ok && low >= 0xDC00u && low <= 0xDFFFu) {
                                pos += 6;
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                                paired = true;
                            }
                        }
                        if (!paired) {
                            cp = 0xFFFDu;
                        }
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        cp = 0xFFFDu;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return std::unexpected("Unknown JSON escape");
            }
        } else if (static_cast<unsigned char>(ch) < 0x20u) {
            return std::unexpected("Unescaped control character in JSON string");
        } else {
            out.push_back(ch);
        }
    }
    return std::unexpected("Unterminated JSON string");
}

void skip_ws(std::string_view s, std::size_t& pos) noexcept {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
        ++pos;
    }
}

} // namespace

std::string compute_accept_key(std::string_view client_key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string combined;
    combined.reserve(client_key.size() + kGuid.size());
    combined.append(client_key);
    combined.append(kGuid);
    const auto digest = sha1_digest(combined);
    return base64_encode(digest);
}

std::vector<std::byte> encode_ws_frame(Opcode op, std::string_view payload) {
    std::vector<std::byte> out;
    out.reserve(payload.size() + 10);
    out.push_back(static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(op)));
    const std::size_t n = payload.size();
    if (n < 126u) {
        out.push_back(static_cast<std::byte>(n));
    } else if (n <= 0xFFFFu) {
        out.push_back(static_cast<std::byte>(126u));
        out.push_back(static_cast<std::byte>((n >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(n & 0xFFu));
    } else {
        out.push_back(static_cast<std::byte>(127u));
        const std::uint64_t len64 = n;
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::byte>((len64 >> shift) & 0xFFu));
        }
    }
    const auto* ptr = reinterpret_cast<const std::byte*>(payload.data());
    out.insert(out.end(), ptr, ptr + n);
    return out;
}

void WsParser::feed(std::span<const std::byte> chunk) {
    if (chunk.empty()) {
        return;
    }
    if (read_offset_ > 0 && read_offset_ == buffer_.size()) {
        buffer_.clear();
        read_offset_ = 0;
    }
    buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
}

std::expected<std::vector<WsFrame>, std::string> WsParser::drain() {
    std::vector<WsFrame> out;
    while (buffer_.size() - read_offset_ >= 2) {
        const std::span<const std::byte> av(buffer_.data() + read_offset_, buffer_.size() - read_offset_);
        const std::uint8_t b0 = std::to_integer<std::uint8_t>(av[0]);
        const std::uint8_t b1 = std::to_integer<std::uint8_t>(av[1]);

        const bool fin = (b0 & 0x80u) != 0;
        if ((b0 & 0x70u) != 0) {
            clear();
            return std::unexpected("Non-zero WebSocket RSV bits");
        }
        const std::uint8_t raw_op = b0 & 0x0Fu;
        const bool masked = (b1 & 0x80u) != 0;
        if (require_masked_ && !masked) {
            clear();
            return std::unexpected("Client WebSocket frame must be masked (RFC 6455)");
        }
        std::uint64_t payload_len = b1 & 0x7Fu;

        const bool is_control = (raw_op & 0x08u) != 0;
        if (is_control) {
            if (!fin) {
                clear();
                return std::unexpected("Fragmented WebSocket control frame");
            }
            if (payload_len > 125u) {
                clear();
                return std::unexpected("WebSocket control frame exceeds 125 bytes");
            }
        }

        std::size_t pos = 2;
        if (payload_len == 126u) {
            if (av.size() < pos + 2) break;
            payload_len = (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(av[pos])) << 8) |
                          static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(av[pos + 1]));
            pos += 2;
        } else if (payload_len == 127u) {
            if (av.size() < pos + 8) break;
            payload_len = 0;
            for (int k = 0; k < 8; ++k) {
                payload_len = (payload_len << 8) |
                              static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(av[pos + k]));
            }
            pos += 8;
        }

        if (payload_len > kMaxWsPayloadBytes) {
            clear();
            return std::unexpected("WebSocket frame exceeds 64 KiB cap");
        }

        std::array<std::uint8_t, 4> mask_key{};
        if (masked) {
            if (av.size() < pos + 4) break;
            for (std::size_t k = 0; k < 4; ++k) {
                mask_key[k] = std::to_integer<std::uint8_t>(av[pos + k]);
            }
            pos += 4;
        }

        if (av.size() < pos + payload_len) {
            break; // Wait for more TCP bytes
        }

        std::string decoded(static_cast<std::size_t>(payload_len), '\0');
        for (std::size_t i = 0; i < payload_len; ++i) {
            std::uint8_t byte = std::to_integer<std::uint8_t>(av[pos + i]);
            if (masked) {
                byte ^= mask_key[i & 3u];
            }
            decoded[i] = static_cast<char>(byte);
        }

        read_offset_ += pos + static_cast<std::size_t>(payload_len);

        const auto op = static_cast<Opcode>(raw_op);
        if (op == Opcode::Close || op == Opcode::Ping || op == Opcode::Pong) {
            out.push_back(WsFrame{op, std::move(decoded)});
            continue;
        }

        if (op == Opcode::Continuation) {
            if (!frag_active_) {
                clear();
                return std::unexpected("Unexpected WebSocket continuation frame");
            }
            if (frag_buf_.size() + decoded.size() > kMaxWsPayloadBytes) {
                clear();
                return std::unexpected("Fragmented WebSocket message exceeds 64 KiB cap");
            }
            frag_buf_.append(decoded);
            if (fin) {
                out.push_back(WsFrame{frag_opcode_, std::move(frag_buf_)});
                frag_buf_.clear();
                frag_active_ = false;
            }
        } else if (op == Opcode::Text || op == Opcode::Binary) {
            if (frag_active_) {
                clear();
                return std::unexpected("Interleaved WebSocket data frame during fragmentation");
            }
            if (!fin) {
                frag_active_ = true;
                frag_opcode_ = op;
                frag_buf_ = std::move(decoded);
            } else {
                out.push_back(WsFrame{op, std::move(decoded)});
            }
        } else {
            clear();
            return std::unexpected("Unsupported WebSocket opcode");
        }
    }

    if (read_offset_ == buffer_.size()) {
        buffer_.clear();
        read_offset_ = 0;
    } else if (read_offset_ >= 4096) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
        read_offset_ = 0;
    }
    return out;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string encode_server_json(FrameType type, const std::vector<std::string>& fields) {
    std::string out = "{\"type\":\"";
    out.append(frame_type_name(type));
    out += "\",\"fields\":[";
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) out.push_back(',');
        out.push_back('"');
        out += json_escape(fields[i]);
        out.push_back('"');
    }
    out += "]}";
    return out;
}

std::expected<std::unordered_map<std::string, std::string>, std::string>
parse_flat_json_object(std::string_view json) {
    std::size_t pos = 0;
    skip_ws(json, pos);
    if (pos >= json.size() || json[pos] != '{') {
        return std::unexpected("Expected JSON object");
    }
    ++pos;
    std::unordered_map<std::string, std::string> out;
    skip_ws(json, pos);
    if (pos < json.size() && json[pos] == '}') {
        ++pos;
        skip_ws(json, pos);
        if (pos != json.size()) return std::unexpected("Trailing data after JSON object");
        return out;
    }
    while (pos < json.size()) {
        skip_ws(json, pos);
        auto key = parse_json_string(json, pos);
        if (!key) return std::unexpected(key.error());
        skip_ws(json, pos);
        if (pos >= json.size() || json[pos] != ':') {
            return std::unexpected("Expected ':' in JSON object");
        }
        ++pos;
        skip_ws(json, pos);
        auto val = parse_json_string(json, pos);
        if (!val) return std::unexpected(val.error());
        out[std::move(*key)] = std::move(*val);
        skip_ws(json, pos);
        if (pos < json.size() && json[pos] == ',') {
            ++pos;
            continue;
        }
        if (pos < json.size() && json[pos] == '}') {
            ++pos;
            skip_ws(json, pos);
            if (pos != json.size()) return std::unexpected("Trailing data after JSON object");
            return out;
        }
        return std::unexpected("Expected ',' or '}' in JSON object");
    }
    return std::unexpected("Unterminated JSON object");
}

std::string detect_lan_ipv4() {
    try {
        asio::io_context ioc;
        asio::ip::udp::socket sock(ioc);
        // Connecting a UDP socket does not transmit packets — it asks the OS routing table for our Wi-Fi/LAN IP.
        sock.connect(asio::ip::udp::endpoint(asio::ip::make_address_v4("192.0.2.1"), 53));
        const std::string ip = sock.local_endpoint().address().to_string();
        if (!ip.empty() && ip != "0.0.0.0") {
            return ip;
        }
    } catch (...) {
    }
    return "127.0.0.1";
}

std::string_view mobile_chat_html() noexcept {
    static constexpr std::string_view kHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,viewport-fit=cover">
<title>ChatRoom — Phone &amp; Web Client</title>
<style>
  :root {
    --bg:#0b101b; --card:#131b2c; --card2:#1a243a; --border:#263450;
    --text:#eef4ff; --muted:#8fa3c4; --accent:#38bdf8; --green:#34d399;
    --purple:#c084fc; --warn:#fbbf24; --danger:#f87171;
  }
  * { box-sizing:border-box; margin:0; padding:0; -webkit-tap-highlight-color:transparent; }
  html,body { height:100dvh; background:var(--bg); color:var(--text); font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif; overflow:hidden; }
  .screen { display:flex; flex-direction:column; height:100dvh; }
  .hidden { display:none !important; }

  /* Login Screen */
  #login { justify-content:center; align-items:center; padding:24px; }
  .login-card { width:100%; max-width:380px; background:var(--card); border:1px solid var(--border); border-radius:16px; padding:24px; display:flex; flex-direction:column; gap:14px; }
  .login-card h1 { font-size:22px; color:var(--accent); }
  .login-card p { font-size:14px; color:var(--muted); line-height:1.4; }
  label { font-size:12px; color:var(--muted); text-transform:uppercase; letter-spacing:.05em; display:block; margin-bottom:6px; }
  input { width:100%; background:var(--card2); border:1px solid var(--border); color:var(--text); border-radius:10px; padding:12px 14px; font-size:16px; outline:none; }
  input:focus { border-color:var(--accent); }
  button { border:none; border-radius:10px; padding:12px 16px; font-size:15px; font-weight:600; cursor:pointer; color:#fff; background:#2563eb; }
  button:active { opacity:.85; }
  .btn-green { background:#10b981; color:#06281e; }
  .btn-red { background:#dc2626; padding:7px 12px; font-size:13px; }
  .btn-soft { background:var(--card2); border:1px solid var(--border); color:var(--text); padding:7px 12px; font-size:13px; }

  /* Chat Header & Room Bar */
  header { background:var(--card); border-bottom:1px solid var(--border); padding:10px 14px; display:flex; align-items:center; justify-content:space-between; gap:8px; }
  .me { font-size:14px; font-weight:600; display:flex; align-items:center; gap:6px; flex-wrap:wrap; }
  .dot { width:9px; height:9px; border-radius:50%; background:var(--green); display:inline-block; }
  .sub { font-size:12px; color:var(--accent); font-family:ui-monospace,Consolas,monospace; }
  .bar { background:#0f1626; border-bottom:1px solid var(--border); padding:8px 12px; display:flex; gap:8px; overflow-x:auto; align-items:center; }
  .pill { flex:0 0 auto; background:var(--card2); border:1px solid var(--border); color:var(--text); padding:6px 12px; border-radius:999px; font-size:13px; font-weight:600; }
  .pill.active { background:#1d4ed8; border-color:var(--accent); }
  .pill.dm { border-color:var(--purple); color:#f3e8ff; }
  .pill.dm.active { background:#7e22ce; }

  /* Feed */
  #banner { background:#2a1f0a; color:var(--warn); font-size:13px; padding:8px 14px; border-bottom:1px solid #594112; }
  #feed { flex:1; overflow-y:auto; padding:14px; display:flex; flex-direction:column; gap:10px; }
  .msg { background:var(--card); border:1px solid var(--border); border-radius:12px; padding:10px 12px; max-width:92%; align-self:flex-start; word-break:break-word; }
  .msg.mine { background:#132a47; border-color:#26548c; align-self:flex-end; }
  .msg.dm { border-color:#6b21a8; background:#201433; }
  .msg.sys { align-self:center; background:transparent; border:none; color:var(--muted); font-size:12px; padding:2px 8px; text-align:center; }
  .msg.admin { align-self:stretch; max-width:100%; background:#2b2108; border-color:#a16207; color:#fde68a; }
  .msg.err { align-self:stretch; max-width:100%; background:#2d1115; border-color:#991b1b; color:#fecaca; }
  .meta { font-size:12px; color:var(--muted); margin-bottom:4px; display:flex; gap:6px; align-items:baseline; flex-wrap:wrap; }
  .who { font-weight:700; color:var(--accent); }
  .ep { font-family:ui-monospace,Consolas,monospace; font-size:11px; opacity:.8; }
  .body { font-size:15px; line-height:1.4; }
  #typing { min-height:20px; padding:2px 14px; font-size:12px; color:var(--accent); }

  /* Composer */
  footer { background:var(--card); border-top:1px solid var(--border); padding:10px 12px calc(10px + env(safe-area-inset-bottom)); display:flex; gap:8px; }
  #composer { flex:1; }

  /* Online Users Modal */
  #modal { position:fixed; inset:0; background:rgba(0,0,0,.65); display:flex; align-items:flex-end; justify-content:center; z-index:20; }
  .sheet { width:100%; max-width:480px; max-height:72dvh; background:var(--card); border:1px solid var(--border); border-radius:18px 18px 0 0; padding:16px; display:flex; flex-direction:column; gap:10px; overflow-y:auto; }
  .urow { display:flex; align-items:center; justify-content:space-between; background:var(--card2); padding:10px 12px; border-radius:10px; }
</style>
</head>
<body>
<div id="login" class="screen">
  <div class="login-card">
    <h1>ChatRoom Mobile</h1>
    <p>Connects directly over Wi-Fi WebSocket to your C++23 ChatRoom Server. Your phone's real Wi-Fi IP &amp; port will appear live in the Server Control Center!</p>
    <div>
      <label for="nameIn">Your Name</label>
      <input id="nameIn" value="MyPhone" maxlength="24" autocomplete="off">
    </div>
    <div>
      <label for="roomIn">Starting Room</label>
      <input id="roomIn" value="#general" maxlength="30" autocomplete="off">
    </div>
    <button id="joinBtn" class="btn-green">Connect to ChatRoom</button>
    <div id="loginErr" style="color:var(--danger);font-size:13px;"></div>
  </div>
</div>

<div id="app" class="screen hidden">
  <header>
    <div>
      <div class="me"><span class="dot"></span><span id="meName"></span> <span id="whereBadge" class="sub"></span></div>
      <div id="meSub" class="sub"></div>
    </div>
    <div style="display:flex;gap:6px;">
      <button id="usersBtn" class="btn-soft">People (0)</button>
      <button id="leaveBtn" class="btn-red">Leave</button>
    </div>
  </header>

  <div id="roomBar" class="bar"></div>
  <div id="banner" class="hidden"></div>
  <div id="feed"></div>
  <div id="typing"></div>

  <footer>
    <input id="composer" placeholder="Type a message..." maxlength="900" autocomplete="off">
    <button id="sendBtn">Send</button>
  </footer>
</div>

<div id="modal" class="hidden">
  <div class="sheet">
    <div style="display:flex;justify-content:space-between;align-items:center;">
      <strong style="font-size:16px;">Online People &amp; New Room</strong>
      <button id="closeModal" class="btn-soft">Close</button>
    </div>
    <div style="display:flex;gap:8px;">
      <input id="newRoomIn" placeholder="#new-room" maxlength="30">
      <button id="newRoomBtn">Join Room</button>
    </div>
    <div id="userList" style="display:flex;flex-direction:column;gap:8px;"></div>
  </div>
</div>

<script>
)HTML"
R"HTML((() => {
  const $ = id => document.getElementById(id);
  let ws = null, myName = '', activeRoom = '#general', dmPeer = null, leaving = false;
  let rooms = [], users = [], roomLogs = {}, dmLogs = {}, dmNames = {}, seenIds = [];
  let typingUsers = {}, typingTimer = null;

  function canon(s) { return String(s || '').toLowerCase(); }
  function fmtTime(ms) {
    const d = new Date(Number(ms) || Date.now());
    return d.toTimeString().slice(0, 8);
  }
  function sendObj(obj) {
    if (ws && ws.readyState === 1) ws.send(JSON.stringify(obj));
  }
  function showBanner(msg, isErr) {
    const b = $('banner');
    if (!msg) { b.classList.add('hidden'); return; }
    b.textContent = msg;
    b.style.color = isErr ? '#fecaca' : '#fde68a';
    b.style.background = isErr ? '#3a1216' : '#2a1f0a';
    b.classList.remove('hidden');
  }
  function pushMsg(bucket, key, item) {
    if (item.id) {
      const k = key + ':' + item.id;
      if (seenIds.includes(k)) return;
      seenIds.push(k);
      if (seenIds.length > 1500) seenIds.shift();
    }
    if (!bucket[key]) bucket[key] = [];
    bucket[key].push(item);
    if (bucket[key].length > 300) bucket[key].shift();
  }
  function renderRooms() {
    const bar = $('roomBar');
    bar.innerHTML = '';
    rooms.forEach(r => {
      const b = document.createElement('button');
      b.className = 'pill' + (!dmPeer && activeRoom === r.name ? ' active' : '');
      b.textContent = r.name + ' (' + r.members + ')';
      b.onclick = () => {
        dmPeer = null;
        if (activeRoom !== r.name) sendObj({ type: 'join', room: r.name });
        renderAll();
      };
      bar.appendChild(b);
    });
    Object.keys(dmLogs).forEach(ck => {
      const label = dmNames[ck] || ck;
      const b = document.createElement('button');
      b.className = 'pill dm' + (dmPeer === ck ? ' active' : '');
      b.textContent = '@' + label;
      b.onclick = () => { dmPeer = ck; renderAll(); };
      bar.appendChild(b);
    });
  }
  function renderFeed() {
    const peerLabel = dmPeer ? (dmNames[dmPeer] || dmPeer) : '';
    $('whereBadge').textContent = dmPeer ? ('DM @' + peerLabel) : activeRoom;
    $('composer').placeholder = dmPeer ? ('Message @' + peerLabel + '...') : ('Message ' + activeRoom + '...');
    const list = dmPeer ? (dmLogs[dmPeer] || []) : (roomLogs[activeRoom] || []);
    const feed = $('feed');
    feed.innerHTML = '';
    if (!list.length) {
      const e = document.createElement('div');
      e.className = 'msg sys';
      e.textContent = dmPeer ? ('Private DM with @' + peerLabel + '. Say hello!') : ('Room ' + activeRoom + ' — only people here see your messages.');
      feed.appendChild(e);
    }
    list.forEach(m => {
      const d = document.createElement('div');
      if (m.kind === 'sys') {
        d.className = 'msg sys';
        d.textContent = '[' + fmtTime(m.ts) + '] ' + m.text;
      } else if (m.kind === 'admin' || m.kind === 'err') {
        d.className = 'msg ' + m.kind;
        d.textContent = '[' + m.who + '] ' + m.text;
      } else {
        d.className = 'msg' + (canon(m.who) === canon(myName) ? ' mine' : '') + (m.kind === 'dm' ? ' dm' : '');
        const meta = document.createElement('div');
        meta.className = 'meta';
        const w = document.createElement('span'); w.className = 'who'; w.textContent = m.who;
        const ep = document.createElement('span'); ep.className = 'ep'; ep.textContent = m.ep || '';
        const tm = document.createElement('span'); tm.textContent = fmtTime(m.ts);
        meta.append(w, ep, tm);
        const bd = document.createElement('div'); bd.className = 'body'; bd.textContent = m.text;
        d.append(meta, bd);
      }
      feed.appendChild(d);
    });
    feed.scrollTop = feed.scrollHeight;
  }
  function renderUsers() {
    $('usersBtn').textContent = 'People (' + users.length + ')';
    const ul = $('userList');
    ul.innerHTML = '';
    users.forEach(u => {
      const row = document.createElement('div');
      row.className = 'urow';
      const left = document.createElement('div');
      const strong = document.createElement('strong');
      strong.textContent = u.name + (canon(u.name) === canon(myName) ? ' (you)' : '');
      const sub = document.createElement('div');
      sub.className = 'sub';
      sub.textContent = u.ep + ' • ' + u.room + (u.muted ? ' [MUTED]' : '');
      left.append(strong, sub);
      row.appendChild(left);
      if (canon(u.name) !== canon(myName)) {
        const b = document.createElement('button');
        b.className = 'btn-soft';
        b.textContent = 'DM';
        b.onclick = () => {
          const ck = canon(u.name);
          dmNames[ck] = u.name;
          dmPeer = ck;
          if (!dmLogs[ck]) dmLogs[ck] = [];
          $('modal').classList.add('hidden');
          renderAll();
        };
        row.appendChild(b);
      }
      ul.appendChild(row);
    });
  }
  function renderTyping() {
    if (dmPeer) { $('typing').textContent = ''; return; }
    const who = Object.keys(typingUsers[activeRoom] || {});
    $('typing').textContent = who.length ? (who.join(', ') + (who.length === 1 ? ' is typing...' : ' are typing...')) : '';
  }
  function renderAll() { renderRooms(); renderFeed(); renderUsers(); renderTyping(); }

  function connect() {
    $('loginErr').textContent = '';
    leaving = false;
    if (ws) { try { ws.onclose = null; ws.close(); } catch (_) {} ws = null; }
    const proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
    const sock = new WebSocket(proto + location.host + '/ws');
    ws = sock;
    sock.onopen = () => {
      sendObj({ type: 'hello', name: $('nameIn').value.trim() || 'Phone', room: $('roomIn').value.trim() || '#general' });
    };
    sock.onmessage = ev => {
      let msg;
      try { msg = JSON.parse(ev.data); } catch (_) { return; }
      const f = Array.isArray(msg.fields) ? msg.fields : [];
      switch (msg.type) {
        case 'WELCOME':
          myName = f[1] || ''; activeRoom = f[2] || '#general';
          $('meName').textContent = myName;
          $('meSub').textContent = f[3] || '';
          $('login').classList.add('hidden');
          $('app').classList.remove('hidden');
          showBanner('');
          renderAll();
          break;
        case 'JOIN_ROOM':
          activeRoom = f[0] || '#general'; dmPeer = null; renderAll(); break;
        case 'HISTORY_BATCH':
          for (let i = 1; i + 4 < f.length; i += 5) {
            pushMsg(roomLogs, f[0], { id: f[i], ts: f[i+1], who: f[i+2], ep: f[i+3], text: f[i+4], kind: 'chat' });
          }
          renderFeed(); break;
        case 'CHAT_MSG':
          pushMsg(roomLogs, f[2], { id: f[0], ts: f[1], who: f[4], ep: f[5], text: f[6], kind: 'chat' });
          if (typingUsers[f[2]]) delete typingUsers[f[2]][f[4]];
          renderAll(); break;
        case 'DIRECT_MSG': {
          const sender = String(f[3] || ''), target = String(f[5] || '');
          const peerName = canon(sender) === canon(myName) ? target : sender;
          const ck = canon(peerName);
          dmNames[ck] = peerName;
          pushMsg(dmLogs, ck, { id: f[0], ts: f[1], who: sender, ep: f[4], text: f[6], kind: 'dm' });
          renderAll(); break;
        }
        case 'NICK_CHANGE': {
          const oldN = String(f[1] || ''), newN = String(f[2] || '');
          if (canon(oldN) === canon(myName)) { myName = newN; $('meName').textContent = myName; }
          const ok = canon(oldN), nk = canon(newN);
          if (ok && nk && ok !== nk && dmLogs[ok]) {
            dmLogs[nk] = (dmLogs[nk] || []).concat(dmLogs[ok]);
            delete dmLogs[ok];
          }
          if (nk) dmNames[nk] = newN;
          if (dmPeer === ok) dmPeer = nk;
          renderAll(); break;
        }
        case 'USER_LIST':
          users = [];
          for (let i = 1; i + 4 < f.length; i += 5) {
            users.push({ id: f[i], name: f[i+1], ep: f[i+2], room: f[i+3], muted: f[i+4] === '1' });
          }
          renderUsers(); break;
        case 'ROOM_LIST':
          rooms = [];
          for (let i = 0; i + 2 < f.length; i += 3) {
            rooms.push({ name: f[i], members: f[i+1], total: f[i+2] });
          }
          renderRooms(); break;
        case 'SERVER_NOTICE': {
          const sev = String(f[2] || 'info');
          pushMsg(roomLogs, f[1] || activeRoom, { ts: f[0], who: sev === 'admin' ? 'SERVER ADMIN' : 'SERVER', text: f[3] || '', kind: sev === 'info' ? 'sys' : 'admin' });
          if (sev === 'admin' || sev === 'warn') showBanner('[' + sev.toUpperCase() + '] ' + (f[3] || ''), sev === 'warn');
          renderFeed(); break;
        }
        case 'TYPING':
          if (!typingUsers[f[0]]) typingUsers[f[0]] = {};
          if (f[2] === '1') typingUsers[f[0]][f[1]] = true; else delete typingUsers[f[0]][f[1]];
          renderTyping(); break;
        case 'KICKED':
          pushMsg(roomLogs, activeRoom, { ts: Date.now(), who: 'KICKED', text: f[0] || 'Disconnected', kind: 'err' });
          showBanner('KICKED: ' + (f[0] || ''), true);
          renderFeed(); break;
        case 'ERROR':
          pushMsg(roomLogs, activeRoom, { ts: Date.now(), who: 'ERROR', text: f[1] || f[0] || 'Error', kind: 'err' });
          renderFeed(); break;
        case 'PING':
          sendObj({ type: 'pong', nonce: f[0] || '' }); break;
      }
    };
    sock.onerror = () => { $('loginErr').textContent = 'Connection failed. Check Server is running on 0.0.0.0.'; };
    sock.onclose = () => { if (!leaving && ws === sock) showBanner('Disconnected from server.', true); };
  }

  function sendCurrent() {
    const text = $('composer').value.trim();
    if (!text) return;
    $('composer').value = '';
    if (dmPeer) sendObj({ type: 'dm', target: dmNames[dmPeer] || dmPeer, text });
    else sendObj({ type: 'chat', room: activeRoom, text });
  }

  $('joinBtn').onclick = connect;
  $('nameIn').onkeydown = e => { if (e.key === 'Enter') connect(); };
  $('sendBtn').onclick = sendCurrent;
  $('composer').onkeydown = e => { if (e.key === 'Enter') sendCurrent(); };
  $('composer').oninput = () => {
    if (dmPeer) return;
    sendObj({ type: 'typing', room: activeRoom, active: '1' });
    clearTimeout(typingTimer);
    typingTimer = setTimeout(() => sendObj({ type: 'typing', room: activeRoom, active: '0' }), 2000);
  };
  $('usersBtn').onclick = () => $('modal').classList.remove('hidden');
  $('closeModal').onclick = () => $('modal').classList.add('hidden');
  $('newRoomBtn').onclick = () => {
    const r = $('newRoomIn').value.trim();
    if (r) { sendObj({ type: 'join', room: r }); $('newRoomIn').value = ''; $('modal').classList.add('hidden'); }
  };
  $('leaveBtn').onclick = () => {
    leaving = true;
    if (ws) { try { ws.close(); } catch (_) {} ws = null; }
    showBanner('');
    $('app').classList.add('hidden');
    $('login').classList.remove('hidden');
  };
})();
</script>
</body>
</html>)HTML";
    return kHtml;
}

} // namespace chat::ws
