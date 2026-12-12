"""Independent pinned FFmpeg decode and matched-source metrics for synthetic VideoToolbox HEVC."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import time

assert os.environ.get("GITHUB_ACTIONS") == "true"
root=Path(sys.argv[1])
deadline=time.monotonic()+15
header=struct.Struct("<IIQqQQQIHHHHIQI4B")
def run(*args):
    return subprocess.check_output(args,stderr=subprocess.STDOUT,timeout=max(.1,deadline-time.monotonic())).decode()
count=0
with (root/"stream.mios").open("rb") as stream,(root/"encoded.hevc").open("wb") as out:
    while data:=stream.read(header.size):
        fields=header.unpack(data)
        magic,size,seq,pts,_,_,_,codec,w,h,vw,vh,fps,_,key,*color=fields
        assert magic==0x3530494d and codec==0x68766331 and seq==count and pts==count*1000000000//60
        assert w==vw and h==vh and fps==60 and color==[1,1,1,0] and 0<size<=64*1024*1024
        unit=stream.read(size)
        assert len(unit)==size and unit.startswith(b"\0\0\0\1")
        out.write(unit);count+=1
assert count==120
expected=w*h*3//2*count
assert (root/"source.yuv").stat().st_size==expected
encoded=(root/"encoded.hevc").stat().st_size
run("ffmpeg","-v","error","-nostdin","-y","-threads","1","-i",str(root/"encoded.hevc"),"-fps_mode","passthrough","-pix_fmt","yuv420p","-f","rawvideo",str(root/"reference.yuv"))
assert (root/"reference.yuv").stat().st_size==expected
for metric in ("psnr","ssim"):
    result=run("ffmpeg","-v","info","-nostdin","-threads","1","-f","rawvideo","-pixel_format","yuv420p","-video_size",f"{w}x{h}","-framerate","60","-i",str(root/"source.yuv"),
        "-threads","1","-f","rawvideo","-pixel_format","yuv420p","-video_size",f"{w}x{h}","-framerate","60","-i",str(root/"reference.yuv"),
        "-filter_complex_threads","1","-lavfi",metric,"-f","null","-")
    for line in result.splitlines():
        if ("PSNR y:" in line or "SSIM Y:" in line):print(line,flush=True)
print(f"VT_FIXTURE {root.name} dimensions={w}x{h} frames={count} annexb_bytes={encoded} bits_per_second={encoded*8*60/count:.0f}",flush=True)
(root/"manifest.json").write_text(json.dumps({"scope":"Generated VideoToolbox fixture, no device capture","codec":"hevc","frames":count,"width":w,"height":h,"nominal_fps":60,
    "sha256":{name:hashlib.sha256((root/name).read_bytes()).hexdigest() for name in ("stream.mios","source.yuv","reference.yuv")}}))
(root/"encoded.hevc").unlink()
