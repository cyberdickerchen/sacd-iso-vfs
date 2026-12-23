#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests with synthetic discs (make_sacd.py): no SACD, no root and no installation needed.

  run_tests.py [--bin ./sacd-iso-vfs] [--tmp DIR] [--fuzz SECONDS]

Builds images, mounts them with the program, and checks: the audio of every track against its original,
bit by bit; random reads against whole ones; tags and tags.txt; the three folder layouts; links (also into
the mount itself), pipes and odd names; damaged and malformed images; a failing and a slow disk (io_shim.c,
needs a C compiler); a source that is away or hangs; shares mounted inside a source (needs `unshare`); files
that change. --fuzz adds images with random damage. Exit status 0 if everything passes. Needs fusermount3
and about 100 MB in DIR.
"""
import argparse
import contextlib
import errno
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_sacd import *             # noqa: E402,F403

BLOCK = 4096
REVERSED = bytes(int(f'{i:08b}'[::-1], 2) for i in range(256))
AREAS = ('Stereo', 'Multi-channel')
passed = failed = 0


def check(what, ok, more=''):
    global passed, failed
    if ok:
        passed += 1
    else:
        failed += 1
    if not ok or VERBOSE:
        print(('ok    ' if ok else 'FAIL  ') + what + (f' ({more})' if more and not ok else ''), flush=True)
    return ok


def section(name):
    print(f'-- {name}', flush=True)


def connection(mnt):
    """The number of the FUSE connection at mnt, or None"""
    for line in open('/proc/self/mountinfo'):
        f = line.split(' ')
        if f[4] == mnt:
            return f[2].split(':')[1]


def abort(conn):
    """Ends a FUSE connection, and with it every request that waits for it"""
    if conn:
        with contextlib.suppress(OSError), open(f'/sys/fs/fuse/connections/{conn}/abort', 'w') as a:
            a.write('1')


def copied(conn):
    """Is it mounted anywhere else? A new mount namespace (test_shares() of another run) has copies of all mounts,
    and the program goes on until the last one is gone."""
    for p in os.listdir('/proc'):
        with contextlib.suppress(OSError, ValueError):
            if int(p) and f' 0:{conn} ' in open(f'/proc/{p}/mountinfo').read():
                return True
    return False


@contextlib.contextmanager
def mounted(src, *options, env=None, kill=False, prefix=()):
    """Mounts src with the program under test; gives the mount point, the process and its log. kill: it can't
    end by itself. prefix: a command that starts it"""
    mnt = tempfile.mkdtemp(prefix='mnt-', dir=TMP)
    log = open(os.path.join(TMP, os.path.basename(mnt) + '.log'), 'w+')
    p = subprocess.Popen([*prefix, BIN, *options, src, mnt], stdout=log, stderr=log, env={**os.environ, **(env or {})})
    for _ in range(300):
        if any(f' {mnt} ' in line for line in open('/proc/self/mountinfo')) or p.poll() is not None:
            break
        time.sleep(0.02)
    try:
        yield mnt, p, log
    finally:
        died, conn = p.poll(), connection(mnt)
        if kill:                # (a request that hangs in the kernel survives even that, but not the abort)
            p.kill()
            abort(conn)
        subprocess.run(['fusermount3', '-uz' if died is not None or kill else '-u', mnt], stderr=subprocess.DEVNULL)
        try:
            if not until(3, lambda: p.poll() is not None) and conn and copied(conn):
                abort(conn)
            end = p.wait(20)
        except subprocess.TimeoutExpired:
            p.kill()
            end = 'no end'
        log.seek(0)
        text = log.read()
        check('the program ends cleanly', died is None and (end == 0 or kill) and 'Sanitizer' not in text and 'runtime error' not in text,
              f'{died} {end} {text[-1500:]}')
        log.close()
        os.rmdir(mnt)


def error(f, *a):
    """The errno name of a failing call, or None"""
    try:
        f(*a)
    except OSError as e:
        return errno.errorcode[e.errno]
    return None


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def read_to_error(path, start=0):
    """What can be read from start, and the errno name of the error it ends with"""
    out = []
    with open(path, 'rb', buffering=0) as f:
        f.seek(start)
        try:
            while b := f.read(65536):
                out.append(b)
        except OSError as e:
            return b''.join(out), errno.errorcode[e.errno]
    return b''.join(out), None


def until(seconds, f):
    """Waits for f() to be true"""
    end = time.time() + seconds
    while not f() and time.time() < end:
        time.sleep(.2)
    return f()


def within(seconds, f, *a):
    """error(f, *a), but 'HANGS' if that takes longer (the thread stays until the program is killed)"""
    r = ['HANGS']
    t = threading.Thread(target=lambda: r.__setitem__(0, error(f, *a)), daemon=True)
    t.start()
    t.join(seconds)
    return r[0]


def tree(top):
    """All files, and the folders that are empty (with a / at the end) or can't be listed (with a !)"""
    out = []
    for d, dirs, files in os.walk(top, onerror=lambda e: out.append(os.path.relpath(e.filename, top) + '!')):
        rel = os.path.relpath(d, top)
        out += [os.path.normpath(os.path.join(rel, x)) for x in files]
        if not dirs and not files and rel != '.':
            out.append(rel + '/')
    return sorted(out)


def parse_dsf(b):
    """(channels, audio as in track_dsd(), tag) of a DSF file; checks everything in its header."""
    size, meta = struct.unpack('<QQ', b[12:28])
    fmt = struct.unpack('<QIIIIIIQII', b[32:80])
    channels, samples = fmt[4], fmt[7]
    data = struct.unpack('<Q', b[84:92])[0] - 12
    n = samples // 8
    ok = (b[:4] == b'DSD ' and struct.unpack('<Q', b[4:12])[0] == 28 and size == len(b) and meta == 92 + data and
          b[28:32] == b'fmt ' and fmt[:3] == (52, 1, 0) and fmt[3] == {2: 2, 5: 6, 6: 7}[channels] and
          fmt[5:7] == (2822400, 1) and fmt[8:] == (BLOCK, 0) and b[80:84] == b'data' and
          data == -(-n // BLOCK) * BLOCK * channels and b[meta:meta + 3] == b'ID3')
    out = bytearray(n * channels)
    for ch in range(channels):
        x = b''.join(b[92 + (g * channels + ch) * BLOCK:92 + (g * channels + ch + 1) * BLOCK]
                     for g in range(data // BLOCK // channels))
        out[ch::channels] = x[:n]
        ok = ok and not x[n:].strip(b'\0')
    return ok, channels, bytes(out).translate(REVERSED), b[meta:]


def tags(b):
    """Text frames of the ID3v2.4 tag b; TXXX as 'TXXX:name'"""
    assert b[:4] == b'ID3\x04'

    def size(x):
        return x[0] << 21 | x[1] << 14 | x[2] << 7 | x[3]
    out, pos = {}, 10
    assert size(b[6:10]) + 10 == len(b)
    while pos + 10 <= len(b) and b[pos]:
        n = size(b[pos + 4:pos + 8])
        key, text = b[pos:pos + 4].decode(), b[pos + 11:pos + 10 + n].decode()
        if key == 'TXXX':
            name, text = text.split('\0')[:2]
            key += ':' + name
        assert key not in out
        out[key] = text
        pos += 10 + n
    return out


def track_tags(path):
    return tags(parse_dsf(read(path))[3])


def silent(audio, frame, channels):
    return audio[frame * FRAME * channels:(frame + 1) * FRAME * channels] == b'\x69' * (FRAME * channels)


# --------------------------------------------------------------------------------------------- audio

def test_audio(src):
    section('audio: every codec, area and sector size')
    discs = {
        'dsd14': dict(stereo=Area([(b'One', 200), (b'Two', 131), (b'Three', 128)])),
        'dsd16': dict(stereo=Area([(b'One', 140), (b'Two', 1)], codec='dsd16')),
        'dst': dict(stereo=Area([(b'One', 16), (b'Two', 9)], codec='dst'),
                    multichannel=Area([(b'One', 9), (b'Two', 4)], 6, 'dst')),
        'stored': dict(stereo=Area([(b'One', 260)], codec='stored'), multichannel=Area([(b'One', 140), (b'Two', 20)], 6, 'stored')),
        '5.0, 2064': dict(multichannel=Area([(b'One', 20), (b'Two', 135)], 5, 'stored'), sector=2064),
        'dst, 2054': dict(stereo=Area([(b'One', 12)], codec='dst'), sector=2054),
        'access list off': dict(stereo=Area([(b'One', 150)], codec='stored', margins=False)),
    }
    for i, (name, kw) in enumerate(discs.items()):
        os.makedirs(f'{src}/{name}')
        write_image(f'{src}/{name}/Disc 1.iso', seed=i, **kw)
    with mounted(src) as (mnt, _, _):
        r = random.Random(1)
        for i, (name, kw) in enumerate(discs.items()):
            for folder, a in zip(AREAS, (kw.get('stereo'), kw.get('multichannel'))):
                d = f'{mnt}/{name}/{folder}'
                if a is None:
                    check(f'{name}: no {folder}', error(os.listdir, d) == 'ENOENT')
                    continue
                check(f'{name} {folder}: tracks', sorted(os.listdir(d)) == [f'{t + 1:02d}. {x[0].decode()}.dsf' for t, x in enumerate(a.tracks)])
                for t, f in enumerate(sorted(os.listdir(d))):
                    path = f'{d}/{f}'
                    b = read(path)
                    ok, channels, audio, _ = parse_dsf(b)
                    check(f'{name} {folder} {f}: header, size, padding', ok and os.path.getsize(path) == len(b) and channels == a.channels)
                    check(f'{name} {folder} {f}: audio is the original', audio == a.dsd(i, t + 1))
                    fd, wrong = os.open(path, os.O_RDONLY), []
                    end = struct.unpack('<Q', b[20:28])[0]
                    for k in range(150):        # anywhere, around the last block, across the start of the tag
                        off = r.choice((r.randrange(len(b)), max(0, end - r.randrange(1, 3 * BLOCK * channels)), end // BLOCK * BLOCK))
                        n = r.choice((1, 100, BLOCK, 65536, 200000))
                        if os.pread(fd, n, off) != b[off:off + n]:
                            wrong.append((off, n))
                    check(f'{name} {folder} {f}: random reads', not wrong, f'{len(wrong)} wrong, first {wrong[:3]}')
                    os.close(fd)


# ---------------------------------------------------------------------------------------------- tags

def test_tags(src):
    section('tags from the disc, tags.txt')
    texts = [(1, b'Aria (\xdcber)'), (2, b'Some Singer'), (3, b'Words'), (4, b'Composer Name'), (5, b'Arr'), (6, b'A message'), (7, b'')]
    items = [[texts, [(1, b'Second')], [(2, b'x' * k) for k in (3,)] + [(4, b'abcd')]],       # a language with other numbers of items
             [[(1, b'Deuxieme langue')], [(k, b'y' * k) for k in range(1, 8)], None]]
    os.makedirs(f'{src}/A')
    write_image(f'{src}/A/a.iso', Area([(None, 3)] * 3, items=items), title=b'Alb\xfcm', artist=b'Album Artist',
                languages=2, disc_artist=b'Disc Artist', publisher=b'Label', copyright=b'(c)')
    os.makedirs(f'{src}/J')
    write_image(f'{src}/J/a.iso', Area([([(1, '春の海'.encode('shift_jis')), (2, b'ABC'), (4, '宮城'.encode('shift_jis'))], 3)]),
                title='日本'.encode('shift_jis'), charset=3)
    os.makedirs(f'{src}/Set')
    for i in (1, 2):
        write_image(f'{src}/Set/Disc {i}.iso', Area([(b'T1', 3), (b'T2', 3)]), title=b'Disc title %d' % i)
    with open(f'{src}/Set/tags.txt', 'wb') as f:
        f.write('﻿# a comment\nALBUM = Mahler: Symphony No. 2\nartist = Bernstein\nyear = 1963\n'
                'track 1 title = first of every disc\nbogus = 1\ntitle = nope\ntrack x title = 3\nno equals sign\n'
                '[DISC 2]\nTrack 1 Title = first of disc 2\ntrack 2 artist = Tourel / Bernstein\nartist = Bernstein 2\n'
                '[foo]\ncomposer = ignored\n[disc 1]\ngenre = Symphonik\n'.encode())
    os.makedirs(f'{src}/Ansi')
    write_image(f'{src}/Ansi/a.iso', Area([(b'T1', 3)]))
    os.makedirs(f'{src}/Many')
    write_image(f'{src}/Many/a.iso', Area([(b'T1', 3)]))
    with open(f'{src}/Many/tags.txt', 'w') as f:
        f.write('nonsense\n' * 200 + 'album = Last\n')
    os.utime(f'{src}/Many/a.iso', ns=(10**18, 10**18 + 5))
    os.utime(f'{src}/Many/tags.txt', ns=(10**18, 10**18 + 7))
    for name, titles in (('Shared', ('Passion BWV 244, CD 1', 'Passion BWV 244, CD 2')), ('Shared2', ('Passion, CD 1', 'Passion, CD 2')),
                         ('Unlike', ('Passion, CD 1', 'Oratorio, CD 2')), ('Same', ('Passion, CD 1', 'Passion, CD 1'))):
        os.makedirs(f'{src}/{name}')
        for i in (1, 2):
            write_image(f'{src}/{name}/Disc {i}.iso', Area([(b'T1', 3)]), title=titles[i - 1].encode())
    with open(f'{src}/Shared2/tags.txt', 'w') as f:
        f.write('album = Mine\n')
    with open(f'{src}/Ansi/tags.txt', 'wb') as f:
        f.write('album = Händel “q”\n'.encode('cp1252') + b'composer = ' + b'A' * 600 + b'\nconductor = ' + b'B' * 2000 + b'\ndisc = 3/9')
    os.makedirs(f'{src}/Empty')
    write_image(f'{src}/Empty/a.iso', Area([(b'T1', 3)], genre=(1, 1)), number=0, count=0, year=0)
    os.makedirs(f'{src}/Part')
    write_image(f'{src}/Part/a.iso', Area([(b'T1', 3)], genre=(1, 14)), number=2, count=0, month=0)
    with mounted(src) as (mnt, _, log):
        t = track_tags(f'{mnt}/Empty/Stereo/01. T1.dsf')
        check('nothing where the disc has nothing', not {'TPOS', 'TDRC', 'TCON'} & set(t), t)
        t = track_tags(f'{mnt}/Part/Stereo/01. T1.dsf')
        check('what it has', (t['TPOS'], t['TDRC'], t['TCON']) == ('2', '2003', 'Jazz'), t)
        t = [track_tags(f'{mnt}/A/Stereo/{f}') for f in sorted(os.listdir(f'{mnt}/A/Stereo'))]
        check('every text of a track', [t[0].get(k) for k in ('TIT2', 'TPE1', 'TXXX:Performer', 'TEXT', 'TCOM', 'TXXX:Arranger', 'TXXX:Comment')] ==
              ['Aria (Über)', 'Some Singer', 'Some Singer', 'Words', 'Composer Name', 'Arr', 'A message'], t[0])
        check('an empty text is none', 'TXXX:Extra Message' not in t[0])
        check('album texts', [t[0].get(k) for k in ('TALB', 'TPE2', 'TPUB', 'TCOP', 'TRCK', 'TPOS', 'TDRC')] ==
              ['Albüm', 'Album Artist', 'Label', '(c)', '1/3', '1/1', '2003-05-06'], t[0])
        check('disc artist when a track has none', t[1]['TPE1'] == 'Disc Artist' and t[1]['TIT2'] == 'Second' and 'TCOM' not in t[1], t[1])
        check('texts without a title', t[2]['TPE1'] == 'xxx' and t[2]['TCOM'] == 'abcd' and t[2]['TIT2'] == 'Albüm', t[2])
        j = track_tags(f'{mnt}/J/Stereo/01. 春の海.dsf')
        check('Shift-JIS', [j.get(k) for k in ('TIT2', 'TPE1', 'TCOM', 'TALB')] == ['春の海', 'ABC', '宮城', '日本'], j)
        s = {(d, n): track_tags(f'{mnt}/Set/Stereo/Disc {d}/0{n}. T{n}.dsf') for d in (1, 2) for n in (1, 2)}
        check('tags.txt: album-wide', all(x['TALB'] == 'Mahler: Symphony No. 2' and x['TDRC'] == '1963' for x in s.values()))
        check('tags.txt: disc number', [x['TPOS'] for x in s.values()] == ['1/2', '1/2', '2/2', '2/2'])
        check('tags.txt: disc < track', [x['TPE1'] for x in s.values()] == ['Bernstein', 'Bernstein', 'Bernstein 2', 'Tourel / Bernstein'], s)
        check('tags.txt: track of every disc, of one disc', [x['TIT2'] for x in s.values()] == ['first of every disc', 'T2', 'first of disc 2', 'T2'], s)
        check('tags.txt: sections', [x.get('TCON') for x in s.values()] == ['Symphonik', 'Symphonik', None, None] and not any('TCOM' in x for x in s.values()))
        a = track_tags(f'{mnt}/Ansi/Stereo/01. T1.dsf')
        check('tags.txt: Windows-1252, long values', a['TALB'] == 'Händel “q”' and 'TCOM' not in a and 'TPE3' not in a and a['TPOS'] == '3/9', a)
        log.seek(0)
        text = log.read()
        check('tags.txt: ignored lines are logged once', all(text.count(f'line {n} ignored') == 1 for n in (6, 7, 8, 9, 14, 15)), text)
        check('tags.txt: many bad lines', track_tags(f'{mnt}/Many/Stereo/01. T1.dsf')['TALB'] == 'Last')
        log.seek(0)
        said = [x for x in log.read().splitlines() if 'Many/tags.txt' in x and 'ignored' in x]
        check('tags.txt: ten of them are logged, then their number', len(said) == 11 and '190 more' in said[-1], said[-2:])
        times = []
        for later in (7, 3):            # tags.txt is newer than the ISO, then older
            os.utime(f'{src}/Many/tags.txt', ns=(10**18, 10**18 + later))
            time.sleep(10.5 if times else 0)        # (the kernel remembers it for 10 s)
            times.append([os.stat(f'{mnt}/Many/Stereo{x}').st_mtime_ns - 10**18 for x in ('', '/01. T1.dsf')])
        check('files are as new as the newer of ISO and tags.txt', times == [[7, 7], [5, 5]], times)
        s = {n: [track_tags(f'{mnt}/{n}/Stereo/Disc {i}/01. T1.dsf')['TALB'] for i in (1, 2)] for n in ('Shared', 'Shared2', 'Unlike', 'Same')}
        check('one title for discs that only differ in the disc', s == {'Shared': ['Passion BWV 244'] * 2, 'Shared2': ['Mine'] * 2,
              'Unlike': ['Passion, CD 1', 'Oratorio, CD 2'], 'Same': ['Passion, CD 1'] * 2}, s)
        # an edit is picked up at the next open; an open file keeps its tag
        p = f'{mnt}/Ansi/Stereo/01. T1.dsf'
        with open(p, 'rb') as f:
            f.read(200)
            time.sleep(0.05)
            with open(f'{src}/Ansi/tags.txt', 'w') as e:
                e.write('album = New\n')
            f.seek(0)
            old = tags(parse_dsf(f.read())[3])
        check('tags.txt: edited', old['TALB'] == 'Händel “q”' and track_tags(p)['TALB'] == 'New')


def test_tag_limit(src):
    section('the size limit of a tag')
    top, cc = os.path.dirname(os.path.dirname(os.path.abspath(__file__))), compiler()
    if not cc:
        return print('   skipped: no C compiler')
    r = subprocess.run([cc, '-D_GNU_SOURCE', *(f'-I{top}/{x}' for x in ('libs', 'libs/libsacdvfs/include', 'libs/libsacdvfs/src')), '-o', f'{src}/unit_tags',
                        f'{top}/tests/unit_tags.c', f'{top}/libs/libsacdvfs/src/sacd_tags.c'], capture_output=True, text=True)
    r = r if r.returncode else subprocess.run([f'{src}/unit_tags'], capture_output=True, text=True)
    check('a tag never exceeds it, and stays as it was if it would', r.returncode == 0, r.stdout + r.stderr)


# ------------------------------------------------------------------------------------ character sets

def test_charsets(src):
    section('character sets')
    texts = {1: ('ascii', 'Plain', 'Other'), 2: ('latin-1', 'Händel', 'Hüsker'), 3: ('cp932', '髙橋 春の海①', '髙橋 春の海②'), 4: ('cp949', '교향곡 제1번 똠', '피아노 협주곡 펲'),
             5: ('gbk', '贝多芬 朱镕', '莫扎特 朱镕'), 6: ('big5', '貝多芬', '莫札特'), 7: ('latin-1', 'Fauré', 'Farbé')}
    for code, (codec, *titles) in texts.items():
        for name, t in zip('ab', titles):       # two albums in one folder
            os.makedirs(f'{src}/s/{code}', exist_ok=True)
            write_image(f'{src}/s/{code}/{name}.iso', Area([(t.encode(codec), 2)]), title=t.encode(codec), charset=code)
    with mounted(f'{src}/s') as (mnt, _, _):
        for code, (codec, *titles) in texts.items():
            got = sorted(os.listdir(f'{mnt}/{code}'))
            check(f'{code} ({codec}): two albums, with their names', got == sorted(titles), got)
            got = [track_tags(f'{mnt}/{code}/{t}/Stereo/01. {t}.dsf').get('TALB') for t in titles if t in got]
            check(f'{code} ({codec}): tags', got == titles, got)
    so = io_shim()
    if not so:
        return print('   the rest skipped: no C compiler')
    # the artist decides, too, if there is only one disc in the set
    for name, artist in (('c', '조용필'), ('d', '이미자')):
        write_image(f'{src}/s/4/{name}.iso', Area([(b'T1', 2)]), title=b'Hits', artist=artist.encode('cp949'), charset=4)
    with open(f'{TMP}/rules', 'w') as f:
        f.write('iconv CP932 0\niconv CP949 0\niconv KSC_5601 0\n')
    with mounted(f'{src}/s', env={'LD_PRELOAD': f'{os.environ.get("LD_PRELOAD_FIRST", "")}:{so}'.lstrip(':'), 'IO_SHIM': f'{TMP}/rules'}) as (mnt, _, _):
        got = sorted(os.listdir(f'{mnt}/3'))
        check('without CP932: Shift-JIS', len(got) == 2 and all('春の海' in x for x in got), got)
        got = sorted(os.listdir(f'{mnt}/4'))
        check('without a character set, albums are not mixed up', got == ['Hits (c)', 'Hits (d)', 'a', 'b'] or got == ['a', 'b', 'c', 'd'], got)
        t = track_tags(f'{mnt}/4/a/Stereo/' + os.listdir(f'{mnt}/4/a/Stereo')[0])['TALB']
        check('and what is lost is marked', '\ufffd' in t and '1' in t, t)
    # that says nothing about a system that is only out of memory
    with open(f'{TMP}/rules', 'w') as f:
        f.write('nomem ISO-8859-1 0\n')
    with mounted(f'{src}/s', env={'LD_PRELOAD': f'{os.environ.get("LD_PRELOAD_FIRST", "")}:{so}'.lstrip(':'), 'IO_SHIM': f'{TMP}/rules'}) as (mnt, _, _):
        got = error(os.listdir, f'{mnt}/2')
        with open(f'{TMP}/rules', 'w'):
            pass
        check('out of memory: an error, and right as soon as there is some', got == 'EIO' and sorted(os.listdir(f'{mnt}/2')) == sorted(texts[2][1:]), got)


# -------------------------------------------------------------------------------------------- layout

def small(path, title, tracks=1, mch=False, **kw):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    write_image(path, Area([(b'T%d' % (i + 1), 2) for i in range(tracks)]),
                Area([(b'T%d' % (i + 1), 2) for i in range(tracks)], 6, 'stored') if mch else None, title=title, **kw)


def test_layout(src):
    section('folder layouts, covers')
    small(f'{src}/1/One/anything.iso', b'x', mch=True)
    small(f'{src}/1/Set/Disc 1.iso', b'Living Stereo', mch=True)
    small(f'{src}/1/Set/disc 2.iso', b'other - CD2')
    os.makedirs(f'{src}/1/Set/Scans')
    os.makedirs(f'{src}/1/Set/Stereo/hidden')
    for f in ('folder.jpg', 'notes.txt', 'Scans/p1.png', 'Scans/p1.txt'):
        open(f'{src}/1/Set/{f}', 'w').write(f)
    for i, n in ((1, 3), (2, 2), (3, 1)):
        os.makedirs(f'{src}/2', exist_ok=True)      # (the tracks tell which disc it is)
        write_image(f'{src}/2/dg-{i}.iso', Area([(b'D%d' % n, 2)]), title=b'Don Giovanni - ' + (b'Disc 3', b'CD2', b'Disc 1')[i - 1], number=n, count=3)
    small(f'{src}/3/rum.iso', b'Rumours')
    small(f'{src}/3/w1.iso', b'Wagner: Die Walkure', number=1, count=2)
    small(f'{src}/3/w2.iso', b'Wagner: Die Walkure', number=2, count=2)
    small(f'{src}/3/none.iso', None)
    small(f'{src}/3/st.iso', b'Stereo')
    small(f'{src}/3/dup.iso', b'Taken')
    os.makedirs(f'{src}/3/Taken')
    open(f'{src}/3/dvd.iso', 'wb').write(bytes(1200000))
    os.utime(f'{src}/3/dvd.iso', (1e9, 1e9))
    small(f'{src}/only5/a.iso', b'y')
    small(f'{src}/nut/x.iso', b'THE NUTCRACKER - DISC 1 OF 2', number=1, count=2)
    small(f'{src}/nut/y.iso', b'THE NUTCRACKER - DISC 2 OF 2', number=2, count=2)
    small(f'{src}/of/x.iso', b'The Best of 2')
    small(f'{src}/of/y.iso', b'The Best of 3')
    for file, track, artist, n, count in (
            ('gap/a', b'D3', b'x', 3, 3), ('gap/b', b'D1', b'x', 1, 3),                         # disc 2 of 3 isn't there
            ('mahler/bernstein-a', b'B2', b'Bernstein', 2, 2), ('mahler/bernstein-b', b'B1', b'Bernstein', 1, 2),
            ('mahler/fischer-1', b'F1', b'Fischer', 1, 2), ('mahler/fischer-2', b'F2', b'Fischer', 2, 2),
            ('artists/a', b'D2', b'Second', 2, 2), ('artists/b', b'D1', b'First', 1, 2),        # one set, two artists
            ('twice/a1', b'A1', b'Same', 1, 2), ('twice/a2', b'A2', b'Same', 2, 2),             # can't be told apart
            ('twice/b1', b'B1', b'Same', 1, 2), ('twice/b2', b'B2', b'Same', 2, 2)):
        os.makedirs(os.path.dirname(f'{src}/{file}'), exist_ok=True)
        write_image(f'{src}/{file}.iso', Area([(track, 2)]), title=b'Symphony No. 2', artist=artist, number=n, count=count)
    small(f'{src}/hits/abba.iso', b'Greatest Hits', artist=b'Abba')
    small(f'{src}/hits/queen.iso', b'Greatest Hits', artist=b'Queen')
    small(f'{src}/hits/more.iso', b'More')
    for i in range(1, 12):
        os.makedirs(f'{src}/Ring', exist_ok=True)
        write_image(f'{src}/Ring/ring-{i}.iso', Area([(b'T%d' % i, 2)]), title=b'Ring')        # every one "disc 1 of 1"
    want = """1/One/Multi-channel/01. T1.dsf|1/One/Stereo/01. T1.dsf|1/Set/Multi-channel/Disc 1/01. T1.dsf
        1/Set/Multi-channel/Disc 1/Scans - p1.png|1/Set/Multi-channel/Disc 1/folder.jpg|1/Set/Multi-channel/Scans - p1.png
        1/Set/Multi-channel/folder.jpg|1/Set/Scans/p1.png|1/Set/Scans/p1.txt|1/Set/Stereo/Disc 1/01. T1.dsf
        1/Set/Stereo/Disc 1/Scans - p1.png|1/Set/Stereo/Disc 1/folder.jpg|1/Set/Stereo/Scans - p1.png
        1/Set/Stereo/disc 2/01. T1.dsf|1/Set/Stereo/disc 2/Scans - p1.png|1/Set/Stereo/disc 2/folder.jpg
        1/Set/Stereo/folder.jpg|1/Set/folder.jpg|1/Set/notes.txt|2/Stereo/Disc 1/01. D1.dsf|2/Stereo/Disc 2/01. D2.dsf
        2/Stereo/Disc 3/01. D3.dsf|3/Rumours/Stereo/01. T1.dsf|3/Stereo (st)/Stereo/01. T1.dsf|3/Taken (dup)/Stereo/01. T1.dsf|3/Taken/
        gap/Stereo/Disc 1/01. D1.dsf|gap/Stereo/Disc 2/01. D3.dsf|artists/Stereo/Disc 1/01. D1.dsf|artists/Stereo/Disc 2/01. D2.dsf
        mahler/Symphony No. 2 (bernstein-a)/Stereo/Disc 1/01. B1.dsf|mahler/Symphony No. 2 (bernstein-a)/Stereo/Disc 2/01. B2.dsf
        mahler/Symphony No. 2 (fischer-1)/Stereo/Disc 1/01. F1.dsf|mahler/Symphony No. 2 (fischer-1)/Stereo/Disc 2/01. F2.dsf
        twice/Stereo/Disc 1/01. A1.dsf|twice/Stereo/Disc 2/01. A2.dsf|twice/Stereo/Disc 3/01. B1.dsf|twice/Stereo/Disc 4/01. B2.dsf
        nut/Stereo/Disc 1/01. T1.dsf|nut/Stereo/Disc 2/01. T1.dsf|of/The Best of 2/Stereo/01. T1.dsf|of/The Best of 3/Stereo/01. T1.dsf
        hits/Greatest Hits (abba)/Stereo/01. T1.dsf
        hits/Greatest Hits (queen)/Stereo/01. T1.dsf|hits/More/Stereo/01. T1.dsf
        Ring/Stereo/Disc 1/01. T1.dsf|Ring/Stereo/Disc 2/01. T2.dsf|Ring/Stereo/Disc 3/01. T3.dsf|Ring/Stereo/Disc 4/01. T4.dsf
        Ring/Stereo/Disc 5/01. T5.dsf|Ring/Stereo/Disc 6/01. T6.dsf|Ring/Stereo/Disc 7/01. T7.dsf|Ring/Stereo/Disc 8/01. T8.dsf
        Ring/Stereo/Disc 9/01. T9.dsf|Ring/Stereo/Disc 10/01. T10.dsf|Ring/Stereo/Disc 11/01. T11.dsf
        3/Wagner_ Die Walkure/Stereo/Disc 1/01. T1.dsf|3/Wagner_ Die Walkure/Stereo/Disc 2/01. T1.dsf|3/none/Stereo/01. T1.dsf
        only5/Stereo/01. T1.dsf"""
    want = sorted(x.strip() for line in want.splitlines() for x in line.split('|'))
    with mounted(src) as (mnt, _, _):
        got = tree(mnt)
        check('the tree', got == want, f'missing {sorted(set(want) - set(got))}, not expected {sorted(set(got) - set(want))}')
        check('disc order from the disc', track_tags(f'{mnt}/2/Stereo/Disc 1/01. D1.dsf')['TPOS'] == '1/3' and
              track_tags(f'{mnt}/2/Stereo/Disc 3/01. D3.dsf')['TALB'] == 'Don Giovanni')
        check('"Disc 1 of 2" in a title', [track_tags(f'{mnt}/nut/Stereo/Disc {i}/01. T1.dsf')['TALB'] for i in (1, 2)] == ['THE NUTCRACKER'] * 2)
        check('"Stereo" in a title', [parse_dsf(read(f'{mnt}/1/Set/{a}/Disc 1/01. T1.dsf'))[1] for a in AREAS] == [2, 6])
        check('covers', read(f'{mnt}/1/Set/Stereo/Disc 1/folder.jpg') == b'folder.jpg' and read(f'{mnt}/1/Set/Stereo/Scans - p1.png') == b'Scans/p1.png')
        check('an incomplete set is numbered as it is there', [track_tags(f'{mnt}/gap/Stereo/Disc {i}/01. D{2 * i - 1}.dsf')['TPOS'] for i in (1, 2)] == ['1/2', '2/2'])
        check('albums of the same title', [track_tags(f'{mnt}/hits/Greatest Hits ({x})/Stereo/01. T1.dsf')['TPE1'] for x in ('abba', 'queen')] == ['Abba', 'Queen'])
        s = f'{mnt}/1/One/Stereo'
        check('no invented names', all(error(os.stat, f'{s}/{n}') == 'ENOENT' for n in ('01. T1.lrc', '01', '01. t1.dsf', '1. T1.dsf', '257. T1.dsf', '02. T2.dsf')))
        check('ISOs are not shown', error(os.stat, f'{mnt}/1/One/anything.iso') == 'ENOENT' and error(os.stat, f'{mnt}/3/dvd.iso') == 'ENOENT' and
              error(os.stat, f'{mnt}/1/One/anything') == 'ENOENT')
        check('types', error(os.listdir, f'{s}/01. T1.dsf') == 'ENOTDIR' and error(os.stat, f'{s}/01. T1.dsf/x') == 'ENOTDIR' and error(read, s) == 'EISDIR')
        check('read-only', error(open, f'{mnt}/1/Set/notes.txt', 'r+') == 'EROFS' and error(os.mkdir, f'{mnt}/new') == 'EROFS')
        check('directly by path', os.path.getsize(f'{mnt}/3/Wagner_ Die Walkure/Stereo/Disc 2/01. T1.dsf') > 0)
        # a new disc, a removed one
        small(f'{src}/2/dg-4.iso', b'Another Album')
        check('a new disc changes the layout', sorted(os.listdir(f'{mnt}/2')) == ['Another Album', 'Don Giovanni'])
        os.remove(f'{src}/2/dg-4.iso')
        time.sleep(2.1)
        check('and back', sorted(os.listdir(f'{mnt}/2')) == ['Stereo'])
        # no path goes from one album to another
        os.remove(f'{src}/hits/abba.iso')
        time.sleep(2.1)
        check('a title that is there once', sorted(os.listdir(f'{mnt}/hits')) == ['Greatest Hits', 'More'])
        small(f'{src}/hits/a.iso', b'Greatest Hits', artist=b'Abba')
        check('a second one comes', sorted(os.listdir(f'{mnt}/hits')) == ['Greatest Hits (a)', 'Greatest Hits (queen)', 'More'])
        small(f'{src}/hits/c.iso', b'Greatest Hits (a)')
        check('and a title that looks like one of them', sorted(os.listdir(f'{mnt}/hits')) ==
              ['Greatest Hits (a) (a)', 'Greatest Hits (a) (c)', 'Greatest Hits (queen)', 'More'], os.listdir(f'{mnt}/hits'))
        # filesystems where the time of a folder doesn't change with its content
        old = os.stat(f'{src}/only5').st_mtime_ns
        os.utime(f'{src}/only5', (1e9, 1e9))
        os.listdir(f'{mnt}/only5')
        small(f'{src}/only5/b.iso', b'z')
        os.utime(f'{src}/only5', (1e9, 1e9))
        check('a new ISO in a folder that looks unchanged', sorted(os.listdir(f'{mnt}/only5')) == ['y', 'z'], os.listdir(f'{mnt}/only5'))
        check('and it can be read', len(read(f'{mnt}/only5/z/Stereo/01. T1.dsf')) > 9000)
        os.remove(f'{src}/only5/b.iso')
        os.utime(f'{src}/only5', (1e9, 1e9))
        check('one that is gone', os.listdir(f'{mnt}/only5') == ['Stereo'], os.listdir(f'{mnt}/only5'))
    for option, areas in (('no_multichannel', ['Stereo']), ('no_stereo', ['Multi-channel'])):
        with mounted(src, '-o', f'{option},cache_timeout=60') as (mnt, _, _):
            check(option, os.listdir(f'{mnt}/1/One') == areas and os.listdir(f'{mnt}/only5') == ['Stereo'])


def test_names(src):
    section('names, links, pipes')
    long_title = ('é' * 400).encode('latin-1')
    small(f'{src}/s/AC\\DC/a.iso', b'x')
    os.makedirs(f'{src}/s/Long')
    write_image(f'{src}/s/Long/a.iso', Area([(long_title, 2), (b'a/b:c?', 2), (b'...', 2)] + [(b'T', 1)] * 252))
    deep = f'{src}/s/' + '/'.join(['クラシック音楽' * 8] * 4)
    small(f'{deep}/a.iso', b'x')
    small(f'{src}/s/L/a.iso', b'x')
    os.makedirs(f'{src}/out')
    small(f'{src}/out/b.iso', b'outside')
    with open(f'{src}/secret.txt', 'w') as f:
        f.write('secret')
    links = {'s/evil.txt': '../secret.txt', 's/L/evil.jpg': '../../secret.txt', 's/L/Scans': '../../out', 's/dir': '../out', 's/abs': f'{src}/out',
             's/out.iso': '../out/b.iso', 's/dead': 'nowhere', 's/in': 'L', 's/self': '.', 's/L/up': '..', 's/file.jpg': 'L/real.jpg',
             's/iso/linked.iso': '../L/a.iso', 's/n0/n1': '../N1', 's/N1/n2': '../N2', 's/N2/n3': '../L', 's/X/toY': '../Y', 's/Y/toX': '../X', 's/a2': 'b2', 's/T/tags.txt': '../../secret.txt'}
    small(f'{src}/s/T/a.iso', b'x')
    for d in ('X', 'Y', 'iso', 'n0', 'N1', 'N2'):
        os.makedirs(f'{src}/s/{d}')
    open(f'{src}/s/L/real.jpg', 'w').write('jpg')
    for k, v in links.items():
        os.symlink(v, f'{src}/{k}')
    small(f'{src}/s/P/a.iso', b'x')
    for n in ('b.iso', 'tags.txt', 'x.jpg', 'pipe'):
        os.mkfifo(f'{src}/s/P/{n}')
    with mounted(f'{src}/s') as (mnt, _, _):
        up = '..\\..\\' * 12 + src.lstrip('/').replace('/', '\\') + '\\secret.txt'
        check('no way out with backslashes', all(error(os.stat, f'{mnt}/{p}') == 'ENOENT' for p in ('..\\secret.txt', '..\\out', up, 'L\\a.iso')))
        check('a backslash in a name', os.listdir(f'{mnt}/AC\\DC') == ['Stereo'])
        got = set(tree(mnt))
        check('links out of the source are hidden', not any(x.split('/')[0] in ('evil.txt', 'dir', 'abs', 'out', 'dead', 'a2') or 'evil' in x or 'Scans' in x
                                                            for x in got), sorted(got))
        check('and can not be reached', all(error(os.stat, f'{mnt}/{p}') == 'ENOENT' for p in ('evil.txt', 'dir', 'dir/b.iso', 'abs', 'L/evil.jpg',
                                            'L/Stereo/evil.jpg', 'L/Stereo/Scans - b.jpg', 'L/Scans', 'self', 'L/up')))
        check('links inside work', {'in/Stereo/01. T1.dsf', 'iso/Stereo/01. T1.dsf', 'file.jpg'} <= got and
              [e.is_dir() for e in os.scandir(mnt) if e.name == 'in'] == [True], sorted(got))
        check('two folder links inside each other, not three', os.listdir(f'{mnt}/n0/n1/n2') == [] and error(os.stat, f'{mnt}/n0/n1/n2/n3') == 'ENOENT' and
              os.listdir(f'{mnt}/N1/n2') == ['n3'] and 'Stereo' in os.listdir(f'{mnt}/N1/n2/n3'))
        check('loops end', not any('toY/toX' in x or 'toX/toY' in x for x in got) and len(got) < 700, len(got))
        check('a tags.txt from outside is ignored', track_tags(f'{mnt}/T/Stereo/01. T1.dsf')['TALB'] == 'x')
        check('pipes', os.listdir(f'{mnt}/P') == ['Stereo'] and os.listdir(f'{mnt}/P/Stereo') == ['01. T1.dsf'] and
              error(os.stat, f'{mnt}/P/pipe') == 'ENOENT' and len(read(f'{mnt}/P/Stereo/01. T1.dsf')) > 9000)
        names = sorted(os.listdir(f'{mnt}/Long/Stereo'))
        check('255 tracks, long and odd titles', len(names) == 255 and all(n.endswith('.dsf') and len(n.encode()) <= 255 for n in names) and
              '02. a_b_c_.dsf' in names and '03. untitled.dsf' in names and all(os.path.getsize(f'{mnt}/Long/Stereo/{n}') > 9000 for n in names))
        d = f'{mnt}/' + os.path.relpath(deep, f'{src}/s') + '/Stereo'
        check('a long path', len(read(f'{d}/01. T1.dsf')) > 9000)


def test_own_links(src):
    section('links into the mount itself')
    for d in ('a', 'b'):
        small(f'{src}/{d}/L/a.iso', b'x')
        os.makedirs(f'{src}/{d}/N')
    ok = True
    # after a request that hangs the rest makes no sense
    with mounted(f'{src}/a', kill=True) as (ma, _, _), mounted(f'{src}/b', kill=True) as (mb, _, _):
        os.symlink(f'{ma}/L', f'{src}/a/toself')
        os.symlink(f'{ma}/toself2/toself2', f'{src}/a/toself2')
        os.symlink(f'{ma}/L/Stereo/01. T1.dsf', f'{src}/a/N/x.iso')
        os.symlink(f'{ma}/L/Stereo', f'{src}/a/N/Scans')
        os.symlink(ma, f'{src}/a/N/tags.txt')
        os.symlink(f'{mb}/other', f'{src}/a/other')
        os.symlink(f'{ma}/other', f'{src}/b/other')
        os.symlink(os.path.relpath(f'{ma}/N', f'{src}/a'), f'{src}/a/relative')
        for m, names in ((ma, ('toself', 'toself2', 'N/x.iso', 'N/Scans', 'N/tags.txt', 'other', 'other/other', 'relative')), (mb, ('other',))):
            for n in names:
                if ok:
                    ok = check(f'{n}: not followed', within(5, os.stat, f'{m}/{n}') == 'ENOENT')
            for d in ('', 'N'):
                if ok and os.path.isdir(f'{m}/{d}'):
                    ok = check(f'"{d}": listed', within(5, os.listdir, f'{m}/{d}') is None)
        if ok:
            check('they are not in it', sorted(os.listdir(ma)) == ['L', 'N'] and os.listdir(f'{ma}/N') == [] and
                  sorted(os.listdir(mb)) == ['L', 'N'])
    # the source is a link, into the mount or beside it
    os.symlink(f'{src}/a', f'{src}/fine')
    with mounted(f'{src}/fine') as (m, _, _):
        check('a source that is a link', len(read(f'{m}/L/Stereo/01. T1.dsf')) > 9000)
    os.makedirs(f'{src}/a/inside')
    os.symlink(f'{src}/a/inside', f'{src}/outside')
    for what, a, b in (('a mount point inside the source, through a link', f'{src}/a', f'{src}/outside'),
                       ('a source inside the mount point, through a link', f'{src}/fine/L', f'{src}/a')):
        p = subprocess.Popen([BIN, a, b], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            err = p.communicate(timeout=20)[1]
            check(what, p.returncode == 1 and 'overlap' in err, f'{p.returncode} {err}')
        except subprocess.TimeoutExpired:
            p.kill()
            abort(connection(b))
            subprocess.run(['fusermount3', '-uz', b], stderr=subprocess.DEVNULL)
            check(what, False, 'goes on')


# ------------------------------------------------------------------------------------------- failures

def test_damage(src):
    section('damaged images')
    a = Area([(b'One', 140), (b'Two', 20)], codec='stored')
    os.makedirs(f'{src}/ok')
    parts = write_image(f'{src}/ok/a.iso', a)
    audio_at, audio = parts[-1]
    cut = audio_at + len(audio) // SECTOR - 60
    lost = Area([(b'One', 140), (b'Two', 20)], codec='stored', lose=(50, 159))
    for name in ('zero', 'noise', 'lost', 'short', 'dsd', 'dst'):
        os.makedirs(f'{src}/{name}')
    bad = audio_at + len(audio) // SECTOR // 2
    for name, junk in (('zero', bytes(SECTOR)), ('noise', random.Random(5).randbytes(SECTOR * 12))):
        save(f'{src}/{name}/a.iso', parts + [[bad, junk]])
    write_image(f'{src}/lost/a.iso', lost)
    save(f'{src}/short/a.iso', parts)
    os.truncate(f'{src}/short/a.iso', cut * SECTOR)
    p = write_image(f'{src}/dsd/a.iso', Area([(b'One', 90)]))
    os.truncate(f'{src}/dsd/a.iso', (p[-1][0] + len(p[-1][1]) // SECTOR - 30) * SECTOR + 700)
    # tables of contents: the copies are used, and a good area is shown without the other one
    both = Area([(b'One', 4)]), Area([(b'One', 4)], 6, 'stored')
    junk = random.Random(6).randbytes(SECTOR * 60)
    for name, bad_parts in (('main 1', (0,)), ('main 1, 2', (0, 1)), ('area 1', (3, 6)), ('5.1', (6, 7)), ('all', (3, 4, 6, 7))):
        os.makedirs(f'{src}/{name}')
        p = write_image(f'{src}/{name}/a.iso', *both)
        save(f'{src}/{name}/a.iso', [[at, junk[:len(b)] if i in bad_parts else b] for i, (at, b) in enumerate(p)])
    c = Area([(b'One', 12)], codec='dst')
    p = write_image(f'{src}/dst/a.iso', c)
    save(f'{src}/dst/a.iso', p + [[p[-1][0] + 3, p[-1][1][3 * SECTOR:3 * SECTOR + 1000] + bytes(40) + p[-1][1][3 * SECTOR + 1040:4 * SECTOR]]])
    for d in os.listdir(src):
        os.utime(f'{src}/{d}/a.iso', (1e9, 1e9))
    want = b''.join(a.dsd(1, t) for t in (1, 2))
    with mounted(src) as (mnt, _, log):
        for name, areas in (('main 1', AREAS), ('main 1, 2', AREAS), ('area 1', AREAS), ('5.1', AREAS[:1]), ('all', ())):
            check(f'bad tables of contents ({name})', sorted(os.listdir(f'{mnt}/{name}')) == sorted(areas) and
                  all(parse_dsf(read(f'{mnt}/{name}/{x}/01. One.dsf'))[2] == both[AREAS.index(x)].dsd(1, 1) for x in areas))
        for name, most in (('zero', 3), ('noise', 9), ('lost', 2)):
            got = b''.join(parse_dsf(read(f'{mnt}/{name}/Stereo/{f}'))[2] for f in ('01. One.dsf', '02. Two.dsf'))
            differ = [i for i in range(160) if got[i * FRAME * 2:(i + 1) * FRAME * 2] != want[i * FRAME * 2:(i + 1) * FRAME * 2]]
            check(f'{name}: only damaged frames are lost', 0 < len(differ) <= most, differ)
            check(f'{name}: they are silent', name == 'noise' or all(silent(got, i, 2) for i in differ), differ)
            if name == 'lost':
                check('lost: exactly these', differ == [50, 159], differ)
            path = f'{mnt}/{name}/Stereo/01. One.dsf'
            whole, fd, r = read(path), os.open(path, os.O_RDONLY), random.Random(2)
            offs = [r.randrange(len(whole)) for _ in range(150)]
            check(f'{name}: random reads give the same', all(os.pread(fd, 40000, o) == whole[o:o + 40000] for o in offs))
            os.close(fd)
        # what lies behind the end of a cut image is an error, not silence. (Whole blocks are compared.)
        for name, file, original, least in (('short', '02. Two.dsf', a.dsd(1, 2), 5), ('dsd', '01. One.dsf', Area([(b'One', 90)]).dsd(1, 1), 80)):
            path = f'{mnt}/{name}/Stereo/{file}'
            got, e = read_to_error(path)
            n = (len(got) - 92) // (2 * BLOCK) * BLOCK
            left = b''.join(got[92 + o:92 + o + BLOCK] for o in range(0, 2 * n, 2 * BLOCK)).translate(REVERSED)
            check(f'{name}: read up to the end of the image, then an error', e == 'EIO' and n >= least * FRAME and left == original[:2 * n:2], (e, n / FRAME))
            check(f'{name}: likewise after a jump', all(read_to_error(path, o)[1] == 'EIO' for o in (len(got) - 5000, len(got) + 100, len(got) + 30000)))
        check('short: the track before it', parse_dsf(read(f'{mnt}/short/Stereo/01. One.dsf'))[2] == a.dsd(1, 1))
        got, orig = parse_dsf(read(f'{mnt}/dst/Stereo/01. One.dsf'))[2], c.dsd(1, 1)
        differ = [i for i in range(12) if got[i * FRAME * 2:(i + 1) * FRAME * 2] != orig[i * FRAME * 2:(i + 1) * FRAME * 2]]
        check('a damaged compressed frame', 0 < len(differ) <= 2, differ)
        log.seek(0)
        check('damage is logged', 'replaced by 1 frame of silence' in log.read())


def malformed():
    """name -> image parts: tables of contents no disc should have"""
    big = b'A' * 60000
    plain = Area([(b'T1', 30), (b'T2', 20)])
    stored = Area([(b'T1', 30), (b'T2', 20)], codec='stored')

    def image(area=plain, patch=None, items=None, table=None, length=None, master=None):
        a = Area(area.tracks, area.channels, area.codec, items)
        at = 700
        toc, audio = a.build(1, STEREO_TOC, at, 2)
        if table is not None:                       # the text table, replaced
            o = struct.unpack('>H', toc[128:130])[0] * SECTOR
            toc = toc[:o] + table
        toc = bytearray(toc)
        if patch:
            patch(toc)
        m = bytearray(master_toc((STEREO_TOC, len(toc) // SECTOR if length is None else length, STEREO_TOC), languages=len(a.items)))
        if master:
            master(m)
        return [[MASTER_TOC, bytes(m)], [STEREO_TOC, bytes(toc)], [at, audio]]

    def put(off, fmt, *v):
        return lambda t: struct.pack_into(fmt, t, off, *v)

    def no_zeros(t):
        for s in range(1, 9):
            t[SECTOR * s + 8:SECTOR * (s + 1)] = b'@' * (SECTOR - 8)
        t[SECTOR * 9 + 8:] = b'A' * (SECTOR - 8)
        for s in range(1, 9):
            struct.pack_into('>H', t, SECTOR * s + 16, 64)

    def index(toc):
        off = len(toc)
        toc += (b'SACD_Ind' + struct.pack('>HH', 2047, 600)).ljust(600, b'\0') + b'\xff' * 1448
        struct.pack_into('>H', toc, 130, off // SECTOR)
    acc = 5 * SECTOR
    return {
        'text of 60 KB': image(items=[[[(1, big)], [(1, b'x')]]]),
        'all texts long': image(items=[[[(k, b'\xe4' * 3000) for k in range(1, 8)]] * 2]),
        'more items in the second language': image(items=[[[(1, b'abc')]] * 2, [[(k, b'x%d' % k) for k in range(1, 11)]] * 2]),
        'text without an end': image(table=(b'SACDTTxt' + struct.pack('>HH', 65000, 65400)).ljust(65000, b'\0') + b'\x05\0\0\0' + b'A' * 532),
        'items beyond the end': image(table=(b'SACDTTxt' + struct.pack('>HH', 4096, 4090)).ljust(4096, b'\0') + b'\xff\0\0\0' + b'\x01 Z\0' * 511),
        'texts shared by all': image(Area([(b'T', 1)] * 255), table=(b'SACDTTxt' + struct.pack('>H', 4096) * 2040).ljust(4096, b'\0') + b'\xff\0\0\0' + b'\x01 ' + b'Z' * 61434),
        'access list of 65535': image(stored, put(acc + 8, '>H', 65535)),
        'access list step 0': image(stored, put(acc + 10, 'B', 0)),
        'access list at the end': image(stored, lambda t: (t.extend(b'SACD_ACC'.ljust(SECTOR, b'\xff')), put(132, '>H', len(t) // SECTOR - 1)(t))),
        'access list of nonsense': image(stored, lambda t: t.__setitem__(slice(acc + 16, acc + 16 + 5 * 8), bytes(range(7, 47)))),
        'index list of nonsense': image(patch=index),
        'one sector': image(length=1), 'four sectors': image(patch=lambda t: t.__setitem__(slice(128, 134), bytes(6)), length=4),
        'length 65535': image(length=65535), 'length 0': image(length=0),
        '0 tracks': image(patch=put(69, 'B', 0)), '255 tracks': image(patch=put(69, 'B', 255)),
        '9 languages': image(patch=put(80, 'B', 9)), 'format 1': image(patch=put(21, 'B', 1)), '7 channels': image(patch=put(32, 'B', 7)),
        '6 channels in stereo': image(patch=put(32, 'B', 6)), 'other rate': image(patch=put(20, 'B', 8)),
        'endless tracks': image(patch=lambda t: t.__setitem__(slice(2 * SECTOR + 1028, 2 * SECTOR + 1036), b'\xff' * 8)),
        'no zero in the master TOC': image(master=no_zeros), 'texts of the last byte': image(master=put(SECTOR + 16, '>8H', *[2047] * 8)),
        'audio past the end': image(stored, put(72, '>II', 0xfffffff0, 0xffffffff)),
        'audio is the TOC': image(stored, put(72, '>II', STEREO_TOC, 0xffffffff)),
        'packets beyond their sector': [[MASTER_TOC, b''], [0, b'']],     # filled in below
    }


def use_everything(mnt):
    """Lists and reads all of it; I/O errors are fine, hanging and dying are not."""
    for d, _, files in os.walk(mnt):
        for f in files[:3]:
            with contextlib.suppress(OSError):
                with open(os.path.join(d, f), 'rb') as h:
                    n = os.path.getsize(os.path.join(d, f))
                    h.read(100000)
                    for o in (n // 2, max(n - 30000, 0)):
                        h.seek(o)
                        h.read(60000)
        for f in files:
            with contextlib.suppress(OSError):
                os.stat(os.path.join(d, f))


def test_malformed(src):
    section('malformed images')
    good = Area([(b'Good', 5)])
    images = malformed()
    stored = Area([(b'T1', 30)], codec='stored')
    os.makedirs(f'{src}/z good')
    parts = write_image(f'{src}/z good/a.iso', stored)
    audio = bytearray(parts[-1][1])
    for s in range(0, len(audio), SECTOR):
        audio[s] = 1 | 7 << 5 | audio[s] & 0x1c
        audio[s + 3:s + 15] = b'\x17\xff' * 6
    images['packets beyond their sector'] = parts[:-1] + [[parts[-1][0], bytes(audio)]]
    write_image(f'{src}/z good/a.iso', good)
    for name, p in images.items():
        os.makedirs(f'{src}/{name}')
        save(f'{src}/{name}/a.iso', p)
        os.utime(f'{src}/{name}/a.iso', (1e9, 1e9))
    with mounted(src) as (mnt, p, _):
        for name in images:
            t0 = time.time()
            use_everything(f'{mnt}/{name}')
            check(f'{name}: survives', p.poll() is None and time.time() - t0 < 30, f'{time.time() - t0:.0f} s')
        check('the disc next to them', parse_dsf(read(f'{mnt}/z good/Stereo/01. Good.dsf'))[2] == good.dsd(1, 1))
        t = track_tags(f'{mnt}/more items in the second language/Stereo/01. abc.dsf')
        check('items of the first language', t['TIT2'] == 'abc' and 'TCOM' not in t)
        check('long texts are cut', len(track_tags(next(e.path for e in os.scandir(f'{mnt}/text of 60 KB/Stereo') if e.name[:2] == '01'))['TIT2']) == 1000)


def test_fuzz(src, seconds):
    section(f'random damage, {seconds} s')
    r, n, end = random.Random(time.time()), 0, time.time() + seconds
    base = write_image(f'{src}/base', Area([(b'T1', 12), (b'T2', 5)], codec='dst'), Area([(b'T1', 6)], 6, 'dst'))
    os.remove(f'{src}/base')
    os.makedirs(f'{src}/s/a')
    with mounted(f'{src}/s', '-o', 'log_level=error') as (mnt, p, _):
        while time.time() < end and p.poll() is None:
            parts = [[at, bytearray(b)] for at, b in base]
            for _ in range(r.randrange(1, 6)):
                b = parts[r.choice((0, 3, 5, 6, 8))][1]         # not in the second copies ...
                sector = r.randrange(len(b) // SECTOR) * SECTOR
                o = sector + (r.randrange(8, 160) if r.random() < .5 else r.randrange(SECTOR - 4))
                k = r.choice((1, 1, 2, 4))
                b[o:o + k] = bytes(r.choice((0, 1, 127, 255, r.randrange(256))) for _ in range(k))
            if r.random() < .8:                                 # ... which are mostly as bad as the first
                for i, j in ((1, 0), (2, 0), (4, 3), (7, 6)):
                    parts[i][1] = parts[j][1]
            save(f'{src}/s/a/new', parts)
            if r.random() < .3:
                with open(f'{src}/s/a/tags.txt', 'wb') as f:
                    f.write(b''.join(r.choice((b'album', b'track 1 title', b'track', b'[disc 1]', b'[', b' = ', b'\n', b'\xff', b'\0', b'x' * 300, b'#', b'\r\n', b'9' * 30))
                                     for _ in range(r.randrange(40))))
            os.replace(f'{src}/s/a/new', f'{src}/s/a/a.iso')
            use_everything(mnt)
            n += 1
        check(f'{n} damaged images', p.poll() is None)


def compiler():
    return shutil.which('cc') or shutil.which('gcc')


def io_shim():
    """Builds io_shim.c; None without a compiler"""
    cc = compiler()
    so = os.path.join(TMP, 'io_shim.so')
    if cc and not os.path.exists(so):
        subprocess.run([cc, '-O1', '-shared', '-fPIC', '-U_FORTIFY_SOURCE', '-o', so,
                        os.path.join(os.path.dirname(os.path.abspath(__file__)), 'io_shim.c'), '-ldl'], check=True)
    return so if cc else None


def test_disk(src):
    section('a disk that fails, or is slow')
    so = io_shim()
    if not so:
        return print('   skipped: no C compiler')
    rules, count = f'{TMP}/rules', f'{TMP}/rules.count'
    preload = os.environ.get('LD_PRELOAD_FIRST', '')           # a sanitizer's library, which must come first
    env = {'LD_PRELOAD': f'{preload}:{so}'.lstrip(':'), 'IO_SHIM': rules}

    def rule(*lines):
        with open(rules + '.new', 'w') as f:
            f.write(''.join(x + '\n' for x in lines))
        os.replace(rules + '.new', rules)

    def reads():
        """How many reads have failed since the last call"""
        n = os.path.getsize(count) if os.path.exists(count) else 0
        open(count, 'w').close()
        return n
    toc = [f'{(510 + 10 * i) * SECTOR} {(511 + 10 * i) * SECTOR}' for i in range(3)]
    src += '/s'
    a = Area([(b'One', 200), (b'Two', 20)], codec='stored', margins=40)
    small(f'{src}/one/a.iso', b'One')
    parts = write_image(f'{src}/audio.iso', a, Area([(b'One', 5)], 6, 'stored'))
    os.makedirs(f'{src}/audio')
    os.rename(f'{src}/audio.iso', f'{src}/audio/a.iso')
    for i, t in enumerate((b'Set', b'Set', b'Set', b'Other', b'Third')):
        small(f'{src}/mix/{("s-1", "s-2", "s-3", "other", "third")[i]}.iso', t, number=i % 3 + 1, count=3 if i < 3 else 1)
    for i, n in enumerate(('ring-1', 'ring-2', 'ring-3', 'solo')):
        small(f'{src}/names/{n}.iso', (b'Ring', b'Ring', b'Ring', b'Solo')[i])                  # "disc 1 of 1"
    for i, n in enumerate(('Act I', 'Act II', 'Act III')):
        small(f'{src}/set/{n}.iso', b'Opera', number=(3, 1, 2)[i], count=3)
    for i in range(1, 4):
        small(f'{src}/disc/Disc {i}.iso', b'x')
    for x in ('alpha', 'beta', 'gamma'):
        small(f'{src}/two/{x}.iso', b'Same')
    small(f'{src}/target/album/a.iso', b'Target')
    open(f'{src}/target/file.jpg', 'w').close()
    small(f'{src}/links/own.iso', b'Own')
    for name, to in (('dir', '../target/album'), ('file.jpg', '../target/file.jpg'), ('Scans', '../target'), ('gone', 'nowhere')):
        os.symlink(to, f'{src}/links/{name}')
    for d, _, files in os.walk(src, topdown=False):
        for f in files:
            if not os.path.islink(f'{d}/{f}'):
                open(f'{d}/{f}.txt', 'w').write('text')
                os.utime(f'{d}/{f}', (1e9, 1e9))
        os.utime(d, (1e9, 1e9))
    rule()
    with mounted(src, env=env) as (mnt, _, _):
        good = tree(mnt)
    want = b''.join(a.dsd(1, t) for t in (1, 2))

    def layout(m, folder):
        """Folders below folder; '!' after those that can't be listed"""
        out = []
        for e in sorted(os.scandir(f'{m}/{folder}'), key=lambda e: e.name):
            if e.is_dir():
                try:
                    out += [f'{e.name}/{x}' for x in layout(m, f'{folder}/{e.name}')] or [e.name]
                except OSError:
                    out.append(e.name + '!')
        return out
    # tables of contents
    rule(f'read one/ 0 {toc[0]}', f'read mix/ 0 {toc[0]}', f'read mix/ 0 {toc[1]}')
    with mounted(src, env=env) as (mnt, _, _):
        check('the main table of contents is unreadable: a copy is used', tree(mnt) == good and len(read(f'{mnt}/one/Stereo/01. T1.dsf')) > 9000)
    place = f'{(STEREO_TOC + 1) * SECTOR} {(STEREO_TOC + 2) * SECTOR}'
    second = f'{(parts[4][0] + 1) * SECTOR} {(parts[4][0] + 2) * SECTOR}'
    rule(f'read audio/ 0 {place}')
    with mounted(src, env=env) as (mnt, _, _):
        check("an area's table of contents: a copy is used", tree(mnt) == good)
    rule(f'read audio/ 0 {place}', f'read audio/ 0 {second}')
    with mounted(src, '-o', 'cache_timeout=1', env=env) as (mnt, _, _):
        check('both copies: the area gives errors, the other one is fine', layout(mnt, 'audio') == ['Multi-channel', 'Stereo!'] and
              len(read(f'{mnt}/audio/Multi-channel/01. One.dsf')) > 9000, layout(mnt, 'audio'))
        check('its tracks', error(read, f'{mnt}/audio/Stereo/01. One.dsf') == 'EIO')
        rule('clock 61')
        check('it is found when it can be read again', until(15, lambda: layout(mnt, 'audio') == ['Multi-channel', 'Stereo']))
    bad = [f'0 {x}' for x in toc]
    expect_mix = ['Other/Stereo', 'Set/Stereo/Disc 1', 'Set/Stereo/Disc 2', 'Set/Stereo/Disc 3', 'Third/Stereo']
    for what, name, folder, expect in (
            ('one ISO', 'one/a.iso', 'one', ['Multi-channel!', 'Stereo!']),
            ('one of "Disc N"', 'Disc 2.iso', 'disc', ['Stereo/Disc 1', 'Stereo/Disc 2!', 'Stereo/Disc 3']),
            ('one of a set', 'Act II.iso', 'set', ['Stereo/Disc 1!', 'Stereo/Disc 2', 'Stereo/Disc 3']),
            ('one of a set beside others', 's-2.iso', 'mix', ['Other/Stereo', 'Set/Stereo/Disc 1', 'Set/Stereo/Disc 2!', 'Set/Stereo/Disc 3', 'Third/Stereo']),
            ('one of a set that says it is none', 'ring-2.iso', 'names', ['Ring/Stereo/Disc 1', 'Ring/Stereo/Disc 2!', 'Ring/Stereo/Disc 3', 'Solo/Stereo']),
            ('an album beside others', 'third.iso', 'mix', ['Other/Stereo', 'Set/Stereo/Disc 1', 'Set/Stereo/Disc 2', 'Set/Stereo/Disc 3', 'third!'])):
        rule(*(f'read {name.replace(" ", "?")} {b}' for b in bad))
        with mounted(src, '-o', 'cache_timeout=1', env=env) as (mnt, _, _):
            reads()
            got = [layout(mnt, folder) for _ in range(3)][-1]
            n = reads()
            check(f'unreadable: {what}: it has its place, the others keep theirs', got == expect, got)
            check(f'unreadable: {what}: few attempts', 0 < n <= 4, n)
            for i in range(30):
                error(os.stat, f'{mnt}/{folder}/{i}')
                error(os.listdir, f'{mnt}/{folder}/Stereo')
            check(f'unreadable: {what}: the answer is remembered', reads() == 0)
            rule('clock 61')
            right = [x[len(folder) + 1:] for x in good if x.startswith(folder + '/')]
            check(f'unreadable: {what}: tried again after a minute', until(15, lambda: tree(f'{mnt}/{folder}') == right), layout(mnt, folder))
    # a slow failure holds up nobody else
    rule('read other 700')
    with mounted(src, '-o', 'cache_timeout=1', env=env) as (mnt, _, _):
        threads = [threading.Thread(target=error, args=(os.stat, f'{mnt}/mix/{i}')) for i in range(40)]
        for t in threads:
            t.start()
        time.sleep(.2)
        t0 = time.time()
        fine = len(read(f'{mnt}/one/Stereo/01. T1.dsf')) > 9000 and len(read(f'{mnt}/one/a.iso.txt')) == 4
        t1 = time.time()
        check('others go on while an ISO fails slowly', fine and t1 - t0 < .5, t1 - t0)
        for t in threads:
            t.join()
        check('40 requests together take as long as one', time.time() - t0 < 8, time.time() - t0)
        rule('read other 700', 'clock 100')
        t0, slowest = time.time(), 0
        while time.time() - t0 < 4:
            t1 = time.time()
            error(os.stat, f'{mnt}/mix/none')
            slowest = max(slowest, time.time() - t1)
        check('nobody waits for further attempts', slowest < .5, slowest)
    # a disc that was read before and now fails: the layout stays, also when its folder changes
    for what, *r in (('opening a track fails', 'read two/alpha 0'), ('its image is of no use any more', 'fstat two/alpha 0'),
                     ('nothing of it can be asked', 'all two/alpha 0')):
        if 'fstat' in r[0] and 'tsan' in preload:
            continue                    # the thread sanitizer's fstat() goes past the shim
        rule()
        with mounted(src, env=env) as (mnt, _, _):
            before = [x.rstrip('!') for x in layout(mnt, 'two')]
            rule(*r)
            failed = error(read, f'{mnt}/two/Stereo/Disc 1/01. T1.dsf')
            for i in range(2):
                open(f'{src}/two/note{i}.txt', 'w').close()
                after = layout(mnt, 'two')
                check(f'known, then {what}: the same layout', failed == 'EIO' and before == ['Stereo/Disc 1', 'Stereo/Disc 2', 'Stereo/Disc 3'] and
                      [x.rstrip('!') for x in after] == before and after[1:] == before[1:], (failed, before, after))
                os.remove(f'{src}/two/note{i}.txt')
            rule()
            check(f'known, then {what}: right again', until(20, lambda: error(read, f'{mnt}/two/Stereo/Disc 1/01. T1.dsf') is None))
    # one new ISO can't be read, and the first of the others doesn't answer either: that is not all of them
    rule()
    with mounted(src, env=env) as (mnt, _, _):
        os.listdir(f'{mnt}/mix')
        rule('read mix/other 0', 'read mix/new 0')
        small(f'{src}/mix/new.iso', b'New')
        try:
            got = [x.rstrip('!') for x in layout(mnt, 'mix')]
        except OSError as e:
            got = e
        check('two of many fail: the others stay visible', got == sorted(expect_mix + ['new']), got)
        os.remove(f'{src}/mix/new.iso')
        os.utime(f'{src}/mix', (1e9, 1e9))
    # links whose target fails: shown, but nothing else is affected
    rule('open /target/ 0', 'open /target 0')
    with mounted(src, env=env) as (mnt, _, _):
        got = sorted(os.listdir(f'{mnt}/links')) if error(os.listdir, f'{mnt}/links') is None else None
        check('links that fail are shown', got == ['Scans', 'Stereo', 'dir', 'file.jpg', 'own.iso.txt'], got)
        check('and give errors', [error(os.stat, f'{mnt}/links/{x}') for x in ('dir', 'dir/Stereo', 'file.jpg', 'Scans', 'gone')] == ['EIO'] * 4 + ['ENOENT'])
        check('the tracks beside them', len(read(f'{mnt}/links/Stereo/01. T1.dsf')) > 9000 and '01. T1.dsf' in os.listdir(f'{mnt}/links/Stereo'))
        rule()
        check('they work again', 'Stereo' in os.listdir(f'{mnt}/links/dir') and len(read(f'{mnt}/links/dir/Stereo/01. T1.dsf')) > 9000)
    # many requests for an ISO that is slow to open: it is opened once
    counts = []
    for n in (1, 12):
        rule(f'read one/ +150 {toc[0]}')
        with mounted(src, env=env) as (mnt, _, _):
            reads()
            # (different names: the kernel asks only once for the same one)
            threads = [threading.Thread(target=error, args=(os.stat, f'{mnt}/one/{i}')) for i in range(n)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            counts.append(reads())
    check('a slow ISO is opened once for all', 0 < counts[0] == counts[1], counts)
    # audio
    at = parts[5][0]
    rule(f'read audio/ 0 {(at + 300) * SECTOR} {(at + 302) * SECTOR}')
    with mounted(src, env=env) as (mnt, _, log):
        got = b''.join(parse_dsf(read(f'{mnt}/audio/Stereo/{f}'))[2] for f in ('01. One.dsf', '02. Two.dsf'))
        differ = [i for i in range(220) if got[i * FRAME * 2:(i + 1) * FRAME * 2] != want[i * FRAME * 2:(i + 1) * FRAME * 2]]
        check('a bad spot in the audio is silence', 0 < len(differ) <= 3 and all(silent(got, i, 2) for i in differ), differ)
        rule(f'read audio/ 0 {(at + 300) * SECTOR} {1 << 40}')
        got, e = read_to_error(f'{mnt}/audio/Stereo/01. One.dsf')
        n = (len(got) - 92) // 2 // FRAME
        first = 300 * SECTOR // (FRAME * 2)
        check('a second of it is an error', e == 'EIO' and first + 70 < n < first + 80, (e, n, first))
        with open(f'{mnt}/audio/Stereo/01. One.dsf', 'rb', buffering=0) as f:
            f.read(1000)
            f.seek(92 + 300 * SECTOR)
            rule(f'read audio/ 0 {(at + 300) * SECTOR} {(at + 302) * SECTOR}', f'open {src} 0')
            check('nor is it silence if the source has gone meanwhile', error(f.read, 100000) == 'EIO')
        rule('all audio/ 0')
        check('all of the disc', error(read, f'{mnt}/audio/Stereo/02. Two.dsf') == 'EIO')
        rule()
        check('and it is right again', parse_dsf(read(f'{mnt}/audio/Stereo/01. One.dsf'))[2] == a.dsd(1, 1))
        rule('read .iso.txt 0')
        check('other files, too', error(read, f'{mnt}/one/a.iso.txt') == 'EIO')
        rule()
        for i in range(500):
            error(read, f'{mnt}/audio/Stereo/0{i}')
        rule('read a.iso 0')
        with contextlib.suppress(OSError):
            f = os.open(f'{mnt}/audio/Stereo/01. One.dsf', os.O_RDONLY)
            for i in range(200):
                error(os.pread, f, 4096, 700000 + i * 4096)
            os.close(f)
        log.seek(0)
        check('the log stays short', log.read().count('read error') <= 4)
    # everything fails: the source is away, whatever single files would say
    for what, *r in (('all calls fail', f'all {src} 0'), ('all reads fail', f'read {src} 0')):
        rule()
        with mounted(src, env=env) as (mnt, _, _):
            os.listdir(mnt)
            rule(*r)
            bad = [d for d in ('mix', 'set') if error(os.listdir, f'{mnt}/{d}') != 'EIO']
            check(f'{what}: errors, no other layout', not bad and error(os.stat, f'{mnt}/mix/third') == 'EIO', bad)
            if what == 'all calls fail':
                rule()
                check(f'{what}: and at once right again', tree(mnt) == good)
    rule()
    with mounted(src, env=env) as (mnt, _, _):
        os.listdir(f'{mnt}/mix')
        rule(f'read {src} 0')
        small(f'{src}/mix/new.iso', b'New')
        check('all reads fail, the other discs are known from before', error(os.listdir, f'{mnt}/mix') == 'EIO')
        os.remove(f'{src}/mix/new.iso')
        os.utime(f'{src}/mix', (1e9, 1e9))
    rule()
    # out of file descriptors: errors, but no other layout. (50 of them: more tracks are opened than that)
    with mounted(src, prefix=['sh', '-c', 'ulimit -n 50; exec "$@"', 'sh']) as (mnt, _, _):
        files, wrong, errors = [], [], 0
        with contextlib.suppress(OSError):
            for _ in range(60):
                files.append(open(f'{mnt}/one/Stereo/01. T1.dsf', 'rb'))
        full = len(files)
        while files:
            try:
                got = layout(mnt, 'mix')
                wrong += [got] if got != expect_mix else []
            except OSError as e:
                errors += 1
                wrong += [e] if e.errno != errno.EIO else []
            for _ in range(2):
                files and files.pop().close()
            time.sleep(.05)
        check('out of file descriptors', full < 60 and errors and not wrong, (full, errors, wrong[:2]))
        check('and enough again', layout(mnt, 'mix') == expect_mix)
    for i in range(6):
        rule(f'readdir {src}/mix 0 {i}')
        with mounted(src, env=env) as (mnt, _, _):
            check(f'a listing that fails after {i} entries', error(os.listdir, f'{mnt}/mix') == 'EIO' and error(os.stat, f'{mnt}/mix/none') == 'EIO')
    # a source that hangs at the start
    rule(f'open {src} +3000')
    t0 = time.time()
    with mounted(src, env=env) as (mnt, p, _):
        check('mounted although the source hangs', time.time() - t0 < 1.5 and any(f' {mnt} ' in x for x in open('/proc/self/mountinfo')), time.time() - t0)
        rule()
        check('and there when it answers', within(20, os.listdir, mnt) is None and tree(mnt) == good)


def test_permissions(src):
    section('no permission')
    prefix = []
    if os.getuid() == 0:                    # root may read everything, unless it gives that up
        if not shutil.which('setpriv'):
            return print('   skipped: no setpriv')
        prefix = ['setpriv', '--bounding-set', '-dac_override,-dac_read_search', '--inh-caps', '-dac_override,-dac_read_search']
    so = io_shim()                          # makes listing the folder slow, to see how often that happens
    env = {'LD_PRELOAD': f'{os.environ.get("LD_PRELOAD_FIRST", "")}:{so}'.lstrip(':'), 'IO_SHIM': f'{TMP}/rules'} if so else {}
    with open(f'{TMP}/rules', 'w') as f:
        f.write('readdir s/mix +100\n')
    small(f'{src}/s/closed/a.iso', b'x')
    small(f'{src}/s/open/a.iso', b'x')
    os.makedirs(f'{src}/s/open/Scans')
    for x in ('Alpha', 'Beta', 'Shut'):
        small(f'{src}/s/mix/{x.lower()}.iso', x.encode())
    for d in ('closed', 'open', 'mix'):
        for f in os.listdir(f'{src}/s/{d}'):
            os.utime(f'{src}/s/{d}/{f}', (1e9, 1e9))
        os.utime(f'{src}/s/{d}', (1e9, 1e9))
    open(f'{src}/s/note.txt', 'w').close()
    shut = [f'{src}/s/{x}' for x in ('closed', 'open/Scans', 'mix/shut.iso', 'note.txt')]
    for x in shut:
        os.chmod(x, 0)
    with mounted(f'{src}/s', prefix=prefix, env=env) as (mnt, _, log):
        check('everything is listed', sorted(os.listdir(mnt)) == ['closed', 'mix', 'note.txt', 'open'] and sorted(os.listdir(f'{mnt}/mix')) == ['Alpha', 'Beta', 'shut'])
        for _ in range(3):
            got = [error(f, f'{mnt}/{x}') for f, x in ((os.listdir, 'closed'), (os.stat, 'closed/Stereo'), (os.stat, 'closed/none'), (read, 'note.txt'),
                                                       (os.listdir, 'mix/shut'), (os.listdir, 'mix/shut/Stereo'))]
        check('and gives errors', got == ['EIO'] * 6, got)
        check('the others are fine', len(read(f'{mnt}/mix/Alpha/Stereo/01. T1.dsf')) > 9000 and os.listdir(f'{mnt}/open/Stereo') == ['01. T1.dsf'])
        time.sleep(2.5)                     # the layout is looked at again after 2 s
        t0 = time.time()
        error(os.stat, f'{mnt}/mix/none')
        check('the layout is kept', time.time() - t0 < .1, time.time() - t0)
        log.seek(0)
        said = [x for x in log.read().splitlines() if 'no permission' in x]
        check('it is said once', len(said) == len(set(said)) == 4 and all(any(x.endswith(y) for x in said) for y in shut), said)
        for x in shut:
            os.chmod(x, 0o755)
        check('and right again with permission', until(25, lambda: '!' not in ''.join(tree(mnt))) and os.listdir(f'{mnt}/closed/Stereo') == ['01. T1.dsf'], tree(mnt))


def test_idle(src):
    section('images nobody uses')
    small(f'{src}/a/a.iso', b'x')
    small(f'{src}/b/b.iso', b'x')
    with mounted(src, '-o', 'cache_timeout=2') as (mnt, p, _):
        def images():
            links = []
            for fd in os.listdir(f'/proc/{p.pid}/fd'):
                with contextlib.suppress(OSError):
                    links.append(os.readlink(f'/proc/{p.pid}/fd/{fd}'))
            return sum(x.endswith('.iso') for x in links)
        with open(f'{mnt}/a/Stereo/01. T1.dsf', 'rb') as f:
            os.listdir(f'{mnt}/b/Stereo')
            before = images()
            check('closed, though nothing is asked for', before >= 3 and until(15, lambda: images() < before) and images() > 0, (before, images()))
            check('not one that is in use', len(f.read()) > 9000)
        check('all closed', until(15, lambda: images() == 0), images())
        check('and opened again', len(read(f'{mnt}/b/Stereo/01. T1.dsf')) > 9000)


def test_open_images(src):
    section('many images')
    small(f'{src}/0/a.iso', b'x')
    for i in range(1, 110):
        os.makedirs(f'{src}/{i}')
        os.link(f'{src}/0/a.iso', f'{src}/{i}/a.iso')
    with mounted(src, '-o', 'cache_timeout=0') as (mnt, p, _):
        for i in range(110):
            os.listdir(f'{mnt}/{i}/Stereo')
        got = {os.readlink(f'/proc/{p.pid}/fd/{fd}') for fd in os.listdir(f'/proc/{p.pid}/fd') if os.path.lexists(f'/proc/{p.pid}/fd/{fd}')}
        got = sum(x.endswith('.iso') for x in got)
        check('not all of them stay open', 40 < got <= 81, got)


def test_shares(src):
    section('shares mounted in a source')
    if not INSIDE:              # needs a mount namespace of its own: this script again, in one
        for options in (['-m'], ['-Urm']) if os.getuid() == 0 else (['-Urm'],):
            if subprocess.run(['unshare', *options, 'mount', '-t', 'tmpfs', 'x', src], capture_output=True).returncode == 0:
                r = subprocess.run(['unshare', *options, sys.executable, os.path.abspath(__file__), '--bin', BIN, '--tmp', TMP, '--only', 'shares',
                                    '--inside', *(['-v'] if VERBOSE else [])], capture_output=True, text=True)
                print(''.join(x + '\n' for x in r.stdout.splitlines() if x.startswith(('ok ', 'FAIL'))), end='')
                check('the tests in a mount namespace', r.returncode == 0, r.stdout[-300:] + r.stderr[-600:])
                return
        return print('   skipped: no mount namespaces here')

    def mount(where, *what):
        subprocess.run(['mount', *(what or ('-t', 'tmpfs', 'x')), where], check=True)

    def umount(where):
        subprocess.run(['umount', '-l', where], check=True)
    s = f'{src}/share'
    os.makedirs(s)
    mount(s)
    small(f'{s}/a/a.iso', b'x')
    small(f'{s}/local/a.iso', b'x')
    os.makedirs(f'{s}/nested')
    mount(f'{s}/nested')
    small(f'{s}/nested/n/a.iso', b'x')
    os.symlink('nested/n', f'{s}/link')
    os.symlink(f'{s}/a', f'{s}/nested/back')
    os.makedirs(f'{src}/beside')
    mount(f'{src}/beside')
    small(f'{src}/beside/b/a.iso', b'x')
    os.symlink('../beside/b', f'{s}/out')
    with mounted(s) as (mnt, _, _):
        check('a share in the source, and links across it', tree(mnt) == [f'{x}/Stereo/01. T1.dsf' for x in ('a', 'link', 'local', 'nested/back', 'nested/n')], tree(mnt))
        umount(f'{s}/nested')
        time.sleep(10.5)
        check('it drops: errors, not an empty folder', error(os.listdir, f'{mnt}/nested') == 'EIO' and error(os.stat, f'{mnt}/nested/n') == 'EIO')
        check('so does a link into it', 'link' in os.listdir(mnt) and error(os.stat, f'{mnt}/link') == 'EIO')
        check('the rest of the source goes on', os.listdir(f'{mnt}/a') == ['Stereo'])
        mount(f'{s}/nested')
        small(f'{s}/nested/n/a.iso', b'x')
        check('it is back', os.listdir(f'{mnt}/nested/n') == ['Stereo'])
        umount(f'{s}/nested')
        umount(s)
        time.sleep(10.5)
        check('the source itself drops: errors, not an empty folder', error(os.listdir, mnt) == 'EIO' and error(os.stat, f'{mnt}/a') == 'EIO')
        mount(s)
        small(f'{s}/a/a.iso', b'x')
        check('and is back', os.listdir(f'{mnt}/a') == ['Stereo'])
        # the source mounted over itself, elsewhere, and a mount point in there
        os.makedirs(f'{src}/bind')
        mount(f'{src}/bind', '--bind', s)
        os.makedirs(f'{s}/point')
        p = subprocess.Popen([BIN, s, f'{src}/bind/point'], stdout=subprocess.DEVNULL)
        time.sleep(1)
        check('a mount point in the same folder under another name', within(5, lambda: tree(f'{src}/bind/point')) is None and p.poll() is None)
        abort(connection(f'{src}/bind/point'))
        subprocess.run(['fusermount3', '-uz', f'{src}/bind/point'])
        p.kill()
        p.wait()
    umount(f'{src}/bind')
    umount(s)
    umount(f'{src}/beside')


def test_offline(src):
    section('a source that is away')
    small(f'{src}/real/s/Set/Disc 1.iso', b'x', 2, True)
    small(f'{src}/real/s/Set/Disc 2.iso', b'y', 2)
    small(f'{src}/real/s/Mix/a.iso', b'Album A')
    small(f'{src}/real/s/Mix/b.iso', b'Album B')
    open(f'{src}/real/s/Set/folder.jpg', 'w').write('jpg')
    with mounted(f'{src}/real/s') as (mnt, _, _):
        files = tree(mnt)
        dirs = sorted({os.path.dirname(f) for f in files} | {'', 'Set', 'Mix', 'Set/Stereo', 'Mix/Album A'})
        first = {f: read(f'{mnt}/{f}') for f in files}
        held = open(f'{mnt}/Set/Stereo/Disc 1/01. T1.dsf', 'rb')
        os.rename(f'{src}/real', f'{src}/away')
        # what the kernel remembers for up to 10 s doesn't count: ask for names it hasn't seen, and wait
        bad = [d for d in dirs if error(os.listdir, f'{mnt}/{d}') != 'EIO']
        check('listings give I/O errors', not bad, bad)
        time.sleep(10.5)
        bad = [(f, error(os.stat, f'{mnt}/{f}')) for f in files + dirs + ['nothing', 'Set/nothing'] if error(os.stat, f'{mnt}/{f}') != 'EIO']
        check('so do files and folders, also unknown ones', not bad, bad)
        check('an open file reads on or fails', error(held.read) in (None, 'EIO'))
        held.close()
        os.rename(f'{src}/away', f'{src}/real')
        time.sleep(0.1)
        check('back: the same tree and content', tree(mnt) == files and all(read(f'{mnt}/{f}') == first[f] for f in files))
        check('and "not found" again', error(os.stat, f'{mnt}/nothing') == 'ENOENT')
    os.rename(f'{src}/real', f'{src}/away')
    with mounted(f'{src}/real/s') as (mnt, p, _):
        check('mounted without its source', p.poll() is None and error(os.listdir, mnt) == 'EIO' and error(os.stat, f'{mnt}/Set') == 'EIO')
        os.rename(f'{src}/away', f'{src}/real')
        check('and there when it comes', tree(mnt) == files)


def test_changes(src):
    section('files that change')
    plain, other = Area([(b'T1', 150), (b'T2', 40)]), Area([(b'New', 150)], codec='stored')
    os.makedirs(f'{src}/s/A')
    iso = f'{src}/s/A/a.iso'
    write_image(iso, plain)
    os.utime(iso, (1e9, 1e9))
    with mounted(f'{src}/s') as (mnt, _, _):
        old = open(f'{mnt}/A/Stereo/01. T1.dsf', 'rb', buffering=0)
        old.read(50000)
        write_image(f'{src}/new', other, title=b'z')
        os.utime(f'{src}/new', (1e9, 1e9 + 0.5))
        os.replace(f'{src}/new', iso)
        check('replaced: the open file gives an error', error(old.read, 1000) == 'EIO')
        old.close()
        check('replaced: the new content', os.listdir(f'{mnt}/A/Stereo') == ['01. New.dsf'] and
              parse_dsf(read(f'{mnt}/A/Stereo/01. New.dsf'))[2] == other.dsd(1, 1))
        # overwritten in place, the folder stays as it is
        old = open(f'{mnt}/A/Stereo/01. New.dsf', 'rb', buffering=0)
        time.sleep(2.1)
        write_image(iso, plain)
        check('overwritten: the open file gives an error', error(old.read, 1000) == 'EIO')
        old.close()
        check('overwritten: the new content', sorted(os.listdir(f'{mnt}/A/Stereo')) == ['01. T1.dsf', '02. T2.dsf'] and
              parse_dsf(read(f'{mnt}/A/Stereo/02. T2.dsf'))[2] == plain.dsd(1, 2))
        # an image that is being filled: what is not there yet is no silence
        os.makedirs(f'{src}/s/C')
        write_image(f'{src}/s/C/c.iso', Area([(b'T1', 90)], codec='stored', lose=(50,)))
        check('gaps in a new image are errors', error(read, f'{mnt}/C/Stereo/01. T1.dsf') == 'EIO')
        os.utime(f'{src}/s/C/c.iso', (1e9, 1e9))
        check('and silence in an old one', silent(parse_dsf(read(f'{mnt}/C/Stereo/01. T1.dsf'))[2], 50, 2))
        # an image that is still being copied
        data = read(iso)
        os.makedirs(f'{src}/s/B')
        with open(f'{src}/s/B/b.iso', 'wb', buffering=0) as f:
            f.write(data[:500000])
            check('a copy begins: nothing to show yet', os.listdir(f'{mnt}/B') == [])
            f.write(data[500000:1500000])
            time.sleep(2.1)
            path = f'{mnt}/B/Stereo/01. T1.dsf'
            check('a copy goes on: the album is there, its missing audio an error', os.listdir(f'{mnt}/B') == ['Stereo'] and error(read, path) == 'EIO')
            f.write(data[1500000:])
        check('the copy is done', parse_dsf(read(path))[2] == plain.dsd(1, 1))


def test_threads(src):
    section('many readers at once')
    for i in range(6):
        os.makedirs(f'{src}/{i}')
        write_image(f'{src}/{i}/Disc 1.iso', Area([(b'T1', 140)]), Area([(b'T1', 12)], 6, 'dst'), seed=i)
    wrong = []
    with mounted(src, '-o', 'cache_timeout=1') as (mnt, _, _):
        files = [f'{mnt}/{f}' for f in tree(mnt)]
        want = {f: read(f) for f in files}
        shared = {f: os.open(f, os.O_RDONLY) for f in files}

        def work(k):
            r = random.Random(k)
            end = time.time() + 8
            while time.time() < end:
                f = r.choice(files)
                o, n = r.randrange(len(want[f])), r.choice((100, 70000))
                try:
                    if r.random() < .5:
                        got = os.pread(shared[f], n, o)             # several threads on one open file
                    else:
                        with open(f, 'rb') as h:
                            h.seek(o)
                            got = h.read(n)
                        os.listdir(os.path.dirname(f))
                    if got != want[f][o:o + n]:
                        wrong.append(f)
                    if k == 0:
                        with open(f'{src}/{r.randrange(6)}/x.txt', 'w'):
                            pass
                except OSError as e:
                    wrong.append(e)
        threads = [threading.Thread(target=work, args=(k,)) for k in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        for fd in shared.values():
            os.close(fd)
        check('all reads are right', not wrong, wrong[:3])


def test_command_line(src):
    section('command line')

    def run(*a):
        return subprocess.run([BIN, *a], capture_output=True, text=True, timeout=20).returncode
    os.makedirs(f'{src}/s/inside')
    os.makedirs(f'{src}/m')
    open(f'{src}/file', 'w').close()
    check('help', run('-h') == 0)
    version = subprocess.run([BIN, '-V'], capture_output=True, text=True).stdout.split()
    with open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'README.md')) as f:
        check('version, as in the README', version[0] == 'sacd-iso-vfs' and f'Version {version[1]}' in f.read() and run('--version') == 0, version)
    p = subprocess.Popen([BIN, f'{src}/s', f'{src}/m'], stdout=subprocess.DEVNULL)
    until(5, lambda: any(f' {src}/m ' in x for x in open('/proc/self/mountinfo')))
    abort(connection(f'{src}/m'))
    subprocess.run(['fusermount3', '-uz', f'{src}/m'], stderr=subprocess.DEVNULL)
    check('ended from outside', p.wait(20) == 0, p.returncode)
    check('refused', all(run(*a) == 1 for a in ((), (f'{src}/s',), (f'{src}/file', f'{src}/m'), (f'{src}/s', f'{src}/s/inside'),
                         (f'{src}/s/inside', src), ('-o', 'no_such_option', f'{src}/s', f'{src}/m'), ('-o', 'cache_timeout=x', f'{src}/s', f'{src}/m'),
                         ('-o', 'log_level=loud', f'{src}/s', f'{src}/m'), ('-o', 'no_stereo', '-o', 'no_multichannel', f'{src}/s', f'{src}/m'))))


def stop_properly():
    """Ended by a signal: clean up, too"""
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, lambda *_: sys.exit(1))


def main():
    global BIN, TMP, VERBOSE, INSIDE
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bin', default=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'sacd-iso-vfs'))
    ap.add_argument('--tmp', help='folder for the images (default: a new one in the system\'s temporary folder)')
    ap.add_argument('--fuzz', type=float, default=0, metavar='SECONDS')
    ap.add_argument('--only', help='run only the tests whose name contains this')
    ap.add_argument('-v', '--verbose', action='store_true', help='also list what passes')
    ap.add_argument('--inside', action='store_true', help=argparse.SUPPRESS)
    args = ap.parse_args()
    BIN, VERBOSE, INSIDE = os.path.abspath(args.bin), args.verbose, args.inside
    if not os.path.exists(BIN):
        sys.exit(f'{BIN}: not there; run make first')
    TMP = tempfile.mkdtemp(prefix='sacd-test-', dir=args.tmp)
    stop_properly()
    tests = [test_command_line, test_audio, test_tags, test_tag_limit, test_charsets, test_layout, test_names, test_own_links, test_damage, test_malformed, test_disk, test_permissions, test_idle, test_open_images, test_shares, test_offline, test_changes, test_threads]
    if args.fuzz:
        tests.append(lambda src: test_fuzz(src, args.fuzz))
    try:
        for t in tests:
            if args.only and args.only not in t.__name__ and t.__name__ != '<lambda>':
                continue
            src = tempfile.mkdtemp(prefix='src-', dir=TMP)
            t(src)
            shutil.rmtree(src)
    finally:
        shutil.rmtree(TMP, ignore_errors=True)
    print(f'{passed} checks passed, {failed} failed')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
