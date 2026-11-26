"""Live MP3 ICY probe: strip metadata exactly like the firmware, walk frames,
and report how much audio the server actually delivers per wall second."""

import sys
import time
import urllib.request

URL = sys.argv[1]
SECONDS = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0

BR = {0: [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0],
      1: [0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0],
      2: [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0]}
BR2 = {0: [0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0],
       1: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
       2: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0]}
SR = {0: [44100, 48000, 32000], 1: [22050, 24000, 16000], 2: [11025, 12000, 8000]}


def frame(buf, off):
    if off + 4 > len(buf) or buf[off] != 0xFF or (buf[off + 1] & 0xE0) != 0xE0:
        return None
    ver = (buf[off + 1] >> 3) & 3
    lay = (buf[off + 1] >> 1) & 3
    if ver == 1 or lay == 0:
        return None
    layer = 3 - lay
    bi = (buf[off + 2] >> 4) & 0xF
    si = (buf[off + 2] >> 2) & 3
    pad = (buf[off + 2] >> 1) & 1
    if bi in (0, 15) or si == 3:
        return None
    vg = 0 if ver == 3 else (1 if ver == 2 else 2)
    br = (BR if vg == 0 else BR2)[layer][bi]
    sr = SR[vg][si]
    if layer == 0:
        n, spf = (12 * br * 1000 // sr + pad) * 4, 384
    elif layer == 1 or vg == 0:
        n, spf = 144 * br * 1000 // sr + pad, 1152
    else:
        n, spf = 72 * br * 1000 // sr + pad, 576
    return (n, sr, spf) if n > 4 else None


req = urllib.request.Request(URL, headers={
    "User-Agent": "WinampMPEG/5.09", "Icy-MetaData": "1",
    "Accept": "*/*", "Connection": "close"})
resp = urllib.request.urlopen(req, timeout=8)
metaint = int(resp.headers.get("icy-metaint") or 0)
print("metaint:", metaint, " content-type:", resp.headers.get("content-type"))

audio = bytearray()
to_meta = metaint
in_meta = False
meta_left = 0
raw = 0
start = time.time()
while time.time() - start < SECONDS:
    chunk = resp.read(4096)
    if not chunk:
        break
    raw += len(chunk)
    i = 0
    while i < len(chunk):
        if metaint == 0:
            audio += chunk[i:]
            break
        if in_meta:
            take = min(len(chunk) - i, meta_left)
            i += take
            meta_left -= take
            if meta_left == 0:
                in_meta = False
                to_meta = metaint
            continue
        if to_meta == 0:
            meta_left = chunk[i] * 16
            i += 1
            if meta_left == 0:
                to_meta = metaint
            else:
                in_meta = True
            continue
        take = min(len(chunk) - i, to_meta)
        audio += chunk[i:i + take]
        i += take
        to_meta -= take

dt = time.time() - start

off = 0
frames = 0
samples = 0
bad = 0
while off < len(audio) - 4:
    fi = frame(audio, off)
    if fi is None:
        bad += 1
        break
    n, sr, spf = fi
    if off + n > len(audio):
        break
    frames += 1
    samples += spf
    off += n

print(f"raw {raw} B in {dt:.1f}s = {raw/dt/1024:.1f} KB/s")
print(f"clean audio {len(audio)} B, frames {frames} ({frames/dt:.1f}/s), "
      f"tail-bad {bad}")
if sr:
    print(f"audio delivered {samples/dt/sr:.3f}x real time (at {sr} Hz)")
