#!/usr/bin/env python3
"""Integration, regression, and concurrency tests for chat_server."""

import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class ServerRunner:
    def __init__(self, binary: str, port: int | None = None):
        self.binary = binary
        self.port = port if port is not None else pick_free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.stdout_lines: list[str] = []
        self.stderr_lines: list[str] = []
        self._stdout_thread: threading.Thread | None = None
        self._stderr_thread: threading.Thread | None = None
        self._started = threading.Event()

    def _pump(self, pipe, sink: list[str], detect_start: bool = False):
        for line in pipe:
            sink.append(line)
            if detect_start and "<[ SERVER STARTED ]>" in line:
                self._started.set()

    def start(self):
        env = os.environ.copy()
        env.setdefault("ASAN_OPTIONS", "detect_leaks=1:halt_on_error=1")
        env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")
        env.setdefault("TSAN_OPTIONS", "halt_on_error=1")
        self.proc = subprocess.Popen(
            [self.binary, str(self.port)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        self._stdout_thread = threading.Thread(
            target=self._pump, args=(self.proc.stdout, self.stdout_lines, True), daemon=True
        )
        self._stderr_thread = threading.Thread(
            target=self._pump, args=(self.proc.stderr, self.stderr_lines, False), daemon=True
        )
        self._stdout_thread.start()
        self._stderr_thread.start()
        if not self._started.wait(timeout=5.0):
            rc = self.proc.poll()
            self.stop(expect_clean=False)
            raise AssertionError(
                f"Server failed to start (rc={rc})\nstdout={''.join(self.stdout_lines)}\nstderr={''.join(self.stderr_lines)}"
            )

    def stop(self, expect_clean: bool = True):
        if self.proc is None:
            return
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=10.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5.0)
                if expect_clean:
                    raise AssertionError("Server did not shut down cleanly on SIGTERM")
        if self._stdout_thread:
            self._stdout_thread.join(timeout=2.0)
        if self._stderr_thread:
            self._stderr_thread.join(timeout=2.0)

        stdout = "".join(self.stdout_lines)
        stderr = "".join(self.stderr_lines)
        if expect_clean:
            assert self.proc.returncode == 0, (
                f"Expected exit code 0, got {self.proc.returncode}\nstdout:\n{stdout}\nstderr:\n{stderr}"
            )
            assert "<[ SERVER STOPPED ]>" in stdout, f"Missing stop banner\nstdout:\n{stdout}"
            assert "Sanitizer" not in stderr and "runtime error:" not in stderr, (
                f"Sanitizer error detected:\n{stderr}"
            )
        self.proc = None

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.stop(expect_clean=(exc_type is None))


class ChatClient:
    def __init__(self, port: int, timeout: float = 5.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.uid: int | None = None

    def send_raw(self, data: bytes):
        self.sock.sendall(data)

    def send_line(self, line: str):
        self.sock.sendall((line + "\r\n").encode("utf-8"))

    def recv_line(self, timeout: float = 3.0) -> str | None:
        self.sock.settimeout(timeout)
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buf:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"Timed out waiting for line; buffered={self.buf!r}")
            self.sock.settimeout(remaining)
            chunk = self.sock.recv(4096)
            if not chunk:
                if self.buf:
                    line = self.buf.decode("utf-8", errors="replace").rstrip("\r\n")
                    self.buf = b""
                    return line
                return None
            self.buf += chunk
        idx = self.buf.index(b"\n")
        raw = self.buf[:idx]
        self.buf = self.buf[idx + 1 :]
        return raw.decode("utf-8", errors="replace").rstrip("\r")

    def wait_for(self, predicate, timeout: float = 3.0) -> str:
        deadline = time.monotonic() + timeout
        seen: list[str] = []
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(f"Timed out waiting for match; seen={seen!r}")
            line = self.recv_line(timeout=remaining)
            if line is None:
                raise AssertionError(f"Connection closed before match; seen={seen!r}")
            seen.append(line)
            if predicate(line):
                return line

    def read_welcome(self) -> list[str]:
        lines = []
        while True:
            line = self.recv_line()
            assert line is not None, "Closed during welcome"
            lines.append(line)
            m = re.match(r"^<< (\d+) has joined$", line)
            if m and self.uid is None:
                self.uid = int(m.group(1))
            if line == "<< see /help for assistance":
                return lines

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def rst_close(self):
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            self.sock.close()
        except OSError:
            pass


def test_invalid_cli_args(binary: str):
    for bad in [["0"], ["70000"], ["abc"], ["-1"], ["5000", "extra"]]:
        res = subprocess.run([binary, *bad], capture_output=True, text=True, timeout=5)
        assert res.returncode != 0, f"Expected failure for args {bad}"


def test_basic_chat_and_commands(binary: str):
    with ServerRunner(binary) as srv:
        a = ChatClient(srv.port)
        a.read_welcome()
        assert a.uid is not None

        a.send_line("/ping")
        assert a.wait_for(lambda l: l == "<< pong") == "<< pong"

        a.send_line("/help")
        a.wait_for(lambda l: "/quit" in l)
        a.wait_for(lambda l: "/help" in l)

        a.send_line("/doesnotexist")
        assert a.wait_for(lambda l: l == "<< unknown command") == "<< unknown command"

        b = ChatClient(srv.port)
        b.read_welcome()
        assert b.uid is not None
        a.wait_for(lambda l: l == f"<< {b.uid} has joined")

        a.send_line("hello everyone")
        assert b.wait_for(lambda l: l == f"[{a.uid}] hello everyone")

        # Sender should not receive echo of its own message
        a.send_line("/ping")
        assert a.recv_line() == "<< pong"

        a.send_line("/quit")
        assert b.wait_for(lambda l: l == f"<< {a.uid} has left")
        assert a.recv_line() is None
        a.close()
        b.close()


def test_topic_nick_msg_list(binary: str):
    with ServerRunner(binary) as srv:
        a = ChatClient(srv.port)
        a.read_welcome()
        b = ChatClient(srv.port)
        b.read_welcome()
        a.wait_for(lambda l: l == f"<< {b.uid} has joined")

        # /topic validation and formatting (no trailing/double space, preserves internal spaces)
        a.send_line("/topic")
        assert a.wait_for(lambda l: l == "<< message cannot be null")
        a.send_line("/topic    ")
        assert a.wait_for(lambda l: l == "<< message cannot be null")
        a.send_line("/topic   hello   world   ")
        expected_topic = "<< topic changed to: hello   world"
        assert a.wait_for(lambda l: l == expected_topic) == expected_topic
        assert b.wait_for(lambda l: l == expected_topic) == expected_topic

        # New client sees existing topic without trailing space
        c = ChatClient(srv.port)
        welcome_c = c.read_welcome()
        assert "<< topic: hello   world" in welcome_c, f"Unexpected welcome: {welcome_c}"

        # /nick validation, uniqueness, and truncation
        a.send_line("/nick")
        assert a.wait_for(lambda l: l == "<< name cannot be null")
        a.send_line("/nick alice")
        assert a.wait_for(lambda l: l == f"<< {a.uid} is now known as alice")
        assert b.wait_for(lambda l: l == f"<< {a.uid} is now known as alice")

        b.send_line("/nick alice")
        assert b.wait_for(lambda l: l == "<< name already taken")

        long_name = "N" * 50
        truncated = "N" * 31
        b.send_line(f"/nick {long_name}")
        assert b.wait_for(lambda l: l == f"<< {b.uid} is now known as {truncated}")

        # /list consistency
        a.send_line("/list")
        a.wait_for(lambda l: l == "<< clients 3")
        listed = [a.recv_line(), a.recv_line(), a.recv_line()]
        assert f"<< [{a.uid}] alice" in listed, f"Bad /list: {listed}"
        assert f"<< [{b.uid}] {truncated}" in listed, f"Bad /list: {listed}"
        assert f"<< [{c.uid}] {c.uid}" in listed, f"Bad /list: {listed}"

        # /msg validation and delivery
        a.send_line("/msg")
        assert a.wait_for(lambda l: l == "<< reference cannot be null")
        a.send_line("/msg notanumber hi")
        assert a.wait_for(lambda l: l == "<< invalid reference")
        a.send_line("/msg -1 hi")
        assert a.wait_for(lambda l: l == "<< invalid reference")
        a.send_line(f"/msg {b.uid}")
        assert a.wait_for(lambda l: l == "<< message cannot be null")
        a.send_line("/msg 999999 hi")
        assert a.wait_for(lambda l: l == "<< reference not found")

        a.send_line(f"/msg {b.uid} private   note")
        assert b.wait_for(lambda l: l == "[PM][alice] private   note")
        # Ensure C did not get the PM
        c.send_line("/ping")
        assert c.wait_for(lambda l: l == "<< pong")

        a.close()
        b.close()
        c.close()


def test_issue_8_immediate_send_and_rst(binary: str):
    with ServerRunner(binary) as srv:
        observer = ChatClient(srv.port)
        observer.read_welcome()

        for i in range(15):
            s = socket.create_connection(("127.0.0.1", srv.port), timeout=2.0)
            s.sendall(f"burst {i}\n".encode())
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            s.close()

        # Server must still be alive and responsive
        assert srv.proc is not None and srv.proc.poll() is None, "Server crashed on immediate send+RST!"
        observer.send_line("/ping")
        assert observer.wait_for(lambda l: l == "<< pong")
        observer.close()


def test_tcp_framing_iac_overlong_and_sanitize(binary: str):
    with ServerRunner(binary) as srv:
        a = ChatClient(srv.port)
        a.read_welcome()
        b = ChatClient(srv.port)
        b.read_welcome()
        a.wait_for(lambda l: l == f"<< {b.uid} has joined")

        # Pipelined multi-line packet
        a.send_raw(b"/nick pipe\r\nhello pipelined\r\n/ping\r\n")
        assert a.wait_for(lambda l: l == f"<< {a.uid} is now known as pipe")
        assert a.wait_for(lambda l: l == "<< pong")
        assert b.wait_for(lambda l: l == "[pipe] hello pipelined")

        # Fragmented 1-byte-at-a-time command
        for ch in b"/ping\r\n":
            a.send_raw(bytes([ch]))
            time.sleep(0.005)
        assert a.wait_for(lambda l: l == "<< pong")

        # Telnet IAC + subnegotiation stripped cleanly
        iac_prefix = b"\xff\xfd\x03\xff\xfb\x18\xff\xfa\x18\x00xterm\xff\xf0"
        a.send_raw(iac_prefix + b"/ping\r\n")
        assert a.wait_for(lambda l: l == "<< pong")

        # Control characters and ANSI ESC stripped, UTF-8 preserved
        a.send_raw(b"\x1b[31mred\x00text\x07 caf\xc3\xa9\r\n")
        assert b.wait_for(lambda l: l == "[pipe] [31mredtext café")

        # Overlong line rejected without splitting tail into a /quit command
        a.send_raw(b"X" * 2500 + b"/quit\r\n")
        assert a.wait_for(lambda l: l == "<< message too long")
        a.send_line("/ping")
        assert a.wait_for(lambda l: l == "<< pong")

        a.close()
        b.close()


def test_concurrency_stress(binary: str):
    with ServerRunner(binary) as srv:
        observer = ChatClient(srv.port)
        observer.read_welcome()
        errors: list[Exception] = []

        def worker(idx: int):
            try:
                c = ChatClient(srv.port, timeout=5.0)
                c.read_welcome()
                for step in range(15):
                    if idx % 3 == 0:
                        c.send_line(f"/nick u{idx}_{'A' * 35}_{step}")
                    elif idx % 3 == 1:
                        c.send_line(f"/topic stress topic {idx} {step}")
                    else:
                        c.send_line("/list")
                    c.send_line(f"msg from {idx} step {step}")
                    if observer.uid is not None and step % 5 == 0:
                        c.send_line(f"/msg {observer.uid} pm {idx} {step}")
                if idx % 2 == 0:
                    c.rst_close()
                else:
                    c.send_line("/quit")
                    c.close()
            except Exception as exc:
                errors.append(exc)

        def drain_observer():
            observer.sock.settimeout(0.2)
            while not stop_drain.is_set():
                try:
                    data = observer.sock.recv(8192)
                    if not data:
                        break
                except socket.timeout:
                    continue
                except OSError:
                    break

        stop_drain = threading.Event()
        drainer = threading.Thread(target=drain_observer, daemon=True)
        drainer.start()

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(16)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=15.0)
            assert not t.is_alive(), "Stress worker hung"

        stop_drain.set()
        drainer.join(timeout=2.0)
        assert not errors, f"Worker errors: {errors}"

        # Verify server is still healthy after stress
        check = ChatClient(srv.port)
        check.read_welcome()
        check.send_line("/ping")
        assert check.wait_for(lambda l: l == "<< pong")
        check.close()
        observer.close()


def test_max_clients_100(binary: str):
    with ServerRunner(binary) as srv:
        clients: list[ChatClient] = []
        try:
            for _ in range(100):
                c = ChatClient(srv.port, timeout=5.0)
                c.read_welcome()
                clients.append(c)

            # Verify 100th client works
            clients[-1].send_line("/ping")
            assert clients[-1].wait_for(lambda l: l == "<< pong")

            # 101st client must be rejected
            extra = ChatClient(srv.port, timeout=3.0)
            assert extra.recv_line(timeout=3.0) is None, "101st client should be rejected"
            extra.close()

            # Disconnect one client and verify slot is freed
            clients.pop().close()
            deadline = time.monotonic() + 3.0
            replacement = None
            while time.monotonic() < deadline:
                cand = ChatClient(srv.port, timeout=3.0)
                first = cand.recv_line(timeout=1.0)
                if first is not None:
                    replacement = cand
                    break
                cand.close()
                time.sleep(0.05)
            assert replacement is not None, "Freed slot was not reusable"
            replacement.send_line("/ping")
            assert replacement.wait_for(lambda l: l == "<< pong")
            clients.append(replacement)
        finally:
            for c in clients:
                c.close()


def test_graceful_shutdown_and_reuseaddr(binary: str):
    port = pick_free_port()
    srv1 = ServerRunner(binary, port=port)
    srv1.start()
    clients = [ChatClient(port) for _ in range(5)]
    for c in clients:
        c.read_welcome()

    # Stop cleanly while clients are connected
    srv1.stop(expect_clean=True)
    for c in clients:
        c.close()

    # Immediate restart on same port must succeed (SO_REUSEADDR)
    with ServerRunner(binary, port=port) as srv2:
        c = ChatClient(srv2.port)
        c.read_welcome()
        c.send_line("/ping")
        assert c.wait_for(lambda l: l == "<< pong")
        c.close()


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else "./chat_server"
    tests = [
        test_invalid_cli_args,
        test_basic_chat_and_commands,
        test_topic_nick_msg_list,
        test_issue_8_immediate_send_and_rst,
        test_tcp_framing_iac_overlong_and_sanitize,
        test_concurrency_stress,
        test_max_clients_100,
        test_graceful_shutdown_and_reuseaddr,
    ]
    for fn in tests:
        start = time.monotonic()
        fn(binary)
        elapsed = time.monotonic() - start
        print(f"PASS {fn.__name__} ({elapsed:.2f}s)")
    print(f"All {len(tests)} tests passed for {binary}")


if __name__ == "__main__":
    main()
