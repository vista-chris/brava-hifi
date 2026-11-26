"""
Fetch a slice of an MP3 ICY stream, strip the metadata blocks using the
advertised icy-metaint, then walk the MP3 frames: every frame's computed length
must land exactly on the next sync word.

If chaining breaks at a regular interval, the metadata split is wrong (the
firmware would lose frames there, which is heard as breaking audio).
"""

import re
import sys
import urllib.request

URL = sys.argv[1]
req = urllib.request.Request(URL, headers={
    "User-Agent": "WinampMPEG/5.09",
    "Icy-MetaData": "1",
    "Accept": "*/*",
    "Connection": "close",
})
resp = urllib.request.urlopen(req, timeout=8)
metaint = int(resp.headers.get("icy-metaint") or 0)
print("content-type:", resp.headers.get("content-type"), " metaint:", metaint)

body = resp.read(65536 if metaint else 40000)
audio = bytearray()
pos = 0
titles = 0
while pos < len(body) and metaint:
    audio += body[pos:pos + metaint]
    pos += metaint
    if pos >= len(body):
        break
    length = body[pos] * 16
    pos += 1
    if length:
        block = body[pos:pos + length]
        if re.search(rb"StreamTitle='", block):
            titles += 1
    pos += length
print("body:", len(body), " audio:", len(audio), " titles:", titles)

BITRATE = {
    0: [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0],
    1: [0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0],
    2: [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0],
}
BITRATE_V2 = {
    0: [0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0],
    1: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
    2: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0],
}
SR = {0: [44100, 48000, 32000], 1: [22050, 24000, 16000], 2: [11025, 12000, 8000]}


def frame_len(buf, off):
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
    br = (BITRATE if vg == 0 else BITRATE_V2)[layer][bi]
    sr = SR[vg][si]
    if layer == 0:
        n = (12 * br * 1000 // sr + pad) * 4
    elif layer == 1 or vg == 0:
        n = 144 * br * 1000 // sr + pad
    else:
        n = 72 * br * 1000 // sr + pad
    return n if n > 4 else None


off = 0
frames = 0
bad = []
while off < len(audio) - 4:
    n = frame_len(audio, off)
    if n is None:
        bad.append(off)
        break
    nxt = off + n
    frames += 1
    if nxt + 1 < len(audio) and not (audio[nxt] == 0xFF and (audio[nxt + 1] & 0xE0) == 0xE0):
        bad.append(off)
        break
    off = nxt

print(f"frames chained: {frames}  stopped at offset: {bad[0] if bad else None}")
if bad:
    o = bad[0]
    print("  bytes there:", bytes(audio[o:o + 16]).hex(" "))
    print("  previous 8  :", bytes(audio[max(0, o - 8):o]).hex(" "))
