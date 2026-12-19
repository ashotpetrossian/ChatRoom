# ChatRoom — Modern C++23 Async Chat Platform & Multi-Window Server Monitor

[![ChatRoom CI](https://github.com/ashotpetrossian/ChatRoom/actions/workflows/ci.yml/badge.svg)](https://github.com/ashotpetrossian/ChatRoom/actions/workflows/ci.yml)

A modern **C++23 asynchronous multi-room chat platform** built with **Standalone Asio**, **SQLite3 WAL persistence**, and **native multi-window Dear ImGui + GLFW desktop applications** (plus lightweight terminal CLI binaries).

- **Zero external installs:** CMake `FetchContent` automatically fetches header-only Standalone Asio, SQLite3 amalgamation, GLFW, Dear ImGui, and GoogleTest.
- **Interactive Server Control Center (`chat_server_gui`):** Live connected clients table (`ID`, `Username`, `IP`, `:Port`, `Room`, `Sent/Recv`, `Ping RTT`), Wireshark-style **Packet & Port Inspector** with one-click port filtering, SQLite3 room history preview, live throughput sparkline, **Kick / Mute / Warn / IP Ban**, **`+ New Client Window`** / **`+ Open Alice & Bob (2 Sockets)`**, **`Run 3 Demo Bots`**, and built-in **Wi-Fi Phone Browser (`HTTP + RFC 6455 WebSocket`)** support.
- **Multi-Window Chat Client (`chat_client_gui`):** Open as many independent client windows as you like — supports multi-room chat (`#general`, `#random`, custom `#rooms`), private **Direct Messages (`@user`)**, live typing indicators, persisted SQLite history replay across restarts, optional sender `IP:Port` badges, and slash commands (`/join`, `/dm`, `/nick`, `/clear`, `/quit`).

---

## Architecture

```text
ChatRoom/
├── CMakeLists.txt                   # C++23, Standalone Asio, SQLite3, GLFW/ImGui, GoogleTest
├── include/chat/
│   ├── types.hpp                    # FrameType, ClientInfo, PacketEvent, ServerSnapshot, ClientEvent
│   ├── protocol.hpp                 # Big-endian length-prefixed binary codec & streaming FrameParser
│   ├── websocket.hpp                # RFC 6455 WebSocket handshake/parser & embedded mobile HTML5 UI
│   ├── sqlite_store.hpp             # Thread-safe SQLite3 WAL store (rooms, messages, DMs, IP bans)
│   ├── server.hpp                   # Async ChatServer (Asio event loop, HTTP+WS, telemetry, moderation)
│   └── client.hpp                   # Async ChatClient (queued writes, auto-pong, event queue)
├── src/
│   ├── core/                        # protocol.cpp, websocket.cpp, sqlite_store.cpp, server.cpp, client.cpp
│   ├── cli/                         # chat_server & chat_client headless terminal binaries
│   └── gui/
│       ├── common/                  # HiDPI GLFW + Dear ImGui shell (UI + Mono fonts) & launcher
│       ├── server_app/              # chat_server_gui (Server Control Center)
│       └── client_app/              # chat_client_gui (Multi-Window Chat Client)
├── tests/                           # 5 GoogleTest suites (protocol, WebSocket, SQLite WAL, integration, stress)
└── scripts/
    └── e2e_simulate.py              # Binary-protocol E2E verifier & live multi-bot traffic generator
```

### Binary Wire Protocol

Every TCP frame uses strict big-endian length-prefixed framing (immune to TCP fragmentation, packet coalescing, embedded NUL bytes, and oversized payload DoS):

```text
[uint32_be body_len (1..65536)] [uint8 FrameType] [uint16_be field_count] ([uint32_be len][UTF-8 bytes])*
```

Supported frame types: `HELLO`, `WELCOME`, `JOIN_ROOM`, `LEAVE_ROOM`, `CHAT_MSG`, `DIRECT_MSG`, `TYPING`, `USER_LIST`, `ROOM_LIST`, `NICK_CHANGE`, `SERVER_NOTICE`, `HISTORY_BATCH`, `KICKED`, `ERROR`, `PING`, `PONG`.

---

## Quick Start (Build & Run)

### 1. Clone & Build

```powershell
git clone https://github.com/ashotpetrossian/ChatRoom.git
cd ChatRoom
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

> **Headless / CLI-only build (no OpenGL/X11 needed):**
> `cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_GUI=OFF`
>
> **Linux GUI dependencies (`BUILD_GUI=ON`):**
> `sudo apt-get install -y libgl1-mesa-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev`

### 2. Launch the Interactive Multi-Window Desktop Apps (PC + Phone on Wi-Fi)

```powershell
# Launch the Server Control Center (listens on 0.0.0.0:25000 TCP + :8080 Phone/Web + chatroom.db):
Start-Process .\build\chat_server_gui.exe
```

Inside the **Server Control Center** window:
- **PC Desktop Clients:** Click **`+ Open Alice & Bob (2 Sockets)`** or enter any name and click **`+ New Client Window`**.
- **Phone / Mobile Browser on Wi-Fi:** Open the **`Phone Browser: http://<your-wifi-ip>:8080`** URL shown at the top of the Server window in Safari/Chrome on your phone — your phone's real Wi-Fi IP & port will appear live in the Server table and chat directly with PC desktop windows! *(Click **Allow** if Windows Firewall prompts for private Wi-Fi access.)*
- **Instant Live Demo:** Click **`Run 3 Demo Bots`** to watch 3 bots connect on separate TCP ports and send room messages & DMs automatically.
- **Port Filtering:** Click any cyan **`:Port`** in the Active Client Sockets table to filter the Packet Inspector down to that exact client.

### 3. Optional: Send Live Simulated Traffic From PowerShell

While `chat_server_gui.exe` is still open and **ONLINE** on port `25000`:

```powershell
python scripts\e2e_simulate.py --live --port 25000
```

### 4. Headless Terminal CLI Mode

```powershell
# Terminal 1 — Server (supports /clients, /rooms, /say, /kick, /mute, /ban, /quit; add --web-port 8080 for mobile browsers):
.\build\chat_server.exe --host 127.0.0.1 --port 25000 --web-port 8080 --db chatroom.db

# Terminal 2 — Client (supports /join #room, /dm user msg, /nick name, /who, /rooms, /quit):
.\build\chat_client.exe --host 127.0.0.1 --port 25000 --name Alice --room #general
```

---

## Testing & Verification

```powershell
# Run all 5 C++23 GoogleTest suites (protocol, WebSocket, SQLite WAL, integration, 16-client stress):
ctest --test-dir build -C Release --output-on-failure

# Run the automated Python wire-protocol & server-restart persistence E2E verifier:
python scripts\e2e_simulate.py
```
