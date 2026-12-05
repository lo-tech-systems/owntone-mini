"""Feed quiet white noise into owntone-mini's pipe, in the bed's format (S32_LE
stereo 48 kHz), paced to real time, about -40 dBFS RMS. The noise is seeded, so
every run sends the same samples. Stops after max_seconds.

Usage: python3 feed.py [fifo] [max_seconds]
"""
import os
import random
import struct
import sys
import time

PATH = sys.argv[1] if len(sys.argv) > 1 else "/run/autostream-pipes/autostream.fifo"
MAX_SECONDS = float(sys.argv[2]) if len(sys.argv) > 2 else 600.0
AMPLITUDE = 570 << 16    # of 2^31: about -40 dBFS RMS
FRAMES = 4800            # 100 ms per write
RATE = 48000

rng = random.Random(1)
fd = os.open(PATH, os.O_WRONLY)
start = time.monotonic()
sent = 0
try:
    while time.monotonic() - start < MAX_SECONDS:
        samples = [rng.randint(-AMPLITUDE, AMPLITUDE) for _ in range(FRAMES * 2)]
        os.write(fd, struct.pack("<%di" % len(samples), *samples))
        sent += FRAMES
        ahead = sent / RATE - (time.monotonic() - start)
        if ahead > 0.2:
            time.sleep(ahead - 0.2)
finally:
    os.close(fd)
