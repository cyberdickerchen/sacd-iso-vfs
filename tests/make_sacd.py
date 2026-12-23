#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Synthetic SACD images for tests: no disc and no music needed.

  make_sacd.py DIR          writes a small collection (used by hand; run_tests.py builds its own)

The audio is made up from a seed, so the original of every track can be computed again:
track_dsd(seed, area, track, frames, channels). Images can have a stereo and a multichannel area, as
plain DSD (3 frames in 14 or in 16 sectors) or DST, with frames stored or really compressed (dst_encode()
is a small DST encoder), sectors of 2048, 2054 or 2064 bytes, and texts in several languages. As on a
real disc there are three copies of the main table of contents, and two of each area's.
"""
import os
import random
import struct
import sys

SECTOR = 2048
FRAME = 4704                # bytes per channel and frame; 75 frames a second
MASTER_TOC = 510            # copies at 520 and 530
STEREO_TOC = 544


def track_dsd(seed, area, track, frames, channels, smooth=False):
    """The DSD data of a track: bytes interleaved by channel, most significant bit first. smooth: a
    pattern with a few random changes, which DST can compress (random data can't be)."""
    r = random.Random(f'{seed}/{area}/{track}')
    n = frames * FRAME * channels
    if not smooth:
        return r.randbytes(n)
    b = bytearray(b'\x69' * n)
    for _ in range(n // 6):
        b[r.randrange(n)] ^= 1 << r.randrange(8)
    return bytes(b)


# ---------------------------------------------------------------------------------------- DST encoder

class Bits:
    def __init__(self):
        self.v, self.n = 0, 0

    def put(self, value, bits):
        self.v = self.v << bits | (value & ((1 << bits) - 1))
        self.n += bits

    def bytes(self):
        pad = -self.n % 8
        return (self.v << pad).to_bytes((self.n + pad) // 8, 'big')


PRED_FILTER = ((-8,), (-16, 8), (-9, -5, 6))
PRED_PROB = ((-8,), (-16, 8), (-24, 24, -8))


def _put_table(out, coeff, length_bits, coeff_bits, signed, method):
    """A filter or probability table, plain (method None) or predicted and Rice coded."""
    offset = 0 if signed else 1
    out.put(len(coeff) - 1, length_bits)
    if not signed and len(coeff) == 1:
        return
    out.put(method is not None, 1)
    if method is None:
        for c in coeff:
            out.put(c - offset, coeff_bits)
        return
    out.put(method, 2)
    for c in coeff[:method + 1]:
        out.put(c - offset, coeff_bits)
    pred, k = (PRED_FILTER if signed else PRED_PROB)[method], 2
    out.put(k, 3)
    for j in range(method + 1, len(coeff)):
        x = sum(p * coeff[j - i - 1] for i, p in enumerate(pred))
        v = coeff[j] + ((x + 4) // 8 if x >= 0 else -((-x + 3) // 8))
        out.put(1, (abs(v) >> k) + 1)
        out.put(abs(v), k)
        if v:
            out.put(v < 0, 1)


def dst_encode(dsd, channels, coeff=(-3, 5, -12, 7, 14, -6, 3, 190, -9), probs=(90, 45, 30, 20, 12), method=None,
               per_channel=False, half=False, flat=False):
    """One DST frame. Not a good encoder, but a correct one: the decoder must give back dsd. The filter
    expects each bit to be like the one 8 bits earlier, which suits track_dsd(smooth=True). flat:
    the first of several probability tables has only one entry. That one isn't written, it always means 128,
    so what uses it isn't compressed at all."""
    out = Bits()
    out.put(1, 1)                           # compressed
    out.put(0b111, 3)                       # one segment, the same for filters and probabilities
    out.put(1, 1)                           # probability tables mapped like the filters
    tables = 1
    if per_channel and channels > 1:        # every channel has a table of its own
        out.put(0, 1)
        for ch in range(1, channels):
            out.put(ch, ch.bit_length())
        tables = channels
    else:
        out.put(1, 1)
    out.put((1 << channels) - 1 if half else 0, channels)
    filters = [tuple(c + t for c in coeff) for t in range(tables)]
    for f in filters:
        _put_table(out, f, 7, 9, True, method)
    prob = [tuple(max(1, p - t) for p in probs) if t or not flat or tables == 1 else (128,) for t in range(tables)]
    for p in prob:
        _put_table(out, p, 6, 7, False, method)
    out.put(0, 1)
    # predictions for every history of len(coeff) bits; the newest bit is bit 0
    taps = len(coeff)
    look = []
    for t in range(tables):
        f, row = filters[t], []
        for h in range(1 << taps):
            s = sum(c if h >> i & 1 else -c for i, c in enumerate(f))
            row.append((1 if s < 0 else 0, prob[t][min(abs(s) >> 3, len(prob[t]) - 1)]))
        look.append(row)
    # arithmetic coder: interval [low, low + a); e = 1 takes its lower part
    low, a, n, mask = 0, 4095, 12, (1 << taps) - 1
    rev = int(f'{filters[0][0] & 127:07b}'[::-1], 2) + 1

    def code(e, p):
        nonlocal low, a, n
        q = ((a >> 8) | (a >> 7 & 1)) * p
        if e:
            a -= q
        else:
            low += a - q
            a = q
        if a < 2048:
            s = 12 - a.bit_length()
            a <<= s
            low <<= s
            n += s
    code(1, rev)
    hist = [int.from_bytes(b'\xaa' * 16, 'little') & mask] * channels
    chunks, done = [], 0                    # finished high parts of low (kept short: it grows with every bit)
    for i in range(FRAME):
        for bit in range(7, -1, -1):
            for ch in range(channels):
                v = dsd[i * channels + ch] >> bit & 1
                neg, p = look[ch if tables > 1 else 0][hist[ch]]
                code(v ^ neg, 128 if half and i * 8 + 7 - bit < taps else p)
                hist[ch] = (hist[ch] << 1 | v) & mask
        if n - done > 2048:
            keep = 64
            chunks.append((low >> keep, n - done - keep))
            low &= (1 << keep) - 1
            done = n - keep
    chunks.append((low + a - 1 & ~1023 if low + a - 1 & ~1023 >= low else low, n - done))
    total = 0
    for v, bits in chunks:                  # an addition may have carried into the part before
        total = (total << bits) + v
    out.v = out.v << n | total
    out.n += n
    return out.bytes()


# --------------------------------------------------------------------------------------------- sectors

def time_code(frame):
    return bytes((frame // 4500, frame // 75 % 60, frame % 75))


def dsd_sectors(dsd, per_16=False):
    """Plain DSD, 3 frames in 14 sectors (or in 16)."""
    head, size = (284, 1764) if per_16 else (32, 2016)
    return b''.join(bytes(head) + dsd[i:i + size].ljust(size, b'\0') for i in range(0, len(dsd), size))


def dst_sectors(frames, first=0):
    """DST frames packed one behind the other. Returns the sectors and, per frame, its first sector."""
    out, starts, spans = [], [], [0] * len(frames)
    i = pos = 0
    while i < len(frames):                          # one sector
        packets, infos, data, room = [], [], b'', SECTOR - 1
        while i < len(frames) and len(packets) < 7:
            start = pos == 0
            space = room - 2 - (4 if start else 0)
            if space < 1:
                break
            part = frames[i][pos:pos + min(space, 2047)]
            if start:
                starts.append(len(out))
                infos.append(i)
            packets.append(struct.pack('>H', start << 15 | 2 << 11 | len(part)))
            data += part
            room = space - len(part)
            pos += len(part)
            spans[i] += 1
            if pos == len(frames[i]):
                i, pos = i + 1, 0
        out.append([packets, infos, data])
    sectors = b''.join(
        (bytes((1 | len(infos) << 2 | len(packets) << 5,)) + b''.join(packets) +
         b''.join(time_code(first + k) + bytes((min(spans[k], 31) << 2,)) for k in infos) + data).ljust(SECTOR, b'\0')
        for packets, infos, data in out)
    return sectors, starts


# -------------------------------------------------------------------------------------------------- TOC

def master_toc(stereo=(0, 0, 0), multichannel=(0, 0, 0), title=b'Album', artist=b'Artist', disc_title=None, disc_artist=None,
               number=1, count=1, charset=2, languages=1, year=2003, month=5, day=6, publisher=None, copyright=None):
    """stereo, multichannel: first sector, number of sectors and first sector of the second copy"""
    s = b'SACDMTOC\x01\x14'.ljust(16, b'\0')
    s += struct.pack('>HH4x16s16s8x', count, number, b'CATALOG', b'')
    (sl, sn, s2), (ml, mn, m2) = stereo, multichannel
    s += struct.pack('>4I4xHH16s16sHBB4x', sl, s2, ml, m2, sn, mn, b'DISC', b'', year, month, day)
    s += bytes((languages,)).ljust(8, b'\0') + (b'en' + bytes((charset, 0))) * languages
    out = [s.ljust(SECTOR, b'\0')]
    for _ in range(8):
        t, pos = bytearray(b'SACDText'.ljust(SECTOR, b'\0')), 64
        for off, text in ((16, title), (18, artist), (20, publisher), (22, copyright), (32, disc_title), (34, disc_artist)):
            if text is not None:
                struct.pack_into('>H', t, off, pos)
                t[pos:pos + len(text) + 1] = text + b'\0'
                pos += len(text) + 1
        out.append(bytes(t[:SECTOR]))
    return b''.join(out) + b'SACD_Mantest'.ljust(SECTOR, b'\0')


def text_table(items):
    """items: per language, per track, a list of (type, text) or None"""
    t = bytearray(b'SACDTTxt'.ljust(4096, b'\0'))
    n = len(items[0])
    for c, tracks in enumerate(items):
        for i, texts in enumerate(tracks):
            if texts is None:
                continue
            struct.pack_into('>H', t, 8 + 2 * (c * n + i), len(t))
            t += bytes((len(texts), 0, 0, 0))
            for kind, text in texts:
                item = bytes((kind, 0x20)) + text + b'\0'
                t += item + bytes(-len(item) % 4)
    return bytes(t) + bytes(-len(t) % SECTOR)


def area_toc(multichannel, channels, frame_format, frames, first_sector, last_sector, items, charset=2,
             access=None, step=10, index=None, genre=(0, 0)):
    """frames: length of each track. Returns the sectors of the area TOC."""
    n, languages = len(frames), len(items) if items else 0
    h = bytearray((b'MULCHTOC' if multichannel else b'TWOCHTOC') + b'\x01\x14').ljust(SECTOR, b'\0')
    h[20], h[21], h[32], h[33], h[34] = 4, frame_format, channels, {2: 0, 5: 3, 6: 4}[channels] << 3, channels
    h[64:67], h[69] = time_code(sum(frames)), n
    struct.pack_into('>II', h, 72, first_sector, last_sector)
    h[80] = languages
    for c in range(languages):
        h[88 + 4 * c:92 + 4 * c] = b'en' + bytes((charset, 0))
    l1, l2, start = bytearray(b'SACDTRL1'.ljust(SECTOR, b'\0')), bytearray(b'SACDTRL2'.ljust(SECTOR, b'\0')), 0
    for i, f in enumerate(frames):
        struct.pack_into('>I', l1, 8 + 4 * i, first_sector)
        l2[8 + 4 * i:11 + 4 * i], l2[1028 + 4 * i:1031 + 4 * i] = time_code(start), time_code(f)
        start += f
    genres = bytes(1024) + struct.pack('>BxH', *genre) * 255 + bytes(4)
    tail, pos = [bytes(l1), bytes(l2), b'SACD_IGL'.ljust(SECTOR, b'\0'), genres], 5
    if access is not None:
        a = bytearray(b'SACD_ACC'.ljust(32 * SECTOR, b'\0'))
        struct.pack_into('>HB', a, 8, len(access), step)
        for i, (lsn, margin) in enumerate(access):
            a[16 + 5 * i:21 + 5 * i] = struct.pack('>H', margin) + lsn.to_bytes(3, 'big')
        struct.pack_into('>H', h, 132, pos)
        tail.append(bytes(a))
        pos += 32
    if items:
        t = text_table(items)
        struct.pack_into('>H', h, 128, pos)
        tail.append(t)
        pos += len(t) // SECTOR
    if index:
        struct.pack_into('>H', h, 130, pos)
        tail.append(index)
    return bytes(h) + b''.join(tail)


def access_list(starts, step=10, margins=True):
    """Entries for every step frames. The margin says how far the reader's estimate (the straight line
    between two entries) may lie behind a frame's real place; margins: so many sectors more than needed."""
    out = []
    for i in range(0, len(starts), step):
        a, b = starts[i], starts[i + step] if i + step < len(starts) else starts[-1]
        late = max(a + (k * (b - a)) // step - starts[i + k] for k in range(min(step, len(starts) - i)))
        out.append((a, max(late, 0) + margins if margins else 0))
    return out


# ------------------------------------------------------------------------------------------------ image

class Area:
    """One area: channels, tracks as [(texts, frames)], codec 'dsd14', 'dsd16', 'stored' or 'dst'.
    texts: a title, a list of (type, text), or a list of those per language in items. genre: table, index"""

    def __init__(self, tracks, channels=2, codec='dsd14', items=None, margins=True, lose=(), genre=(0, 0)):
        self.tracks, self.channels, self.codec, self.margins, self.genre = tracks, channels, codec, margins, genre
        self.frames = [f for _, f in tracks]
        self.items = items or [[[(1, t)] if isinstance(t, bytes) else t for t, _ in tracks]]
        self.lose = lose            # frames left out of the audio

    def dsd(self, seed, track):
        """The original audio of a track (from 1)"""
        return track_dsd(seed, self.channels, track, self.frames[track - 1], self.channels, self.codec == 'dst')

    def build(self, seed, toc_at, audio_at, charset):
        """(TOC sectors, audio sectors)"""
        dsd = b''.join(self.dsd(seed, t + 1) for t in range(len(self.tracks)))
        access, fmt = None, {'dsd14': 2, 'dsd16': 3}.get(self.codec, 0)
        if fmt:
            audio = dsd_sectors(dsd, fmt == 3)
        else:
            size, frames = FRAME * self.channels, []
            for i in range(0, len(dsd), size):
                k = i // size
                if self.codec == 'dst':
                    f = dst_encode(dsd[i:i + size], self.channels, method=(None, 0, 1, 2)[k % 4], per_channel=k % 3 == 1,
                                   half=k % 2 == 1, flat=k % 6 == 4)
                else:
                    f = b'\0' + dsd[i:i + size]
                frames.append(f if k not in self.lose else b'\xff' * 100)
            audio, starts = dst_sectors(frames)
            access = [(audio_at + s, m) for s, m in access_list(starts, margins=self.margins)]
        toc = area_toc(self.channels > 2, self.channels, fmt, self.frames, audio_at,
                       audio_at + len(audio) // SECTOR - 1, self.items, charset, access, genre=self.genre)
        return toc, audio


def write_image(path, stereo=None, multichannel=None, seed=1, sector=2048, charset=2, **master):
    """Writes an image and returns its sectors as a list of [first sector, bytes] parts: the three copies of
    the main table of contents; per area its table of contents, the second copy, and last the audio."""
    parts, places, at = [], [], STEREO_TOC
    for a in (stereo, multichannel):
        if a is None:
            places.append((0, 0, 0))
            continue
        size = len(area_toc(a.channels > 2, a.channels, 2, a.frames, 0, 0, a.items)) // SECTOR
        size += 0 if a.codec.startswith('dsd') else 32
        toc, audio = a.build(seed, at, at + size, charset)
        assert len(toc) == size * SECTOR
        second = at + size + len(audio) // SECTOR
        parts += [[at, toc], [second, toc], [at + size, audio]]
        places.append((at, size, second))
        at = second + size
    m = master_toc(*places, charset=charset, **master)
    parts[:0] = [[MASTER_TOC + 10 * i, m] for i in range(3)]
    save(path, parts, sector)
    return parts


def save(path, parts, sector=2048):
    head = {2048: 0, 2054: 6, 2064: 12}[sector]
    with open(path, 'wb') as f:
        for at, data in parts:
            f.seek(at * sector)
            if sector == SECTOR:
                f.write(data)
            else:
                for i in range(0, len(data), SECTOR):
                    f.write((bytes(head) + data[i:i + SECTOR]).ljust(sector, b'\0'))


def main():
    if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
        print(__doc__)
        return 2
    d = sys.argv[1]
    for name, kw in (
            ('Plain DSD', dict(stereo=Area([(b'One', 200), (b'Two', 90)]))),
            ('DST', dict(stereo=Area([(b'One', 20)], codec='dst'), multichannel=Area([(b'One', 20)], 6, 'dst'))),
            ('Hybrid', dict(stereo=Area([(b'One', 150)], codec='dsd16'), multichannel=Area([(b'One', 150)], 5, 'stored')))):
        os.makedirs(os.path.join(d, name), exist_ok=True)
        write_image(os.path.join(d, name, 'Disc 1.iso'), title=name.encode(), **kw)
        print(os.path.join(d, name, 'Disc 1.iso'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
