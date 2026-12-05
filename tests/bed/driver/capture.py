"""The bed's capture, run inside bed-owntone with docker exec -i.

The event socket admits root and owntone only, and the pipe is in this
container too, so the event reader, the log tail and the feed all run here.
Everything seen goes to stdout as one JSON object per line, stamped with
time.monotonic() (the host shares the clock, so its own marks line up):

  {"t": ..., "src": "event", "msg": {...}}      an event channel message
  {"t": ..., "src": "log", "line": "..."}       an owntone log line
  {"t": ..., "src": "feed", "what": "..."}      the feed started, paused...
  {"t": ..., "src": "capture", "what": "..."}   ready, event channel drops

Commands on stdin, one per line:
  feed start [seconds]   start feeding the pipe
  feed pause | feed resume
  feed stop              close the pipe (pipe EOF, the player stops)
  log reset              start the log tail again from the file's end
  quit

Usage: python3 capture.py [log_offset]   (the tail starts at the file's end
unless an offset is given)
"""
import json
import os
import signal
import subprocess
import sys
import threading
import time

from evreader import Events, SetupError

LOG = "/var/log/owntone/owntone.log"
SOCKET = "/run/owntone-mini/events.sock"
FIFO = "/run/autostream-pipes/autostream.fifo"
FEED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "feed.py")

out_lock = threading.Lock()


def emit(src, **fields):
    fields["t"] = round(time.monotonic(), 4)
    fields["src"] = src
    line = json.dumps(fields, separators=(",", ":"))
    with out_lock:
        sys.stdout.write(line + "\n")
        sys.stdout.flush()


class LogTail:
    """Follows the log file from its end, stamping each line when it is read
    (owntone's own stamps are whole seconds). A file truncated under it is
    read again from the start."""

    def __init__(self, path, offset=None):
        self.path = path
        self.offset = self._size() if offset is None else offset
        self.partial = b""
        self.lock = threading.Lock()

    def _size(self):
        try:
            return os.path.getsize(self.path)
        except OSError:
            return 0

    def reset(self):
        with self.lock:
            self.offset = self._size()
            self.partial = b""

    def poll(self):
        with self.lock:
            size = self._size()
            if size < self.offset:
                self.offset, self.partial = 0, b""
            if size == self.offset:
                return
            with open(self.path, "rb") as f:
                f.seek(self.offset)
                data = f.read(size - self.offset)
            self.offset += len(data)
            lines = (self.partial + data).split(b"\n")
            self.partial = lines.pop()
        # o is the file offset just past the line, so a capture started again
        # after an owntone restart can resume where this one stopped
        end = self.offset - len(self.partial)
        ends = []
        for raw in reversed(lines):
            ends.append(end)
            end -= len(raw) + 1
        for raw, o in zip(lines, reversed(ends)):
            emit("log", line=raw.decode("utf-8", "replace"), o=o)

    def run(self, stop):
        while not stop.is_set():
            self.poll()
            time.sleep(0.01)


class Feed:
    def __init__(self):
        self.proc = None

    def start(self, seconds):
        self.stop()
        self.proc = subprocess.Popen([sys.executable, FEED, FIFO, str(seconds)])
        emit("feed", what="started")

    def signal(self, signum, what):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signum)
            emit("feed", what=what)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
            emit("feed", what="stopped")
        self.proc = None


def main():
    stop = threading.Event()
    tail = LogTail(LOG, int(sys.argv[1]) if len(sys.argv) > 1 else None)
    threading.Thread(target=tail.run, args=(stop,), daemon=True).start()

    events = Events(SOCKET, on_message=lambda t, msg: emit("event", msg=msg),
                    on_drop=lambda: emit("capture", what="event channel dropped"))
    deadline = time.monotonic() + 30
    while True:
        try:
            events.start()
            break
        except SetupError as exc:
            if time.monotonic() > deadline:
                emit("capture", what="no event channel: %s" % exc)
                return 1
            time.sleep(0.2)

    feed = Feed()
    emit("capture", what="ready")
    try:
        for line in sys.stdin:
            words = line.split()
            if not words:
                continue
            if words == ["quit"]:
                break
            if words[0] == "feed" and len(words) >= 2:
                if words[1] == "start":
                    feed.start(float(words[2]) if len(words) > 2 else 600)
                elif words[1] == "pause":
                    feed.signal(signal.SIGUSR1, "paused")
                elif words[1] == "resume":
                    feed.signal(signal.SIGUSR2, "resumed")
                elif words[1] == "stop":
                    feed.stop()
            elif words == ["log", "reset"]:
                tail.reset()
                emit("capture", what="log reset")
    finally:
        feed.stop()
        tail.poll()
        events.stop()
        stop.set()
        emit("capture", what="done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
