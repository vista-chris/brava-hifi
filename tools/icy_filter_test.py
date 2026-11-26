"""
Faithful port of feed_raw() from main/radio.c, exercised against a synthetic
ICY stream: audio bytes with a metadata block inserted every `metaint` bytes.

If the port reproduces the audio byte-for-byte, the C filter is correct and the
decode errors come from elsewhere. If not, it prints where the two diverge.
"""

METAINT = 8000

# Audio: ADTS-ish frames of 270 bytes, each starting with a sync word.
audio = bytearray()
frame_no = 0
while len(audio) < 40000:
    frame = bytearray([0xFF, 0xF9, 0x50, 0x80, 0x15, 0xC0])
    frame += bytes([frame_no & 0xFF]) * (270 - len(frame))
    audio += frame
    frame_no += 1

# Interleave: every METAINT audio bytes, [len_byte][len*16 metadata bytes].
stream = bytearray()
pos = 0
while pos < len(audio):
    stream += audio[pos:pos + METAINT]
    pos += METAINT
    if pos < len(audio):
        meta = b"StreamTitle='TEST ARTIST - TEST TITLE';"
        meta += b"\x00" * ((16 - len(meta) % 16) % 16)
        stream.append(len(meta) // 16)
        stream += meta


class IcyFilter:
    """State machine mirroring feed_raw()."""

    def __init__(self, metaint, space=32 * 1024):
        self.metaint = metaint
        self.to_meta = metaint if metaint else 0
        self.in_meta = False
        self.meta_len = 0
        self.meta_pos = 0
        self.meta = bytearray()
        self.space = space
        self.out = bytearray()
        self.titles = []

    def feed(self, data):
        p, n = 0, len(data)
        while n > 0 and self.space > 0:
            if self.metaint <= 0:
                take = min(n, self.space)
                self.out += data[p:p + take]
                self.space -= take
                p += take
                n -= take
                continue

            if self.in_meta:
                remaining = self.meta_len - self.meta_pos
                take = min(n, remaining)
                self.meta += data[p:p + take]
                self.meta_pos += take
                p += take
                n -= take
                if self.meta_pos >= self.meta_len:
                    self.in_meta = False
                    text = bytes(self.meta)
                    key = text.find(b"StreamTitle='")
                    if key >= 0:
                        key += 13
                        end = text.find(b"'", key)
                        self.titles.append(text[key:end])
                    self.to_meta = self.metaint
                continue

            if self.to_meta <= 0:
                self.meta_len = data[p] * 16
                p += 1
                n -= 1
                self.meta_pos = 0
                self.meta = bytearray()
                if self.meta_len == 0:
                    self.to_meta = self.metaint
                else:
                    self.in_meta = True
                continue

            take = min(n, self.to_meta, self.space)
            self.out += data[p:p + take]
            self.space -= take
            p += take
            n -= take
            self.to_meta -= take
        return n  # leftover we could not consume (space full)


flt = IcyFilter(METAINT)
chunks = [1, 7, 13, 300, 1024, 1460, 2048, 4096, 61, 5000]
pos = 0
i = 0
while pos < len(stream):
    size = chunks[i % len(chunks)]
    flt.feed(stream[pos:pos + size])
    pos += size
    i += 1

got = bytes(flt.out)
print(f"stream={len(stream)} audio={len(audio)} decoded={len(got)}")
print(f"titles seen={len(flt.titles)} first={flt.titles[0] if flt.titles else None}")

if got == audio:
    print("RESULT: filter reproduces the audio exactly")
else:
    limit = min(len(got), len(audio))
    diff = next((k for k in range(limit) if got[k] != audio[k]), limit)
    print(f"RESULT: DIVERGES at byte {diff} (of {limit})")
    print("  expected:", audio[max(0, diff - 8):diff + 8].hex())
    print("  got     :", got[max(0, diff - 8):diff + 8].hex())
