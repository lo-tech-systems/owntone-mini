"""Ends the receiver's half of a connection whose other half owntone-mini has
already lost (a drop-live fault resets owntone's end only).

The receiver would otherwise wait on that socket for ever: shairport-sync's
classic receiver keeps its play lock while it does, and refuses every new
session. For each established connection to the RTSP port this sends the
receiver one segment that looks like it came from owntone but lies outside
the window; the receiver answers with an ACK, owntone-mini's kernel no longer
knows the connection and answers that with a reset, and the reset (carrying
exactly the sequence number the receiver expects) closes the socket.

Usage: python3 poke.py PORT   (needs CAP_NET_RAW in the receiver's namespace)
"""
import socket
import struct
import sys


def established(port):
    """(local ip, local port, remote ip, remote port) of each established
    TCP connection to port, from /proc/net/tcp (this namespace's)."""
    out = []
    with open("/proc/net/tcp") as f:
        next(f)
        for line in f:
            fields = line.split()
            local, remote, state = fields[1], fields[2], fields[3]
            if state != "01":
                continue
            lip, lport = local.split(":")
            rip, rport = remote.split(":")
            if int(lport, 16) != port:
                continue
            out.append((socket.inet_ntoa(struct.pack("<I", int(lip, 16))), int(lport, 16),
                        socket.inet_ntoa(struct.pack("<I", int(rip, 16))), int(rport, 16)))
    return out


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def segment(src, sport, dst, dport):
    """An IPv4 TCP ACK from src:sport to dst:dport with a sequence number far
    outside any window."""
    seq, ack = 0x01020304, 0
    tcp = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, 5 << 4, 0x10, 1024, 0, 0)
    pseudo = socket.inet_aton(src) + socket.inet_aton(dst) + struct.pack("!BBH", 0, 6, len(tcp))
    tcp = tcp[:16] + struct.pack("!H", checksum(pseudo + tcp)) + tcp[18:]
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(tcp), 0, 0, 64, 6, 0,
                     socket.inet_aton(src), socket.inet_aton(dst))
    ip = ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:]
    return ip + tcp


def main():
    port = int(sys.argv[1])
    sock = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_RAW)
    for lip, lport, rip, rport in established(port):
        sock.sendto(segment(rip, rport, lip, lport), (lip, 0))
        print("poked %s:%d <- %s:%d" % (lip, lport, rip, rport))


if __name__ == "__main__":
    main()
