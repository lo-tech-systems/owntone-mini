"""Feed quiet white noise into owntone-mini's pipe, in the bed's format (S32_LE
stereo 48 kHz), paced to real time, about -40 dBFS RMS. The noise is seeded, so
every run sends the same samples. Stops after max_seconds, or on SIGTERM.

SIGUSR1 pauses the feed with the pipe kept open (owntone-mini's input runs
dry, which is how the bed pauses the player); SIGUSR2 resumes it.

Usage: python3 feed.py [fifo] [max_seconds]
"""
import os
import random
import signal
import struct
import sys
import time

PATH = sys.argv[1] if len(sys.argv) > 1 else "/run/autostream-pipes/autostream.fifo"
MAX_SECONDS = float(sys.argv[2]) if len(sys.argv) > 2 else 600.0
AMPLITUDE = 570 << 16    # of 2^31: about -40 dBFS RMS
FRAMES = 4800            # 100 ms per write
RATE = 48000

state = {"paused": False, "resumed": False}


def on_pause(signum, frame):
    state["paused"] = True


def on_resume(signum, frame):
    state["paused"] = False
    state["resumed"] = True


def on_term(signum, frame):
    # Raised, not flagged: a write blocked on a full pipe must end too
    raise SystemExit(0)


signal.signal(signal.SIGUSR1, on_pause)
signal.signal(signal.SIGUSR2, on_resume)
signal.signal(signal.SIGTERM, on_term)

rng = random.Random(1)
fd = os.open(PATH, os.O_WRONLY)
start = time.monotonic()
deadline = start + MAX_SECONDS
sent = 0
try:
    while time.monotonic() < deadline:
        if state["paused"]:
            time.sleep(0.02)
            continue
        if state["resumed"]:
            # Pace from now, not from the start, or the gap would be sent
            # in one burst
            state["resumed"] = False
            start, sent = time.monotonic(), 0
        samples = [rng.randint(-AMPLITUDE, AMPLITUDE) for _ in range(FRAMES * 2)]
        os.write(fd, struct.pack("<%di" % len(samples), *samples))
        sent += FRAMES
        ahead = sent / RATE - (time.monotonic() - start)
        if ahead > 0.2:
            time.sleep(ahead - 0.2)
finally:
    os.close(fd)
