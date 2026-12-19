"""End-to-end binary protocol tester and live traffic generator for ChatRoom (C++23).

Usage:
  1. Automated self-test (auto-starts chat_server & tests SQLite restart persistence):
       python scripts/e2e_simulate.py

  2. Live traffic mode against a running chat_server_gui (watch ports & packets live!):
       python scripts/e2e_simulate.py --live --host 127.0.0.1 --port 25000
"""

from __future__ import annotations

import argparse
import collections
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

# Wire protocol FrameType constants (must match include/chat/types.hpp)
FT_HELLO = 1
FT_WELCOME = 2
FT_JOIN_ROOM = 3
FT_LEAVE_ROOM = 4
FT_CHAT_MSG = 5
FT_DIRECT_MSG = 6
FT_TYPING = 7
FT_USER_LIST = 8
FT_ROOM_LIST = 9
FT_NICK_CHANGE = 10
FT_SERVER_NOTICE = 11
FT_HISTORY_BATCH = 12
FT_KICKED = 13
FT_ERROR = 14
FT_PING = 15
FT_PONG = 16


def encode_frame(frame_type: int, fields: list[str]) -> bytes:
    parts = [struct.pack("!H", len(fields))]
    for f in fields:
        raw = f.encode("utf-8")
        parts.append(struct.pack("!I", len(raw)))
        parts.append(raw)
    payload = b"".join(parts)
    body = struct.pack("!B", frame_type) + payload
    return struct.pack("!I", len(body)) + body


def decode_fields(payload: bytes) -> list[str]:
    if not payload:
        return []
    if len(payload) < 2:
        raise ValueError("Truncated field count header")
    (count,) = struct.unpack_from("!H", payload, 0)
    pos = 2
    out: list[str] = []
    for _ in range(count):
        if pos + 4 > len(payload):
            raise ValueError("Truncated field length")
        (length,) = struct.unpack_from("!I", payload, pos)
        pos += 4
        if pos + length > len(payload):
            raise ValueError("Truncated field body")
        out.append(payload[pos : pos + length].decode("utf-8", errors="replace"))
        pos += length
    if pos != len(payload):
        raise ValueError("Trailing bytes in field payload")
    return out


class BotClient:
    def __init__(self, host: str, port: int, name: str, room: str = "#general") -> None:
        self.sock = socket.create_connection((host, port), timeout=5.0)
        self.sock.settimeout(0.35)
        self.local_port = self.sock.getsockname()[1]
        self.buf = bytearray()
        self.queue: collections.deque[tuple[int, list[str]]] = collections.deque()
        self.send(FT_HELLO, [name, room])

    def send(self, frame_type: int, fields: list[str]) -> None:
        self.sock.sendall(encode_frame(frame_type, fields))

    def recv_frames(self, wait_s: float = 0.25) -> list[tuple[int, list[str]]]:
        deadline = time.monotonic() + wait_s
        while time.monotonic() < deadline:
            try:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
                self.buf.extend(chunk)
            except socket.timeout:
                break

        frames: list[tuple[int, list[str]]] = []
        while len(self.buf) >= 4:
            (body_len,) = struct.unpack_from("!I", self.buf, 0)
            if body_len < 1 or body_len > 65536:
                raise ValueError(f"Invalid frame body length: {body_len}")
            if len(self.buf) < 4 + body_len:
                break
            ft = self.buf[4]
            payload = bytes(self.buf[5 : 4 + body_len])
            del self.buf[: 4 + body_len]
            fields = decode_fields(payload)
            if ft == FT_PING:
                self.send(FT_PONG, fields[:1] if fields else ["0"])
                continue
            self.queue.append((ft, fields))

        while self.queue:
            frames.append(self.queue.popleft())
        return frames

    def wait_for(self, predicate, timeout_s: float = 3.0) -> tuple[int, list[str]]:
        deadline = time.monotonic() + timeout_s
        seen: list[tuple[int, list[str]]] = []
        while time.monotonic() < deadline:
            if not self.queue:
                for item in self.recv_frames(0.1):
                    self.queue.append(item)
            while self.queue:
                item = self.queue.popleft()
                seen.append(item)
                if predicate(*item):
                    return item
        raise AssertionError(f"Timed out waiting for frame. Seen: {seen}")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def find_server_binary() -> pathlib.Path:
    root = pathlib.Path(__file__).resolve().parent.parent
    candidates = [
        root / "build" / "chat_server.exe",
        root / "build" / "Release" / "chat_server.exe",
        root / "build" / "Debug" / "chat_server.exe",
        root / "build" / "chat_server",
    ]
    for c in candidates:
        if c.exists():
            return c
    raise FileNotFoundError(f"Could not find chat_server binary in {root / 'build'}")


def run_automated_verification(port: int) -> None:
    server_exe = find_server_binary()
    tmp_dir = pathlib.Path(tempfile.mkdtemp(prefix="chatroom_e2e_"))
    db_file = tmp_dir / "e2e_chat.db"

    def spawn_server() -> tuple[subprocess.Popen[str], collections.deque[str]]:
        proc = subprocess.Popen(
            [str(server_exe), "--host", "127.0.0.1", "--port", str(port), "--db", str(db_file)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        log_tail: collections.deque[str] = collections.deque(maxlen=40)

        def drain_stdout() -> None:
            if not proc.stdout:
                return
            try:
                for line in proc.stdout:
                    log_tail.append(line.rstrip("\r\n"))
            except OSError:
                pass

        threading.Thread(target=drain_stdout, daemon=True).start()

        # Wait until port accepts TCP connections (or fail fast if server exits)
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            rc = proc.poll()
            if rc is not None:
                raise RuntimeError(
                    f"chat_server exited early with code {rc}. Output:\n" + "\n".join(log_tail)
                )
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    return proc, log_tail
            except OSError:
                time.sleep(0.05)
        proc.kill()
        proc.wait()
        raise RuntimeError("chat_server failed to bind within 5s. Output:\n" + "\n".join(log_tail))

    def stop_server(proc: subprocess.Popen[str]) -> None:
        if proc.stdin:
            try:
                proc.stdin.write("/quit\n")
                proc.stdin.flush()
                proc.stdin.close()
            except OSError:
                pass
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        if proc.stdout:
            try:
                proc.stdout.close()
            except OSError:
                pass

    print(f"[1/4] Starting {server_exe.name} on 127.0.0.1:{port} (SQLite: {db_file.name})...")
    srv, _ = spawn_server()
    checks = 0
    try:
        alice = BotClient("127.0.0.1", port, "PyAlice", "#general")
        bob = BotClient("127.0.0.1", port, "PyBob", "#general")
        charlie = BotClient("127.0.0.1", port, "PyCharlie", "#general")

        _, wf_a = alice.wait_for(lambda ft, f: ft == FT_WELCOME)
        _, wf_b = bob.wait_for(lambda ft, f: ft == FT_WELCOME)
        _, wf_c = charlie.wait_for(lambda ft, f: ft == FT_WELCOME)
        assert wf_a[1] == "PyAlice" and wf_b[1] == "PyBob" and wf_c[1] == "PyCharlie"
        checks += 3

        print(f"[2/4] Verifying multi-port room broadcast & sender endpoint attribution...")
        alice.send(FT_CHAT_MSG, ["#general", "Hello from Python wire client!"])
        _, msg_b = bob.wait_for(
            lambda ft, f: ft == FT_CHAT_MSG and f[6] == "Hello from Python wire client!"
        )
        assert msg_b[4] == "PyAlice"
        assert msg_b[5] == f"127.0.0.1:{alice.local_port}"
        checks += 2

        print("[3/4] Verifying room isolation, private DM routing & nick change...")
        charlie.send(FT_JOIN_ROOM, ["#pyroom"])
        charlie.wait_for(lambda ft, f: ft == FT_JOIN_ROOM and f[0] == "#pyroom")
        charlie.send(FT_CHAT_MSG, ["#pyroom", "Secret room message"])
        charlie.wait_for(lambda ft, f: ft == FT_CHAT_MSG and f[6] == "Secret room message")
        checks += 2

        alice.send(FT_DIRECT_MSG, ["PyBob", "Private Python DM"])
        _, dm_b = bob.wait_for(lambda ft, f: ft == FT_DIRECT_MSG and f[6] == "Private Python DM")
        assert dm_b[3] == "PyAlice" and dm_b[5] == "PyBob"
        # Charlie in #pyroom must not see Alice->Bob DM
        for ft, _ in charlie.recv_frames(0.15):
            assert ft != FT_DIRECT_MSG, "Charlie leaked a private DM!"
        checks += 2

        charlie.send(FT_NICK_CHANGE, ["PyChar"])
        bob.wait_for(lambda ft, f: ft == FT_NICK_CHANGE and f[1] == "PyCharlie" and f[2] == "PyChar")
        checks += 1

        alice.close()
        bob.close()
        charlie.close()
    finally:
        stop_server(srv)

    print("[4/4] Restarting server against same SQLite DB & verifying HistoryBatch replay...")
    srv2, _ = spawn_server()
    try:
        rejoined = BotClient("127.0.0.1", port, "Verifier", "#general")
        rejoined.wait_for(lambda ft, f: ft == FT_WELCOME)
        _, hist = rejoined.wait_for(lambda ft, f: ft == FT_HISTORY_BATCH and f[0] == "#general")
        assert "Hello from Python wire client!" in hist, f"Persisted message missing from history: {hist}"
        checks += 2
        rejoined.close()
    finally:
        stop_server(srv2)
        for p in tmp_dir.glob("*"):
            try:
                p.unlink()
            except OSError:
                pass
        try:
            tmp_dir.rmdir()
        except OSError:
            pass

    print(f"PASS: All {checks} Python E2E binary-protocol & SQLite restart checks succeeded!")


def run_live_traffic(host: str, port: int) -> None:
    print(f"Connecting 3 simulated bots to {host}:{port} — watch your Server Control Center!")
    try:
        bots = [
            BotClient(host, port, "BotAlice", "#general"),
            BotClient(host, port, "BotBob", "#general"),
            BotClient(host, port, "BotCharlie", "#random"),
        ]
    except ConnectionRefusedError:
        print(
            f"\nERROR: Nothing is listening on {host}:{port} yet.\n"
            f"Start the server FIRST and keep it open (for example):\n"
            f"  Start-Process .\\build\\chat_server_gui.exe\n"
            f"(Or click 'Run 3 Demo Bots' directly inside the Server Control Center window!)",
            file=sys.stderr,
        )
        raise SystemExit(1)
    for b in bots:
        b.wait_for(lambda ft, f: ft == FT_WELCOME)
        print(f"  Connected bot on local port :{b.local_port}")

    script = [
        (0, FT_CHAT_MSG, ["#general", "Hey everyone! Testing live port telemetry."]),
        (1, FT_CHAT_MSG, ["#general", "Loud and clear from my ephemeral TCP port!"]),
        (2, FT_CHAT_MSG, ["#random", "Checking in from #random — separate room!"]),
        (0, FT_DIRECT_MSG, ["BotBob", "Psst! This private DM goes straight to BotBob."]),
        (2, FT_JOIN_ROOM, ["#general"]),
        (2, FT_CHAT_MSG, ["#general", "Just hopped into #general — SQLite history loaded!"]),
    ]
    try:
        for idx, ft, fields in script:
            bots[idx].send(ft, fields)
            time.sleep(1.0)
            for b in bots:
                b.recv_frames(0.05)
        print("Live demo script finished! Bots staying online for 5s so you can test Kick/Mute...")
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            for b in bots:
                b.recv_frames(0.1)
    finally:
        for b in bots:
            b.close()


def main() -> int:
    parser = argparse.ArgumentParser(description="ChatRoom Python E2E Verifier & Live Bot Simulator")
    parser.add_argument("--live", action="store_true", help="Send live demo traffic to an already-running server")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=25199)
    args = parser.parse_args()

    if args.live:
        port = 25000 if args.port == 25199 else args.port
        run_live_traffic(args.host, port)
    else:
        run_automated_verification(args.port)
    return 0


if __name__ == "__main__":
    sys.exit(main())
