"""Generate public moving-pattern codec fixtures on a hosted runner, never from devices."""
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

assert os.environ.get("GITHUB_ACTIONS") == "true"
codec, destination = sys.argv[1:]
assert codec in ("h264", "hevc")
root = Path(destination) / codec
root.mkdir(parents=True, exist_ok=True)
deadline = time.monotonic() + 15
width, height, count, fps = 320, 192, 120

def run(*args):
    return subprocess.check_output(args, stderr=subprocess.PIPE, timeout=max(.1, deadline - time.monotonic()))

with (root / "source.yuv").open("wb") as source:
    for frame in range(count):
        for y in range(height):
            source.write(bytes(16 + ((x * 3 + y * 2 + frame * 5) % 220) for x in range(width)))
        for plane in range(2):
            for y in range(height // 2):
                source.write(bytes(64 + ((x * (plane + 1) + y + frame * (plane + 2)) % 128) for x in range(width // 2)))
options = "keyint=12:min-keyint=12:scenecut=0:bframes=0:repeat-headers=1:aud=1"
if codec == "hevc":
    options += ":pools=none:frame-threads=1:log-level=error"
encoded = root / ("encoded." + codec)
run("ffmpeg", "-v", "error", "-nostdin", "-y", "-f", "rawvideo", "-pixel_format", "yuv420p",
    "-video_size", f"{width}x{height}", "-framerate", str(fps), "-i", str(root / "source.yuv"),
    "-an", "-c:v", "libx264" if codec == "h264" else "libx265", "-threads", "1",
    "-preset", "veryfast", "-tune", "zerolatency", "-qp", "20",
    "-x264-params" if codec == "h264" else "-x265-params", options,
    "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709", "-color_range", "tv",
    "-f", codec, str(encoded))
packets = json.loads(run("ffprobe", "-v", "error", "-select_streams", "v:0", "-show_packets",
    "-show_entries", "packet=pos,size,flags", "-of", "json", str(encoded)))["packets"]
assert len(packets) == count
run("ffmpeg", "-v", "error", "-nostdin", "-y", "-threads", "1", "-i", str(encoded),
    "-fps_mode", "passthrough", "-pixel_format", "yuv420p", "-f", "rawvideo", str(root / "reference.yuv"))
assert (root / "reference.yuv").stat().st_size == width * height * 3 // 2 * count
payload = encoded.read_bytes()
header = struct.Struct("<IIQqQQQIHHHHIQI4B")
assert header.size == 80
with (root / "stream.mios").open("wb") as output:
    for index, packet in enumerate(packets):
        begin, size = int(packet["pos"]), int(packet["size"])
        nals = re.split(b"\x00\x00(?:\x00)?\x01", payload[begin:begin + size])
        assert not nals[0] and all(nals[1:])
        unit = b"".join(b"\x00\x00\x00\x01" + nal for nal in nals[1:])
        output.write(header.pack(0x3530494d, len(unit), index, index * 1000000000 // fps,
            0, 0, 0, 0x61766331 if codec == "h264" else 0x68766331,
            width, height, width, height, fps, 0, int("K" in packet["flags"]), 1, 1, 1, 0))
        output.write(unit)
manifest = {"scope": "Generated software fixture; no device capture", "codec": codec,
    "frames": count, "width": width, "height": height, "nominal_fps": fps,
    "fixture_encoder": run("ffmpeg", "-version").decode().splitlines()[0],
    "sha256": {name: hashlib.sha256((root / name).read_bytes()).hexdigest()
        for name in ("stream.mios", "source.yuv", "reference.yuv")}}
(root / "manifest.json").write_text(json.dumps(manifest, indent=2))
encoded.unlink()
print(f"Generated {count} public {codec} motion frames and independent decoded-pixel references")
