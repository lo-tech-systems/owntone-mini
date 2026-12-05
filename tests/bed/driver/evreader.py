"""The event channel reader and transition judge, vendored from the autostream
storm tool (tools/owntone_storm.py: Events, SeqCounter, normalise_state,
illegal_transitions). Keep them in step with it when either changes.

The differences: Events hands each message to a callback as it arrives
instead of keeping a timeline, and the reader carries no Storm types.
"""
import json
import socket
import threading
import time

HELLO_TIMEOUT_S = 5.0
PING_S = 10.0


class SetupError(Exception):
    pass


def normalise_state(state) -> str:
    if not state:
        return "stopped"
    return "connecting" if state == "startup" else str(state)


def illegal_transitions(states) -> list:
    """What is wrong with one speaker's own phases, in the order reported:
    connected or streaming straight after stopped (a start always shows
    connecting first), and a stop that fails before it ends. A speaker
    selected again while stopping may go straight back to connecting."""
    problems = []
    stopped = stopping = False
    for state in states:
        if state in ("connected", "streaming") and stopped:
            problems.append(f"{state} after stopped without connecting")
        if stopping and state == "failed":
            problems.append(f"{state} while stopping, before stopped")
        if state == "stopped":
            stopped, stopping = True, False
        elif state == "connecting":
            stopped = stopping = False
        elif state == "stopping":
            stopping = True
        elif state == "failed":
            stopped = stopping = False
    return problems


class SeqCounter:
    """Checks that the server's message numbers count up from 1 on each
    connection without a gap."""

    def __init__(self):
        self.expected = 1
        self.connections = 0
        self.gaps: list = []

    def new_connection(self) -> None:
        self.connections += 1
        self.expected = 1

    def see(self, seq) -> None:
        if not isinstance(seq, int):
            return
        if seq != self.expected:
            self.gaps.append(f"connection {self.connections}: expected {self.expected}, got {seq}")
        self.expected = seq + 1


class Events:
    """A client of the daemon's event channel on a thread of its own. Each
    message goes to on_message(time, message) as it arrives; a dropped
    connection is counted and opened again (on_drop is told)."""

    def __init__(self, path: str, on_message, on_drop=None, client: str = "owntone-bed",
                 ping_s: float = PING_S):
        self.path = path
        self.on_message = on_message
        self.on_drop = on_drop or (lambda: None)
        self.client = client
        self.ping_s = ping_s
        self.capabilities: list = []
        self.drops = 0
        self.seq = SeqCounter()
        self._sock = None
        self._buf = b""
        self._send_lock = threading.Lock()
        self._stop = threading.Event()
        self._thread = None

    def start(self) -> None:
        try:
            self._open()
        except (OSError, EOFError, ValueError) as exc:
            raise SetupError(f"event channel: {exc}") from exc
        self._thread = threading.Thread(target=self._loop, name="bed-events", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._send({"type": "goodbye"})
        except OSError:
            pass
        if self._thread:
            self._thread.join(3.0)
        self._close()

    def _open(self) -> None:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(self.path)
        self._sock = sock
        self._buf = b""
        self.seq.new_connection()
        self._send({"type": "hello", "protocol": 1, "client": self.client})
        line = self._line(HELLO_TIMEOUT_S)
        if line is None:
            raise EOFError("no hello from the server")
        msg = json.loads(line)
        self._handle(msg, time.monotonic())
        if msg.get("type") != "hello":
            raise ValueError(f"the server answered {msg.get('type')} {msg.get('code', '')}".strip())

    def _close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def _send(self, obj) -> None:
        sock = self._sock
        if sock is None:
            return
        with self._send_lock:
            sock.sendall(json.dumps(obj, separators=(",", ":")).encode("utf-8") + b"\n")

    def _line(self, timeout: float):
        """The next line, None on timeout; EOFError when the server closed."""
        end = time.monotonic() + timeout
        while b"\n" not in self._buf:
            left = end - time.monotonic()
            if left <= 0:
                return None
            self._sock.settimeout(min(left, 0.5))
            try:
                data = self._sock.recv(65536)
            except socket.timeout:
                continue
            except ConnectionResetError:
                data = b""
            if not data:
                raise EOFError("the server closed the connection")
            self._buf += data
        line, _, self._buf = self._buf.partition(b"\n")
        return line.decode("utf-8", "replace")

    def _loop(self) -> None:
        next_ping = time.monotonic() + self.ping_s
        while not self._stop.is_set():
            try:
                line = self._line(0.5)
                if line:
                    self._handle(json.loads(line), time.monotonic())
                if time.monotonic() >= next_ping:
                    self._send({"type": "ping", "t": int(time.time())})
                    next_ping = time.monotonic() + self.ping_s
            except ValueError:
                continue
            except (EOFError, OSError):
                if self._stop.is_set():
                    return
                self.drops += 1
                self.on_drop()
                self._close()
                self._reopen()
                next_ping = time.monotonic() + self.ping_s

    def _reopen(self) -> None:
        while not self._stop.is_set():
            try:
                self._open()
                return
            except (OSError, EOFError, ValueError):
                self._close()
                self._stop.wait(0.2)

    def _handle(self, msg: dict, t: float) -> None:
        self.seq.see(msg.get("seq"))
        if msg.get("type") == "hello":
            self.capabilities = list(msg.get("capabilities") or [])
        self.on_message(t, msg)
