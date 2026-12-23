#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests of sacd-iso-vfs-sources and sacd-iso-vfs-guard. They don't touch the system, and need no root.

  test_guard.py [--bin ./sacd-iso-vfs] [--tmp DIR] [-v]

Runs copies of the two scripts in which every path is replaced by one below DIR and the waiting times are short,
with a systemctl of its own that starts and stops the real program: what the config may say, the names of the
sources, sync and prune, and what the guard does about a mount that hangs or is dead, a source that is away,
and a mount that only gives errors. Takes about a minute. Needs fusermount3.
"""
import argparse
import contextlib
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_tests as T               # noqa: E402
from run_tests import check, error, section, small, until     # noqa: E402

BARE = 0 if os.getuid() == 0 else 0o700             # mode of a mount point while nothing is mounted
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SYSTEMCTL = r'''#!/usr/bin/env python3
# A systemctl for the instances below TOP. "active" is what it was told, not whether the program lives.
import glob, os, signal, subprocess, sys, time
TOP = '@TOP@'
args = [a for a in sys.argv[1:] if not a.startswith('-')]
skip = {'ActiveState', 'ActiveEnterTimestampMonotonic', 'UnitFileState'}
cmd, units, now = args[0], [a for a in args[1:] if a not in skip], '--now' in sys.argv
open(f'{TOP}/systemctl.log', 'a').write(' '.join(sys.argv[1:]) + '\n')
f = lambda u, x: f'{TOP}/units/{u}.{x}'
name = lambda u: u.split('@')[1][:-len('.service')]
mounted = lambda u: any(f' {TOP}/mnt/{name(u)} ' in l for l in open('/proc/self/mountinfo'))

def stop(u):
    if os.path.exists(f(u, 'pid')):
        pid = int(open(f(u, 'pid')).read())
        for sig in (signal.SIGTERM, signal.SIGKILL):
            for _ in range(20):
                try: os.kill(pid, sig if _ == 0 else 0)
                except ProcessLookupError: break
                time.sleep(.05)
        os.remove(f(u, 'pid'))
    subprocess.run(['fusermount3', '-uz', f'{TOP}/mnt/{name(u)}'], stderr=subprocess.DEVNULL)

def start(u):
    stop(u)
    env = dict(os.environ)
    if os.path.exists(f'{TOP}/preload'):
        env.update(LD_PRELOAD=open(f'{TOP}/preload').read(), IO_SHIM=f'{TOP}/rules')
    code = ('import os, subprocess, sys\n'          # a grandchild, so that nobody has to wait for it
            'p = subprocess.Popen(sys.argv[2:], stdin=subprocess.DEVNULL, start_new_session=True)\n'
            'open(sys.argv[1], "w").write(str(p.pid))\nos._exit(0)')
    subprocess.run([sys.executable, '-c', code, f(u, 'pid'), sys.executable, f'{TOP}/bin/sacd-iso-vfs-sources', 'exec', name(u)],
                   stdout=open(f'{TOP}/daemon.log', 'a'), stderr=subprocess.STDOUT, env=env)
    for _ in range(100):
        if mounted(u): return 0
        time.sleep(.05)
    return 1

rc = 0
if cmd == 'list-units':
    for p in glob.glob(f'{TOP}/units/*.pid'):
        print(os.path.basename(p)[:-4], 'loaded active running')
for u in units if cmd != 'list-units' else []:
    if cmd == 'show':
        print('ActiveState=' + ('active' if os.path.exists(f(u, 'pid')) else 'inactive'))
        print('ActiveEnterTimestampMonotonic=1')
        print('UnitFileState=' + ('enabled' if os.path.exists(f'{TOP}/systemd/x.wants/{u}') else 'disabled'))
    if cmd == 'enable': open(f'{TOP}/systemd/x.wants/{u}', 'w').close()
    if cmd == 'disable' and os.path.exists(f'{TOP}/systemd/x.wants/{u}'): os.remove(f'{TOP}/systemd/x.wants/{u}')
    if cmd == 'stop' or (cmd == 'disable' and now): stop(u)
    if cmd in ('start', 'restart') or (cmd == 'enable' and now and not os.path.exists(f(u, 'pid'))): rc |= start(u)
sys.exit(rc)
'''


def install():
    """The two scripts below TOP, with every path of the system replaced"""
    for d in ('bin', 'etc', 'run', 'mnt', 'units', 'systemd/x.wants', 'systemd2'):
        os.makedirs(f'{TOP}/{d}')
    paths = (('/usr/local/bin/', f'{TOP}/bin/'), ('/etc/sacd-iso-vfs/', f'{TOP}/etc/'), ('/mnt/sacd-iso-vfs', f'{TOP}/mnt'),
             ('/run/systemd/system', f'{TOP}/systemd2'), ('/etc/systemd/system', f'{TOP}/systemd'), ('/run/sacd', f'{TOP}/run/sacd'))
    # what only root may do: allow_other, and mounting on a folder without permissions
    other = (('os.geteuid()', '0'), ("OPTS = ['-o', 'allow_other']", 'OPTS = []'), ('os.chmod(mnt, 0)', f'os.chmod(mnt, {BARE:#o})'))
    short = (('PROBE_TIMEOUT', 4), ('STARTUP_GRACE', 0), ('RESTART_GAP', 0), ('MOUNT_WAIT', 12))
    for name in ('sacd-iso-vfs-sources', 'sacd-iso-vfs-guard'):
        s = open(f'{HERE}/{name}').read()
        for a, b in paths:
            s = s.replace(a, b)
        for a, b in other if name.endswith('sources') else ():
            assert a in s, a
            s = s.replace(a, b)
        if name.endswith('guard'):
            for k, v in short:
                s, n = re.subn(rf'^{k} = \d+$', f'{k} = {v}', s, flags=re.M)
                assert n == 1, k
            s = s.replace('p.wait(timeout=20)', 'p.wait(timeout=2)')
        left = [x for x, _ in paths if x in s.replace(f'{TOP}/', '')]
        assert not left and 'geteuid' not in s, f'{name}: paths that would reach the system: {left}'
        write(f'bin/{name}', s, 0o755)
    write('bin/systemctl', SYSTEMCTL.replace('@TOP@', TOP), 0o755)
    os.symlink(T.BIN, f'{TOP}/bin/sacd-iso-vfs')
    os.environ['PATH'] = f'{TOP}/bin:' + os.environ['PATH']
    assert shutil.which('systemctl') == f'{TOP}/bin/systemctl'


def write(name, text, mode=0o644):
    with open(f'{TOP}/{name}', 'w') as f:
        f.write(text)
    os.chmod(f'{TOP}/{name}', mode)


def conf(text, age=3600):
    write('etc/sacd-iso-vfs.conf', text)
    for x in ('sacd-iso-vfs.conf', 'names'):
        with contextlib.suppress(FileNotFoundError):
            os.utime(f'{TOP}/etc/{x}', (time.time() - age,) * 2)


def run(script, *args):
    """(exit code, output) of one of the scripts"""
    r = subprocess.run([sys.executable, '-B', f'{TOP}/bin/sacd-iso-vfs-{script}', *args], capture_output=True, text=True, timeout=120)
    return r.returncode, r.stdout + r.stderr


def names():
    return {x.split('\t')[2]: x.split('\t')[0] for x in run('sources', 'list')[1].splitlines() if x.count('\t') == 2}


def units(what='pid'):
    return sorted(x.split('@')[1].split('.service')[0] for x in os.listdir(f'{TOP}/units' if what == 'pid' else f'{TOP}/systemd/x.wants'))


def restarts():
    """How often the guard restarted something since the last call"""
    n = sum(x.startswith('restart') for x in open(f'{TOP}/systemctl.log'))
    open(f'{TOP}/systemctl.log', 'w').close()
    return n


def cmdline(p):
    try:
        return open(f'/proc/{p}/cmdline').read()
    except OSError:
        return ''


def pid(name):
    return int(open(f'{TOP}/units/sacd-iso-vfs@{name}.service.pid').read())


def test_config():
    section('the config')
    check('none', run('sources', 'list')[0] == 1 and 'list your source folders' in run('sources', 'list')[1])
    for what, text in (('an unknown key', 'sources = /a\n'), ('a relative path', 'source = a\n'), ('a source twice', 'source = /a/b\nsource = /a//b/\n'),
                       ('a source in another', 'source = /a/b\noptional = /a/b/c\n'), ('the mounts in a source', f'source = {TOP}\n'),
                       ('a source in the mounts', f'source = {TOP}/mnt/x\n'), ('everything', 'source = /\n'), ('an unknown option', 'option = debug\n'),
                       ('an option that is two', 'option = no_stereo,allow_root\n')):
        conf(text)
        rc, out = run('sources', 'list')
        check(f'refused: {what}', rc == 1 and 'sacd-iso-vfs.conf' in out and 'Traceback' not in out, (rc, out))
    conf('﻿# comment\n\nsource = /a/With # and#hash # comment\n  OPTIONAL=/b/x\noption = cache_timeout=60\n')
    check('comments, a BOM, spaces', run('sources', 'list')[1].splitlines()[-1].endswith('\toptional\t/b/x') and '/a/With' in names(), run('sources', 'list'))
    write('etc/sacd-iso-vfs.conf', '')
    with open(f'{TOP}/etc/sacd-iso-vfs.conf', 'wb') as f:
        f.write(b'source = /a/\xff\n')
    check('not UTF-8', run('sources', 'list')[0] == 1 and 'UTF-8' in run('sources', 'list')[1])


def test_names():
    section('names')
    conf('source = /srv-x/Music/SACD ISOs\nsource = /srv-x/music/sacd isos\nsource = /srv-x/Jazz\nsource = /srv-x/Björk/Größe\nsource = /srv-x/日本\nsource = /srv-x/中国\n')
    n = names()
    got = [n[x] for x in n]
    check('from the path', got[:3] == ['root-music-sacd_isos', 'root-music-sacd_isos-2', 'root-srv-x-jazz'] and got[3].startswith('root-bjork-gro_e_x') and
          got[4] != got[5] and all(re.fullmatch(r'[a-z0-9_.-]{1,200}', x) for x in got), got)
    check('listing them stores nothing', not os.path.exists(f'{TOP}/etc/names'))


def test_sync(a, b):
    section('sync, prune')
    conf(f'source = {a}\noptional = {b}\noption = cache_timeout=60\n')
    n = names()
    rc, out = run('sources', 'sync')
    check('both run', rc == 0 and units() == units('wants') == sorted(n.values()) and all('Stereo' in os.listdir(f'{TOP}/mnt/{x}/album') for x in n.values()), out)
    check('names are stored', open(f'{TOP}/etc/names').read() == f'{n[a]}\t{a}\n{n[b]}\t{b}\n')
    pids = [pid(x) for x in n.values()]
    check('again: nothing changes', run('sources', 'sync')[0] == 0 and pids == [pid(x) for x in n.values()])
    # taken out of the config without a sync: the guard stops it, but only when the config has settled
    conf(f'optional = {b}\n', age=5)
    run('guard')
    check('a config that was changed just now is left alone', units() == sorted(n.values()))
    conf('', age=3600)
    run('guard')
    check('one that lists nothing, too', units() == sorted(n.values()))
    conf(f'optional = {b}\n')
    run('guard')
    check('the guard stops a source that is gone, but leaves it enabled', units() == [n[b]] and units('wants') == sorted(n.values()), units())
    rc, out = run('sources', 'sync')
    check('sync disables it and removes its folder', units('wants') == [n[b]] and os.listdir(f'{TOP}/mnt') == [n[b]], out)
    conf(f'optional = {b}\nsource = {os.path.dirname(a)}/{os.path.basename(a).lower()}\n')
    check('its name stays reserved', names()[f'{os.path.dirname(a)}/{os.path.basename(a).lower()}'] == n[a] + '-2', names())
    conf(f'source = {b}\nsource = {a}\n')
    check('and comes back with it', names() == {a: n[a], b: n[b]})
    os.rename(f'{TOP}/etc/names', f'{TOP}/names')
    rc, out = run('sources', 'sync')
    check('lost names stop a sync', rc == 1 and 'names is missing' in out and units() == [n[b]], out)
    os.rename(f'{TOP}/names', f'{TOP}/etc/names')
    # a folder that isn't mounted refuses everybody but root
    subprocess.run(['systemctl', 'stop', f'sacd-iso-vfs@{n[b]}.service'])
    check('the bare folder has no permissions', os.stat(f'{TOP}/mnt/{n[b]}').st_mode & 0o7777 == BARE)
    conf(f'source = {a}\n')
    rc, out = run('sources', 'sync')
    check('one source runs', rc == 0 and units() == [n[a]] and os.listdir(f'{TOP}/mnt') == [n[a]], out)
    return n[a]


def test_guard(src, name):
    section('the guard')
    mnt = f'{TOP}/mnt/{name}'
    restarts()
    out = run('guard')[1] + run('guard')[1]
    check('all is well: it says nothing and does nothing', out == '' and restarts() == 0, out)
    os.kill(pid(name), signal.SIGSTOP)
    out = run('guard')[1]
    check('a mount that hangs: not at once', restarts() == 0 and 'hung' in out, out)
    out = run('guard')[1]
    check('the second time it is restarted, and works', restarts() == 1 and 'mount back' in out and error(os.listdir, mnt) is None, out)
    T.abort(T.connection(mnt))
    until(5, lambda: error(os.listdir, mnt) == 'ENOTCONN')
    out = run('guard')[1] + run('guard')[1]
    check('a dead mount is restarted', restarts() == 1 and error(os.listdir, mnt) is None and 'answers with an error' not in out, out)
    subprocess.run(['fusermount3', '-uz', mnt])
    out = run('guard')[1] + run('guard')[1]
    check('so is one that is not mounted', restarts() == 1 and error(os.listdir, mnt) is None, out)
    # the source is away
    os.rename(src, src + '.away')
    out = [run('guard')[1] for _ in range(4)]
    check('a source that is away: said once, no restart', restarts() == 0 and 'source offline' in out[0] and out[1:] == [''] * 3, out)
    os.rename(src + '.away', src)
    out = run('guard')[1]
    check('it is back', restarts() == 0 and 'source is back' in out, out)
    subprocess.run(['fusermount3', '-uz', mnt])
    os.rename(src, src + '.away')
    out = [run('guard')[1] for _ in range(3)]
    check('neither is there one without a mount', restarts() == 0 and 'source offline' in out[0] and out[1:] == [''] * 2, out)
    # an unmounted share leaves an empty folder: that is no source either
    os.makedirs(src)
    run('guard')
    write('run/sacd-iso-vfs-guard.json', '{}')
    out = [run('guard')[1] for _ in range(3)]
    check('nor with an empty source', restarts() == 0 and 'source offline' in out[0] and out[1:] == [''] * 2, out)
    os.rmdir(src)
    os.rename(src + '.away', src)
    subprocess.run(['systemctl', 'start', f'sacd-iso-vfs@{name}.service'])
    run('guard')
    restarts()
    # a config that can't be read: what runs is watched on
    good = open(f'{TOP}/etc/sacd-iso-vfs.conf').read()
    conf('nonsense\n')
    os.kill(pid(name), signal.SIGSTOP)
    out = run('guard')[1] + run('guard')[1]
    check('a broken config: it is said once, and the guard goes on', restarts() == 1 and out.count('source list:') == 1 and units() == [name], out)
    conf(good)                  # (nothing can be started with a broken one)
    subprocess.run(['systemctl', 'restart', f'sacd-iso-vfs@{name}.service'])
    check('with a good one it runs again', 'mount ok again' in run('guard')[1])
    # the mount works, but answers with an error: none of the ISOs in its top folder can be read
    so = T.io_shim()
    if not so:
        return print('   the rest skipped: no C compiler')
    for x in ('one', 'two'):
        small(f'{src}/{x}.iso', x.encode())
        os.utime(f'{src}/{x}.iso', (1e9, 1e9))
    write('rules', f'read {src} 0\n')
    write('preload', f'{os.environ.get("LD_PRELOAD_FIRST", "")}:{so}'.lstrip(':'))
    subprocess.run(['systemctl', 'restart', f'sacd-iso-vfs@{name}.service'])
    restarts()
    out = ''.join(run('guard')[1] for _ in range(6))
    check('a mount that gives an error: one restart, no more', error(os.listdir, mnt) == 'EIO' and restarts() == 1 and 'not trying that again' in out, out)
    write('rules', '')
    until(30, lambda: error(os.listdir, mnt) is None)
    out = run('guard')[1]
    check('until it is over', restarts() == 0 and 'mount ok again' in out, out)


def main():
    global TOP
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bin', default=f'{HERE}/sacd-iso-vfs')
    ap.add_argument('--tmp', help='folder to work in (default: a new one in the system\'s temporary folder)')
    ap.add_argument('-v', '--verbose', action='store_true', help='also list what passes')
    args = ap.parse_args()
    T.BIN, T.VERBOSE = os.path.abspath(args.bin), args.verbose
    if not os.path.exists(T.BIN):
        sys.exit(f'{T.BIN}: not there; run make first')
    TOP = T.TMP = os.path.realpath(tempfile.mkdtemp(prefix='sacd-guard-', dir=args.tmp))
    T.stop_properly()
    try:
        install()
        a, b = f'{TOP}/src/SACD ISOs', f'{TOP}/src/More'
        small(f'{a}/album/Disc 1.iso', b'A')
        small(f'{b}/album/Disc 1.iso', b'B')
        test_config()
        test_names()
        test_guard(a, test_sync(a, b))
    finally:
        for x in os.listdir(f'{TOP}/units'):
            subprocess.run([f'{TOP}/bin/systemctl', 'stop', x[:-len('.pid')]])
        shutil.rmtree(TOP, ignore_errors=True)
        check('nothing is left', not os.path.exists(TOP) and TOP not in open('/proc/self/mountinfo').read() and until(5, lambda: not any(
              f'{TOP}/' in cmdline(p) for p in os.listdir('/proc') if p.isdigit() and int(p) != os.getpid())))
    print(f'{T.passed} checks passed, {T.failed} failed')
    return 1 if T.failed else 0


if __name__ == '__main__':
    sys.exit(main())
