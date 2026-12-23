# sacd-iso-vfs

SACD ISO images as DSF files, for music players and servers: no extracting, no second copy.

A read-only FUSE filesystem for Linux that shows a folder of SACD ISOs as folders of DSF files, stereo
and multichannel, decoded on demand. Your ISOs are only ever read.

Version 0.9, the first public release.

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

## Requirements

Debian 13; other systems with Linux 5.8, libfuse 3.12 or newer should work but are untested:

```sh
sudo apt install build-essential pkg-config libfuse3-dev      # build
sudo apt install fuse3 python3                                # run
```

It needs Linux 5.8 and libfuse 3.12 or newer. Built and tested on x86-64. Settings for other CPUs (ARM, RISC-V) are included but untested.

## Install

```sh
git clone https://github.com/cyberdickerchen/sacd-iso-vfs && cd sacd-iso-vfs
make
sudo make install          # programs to /usr/local/bin (or PREFIX=...), units to /etc/systemd/system,
                           # /etc/sacd-iso-vfs/sacd-iso-vfs.conf if there is none yet
sudo editor /etc/sacd-iso-vfs/sacd-iso-vfs.conf        # list your source folders
sudo systemctl daemon-reload
sudo systemctl enable --now sacd-iso-vfs.target
sudo sacd-iso-vfs-sources sync                         # start one instance per source
sudo systemctl enable --now sacd-iso-vfs-guard.timer
```

Then add `/mnt/sacd-iso-vfs` to your player's library once. New sources appear below it.

After changing the source list, run `sacd-iso-vfs-sources sync` again. It starts new instances, stops
and disables removed ones, and exits with an error if an instance failed to start. A source that is
offline counts as started: it is served as soon as it is there. If you forget it after removing a
source, the guard stops that source's instance a few minutes later; new sources start only with `sync`.

To try it without installing: `./sacd-iso-vfs /path/to/ISOs /some/empty/folder`, and
`fusermount3 -u /some/empty/folder` to end it. Add `-o allow_other` to let other users read it; if you
aren't root, that needs the line `user_allow_other` in `/etc/fuse.conf`.

## Configuration

`/etc/sacd-iso-vfs/sacd-iso-vfs.conf`:

```
source   = /srv/music/SACD           # expected to be there: the guard logs it as a failure when not
optional = /mnt/nas/Music/SACD       # may be offline (a network share): not counted as a failure

option = no_multichannel             # optional: only stereo; or no_stereo
```

Other options: `cache_timeout=N` closes an ISO that was not used for N seconds (default 300), `log_level=L`
with `quiet`, `error`, `warning`, `info` (default), `verbose`, `debug` or `trace`. (The guard reads one
track every 2 minutes, so one ISO per source stays open.)

`#` starts a comment at the beginning of a line or after a space, so a path can contain `#` but
not ` #`. After changing an `option`, run `sudo systemctl restart sacd-iso-vfs.target`.

Each source gets its own process (`sacd-iso-vfs@<name>.service`), so a hanging or offline
source affects only itself. If the source folder is itself a mount point and its share isn't mounted at
the start, its empty folder is still there and the mount looks empty: list a folder inside the share
instead. A share that is mounted *inside* a source folder is shown as a part of it. When it drops, its
folder gives I/O errors, not an empty listing, but only if it was seen mounted since the instance started:
better list each share as a source of its own. (After taking such a mount away for good, restart the
instance.) A source can't be listed twice or inside another one, and it must not contain
`/mnt/sacd-iso-vfs` (so not `/mnt` or `/`): the filesystem would read its own mount.

Names are `<mount>-<parent>-<folder>`, lower case, with spaces and any other character outside
`a-z 0-9 _ . -` as `_`: the last part of the mount point the folder lives on (`root` for `/`; mount
points come from `/proc/self/mountinfo` and `/etc/fstab`, so an offline share keeps its name), the
folder holding it (left out when that is the mount point) and the folder itself. Accents are
dropped (`Ä` → `a`). A part that loses letters which have no plain Latin form (Cyrillic, Japanese,
but also `ø`, `ß`) keeps what is left and gets `x` and a short hash, so different names stay
different (`Björk` → `bjork`, `Bjørk` → `bj_rk_x…`). Names are at most 200 characters. Examples:

```
/mnt/usb_ssd/Music/SACD ISOs  ->  /mnt/sacd-iso-vfs/usb_ssd-music-sacd_isos
/srv/music/SACD               ->  /mnt/sacd-iso-vfs/root-music-sacd
```

`sync` stores each name once derived (`/etc/sacd-iso-vfs/names`, `name<TAB>path`), because it
is part of every path your player keeps: it doesn't change when a share happens to be offline, or
when another source is removed. A name that clashes with an existing one gets `-2`, `-3`. The names
of removed sources stay reserved, so a new source never takes over paths your player still holds
for an old one; delete a line there to free its name (`sync` only ever adds lines). Add a network
share that is mounted outside `/etc/fstab` (a `.mount` unit, gvfs) while it is online, or its name is derived as if it were on `/`.

`sacd-iso-vfs-sources list` shows the names, `systemctl restart sacd-iso-vfs.target`
restarts all instances.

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

A player knows an album by its path: play counts, edits and playlists hang on it. The path of an album
depends on what else is in its folder, so **arrange the folders before you add them to a player**:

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

Many music servers group a multi-disc set only when each disc's tracks sit directly in a
folder named like `Disc 1` / `CD1` under one album folder. With the area folder above the disc
folders, `Stereo` and `Multi-channel` each form one complete album, which servers can show as two
versions of it.

## Covers and booklets

Images and PDFs next to the ISO (`jpg jpeg png gif bmp webp tif tiff pdf`) also
appear in every area and disc folder, because many players take cover art
and booklets only from the folder the tracks are in. Those in a `Scans/` subfolder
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
- Several artists: use the separator your player splits at, often ` / `.
- Disc number and count come from the layout (`Disc N.iso`, or the grouping
  described above) unless set here.
- Stereo and multichannel files get the same tags.
- An edit is picked up on the next open of a file; the virtual files take the
  newest of the ISO's and the `tags.txt`'s modification time, so a rescan sees
  them as changed.
- Robust against faulty files: a missing or empty file means the disc's own
  tags; a UTF-8 BOM is ignored; text that is not UTF-8 is read as
  Windows-1252; lines with unknown keys, bad track numbers, empty or overlong
  values are skipped, and the first ten logged when the file is read (at first use
  and after each change). Values after the 4096th are ignored. If the values would make a
  track's tag larger than 16 KB, that track keeps the disc's tags. Both are logged.
- A `tags.txt` that can't be read (an I/O error) gives I/O errors for the tracks:
  other tags would look like a change.

## Who can read the mount

The instances run as root and mount with `allow_other`, so that a player running as its own user can
read them. **Every listed source is therefore readable by every local user**, whatever the
permissions of the source folder say. Don't list a folder that some users must not see.

## When a source goes offline

While a source can't be reached (a share drops, a server reboots, it isn't there yet at boot), its
folders and files give I/O errors. They don't look empty or deleted, so that a player doesn't take the
music for removed, and a track that is being read doesn't go on as silence. The mount works again by
itself once the source is back. A source that hangs instead makes its mount hang, and nothing else.

An instance mounts without waiting for its source. While it doesn't run, its bare folder below
`/mnt/sacd-iso-vfs` has no permissions (mode 000): a player that isn't root is refused, instead of finding
it empty.

A file that is replaced or changed while a player has it open gives an I/O error until it is opened
again; then it has the new content. An ISO that is still being copied appears as soon as its tables of
contents are there; reading what is still missing is an I/O error. So is anything behind the end of an
ISO that was cut off.

A file or folder that the program has no permission to read (on a share that doesn't let root in, say) is
shown and gives I/O errors, and the log says so once.

## The guard

`sacd-iso-vfs-guard` runs every 2 minutes (`sacd-iso-vfs-guard.timer`). systemd
already restarts a crashed instance; the guard handles one that is alive but hangs. Per instance it
lists the mount and reads 64 KiB from one file, in a child process with a timeout. A file that is
refused (a damaged one, say) counts as an answer, not as a hang. When the source itself is offline or
hangs, the guard waits: a restart can't bring it back. After two
failed runs it aborts only that instance's FUSE connection and restarts it (at most every 10 minutes, and
hourly after three attempts; only once if the mount does answer, but with an error). It finds the connection
through `/proc/self/mountinfo`, never through the mount itself (`mountpoint -d` or `stat` would hang
on a frozen mount). It also stops instances of sources that are no longer in the config
(`sacd-iso-vfs-sources prune --guard`), carefully: only once the config and the names file
have been unchanged for a minute (a file caught mid-save can't stop anything), never when the
config lists no source at all, and it only stops them: they stay enabled and start again at the next
boot until you run `sync`. Messages go to the journal (standing problems are
reported once): `journalctl -u sacd-iso-vfs-guard`.

## Start order, Docker

So that your player finds the mounts at boot, start the instances before it with a drop-in (a
drop-in, so `make install` doesn't overwrite it):

```sh
sudo systemctl edit sacd-iso-vfs@.service
#   [Unit]
#   Before=plexmediaserver.service jellyfin.service
```

A player in a Docker container needs the folder bind-mounted with propagation, or sources mounted
after the container started stay empty inside it: `-v /mnt/sacd-iso-vfs:/music:ro,rslave`
(compose: `bind: {propagation: rslave}`).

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
- FUSE passes no file-change notifications, so rescan in your player after adding or changing ISOs or
  `tags.txt` files.
- **Never run a library clean-up (removing missing files) while a source is offline**: the player would
  drop those albums together with their play history and edits.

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

## Upgrading

```sh
git pull && make
sudo make install                      # keeps your config and names
sudo systemctl daemon-reload
sudo systemctl restart sacd-iso-vfs.target     # running instances keep the old binary until then
```

## Uninstalling

```sh
sudo make uninstall      # stops (with the same PREFIX= as at install, if you set one)
                         # and disables everything, removes binaries and units
sudo rm -rf /etc/sacd-iso-vfs
```

Remove `/mnt/sacd-iso-vfs` from your player first. `make uninstall` also removes drop-ins in
`/etc/systemd/system/sacd-iso-vfs@.service.d` (such as the player ordering above).

## No warranty

This is an unofficial hobby project, provided as is, without warranty of any kind (see `LICENSE`). It
only reads your files, but keep backups. It is not affiliated with DSD-Nexus or any player's maker;
please report problems here, not to them.

## Licence

LGPL-2.1-or-later, see `LICENSE`; origins and the licences of bundled parts are in `NOTICE`.
