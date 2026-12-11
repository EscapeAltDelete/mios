"""Generate the float PCM tone fixture for mios-audio-test."""
import math
import struct
import sys

rate, frames, blocks = 48000, 512, 96
with open(sys.argv[1], "wb") as stream:
    stream.write(struct.pack("<6I", 0x3241494D, rate, 2, 32, frames, 1))
    for sequence in range(blocks):
        begin = sequence * frames
        stream.write(struct.pack("<IIQQQ", 0x3242494D, frames * 8, sequence, begin * 10**9 // rate, begin))
        for sample in range(begin, begin + frames):
            stream.write(struct.pack("<ff", .25 * math.sin(math.tau * 440 * sample / rate), .25 * math.sin(math.tau * 660 * sample / rate)))
