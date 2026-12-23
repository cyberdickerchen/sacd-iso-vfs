#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Is every track the mount shows for one ISO bit-identical to sacd_extract's decode of the disc?

  verify_disc.py ISO MOUNTED_ALBUM_DIR --tmp DIR [--keep]

ISO                the image in the source folder
MOUNTED_ALBUM_DIR  the folder of the same name in the mount (<album>/Stereo/[Disc N/]..., so for
                   ".../Album/Disc 1.iso" it is ".../Album"); for several ISOs in one folder this
                   needs the names Disc 1.iso, Disc 2.iso, ...
--tmp DIR          room for the extracted disc (deleted afterwards unless --keep)

Both areas are extracted with `sacd_extract -2|-m -c -s`, tracks are paired by area and number and
compared block by block. A track passes when the audio is identical up to the extracted file's sample
count and anything declared beyond that is DSD silence. On the last track of an area the mount may
have one more frame than sacd_extract, which omits the area's final frame. Bytes past a file's own
sample count are block padding and are ignored. Exit 0 only if every track passes and the lists match.
"""
import os
import re
import shutil
import struct
import subprocess
import sys

SACD_EXTRACT = shutil.which('sacd_extract') or 'sacd_extract'
HDR = 92
BLK = 4096


def hdr(path):
    """(channels, data bytes, samples per channel)"""
    with open(path, 'rb') as f:
        h = f.read(HDR)
    if h[:4] != b'DSD ' or h[28:32] != b'fmt ' or h[80:84] != b'data':
        raise ValueError(f'not a plain DSF: {path}')
    ch = struct.unpack('<I', h[52:56])[0]
    samples = struct.unpack('<Q', h[64:72])[0]
    size = struct.unpack('<Q', h[84:92])[0] - 12
    return ch, size, samples


SILENCE = (0x69, 0x96)  # DSD idle pattern, either bit order


def compare(vfs, rip, last_track=False):
    """Return (ok, message). Per channel, by byte position p:
      p < rip samples/8           must be identical (the audio)
      rip .. vfs samples/8        vfs must be DSD silence (the vfs may add
                                  frames the TOC claims but the rip ends before)
      p >= vfs samples/8          ignored: padding of the last 4096-byte block,
                                  which DSF players skip by the sample count"""
    chv, sv, nv = hdr(vfs)
    chr_, sr, nr = hdr(rip)
    if chv != chr_:
        return False, f'channels vfs={chv} rip={chr_}'
    ra, va = nr // 8, nv // 8            # audio bytes per channel
    if va < ra:
        return False, f'vfs shorter: {nv} samples, rip {nr}'
    g = chv * BLK
    fast = ra // BLK                     # groups entirely inside the rip's audio
    vgroups = -(-va // BLK)              # groups holding any vfs audio
    bad, first, sil_bad = 0, None, 0
    step = 256
    with open(vfs, 'rb', buffering=0) as fv, open(rip, 'rb', buffering=0) as fr:
        fv.seek(HDR)
        fr.seek(HDR)
        i = 0
        while i < fast:
            k = min(step, fast - i)
            a, b = fv.read(k * g), fr.read(k * g)
            if len(a) != k * g or len(b) != k * g:
                return False, f'short read at group {i}'
            if a != b:
                for j in range(k):
                    if a[j*g:(j+1)*g] != b[j*g:(j+1)*g]:
                        bad += 1
                        if first is None:
                            first = i + j
            i += k
        # the remaining groups, byte by byte
        a = fv.read((vgroups - fast) * g)
        b = fr.read((vgroups - fast) * g)
        for gi in range(vgroups - fast):
            gbad = False
            for c in range(chv):
                for o in range(BLK):
                    pos = (fast + gi) * BLK + o
                    if pos >= va:
                        break
                    idx = gi * g + c * BLK + o
                    x = a[idx]
                    if pos < ra:
                        if idx >= len(b) or x != b[idx]:
                            gbad = True
                    elif x not in SILENCE:
                        sil_bad += 1
            if gbad:
                bad += 1
                if first is None:
                    first = fast + gi
    rgroups = max(1, -(-ra // BLK))
    if bad:
        return False, f'{bad} of {rgroups} groups differ, first at {first} ({100*first/rgroups:.1f}%)'
    if sil_bad:
        # sacd_extract omits the final frame of an area's last track (the vfs
        # serves it as the disc's table of contents says). Accept exactly that.
        if last_track and va - ra <= 4704:
            return True, (f'{max(1, -(-ra // BLK))} groups identical, vfs +1 final '
                          f'frame of the area (sacd_extract omits it)')
        return False, f'audio identical, but {sil_bad} non-silent bytes after the rip ends'
    msg = f'{rgroups} groups identical'
    if va > ra:
        msg += f', vfs +{(va-ra)/4704:.2f} frames of silence'
    return True, msg


def raw2064(iso):
    """True if the image uses 2064-byte raw sectors (12-byte header + 2048
    data + 4 EDC), which sacd-iso-vfs reads but sacd_extract does not."""
    if os.path.getsize(iso) % 2064:
        return False
    with open(iso, 'rb') as f:
        f.seek(510 * 2064 + 12)
        return f.read(8) == b'SACDMTOC'


def to2048(src, dst):
    with open(src, 'rb') as f, open(dst, 'wb') as o:
        while chunk := f.read(2064 * 512):
            o.write(b''.join(chunk[i + 12:i + 2060] for i in range(0, len(chunk), 2064)))


def tracks(folder):
    """{(area, number): path} for the DSF files below folder."""
    out = {}
    for root, _, files in os.walk(folder):
        for fn in files:
            m = re.match(r'(\d+)', fn)
            if fn.lower().endswith('.dsf') and m:
                # area from the channel count: folder names differ
                # (vfs "Stereo"/"Multi-channel", sacd_extract "2ch"/"6ch"/"5ch")
                path = os.path.join(root, fn)
                area = 'mch' if hdr(path)[0] > 2 else 'stereo'
                key = (area, int(m.group(1)))
                if key in out:
                    raise ValueError(f'duplicate track {key} in {folder}')
                out[key] = path
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    keep = '--keep' in sys.argv
    tmp_root = None
    if '--tmp' in sys.argv:
        tmp_root = sys.argv[sys.argv.index('--tmp') + 1]
        args.remove(tmp_root)
    if len(args) != 2 or not tmp_root or not shutil.which('sacd_extract'):
        print(__doc__)
        return 2
    iso, vdir = args
    if not os.path.isfile(iso) or not os.path.isdir(vdir):
        print('ISO or vfs folder missing')
        return 2

    os.makedirs(tmp_root, exist_ok=True)
    # name + hash of the full path: many albums have a "Disc 1.iso", and
    # several verifications may run in parallel
    import hashlib
    tag = hashlib.md5(os.path.abspath(iso).encode()).hexdigest()[:8]
    work = os.path.join(tmp_root, re.sub(r'[^\w.-]+', '_', os.path.basename(iso))[:70] + '-' + tag)
    if os.path.exists(work):
        shutil.rmtree(work)
    os.makedirs(work)
    try:
        ref_iso = iso
        if raw2064(iso):
            ref_iso = os.path.join(work, 'ref-2048.iso')
            print('2064-byte sector image: converting a 2048-byte copy for sacd_extract')
            to2048(iso, ref_iso)
        # One area per run: given -2 and -m together, sacd_extract does only one.
        for area_flag in ('-2', '-m'):
            r = subprocess.run([SACD_EXTRACT, area_flag, '-c', '-s', '-i', ref_iso, '-y', work],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if r.returncode != 0:
                print(r.stdout[-2000:])
                print(f'FAIL sacd_extract {area_flag} exit {r.returncode}')
                return 1
        rip = tracks(work)
        disc = os.path.splitext(os.path.basename(iso))[0]
        vfs = {}
        for area in ('Stereo', 'Multi-channel'):
            for d in (os.path.join(vdir, area, disc), os.path.join(vdir, area)):
                if os.path.isdir(d) and any(f.endswith('.dsf') for f in os.listdir(d)):
                    for fn in os.listdir(d):
                        m = re.match(r'(\d+)', fn)
                        if fn.lower().endswith('.dsf') and m:
                            p = os.path.join(d, fn)
                            vfs[('mch' if hdr(p)[0] > 2 else 'stereo', int(m.group(1)))] = p
                    break
        ok = True
        if set(rip) != set(vfs):
            ok = False
            print(f'track lists differ: only rip {sorted(set(rip) - set(vfs))}, '
                  f'only vfs {sorted(set(vfs) - set(rip))}')
        last = {}
        for area, num in rip:
            last[area] = max(last.get(area, 0), num)
        for key in sorted(set(rip) & set(vfs)):
            good, msg = compare(vfs[key], rip[key], key[1] == last[key[0]])
            if not good:
                # keep the evidence: the rip and a copy of what the vfs served
                ev = os.path.join(tmp_root, 'failed', os.path.basename(work), f'{key[0]}-{key[1]:02d}')
                os.makedirs(ev, exist_ok=True)
                shutil.copy(rip[key], os.path.join(ev, 'rip.dsf'))
                shutil.copy(vfs[key], os.path.join(ev, 'vfs.dsf'))
                print(f'     evidence kept in {ev}')
            ok &= good
            print(f"{'ok  ' if good else 'FAIL'} {key[0]:6s} {key[1]:02d} {msg}  {os.path.basename(vfs[key])}")
            sys.stdout.flush()
        print(f"{'PASS' if ok else 'FAIL'} {os.path.basename(iso)} ({len(rip)} tracks)")
        return 0 if ok else 1
    finally:
        if not keep:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
