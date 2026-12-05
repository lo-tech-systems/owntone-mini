"""A plaintext RTSP method proxy for the bed's start-phase faults.

It runs in a receiver's network namespace behind an iptables REDIRECT of the
RTSP port, and passes each connection to the receiver on 127.0.0.1. While a
connection is plaintext it reads the requests owntone-mini sends, so it can
fault one method:

  --mode error            answer the matching request with --status itself
                          and pass the rest
  --mode blackhole-after  pass the matching request and its answer, then
                          read and drop everything more owntone sends on
                          that connection (it stays open, unanswered)

A request matches on its method and, when --uri is given, on that text in its
URI. Once the stream stops looking like RTSP (an AirPlay 2 session after
pair-verify is encrypted) the proxy passes bytes through untouched.

The receiver sees every client as 127.0.0.1, so its timing and control UDP go
nowhere: use the proxy for faults before SETUP only.

Every request read is written to --trace as one JSON line.
"""
import argparse
import json
import re
import socket
import sys
import threading
import time

REQUEST_LINE = re.compile(rb"^([A-Za-z_-]+) (\S+) (RTSP|HTTP)/1\.[01]$")
HEADER_LIMIT = 64 * 1024


class Trace:
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()

    def write(self, **fields):
        fields["t"] = round(time.monotonic(), 3)
        with self.lock, open(self.path, "a") as f:
            f.write(json.dumps(fields, sort_keys=True) + "\n")


def parse_head(buf):
    """(method, uri, cseq, total length) of the request at the start of buf,
    None when more bytes are needed, or "raw" when buf is not a request."""
    line_end = buf.find(b"\r\n")
    if line_end < 0:
        return "raw" if len(buf) > 512 or (buf and not buf[:1].isalpha()) else None
    match = REQUEST_LINE.match(buf[:line_end])
    if not match:
        return "raw"
    head_end = buf.find(b"\r\n\r\n")
    if head_end < 0:
        return "raw" if len(buf) > HEADER_LIMIT else None
    headers = {}
    for line in buf[line_end + 2:head_end].split(b"\r\n"):
        name, _, value = line.partition(b":")
        headers[name.strip().lower()] = value.strip()
    try:
        length = int(headers.get(b"content-length", b"0"))
    except ValueError:
        length = 0
    total = head_end + 4 + length
    if len(buf) < total:
        return None
    return (match.group(1).decode(), match.group(2).decode(errors="replace"),
            headers.get(b"cseq", b"").decode(errors="replace"), total)


class Connection:
    def __init__(self, args, trace, number, client):
        self.args = args
        self.trace = trace
        self.number = number
        self.client = client
        self.server = socket.create_connection(("127.0.0.1", args.target))
        self.swallow = False

    def matches(self, method, uri):
        return method == self.args.method and (not self.args.uri or self.args.uri in uri)

    def run(self):
        threading.Thread(target=self.pump_back, daemon=True).start()
        self.pump_forward()

    def pump_back(self):
        """Receiver to owntone, untouched."""
        try:
            while True:
                data = self.server.recv(65536)
                if not data:
                    break
                self.client.sendall(data)
        except OSError:
            pass
        self.close()

    def pump_forward(self):
        """owntone to receiver, reading requests while they are plaintext."""
        buf = b""
        plain = True
        try:
            while True:
                data = self.client.recv(65536)
                if not data:
                    break
                if self.swallow:
                    continue
                if not plain:
                    self.server.sendall(data)
                    continue
                buf += data
                while buf and plain and not self.swallow:
                    head = parse_head(buf)
                    if head is None:
                        break
                    if head == "raw":
                        plain = False
                        self.trace.write(conn=self.number, event="raw")
                        self.server.sendall(buf)
                        buf = b""
                        break
                    method, uri, cseq, total = head
                    request, buf = buf[:total], buf[total:]
                    self.handle(method, uri, cseq, request)
                if self.swallow:
                    buf = b""
        except OSError:
            pass
        self.trace.write(conn=self.number, event="closed")
        self.close()

    def handle(self, method, uri, cseq, request):
        hit = self.matches(method, uri)
        if hit and self.args.mode == "error":
            self.trace.write(conn=self.number, method=method, uri=uri, cseq=cseq,
                             action="answered %d" % self.args.status)
            reply = ("RTSP/1.0 %d Bed Fault\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n"
                     % (self.args.status, cseq))
            self.client.sendall(reply.encode())
            return
        self.trace.write(conn=self.number, method=method, uri=uri, cseq=cseq, action="passed")
        self.server.sendall(request)
        if hit and self.args.mode == "blackhole-after":
            self.swallow = True
            self.trace.write(conn=self.number, event="blackhole")

    def close(self):
        for sock in (self.client, self.server):
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--listen", type=int, required=True)
    parser.add_argument("--target", type=int, required=True)
    parser.add_argument("--trace", required=True)
    parser.add_argument("--mode", choices=("error", "blackhole-after"), required=True)
    parser.add_argument("--status", type=int, default=500)
    parser.add_argument("--method", required=True)
    parser.add_argument("--uri", default="")
    args = parser.parse_args()

    trace = Trace(args.trace)
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("0.0.0.0", args.listen))
    listener.listen(16)
    print("listening on %d for %d" % (args.listen, args.target), flush=True)

    number = 0
    while True:
        client, _ = listener.accept()
        number += 1
        trace.write(conn=number, event="accepted")
        try:
            conn = Connection(args, trace, number, client)
        except OSError as exc:
            trace.write(conn=number, event="receiver refused: %s" % exc)
            client.close()
            continue
        threading.Thread(target=conn.run, daemon=True).start()


if __name__ == "__main__":
    sys.exit(main())
