"""
Fetch a few seconds of a real ICY stream, strip the metadata blocks using the
advertised icy-metaint, then check that the remaining bytes chain as ADTS: every
frame's declared length must land exactly on the next 0xFFF sync.

If the chain is perfect, the C filter is fine and the decoder errors are a
frame/decoder problem. If it breaks at the same spacing as the metadata blocks,
the filter is mis-splitting the stream.
"""

import re
import sys
import urllib.request

URL = sys.argv[1] if len(sys.argv) > 1 else "http://media-ice.musicradio.com/Capital"
SECONDS = 6

req = urllib.request.Request(URL, headers={
    "User-Agent": "WinampMPEG/5.09",
    "Icy-MetaData": "1",
    "Accept": "*/*",
    "Connection": "close",
})
resp = urllib.request.urlopen(req, timeout=8)

metaint = resp.headers.get("icy-metaint")
print("content-type:", resp.headers.get("content-type"))
print("icy-metaint :", metaint)
metaint = int(metaint) if metaint else 0

body = resp.read(metaint * 4 if metaint else 60000) if metaint else resp.read(60000)
print("captured    :", len(body), "bytes")

# Strip metadata blocks the way the firmware does.
audio = bytearray()
pos = 0
titles = []
while pos < len(body) and metaint:
    audio += body[pos:pos + metaint]
    pos += metaint
    if pos >= len(body):
        break
    length = body[pos] * 16
    pos += 1
    block = body[pos:pos + length]
    if length:
        m = re.search(rb"StreamTitle='(.*?)'", block)
        if m:
            titles.append(m.group(1))
    pos += length

print("audio       :", len(audio), "bytes;", len(titles), "titles")

# Walk the ADTS frames and verify each length lands on the next sync.
def frame_len(buf, off):
    if buf[off] != 0xFF or (buf[off + 1] & 0xF0) != 0xF0:
        return None
    return ((buf[off + 3] & 0x03) << 11) | (buf[off + 4] << 3) | ((buf[off + 5] & 0xE0) >> 5)

off = 0
frames = 0
bad = []
while True:
    n = frame_len(audio, off)
    if n is None or n < 7 or off + n > len(audio):
        break
    nxt = off + n
    frames += 1
    if nxt < len(audio) - 2:
        ok = audio[nxt] == 0xFF and (audio[nxt + 1] & 0xF0) == 0xF0
        if not ok:
            bad.append((off, n, nxt))
            if len(bad) <= 5:
                print(f"  break at frame {frames} off={off} declared={n} "
                      f"next={audio[nxt]:02x}{audio[nxt+1]:02x}")
            break
    off = nxt

print(f"frames chained: {frames}, breaks: {len(bad)}")

# Show what the very first frame looks like.
if audio:
    print("first 12 bytes:", bytes(audio[:12]).hex(" "))
    n = frame_len(audio, 0)
    print("first frame_len:", n,
          "profile:", ((audio[2] >> 6) & 3) + 1,
          "sfi:", (audio[2] >> 2) & 0xF,
          "ch:", ((audio[2] & 1) << 2) | ((audio[3] >> 6) & 3))
