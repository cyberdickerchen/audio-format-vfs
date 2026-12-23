# audio-format-vfs

**Version 0.9**: first public version. It has been reviewed and tested a lot (see Limitations), but in few places.

Musepack, Opus, WMA and WavPack DSD for music players and servers that don't read them.

A read-only FUSE filesystem for Linux that shows audio files in formats many players can't read
as formats they can, decoded on demand:

| Source format | Shown as | Decoder | Result |
|---|---|---|---|
| Musepack `.mpc` | WAV, 32-bit float (or 16-bit) | libmpcdec | identical to `mpcdec`, gapless |
| Opus `.opus`, up to 7.1 | WAV, 48 kHz float, with channel layout | libopusfile | sample-exact, always the same bytes, gapless |
| WMA `.wma` (v1/v2, Pro, Lossless) | WAV float | libavcodec (FFmpeg) | identical to FFmpeg's decode |
| WavPack DSD `.wv` | DSF (DSD64 to DSD512, mono to 5.1) | libwavpack | audio byte-identical to the original DSF (header and tags rebuilt) |

Your files are only ever read. Nothing is converted on disk, nothing is cached except a few
bytes of information per file. It doesn't modify, hook into or talk to any player: the player sees
ordinary WAV and DSF files in a folder, like any other music on disk.

Lossless formats that convert to FLAC without loss (APE, PCM WavPack, TTA) are not covered:
converting them once is the better answer. This is for the formats where that isn't possible: lossy
ones, and DSD compressed with WavPack.

## How it works

- Every source folder you list is mounted as its own tree under `/mnt/audio-format-vfs/`. Only
  folders that contain one of the formats above are shown, with those files under the new extension
  (`.wav`, `.dsf`). (Right after the start, until the first scan of a source is done, all its folders
  are shown; folders that turn out empty disappear after that scan.)
- New music appears at once in a new folder, or in a folder that is already shown. In a subfolder of
  a folder that had nothing to show so far, it appears after the next scan (`rescan`, 10 minutes).
- The album's images and PDF booklets are shown next to the music files. When the tracks sit one
  folder below the cover (multi-disc albums as `Album/CD1/`, `Album/CD2/`, or WavPack DSD albums kept
  as `Album/Stereo/` and `Album/Multi-channel/`), the album folder's images and booklets are shown in
  each track folder too, for players that look for the cover only where the tracks are. (SACD ISO
  images are not read here; see sacd-vfs under Related.)
- File sizes are exact (computed from the stream's sample count) and reads decode only the part that
  is read, so players can seek freely.
- The same position always returns the same bytes, however it is reached (straight through, by a
  jump, or by the kernel's out-of-order read-ahead). That takes care per format:
  - **Musepack**: libmpcdec's seeking is not bit-exact, so it is never used: a jump backwards decodes
    again from the start (libmpcdec runs at ~900x real time) and the last ~12 s of decoded audio are
    kept per open file.
  - **Opus**: decoded in fixed 4-second segments, each from its own start, with one second of
    decoder warm-up before it. For music that was bit-identical to a straight decode in
    our tests; for low-bitrate speech it differed by up to 0.05 of full scale, for
    some hundredths of a second.
  - **WMA**: ASF timestamps are only millisecond-accurate, so the exact length is found by one full
    decode when a file is first seen (cached), and a jump back beyond the last ~12 s decodes from the
    start.
  - **WavPack DSD**: lossless and sample-accurate by design.
- Lossy formats are served as 32-bit float, so samples above full scale survive (a 16-bit
  decoder like `mpcdec` clips them). `format = s16` gives 16-bit instead.
- Tags (APEv2, Vorbis comments, ASF) are written into the virtual files as ID3v2 (an `id3 ` chunk
  in WAV, the metadata chunk in DSF), which most players read.
- Damage that the decoders can detect gives an I/O error instead of wrong audio. Every Musepack file is checked once with
  `mpcdec -c` (out of process; needs musepack-tools) and a damaged one is refused. A WMA file that
  fails to decode completely (one bad packet is enough, and copy-protected files are among them), or ends inside its audio data (a cut copy or download), is refused. Opus and
  WavPack report decode errors as I/O errors at the damaged spot. This is best effort: Musepack and
  WMA have no checksum over the audio, so some damage decodes without an error (heard as noise, or as
  a missing piece), and an Ogg file stores no total length, so a truncated Opus file plays as a shorter track.
- Results of these checks are kept in `/var/cache/audio-format-vfs`. A replaced file is checked again. If
  a file is refused although it is fine (say, after a decoder update), delete the files in that folder
  and restart the target.

## Requirements

Debian 13 / Ubuntu 24.04 or newer (FFmpeg 6 or later is needed, so not Debian 12):

```sh
# build
sudo apt install build-essential pkg-config libfuse3-dev libmpcdec-dev libwavpack-dev \
                 libopusfile-dev libavcodec-dev libavformat-dev libavutil-dev
# run
sudo apt install fuse3 musepack-tools python3
# tests only (see Testing)
sudo apt install ffmpeg wavpack
```

## Install

```sh
git clone https://github.com/cyberdickerchen/audio-format-vfs.git && cd audio-format-vfs
make
sudo make install          # binary and scripts to /usr/local/bin (or PREFIX=...), units to /etc/systemd/system,
                           # /etc/audio-format-vfs/audio-format-vfs.conf if there is none yet
sudo editor /etc/audio-format-vfs/audio-format-vfs.conf     # list your source folders
sudo systemctl daemon-reload
sudo systemctl enable audio-format-vfs.target
sudo audio-format-vfs-sources sync                             # start one instance per source
sudo systemctl enable --now audio-format-vfs-guard.timer
```

Then add `/mnt/audio-format-vfs` to your player's library once. New sources appear below it
without touching the player again.

After changing the source list, run `audio-format-vfs-sources sync` again. It starts new
instances, stops and disables removed ones, and exits with an error if an instance failed to start.
A source that is offline counts as started: it is served as soon as it is there. If you forget it after
removing a source, the guard stops that source's instance a few minutes later; new sources start
only with `sync`.

## Configuration

`/etc/audio-format-vfs/audio-format-vfs.conf`:

```
source   = /srv/music/Lossy          # expected to be there: the guard logs it as a failure when not
optional = /mnt/nas/Music/More       # may be offline (a network share): not counted as a failure

cache  = /var/cache/audio-format-vfs
format = f32       # f32 (recommended) or s16, for WAV output
rescan = 600       # seconds between folder index rebuilds
```

`#` starts a comment at the beginning of a line or after a space, so a path can contain `#` but
not ` #`.

Each source gets its own process (`audio-format-vfs@<name>.service`), so a hanging or offline
source affects only itself. If the source folder is itself a mount point, its empty folder is still
there while the share is offline, and the mount looks empty: list a folder inside the share instead.
The same goes for a share mounted somewhere inside a source: list each share as a source of its own.
A source can't be listed twice or inside another one, and it must not contain
`/mnt/audio-format-vfs` (so not `/mnt` or `/`): the filesystem would read its own mount.

Names are `<mount>-<parent>-<folder>`, lower case, with spaces and any other character outside
`a-z 0-9 _ . -` as `_`: the last part of the mount point the folder lives on (`root` for `/`; mount
points come from `/proc/self/mountinfo` and `/etc/fstab`, so an offline share keeps its name), the
folder holding it (left out when that is the mount point) and the folder itself. Accents are
dropped (`Ä` → `a`). A part that loses letters which have no plain Latin form (Cyrillic, Japanese,
but also `ø`, `ß`) keeps what is left and gets `x` and a short hash, so different names stay
different (`Björk` → `bjork`, `Bjørk` → `bj_rk_x…`). Names are at most 200 characters. Examples:

```
/mnt/usb_ssd/Music/Lossy   ->  /mnt/audio-format-vfs/usb_ssd-music-lossy
/srv/music/Lossy           ->  /mnt/audio-format-vfs/root-music-lossy
```

`sync` stores each name once derived (`/etc/audio-format-vfs/names`, `name<TAB>path`), because it
is part of every path your player keeps: it doesn't change when a share happens to be offline, or
when another source is removed. A name that clashes with an existing one gets `-2`, `-3`. The names
of removed sources stay reserved, so a new source never takes over paths your player still holds
for an old one; delete a line there to free its name (`sync` only ever adds lines). Add a network
share that is mounted outside
`/etc/fstab` (a `.mount` unit) while it is online, or its name is derived as if it were on `/`.

`audio-format-vfs-sources list` shows the names, `systemctl restart audio-format-vfs.target`
restarts all instances.

Other options: `mpcdec = /path/to/mpcdec` (default `/usr/bin/mpcdec`). After changing an option other
than the sources, run `sudo systemctl restart audio-format-vfs.target`.

## Who can read the mount

The instances run as root and mount with `allow_other`, so that a player running as its own user can
read them. **Every listed source is therefore readable by every local user**, whatever the
permissions of the source folder say. (A normal user who starts the program by hand needs
`user_allow_other` in `/etc/fuse.conf` for that option.) Don't list a folder that some users must not see.

The other way round, root must be able to read the source. A folder or file it may not read is hidden or
gives an error, with a line in the journal. Typical cases: an NFS export with `root_squash`, or an rclone
or sshfs mount of another user without `allow_other`. Folders mounted by a desktop (gvfs) can't be used.

## When a source goes offline

While a source can't be reached (a share drops, a server reboots, it isn't there yet at boot), its
folders and files give I/O errors. They don't look empty or deleted, so that a player doesn't take the music for removed. The
mount works again by itself once the source is back. A file that is replaced or changed while
a player has it open gives an I/O error until it is opened again; its new size may take up to 10 seconds to show.

This needs a mount that reports errors. An NFS mount with the option `hard` (the default) waits for its
server instead, and so does everything that reads from it: use `soft` or `softerr` for a server that
isn't always on.

## The guard

`audio-format-vfs-guard` runs every 2 minutes (`audio-format-vfs-guard.timer`). systemd
already restarts a crashed instance; the guard handles one that is alive but hangs. Per instance it
lists the mount and reads 64 KiB from one file, in a child process with a timeout. A file that is
refused (a damaged one, say) counts as an answer, not as a hang. When the source itself is offline or
hangs, the guard waits: a restart can't bring it back. After two
failed runs it aborts only that instance's FUSE connection and restarts it. It finds the connection
through `/proc/self/mountinfo`, never through the mount itself (`mountpoint -d` or `stat` would hang
on a frozen mount). It also stops instances of sources that are no longer in the config
(`audio-format-vfs-sources prune --guard`), carefully: only once the config and the names file
have been unchanged for a minute (a file caught mid-save can't stop anything), never when the
config lists no source at all, and it only stops them: they stay enabled and start again at the next
boot until you run `sync`. Messages go to the journal (standing problems are
reported once, failed checks each time):
`journalctl -u audio-format-vfs-guard`.

## Start order, Docker

So that your player finds the mounts at boot, start the instances before it with a drop-in (a
drop-in, so `make install` doesn't overwrite it):

```sh
sudo systemctl edit audio-format-vfs@.service
#   [Unit]
#   Before=plexmediaserver.service jellyfin.service
```

A player in a Docker container needs the folder bind-mounted with propagation, or sources mounted
after the container started stay empty inside it: `-v /mnt/audio-format-vfs:/music:ro,rslave`
(compose: `bind: {propagation: rslave}`).

## Upgrading

```sh
git pull && make
sudo make install                      # keeps your config and names
sudo systemctl daemon-reload
sudo systemctl restart audio-format-vfs.target     # running instances keep the old binary until then
```

## Uninstalling

```sh
sudo make uninstall      # stops (with the same PREFIX= as at install, if you set one)
                         # and disables everything, removes binaries and units
sudo rm -rf /etc/audio-format-vfs /var/cache/audio-format-vfs
```

Remove `/mnt/audio-format-vfs` from your player first. `make uninstall` also removes drop-ins in
`/etc/systemd/system/audio-format-vfs@.service.d` (such as the player ordering above).

## Notes for library software

- FUSE passes no file-change notifications, so a player that watches its folders notices new albums
  only at its periodic rescan (or when you rescan by hand).
- **Never run a library clean-up (removing missing files) while an optional source is offline**:
  the player would drop those albums together with their play history and edits.
- Players that analyse audio (loudness, waveforms) do so once for every track after the folder is
  added, like any new music.
- The player shows the tracks as WAV or DSF and may call the WAV "lossless", which is only true of
  the decoded stream, not of the lossy source.
- **Mark these albums with their real source format** if your player has tags, genres or
  collections for that ("Musepack", "Opus", "WMA", "WavPack DSD"). The player can't tell from the
  files, and a mark keeps the format visible and lets you find what is still lossy.

## Best practice

- **Convert what can be converted without loss.** APE, PCM WavPack, TTA and other lossless formats
  belong in FLAC, which every player reads natively. Use this for what can't be converted
  without loss: lossy formats (Musepack, Opus, WMA) and DSD compressed with WavPack.
- **Treat lossy files as a stopgap.** Where a lossless edition of an album is available, getting it
  is better than any decoder. `audio-format-vfs` makes the lossy copy playable until then; marking the
  albums (see above) helps you find what is still lossy.
- **Keep these files in their own source folders.** Only the supported formats are shown anyway,
  but dedicated folders keep the index small and make it obvious what your player gets
  this way. Add `/mnt/audio-format-vfs` to the player once; every source appears below it.
- **Mark network and removable storage as `optional`.** A source that is offline then only affects its
  own instance, and the guard doesn't report it as a failure.
- **Keep the source list stable.** The name of each source becomes part of every path your player
  stores. Append new sources at the end, and don't rename or move source folders without need: the
  player sees new paths as new files, and play history and edits may not follow them.
- **Rescan in your player after adding music to a source**, since FUSE doesn't notify it of changes.
- **Never run a library clean-up while a source is offline**, for the reason given above.
- **Leave `format = f32`.** Lossy decoders produce samples above full scale; 32-bit float keeps them,
  16-bit output clips them.
- **Look for refused files** after adding a collection: `journalctl -u 'audio-format-vfs@*' |
  grep -E 'refused|open|DSF layout'` lists files that were not decoded, with the reason. Their tracks are
  missing in the player, not silent or cut short.
- **Check a new collection, and again after upgrading the decoder libraries**, with `tests/verify.py`
  on a sample of your files (see Testing).
- **Back up the source files.** `audio-format-vfs` never writes to them, but it is not a backup: the virtual
  WAV and DSF files exist only while the mount runs.

## Testing

```sh
tests/make_test_files.sh /tmp/aff-src/gen      # synthetic Opus (mono to 7.1), WMA; Musepack and WavPack DSD
                                               # too when mpcenc and wavpack are installed
# add your own files under /tmp/aff-src as well, then, as a normal user:
mkdir -p /tmp/aff-mnt
echo 'cache = /tmp/aff-cache' > /tmp/aff.conf   # a test config instead of the system one
./audio-format-vfs -c /tmp/aff.conf --source /tmp/aff-src /tmp/aff-mnt -f -o ro &
until grep -q ' /tmp/aff-mnt ' /proc/self/mountinfo; do sleep 0.2; done   # wait for the mount
tests/verify.py /tmp/aff-mnt /tmp/aff-src --bin ./audio-format-vfs
fusermount3 -u /tmp/aff-mnt
```

`tests/behaviour.py` (as any user) checks everything around the decoding: damaged files, links, sources that
go away, files replaced while open. `tests/scripts.py` checks the two scripts with a stand-in for
`systemctl`; neither touches an installation.

`verify.py` checks every presented file: a whole read equals `audio-format-vfs --dump`,
random reads return the same bytes, and the audio matches an independent reference when the tool is
installed (`mpcdec`, `wvunpack`, `ffmpeg`), plus the channel order of the 5.1 and 7.1 test files.

## Limitations

- Folders with many thousands of files in them are slow to list, on network shares above all. Albums in
  folders of their own are no problem, however many there are.
- Linux only (FUSE 3). Read-only.
- Tested, output identical to the reference decoders:
  - Musepack SV7 and SV8 (44.1 and 48 kHz, mono and stereo);
  - Opus mono, stereo, 5.1 and 7.1 (channel order checked);
  - WMA v1/v2, WMA Pro (mono to 7.1, 16 to 96 kHz, 16 and 24 bit) and WMA Lossless (stereo, 16 bit),
    the last two with samples from FFmpeg's sample archive ([Pro](https://samples.ffmpeg.org/A-codecs/WMA9/),
    [Lossless](https://samples.ffmpeg.org/A-codecs/lossless/));
  - WavPack DSD64 to DSD512, mono to 5.1.

  About 440 real files from public archives and many encoders were compared with `mpcdec`, `opusdec`,
  `wvunpack` and FFmpeg.

  Not tested: WMA Lossless with more than two channels, CPUs other than x86-64, real outages of NFS and
  SMB servers beyond a simple stop and restart.
- DSF has no layout for more than 6 channels, for 5 channels with LFE, or for 3 channels without a
  centre. Such files are listed but refused with an I/O error.
- A WAV file can't exceed 4 GiB. Longer lossy files are refused with a log line: about 3.4 hours of
  44.1 kHz stereo as 32-bit float, twice that with `format = s16` (long audiobooks, DJ mixes).
- A folder symlink that loops (pointing to itself, to an ancestor, or to a folder it was reached
  through, like `A/toB -> B` with `B/toA -> A`) is hidden, so the mount can't become an endless
  tree. Symlinks to other folders of the same source work, up to two inside each other. A symlink that leads out of the source, or
  onto a mount of this program, is hidden.
- A mount point inside its own source is refused (the mount would read itself), including through
  symlinks. A bind mount of the source elsewhere is not recognised as the same folder: don't put
  the mount point inside one.
- Without musepack-tools (`mpcdec`), Musepack files are served without the damage check.
- No PCM WavPack (convert it to FLAC).
- Opus files whose page positions skip ahead (rare, seen from one producer) end with a moment of silence, and
  may repeat 20 ms at a 4-second boundary.

## Related

For SACD ISOs, `sacd-vfs` from [dsd-nexus](https://github.com/wichers/dsd-nexus) shows the discs
as DSF files in the same way.

## No warranty

This is an unofficial hobby project, provided as is under the GPL-3.0, without warranty of any kind
(see sections 15 and 16 of `LICENSE`). It only reads your files and never writes to them, but keep
backups. It is not affiliated with or supported by any player's maker; please don't contact their
support about problems with it, report them here.

## Licence

Copyright (C) 2026 cyberdickerchen. GPL-3.0-or-later, see `LICENSE`. It links libmpcdec, libwavpack and libopusfile (BSD licences),
libfuse3 (LGPL) and FFmpeg's libraries (LGPL, or GPL as built by most distributions).
