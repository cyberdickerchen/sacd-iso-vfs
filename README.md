# sacd-iso-vfs

Play SACD ISO images with software that only knows DSF files.

`sacd-iso-vfs` is a read-only FUSE filesystem for Linux. Point it at a folder of SACD ISOs, and a second folder
appears in which every disc is an album of ordinary `.dsf` files, stereo and multichannel. They are decoded while
they are being read: nothing is extracted, there is no second copy, and the ISOs are never touched.

Version 0.9.1.

- **Every track as DSF**, both areas of the disc, DST compression decoded while reading. The audio is
  bit-identical to `sacd_extract`'s in every comparison made (see
  [what it has been tested with](#what-it-has-been-tested-with)).
- **Albums, not discs:** multi-disc sets are grouped, whatever the discs say about themselves.
- **Covers and booklets** next to an ISO appear in its track folders.
- **`tags.txt`** next to an ISO corrects or completes the tags.
- **Several source folders**, each in its own process, so an offline share affects only its own albums.

It doesn't rip discs or remove any protection: it reads ISO images you already have.

It is derived from `sacd-vfs` in [DSD-Nexus](https://github.com/wichers/dsd-nexus) by Alexander Wichers,
with a corrected DST decoder and a different folder layout; see `NOTICE`.

## Installation

It needs Linux 5.8 and libfuse 3.12 or newer. It was built and tested on Debian 13 (x86-64). Other distributions should
work but are untested, and so are the included settings for ARM and RISC-V. (It builds and passes its tests in a Fedora 45
container. Install `glibc-gconv-extra` there, or Japanese and other Asian titles can't be read.)

```sh
sudo apt install git build-essential pkg-config libfuse3-dev  # to build
sudo apt install fuse3 python3                                # to run

git clone https://github.com/cyberdickerchen/sacd-iso-vfs.git
cd sacd-iso-vfs
make
```

To try it without installing anything, mount a folder by hand:

```sh
mkdir /tmp/view
./sacd-iso-vfs ~/Music/SACD /tmp/view        # stays in the foreground
fusermount3 -u /tmp/view                     # in another terminal, to end it
```

To have it running permanently, install the systemd units:

```sh
sudo make install                                      # to /usr/local, or PREFIX=...
sudo editor /etc/sacd-iso-vfs/sacd-iso-vfs.conf        # list your folders, see below
sudo systemctl daemon-reload
sudo systemctl enable --now sacd-iso-vfs.target
sudo sacd-iso-vfs-sources sync                         # mounts every folder in the list
sudo systemctl enable --now sacd-iso-vfs-guard.timer
```

The result is under `/mnt/sacd-iso-vfs/`, one folder per source. Use that as the music folder in your media server or
player, but read [When paths change](#when-paths-change) first.

## Configuration

`/etc/sacd-iso-vfs/sacd-iso-vfs.conf`:

```
source   = /srv/music/SACD           # one line per folder
optional = /mnt/nas/Music/SACD       # the same, for one that may be offline

#option  = no_multichannel           # only stereo, or no_stereo for only multichannel
```

- After changing the list of folders, run `sudo sacd-iso-vfs-sources sync`. After changing an `option`,
  `sudo systemctl restart sacd-iso-vfs.target`.
- `optional` only means that the guard doesn't log it as a failure when the folder is away.
- If a folder gives only I/O errors, `journalctl -u 'sacd-iso-vfs@*'` says why.
- A disc that has only one of the two areas is always shown. Two more options: `cache_timeout=N` closes an ISO that was
  not used for N seconds (default 300), and `log_level=L` takes `quiet`, `error`, `warning`, `info` (default), `verbose`,
  `debug` or `trace`.
- `#` starts a comment at the beginning of a line or after a space; `/music/#1 Hits` is fine.
- Every source has its own process, so a dead network share doesn't affect the others. For the same reason, list each
  network share separately, and list a folder *inside* the share, not its mount point: an unmounted mount point is just an
  empty folder.
- Sources can't contain each other or `/mnt/sacd-iso-vfs`.

### Names of the sources

A source appears as `<mount>-<parent>-<folder>`, in lower case and with `_` for spaces and special characters:

```
/mnt/usb_ssd/Music/SACD ISOs  ->  /mnt/sacd-iso-vfs/usb_ssd-music-sacd_isos
/srv/music/SACD               ->  /mnt/sacd-iso-vfs/root-music-sacd
```

`<mount>` is the last part of the mount point the folder is on (`root` for `/`); `<parent>` is left out when it
is the mount point itself. Accents are dropped; a part with letters that have no plain Latin form gets a short
hash instead, so that different names stay different. A clash gets `-2`.

Music libraries remember files by their path, so a name never changes once it is given, and isn't handed to
another source later. The names are kept in `/etc/sacd-iso-vfs/names`; delete a line there to free one.
Add a network share while it is mounted, unless it is in `/etc/fstab`: otherwise its name is made as if it
were on `/`. `sacd-iso-vfs-sources list` shows them all.

## Folder layout

Each folder that holds ISOs is laid out on its own, so different conventions
can be mixed in one collection. Detection is automatic; nothing to configure.

**1. One album per folder, discs named `Disc N.iso` (recommended)**

```
Mahler/Symphony No. 2  Bernstein/Disc 1.iso          Mahler/Symphony No. 2  Bernstein/Stereo/Disc 1/01. ….dsf
                                /Disc 2.iso    →                                         /Stereo/Disc 2/…
                                /tags.txt                                                /Multi-channel/Disc 1/…
                                /folder.jpg                                              /Multi-channel/Disc 2/…
Toto/1982 - Toto IV/Disc 1.iso                 →     Toto/1982 - Toto IV/Stereo/01. Rosanna.dsf
                                                                        /Multi-channel/…
```

The folder is the album, whatever the discs say about themselves. This is the
most reliable form: the set information on SACDs is often wrong (two-disc
releases where every disc says "disc 1 of 1", single releases numbered as part
of a larger box, disc titles ending in "- CD2", a different catalog number per
disc).

**2. One album per folder, other file names**

```
Toto IV (2003 SACD)/toto_iv.iso                →     Toto IV (2003 SACD)/Stereo/…, /Multi-channel/…
Don Giovanni/dg-1.iso, dg-2.iso, dg-3.iso      →     Don Giovanni/Stereo/Disc 1…3/…
```

When all ISOs in a folder belong to the same album (same album title from the
disc, ignoring "Disc 1"/"CD 2" suffixes, and the same set size), the folder is
the album. Discs are ordered by their set sequence number when that is usable,
otherwise by file name (`ring-2` before `ring-10`).

**3. Several albums in one folder**

```
Other ISOs/rumours.iso                         →     Other ISOs/Rumours/Stereo/…
          /walkuere-1.iso … walkuere-4.iso     →     Other ISOs/Wagner_ Die Walkure/Stereo/Disc 1…4/…
          /kind_of_blue.iso                    →     Other ISOs/Kind of Blue/Stereo/…
```

Each album gets a virtual subfolder named after the album title on the disc. Different albums of the same
title get their (first) file name added, all of them: `Greatest Hits (abba)`, `Greatest Hits (queen)`.
Two releases of the same album (same title, artist and set size) in one folder look like one larger set:
keep them in folders of their own.
If the discs' set information is wrong, move such a set into its own folder
(case 1); `tags.txt` applies to a whole folder and cannot split it.

In cases 2 and 3 the disc number (`TPOS`, e.g. 2/3) and one shared album title
are written into the tags; in case 1 the number, and the shared title if the titles differ only in the
disc ("..., CD 1", "..., CD 2").

A set with discs missing is numbered by what is there, in the right order (discs 1 and 3 of 3 become
`Disc 1` and `Disc 2`). Files named `Disc N.iso` keep their numbers.

### When paths change

Music libraries know an album by its path: play counts, edits and playlists hang on it. Here, the path also
depends on what else is in the folder, so **arrange the folders before you add them to a library**:

- A second ISO in a folder moves the first one: from `Stereo/` to `Stereo/Disc 1/`, or, if they are
  different albums, to `<album title>/Stereo/`.
- A second album of the same title in a folder renames the first one (`Greatest Hits` becomes
  `Greatest Hits (abba)`).
- Adding a missing disc to a set can change the numbers of the others.

The stable form is **one folder per album, with the discs named `Disc 1.iso`, `Disc 2.iso`, ...** Then only one
thing can change: when a second disc is added to a single one, that one moves from `Stereo/` to
`Stereo/Disc 1/`.

### An ISO that can't be read

SACDs hold several copies of their tables of contents; when one is damaged or unreadable (a bad spot
on the disk), another one is used. If only one area's tables are lost, the other area is still shown.

An ISO that can't be read at all doesn't hide the others. It keeps a place of its own, which gives I/O
errors, and is tried again every minute while someone asks for it. If it was read within the last day,
since the start, the layout stays as it was. Otherwise it is placed like this in cases 2 and 3:

- with the album whose files have the same name but for the numbers (`ring-2.iso` with `ring-1.iso`),
- else with the only set in the folder that has discs missing, going by the set size on its other discs;
  in both cases it is the first `Disc N` that is free, and the others keep their numbers,
- else as an album of its own, named after its file.

If that guess is wrong, albums move once the ISO can be read again: with files named `Disc N.iso` (case 1)
that can't happen. When the other ISOs in the folder can't be read either (up to three are tried), the
folder itself gives I/O errors (in cases 2 and 3).

### Why this layout

Many media servers treat several discs as one album only when the tracks are directly in folders like `Disc 1` or `CD1`
below one album folder. With the area above the disc folders, `Stereo` and `Multi-channel` each form a complete album:
two versions of the same one.

## Covers and booklets

Images and PDFs next to the ISO (`jpg jpeg png gif bmp webp tif tiff pdf`) also
appear in every area and disc folder, because many programs only look next to
the tracks. Those in a `Scans/` subfolder
appear as `Scans - <name>`. With several albums in one folder (case 3), every album gets all images of
the folder: nothing tells which belongs to which.

Everything else in a source is shown where it is, unchanged and read-only: other files (`tags.txt`,
notes, FLAC files, ...) and folders, but not the `.iso` files.

## `tags.txt`

A plain UTF-8 text file next to the ISO(s) overrides the tags from the disc.
Anything not set stays as on the disc.

```
# comments start with #
album = Mahler: Symphony No. 2 in C minor "Resurrection"
albumartist = Leonard Bernstein / New York Philharmonic
artist = Leonard Bernstein / New York Philharmonic
composer = Gustav Mahler
conductor = Leonard Bernstein
year = 1963
genre = Classical

[disc 1]
track 1 title = I. Allegro maestoso

[disc 2]
track 2 title = IV. Urlicht
track 2 artist = Jennie Tourel / Leonard Bernstein / New York Philharmonic
```

- Keys: `album`, `albumartist`, `artist`, `composer`, `conductor`, `year`,
  `genre`, `title` (only with `track N`), `disc`. Keys, `track` and `[disc N]`
  are case-insensitive.
- `[disc N]` starts a section for one disc; `track N <key> = …` sets one track
  (before any `[disc]` section: that track number on every disc). The most
  specific value wins (album-wide < disc < track < disc + track).
- Several artists: use the separator that your software splits at, often ` / `.
- Disc number and count come from the layout (`Disc N.iso`, or the grouping
  described above) unless set here.
- Stereo and multichannel files get the same tags.
- An edit is picked up on the next open of a file; the virtual files take the
  newest of the ISO's and the `tags.txt`'s modification time, so a rescan sees
  them as changed.
- Robust against faulty files: a missing or empty file means the disc's own
  tags; a UTF-8 BOM is ignored; text that is not UTF-8 is read as
  Windows-1252; lines with unknown keys, bad track numbers, empty
  values and values over 511 bytes are skipped, and the first ten logged when the file is read (at first use
  and after each change). Values after the 4096th are ignored. If the values would make a
  track's tag larger than 16 KB, that track keeps the disc's tags. Both are logged.
- A `tags.txt` that can't be read (an I/O error) gives I/O errors for the tracks:
  other tags would look like a change.

## Who can read the files

The services run as root, and the mounted folders are readable for everybody, so that a media server with its own user
account can use them. **That means every local user can read every listed source**, whatever the permissions of the
original folder are. Don't list a folder that some users must not see. Symlinks that lead out of a source are hidden for
this reason.

When you start the program by hand as a normal user, only you can read the mount. Add `-o allow_other` to change that,
which needs `user_allow_other` in `/etc/fuse.conf`.

## Offline sources and changed files

While a source can't be reached (a share drops, a server reboots, it isn't there yet at boot), its folders and files give
I/O errors. They don't look empty or deleted, because many programs would then remove the albums from their library, and a
track that is being read doesn't go on as silence. When the source is back, everything works again by itself. Still, don't
run a "remove missing files" clean-up while a source is offline. A source that hangs instead of failing makes its own mount
hang, and nothing else.

A share that is mounted *inside* a source gives I/O errors, too, when it drops, but only if it was seen mounted since the
start. It is better to list it as a source of its own.

An ISO that is still being copied appears as soon as its tables of contents are there; reading what is missing is an I/O
error, and so is anything behind the end of an ISO that was cut off. A file that is replaced while it is being played gives
an error until it is opened again. Files that the program may not read, on a share that doesn't let root in for example, are
shown but give errors, and the log says so once.

FUSE can't send change notifications, so software that watches folders won't notice new ISOs or an edited `tags.txt` by
itself: start its rescan by hand. After editing a `tags.txt`, wait 10 seconds first: until then the old file date and size may
still be shown.

## The guard

systemd restarts an instance that crashes. `sacd-iso-vfs-guard` (a timer, every 2 minutes) looks for one that is
alive but doesn't answer: it lists each mount and reads a piece of one track, with a time limit. If that hangs twice in a
row, it cuts this one FUSE connection and restarts the instance. It never touches other mounts, and it waits when
the source itself is what doesn't answer.

It also stops the instance of a source that was removed from the configuration without `sync`. Its messages are in
`journalctl -u sacd-iso-vfs-guard`. To check, it reads one track every 2
minutes, so one ISO per source stays open.

## Media servers: start order and Docker

If a service should find the folders at boot, let it start after them:

```sh
sudo systemctl edit sacd-iso-vfs@.service
#   [Unit]
#   Before=jellyfin.service
```

In Docker, bind the folder with propagation. Without it, a source mounted after the container started looks empty
inside: `-v /mnt/sacd-iso-vfs:/music:ro,rslave` (compose: `bind: {propagation: rslave}`).

## Other details

- Only SACD images are used; other `.iso` files (DVD images, ...) in a folder
  are ignored (with a line in the log) and do not change its layout.
- The layout of a folder is kept until the folder or one of its ISOs changes
  (size or modification time).
- A real folder named `Stereo` or `Multi-channel` next to ISOs is hidden by
  the virtual one (not in case 3).
- A damaged frame (one that can't be read, found or decoded while the rest of the
  image can) becomes one frame of DSD silence (13 ms) with a warning in the log;
  the rest of the track stays correct and at the right position. If the disk goes on
  giving errors for more than a second of audio, that is an I/O error instead. DST has no
  checksum, so some damage decodes without an error and is heard as a short noise.
- The same position in a file always gives the same bytes (or an error), however it is reached.
  Reads are serialised per open file, so tools that read one file from
  several threads or via `sendfile`/splice (`cp`, Samba, ...) get correct
  data.
- Tags from the disc: title, artist, album, album artist, composer, songwriter,
  publisher, copyright, ISRC, genre, date, track and disc number; arranger,
  performer and messages as `TXXX`. A text longer than 1000 bytes is cut; what the disc
  leaves open ("disc 0 of 0", "genre not defined") is left out.

## Limitations

- Linux only (FUSE 3). Read-only: tags are changed in `tags.txt`, not through the mount.
- Decoding uses one thread per open file. A 6-channel DST stream needs about a quarter of one CPU
  core, and several streams play at once.
- A symlink that leads out of the source is hidden, because the mount would show its target to every
  user, and so is one into a folder that the program has no permission for. Symlinks to ISOs, files and
  folders inside the same source work, folder links up to two inside each other. A folder symlink that
  loops (pointing to itself, to an ancestor, or to a folder it was reached through) is hidden, so the
  mount can't become an endless tree.
- A symlink is only followed as far as it stays on the filesystems the source itself is reached through,
  or in the source. One that leads into a mount of this program (this one or another source's) is hidden:
  the filesystem would wait for itself. A symlink whose target can't be read right now is shown, and
  gives I/O errors.
- Only regular files and folders are shown: no pipes, sockets or devices.
- A mount point inside its own source is refused (the mount would read itself), including through
  symlinks.
- It always runs in the foreground; the systemd units take care of that.

## What it has been tested with

- 121 real discs: DST and plain DSD, stereo and 5.0/5.1, images with sectors of 2048 and of 2064 bytes, on
  Debian 13, x86-64.
- The track lists and texts of 119 of them were compared with `sacd_extract`'s.
- The audio of several whole discs, and of samples from many others, was compared with `sacd_extract`'s, bit
  by bit.
- Synthetic images, with the tests below.

Not tested, or known:

- Real NFS and SMB shares, exFAT disks, and other CPUs are not tested.
- Japanese, Korean and Chinese discs were only tested as synthetic images.
- A failed memory allocation inside the ID3 library ends the process; systemd starts it again.

## Testing

```sh
tests/run_tests.py                 # as any user, nothing needs to be installed; about 2 minutes
tests/run_tests.py --fuzz 60       # plus a minute of images with random damage
```

`tests/test_guard.py` tests the guard and the sources script: copies of them with other paths and a fake
`systemctl`, so it doesn't touch the system. It takes about a minute, and can be run as any user, too.

`run_tests.py` needs no SACD: `tests/make_sacd.py` makes small synthetic images from random data (plain
DSD and DST, stereo and multichannel, all sector sizes, sets of discs, texts), including a small DST
encoder. The tests mount them and compare the audio of every track with that data, bit by bit, and check
random reads, tags, `tags.txt`, the three layouts, links (also into the mount), damaged and malformed
images, a disk that fails or is slow (`tests/io_shim.c`, needs a C compiler), a source that hangs or goes
away, shares mounted in a source (needs `unshare`), and files that change. For a sanitizer build:
`make clean; make HARDEN= CFLAGS="-O1 -g -fsanitize=address,undefined"`, then run the tests with
`LD_PRELOAD_FIRST=$(gcc -print-file-name=libasan.so)`.

`tests/verify_disc.py` compares every track of a real disc with `sacd_extract`'s decode of it (from
[sacd-ripper](https://github.com/sacd-ripper/sacd-ripper), not included):

```sh
tests/verify_disc.py "/srv/music/SACD/Album/Disc 1.iso" "/mnt/sacd-iso-vfs/root-music-sacd/Album" --tmp /big/disk/tmp
```

It needs free space for the extracted disc (up to about 15 GB) and deletes it afterwards.

## Upgrading and uninstalling

```sh
git pull && make
sudo make install                                    # keeps the configuration and the names
sudo systemctl daemon-reload
sudo systemctl restart sacd-iso-vfs.target
```

```sh
sudo make uninstall                                  # with the same PREFIX= as at installation
sudo rm -rf /etc/sacd-iso-vfs
```

`make uninstall` also removes your drop-ins for `sacd-iso-vfs@.service`.

## Related

- [audio-format-vfs](https://github.com/cyberdickerchen/audio-format-vfs) does the same for Musepack, Opus, WMA and
  WavPack DSD files, which appear as WAV and DSF.
- [DSD-Nexus](https://github.com/wichers/dsd-nexus) by Alexander Wichers is where this program comes from. It has more tools
  for DSD and SACD. Please report problems with `sacd-iso-vfs` here, not there.

## Licence

LGPL-2.1-or-later, without any warranty; see `LICENSE`. The origins and the licences of bundled parts are in `NOTICE`.
