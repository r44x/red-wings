"""Generates tests/chd_vectors.h for tests/test_chd.c:
    python tests/mkvec_chd.py > tests/chd_vectors.h
Two small CHD v5 files built by hand, standard library only (no chdman, no game data):
- DVD type (unit 2048, 4096-byte hunks): hunks in lzma, zlib, flac (hand-assembled verbatim
  frames), uncompressed, a self reference, and a last hunk cut by the logical size;
- CD type (2448-byte frames, 8 per hunk): a MODE1 track of 10 sectors in cdzl and cdlz.
The image content is a formula test_chd.c computes too (payload())."""
import lzma
import struct
import zlib

TEXT = b"Red Wings CHD test: Final Fantasy IV. "
HUNK = 4096


def payload(n):
    out = bytearray(n)
    for i in range(n):
        if (i // HUNK) % 2 == 0:
            out[i] = TEXT[i % len(TEXT)]
        else:
            out[i] = (((i * 2654435761) & 0xFFFFFFFF) >> 13) & 0xFF
    return bytes(out)


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


class Bits:
    def __init__(self):
        self.bits = []

    def put(self, v, n):
        for i in range(n - 1, -1, -1):
            self.bits.append((v >> i) & 1)

    def bytes(self):
        while len(self.bits) % 8:
            self.bits.append(0)
        out = bytearray()
        for i in range(0, len(self.bits), 8):
            b = 0
            for k in range(8):
                b = (b << 1) | self.bits[i + k]
            out.append(b)
        return bytes(out)


def raw_deflate(data):
    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    return co.compress(data) + co.flush()


def raw_lzma(data):
    return lzma.compress(data, format=lzma.FORMAT_RAW,
                         filters=[{"id": lzma.FILTER_LZMA1, "lc": 3, "lp": 0, "pb": 2, "dict_size": 1 << 16}])


def flac_verbatim(data):
    """CHD's raw "flac": 'B' (big-endian samples) then FLAC frames of 16-bit stereo, verbatim."""
    samples = len(data) // 4
    bw = Bits()
    bw.put(0x3FFE, 14); bw.put(0, 2)
    bw.put(7, 4)          # block size: 16-bit value follows
    bw.put(9, 4)          # 44.1 kHz
    bw.put(1, 4)          # independent stereo
    bw.put(4, 3)          # 16 bits
    bw.put(0, 1)
    bw.put(0, 8)          # frame number 0
    bw.put(samples - 1, 16)
    bw.put(0, 8)          # CRC-8 (not checked)
    for ch in range(2):
        bw.put(0, 1); bw.put(1, 6); bw.put(0, 1)   # verbatim subframe
        for s in range(samples):
            v = struct.unpack_from(">h", data, s * 4 + ch * 2)[0]
            bw.put(v & 0xFFFF, 16)
    frame = bw.bytes()
    return b"B" + frame + b"\x00\x00"   # CRC-16 (not checked)


def chd(codecs, logical, hunk_bytes, unit_bytes, entries, meta=b""):
    """entries: (type, data) per hunk; type 0-3 compressed with codecs[type], 4 none, 5 self."""
    header_len = 124
    meta_off = header_len if meta else 0
    body = bytearray()
    first = header_len + len(meta)
    bw = Bits()
    for _ in range(16):
        bw.put(4, 4)                       # every map symbol 4 bits long: code = symbol
    for t, _ in entries:
        bw.put(t, 4)
    lenbits, selfbits = 24, 8
    for t, d in entries:
        if t <= 3:
            bw.put(len(d[0]), lenbits); bw.put(d[1], 16)
            body += d[0]
        elif t == 4:
            bw.put(d[1], 16)
            body += d[0]
        else:
            bw.put(d, selfbits)
    mapbits = bw.bytes()
    map_off = first + len(body)
    maphdr = struct.pack(">I", len(mapbits)) + first.to_bytes(6, "big") + struct.pack(">H", 0) + bytes([lenbits, selfbits, 0, 0])
    hdr = bytearray(header_len)
    hdr[0:8] = b"MComprHD"
    struct.pack_into(">II", hdr, 8, header_len, 5)
    for i, c in enumerate(codecs):
        hdr[16 + i * 4:20 + i * 4] = c
    struct.pack_into(">QQQII", hdr, 32, logical, map_off, meta_off, hunk_bytes, unit_bytes)
    return bytes(hdr) + meta + bytes(body) + maphdr + mapbits


# ---- DVD type ----
DVD_LOGICAL = 5 * HUNK + 1500
image = payload(6 * HUNK)
hunks = [image[i * HUNK:(i + 1) * HUNK] for i in range(6)]
hunks[5] = image[5 * HUNK:5 * HUNK + 1500] + bytes(HUNK - 1500)   # past the logical end: zeros
dvd = chd([b"lzma", b"zlib", b"huff", b"flac"], DVD_LOGICAL, HUNK, 2048, [
    (0, (raw_lzma(hunks[0]), crc16(hunks[0]))),
    (1, (raw_deflate(hunks[1]), crc16(hunks[1]))),
    (3, (flac_verbatim(hunks[2]), crc16(hunks[2]))),
    (4, (hunks[3], crc16(hunks[3]))),
    (5, 1),                                                         # the same bytes as hunk 1
    (1, (raw_deflate(hunks[5]), crc16(hunks[5]))),
])
# hunk 4 says "same as hunk 1": make the expected image agree
expect_dvd = (image[:4 * HUNK] + hunks[1] + hunks[5])[:DVD_LOGICAL]

# ---- CD type: MODE1 (2048-byte sectors stored in 2352-byte frames), 10 sectors padded to 12 ----
SECTORS = 10
data = payload(SECTORS * 2048)
frames = []
for s in range(16):
    sec = data[s * 2048:(s + 1) * 2048] if s < SECTORS else b""
    frames.append(sec + bytes(2352 - len(sec)))


def cd_hunk(codec, fr):
    sectors = b"".join(fr)
    sub = bytes(96 * len(fr))
    comp = raw_deflate(sectors) if codec == "cdzl" else raw_lzma(sectors)
    return b"\x00" + struct.pack(">H", len(comp)) + comp + raw_deflate(sub)   # ECC bitmap, length, sectors, subcode


meta_text = b"TRACK:1 TYPE:MODE1 SUBTYPE:NONE FRAMES:10 PREGAP:0 PGTYPE:MODE1 PGSUB:RW POSTGAP:0\x00"
meta = b"CHT2" + struct.pack(">I", 0x01000000 | len(meta_text)) + struct.pack(">Q", 0) + meta_text
cd = chd([b"cdzl", b"cdlz", b"\0\0\0\0", b"\0\0\0\0"], 16 * 2448, 8 * 2448, 2448, [
    (0, (cd_hunk("cdzl", frames[0:8]), 0)),
    (1, (cd_hunk("cdlz", frames[8:16]), 0)),
], meta)


def carr(name, b):
    out = "static const uint8_t %s[%d] = {" % (name, len(b))
    for i, x in enumerate(b):
        if i % 20 == 0:
            out += "\n    "
        out += "%d," % x
    return out + "\n};\n"


print("/* generated by tests/mkvec_chd.py: hand-built CHD v5 files (no game data) */")
print("#define CHD_DVD_LOGICAL %d" % DVD_LOGICAL)
print("#define CHD_CD_SECTORS %d" % SECTORS)
print(carr("CHD_DVD", dvd))
print(carr("CHD_CD", cd))
import hashlib
print('static const char CHD_DVD_SHA1[] = "%s";' % hashlib.sha1(expect_dvd).hexdigest())
print('static const char CHD_CD_SHA1[] = "%s";' % hashlib.sha1(data).hexdigest())
