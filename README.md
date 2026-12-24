# audio-format-vfs

Play Musepack, Opus, WMA and WavPack DSD with software that only knows WAV and DSF.

`audio-format-vfs` is a read-only FUSE filesystem for Linux. Point it at a music folder, and a second
folder appears with the same albums, in which every track is an ordinary `.wav` or `.dsf` file. The files
are decoded while they are being read. Nothing is converted on disk, and the originals are never touched.

| Original | Appears as | Decoder | Compared with the reference |
|---|---|---|---|
| Musepack `.mpc` | WAV, 32-bit float or 16-bit | libmpcdec | identical to `mpcdec`, gapless |
| Opus `.opus`, up to 7.1 | WAV, 48 kHz float, with channel layout | libopusfile | music identical to `opusdec`, gapless |
| WMA `.wma` (v1, v2, Pro, Lossless) | WAV, float | FFmpeg | identical to FFmpeg |
| WavPack DSD `.wv` | DSF (DSD64 to DSD512, mono to 5.1) | libwavpack | audio identical to the original DSF |

Tags, cover images and PDF booklets come along, and seeking works as in any other file.

It is meant for formats that can't be turned into FLAC without loss. APE, TTA and WavPack with PCM audio can:
convert those once and be done.

This is version 0.9.1. See [what it has been tested with](#what-it-has-been-tested-with).

## Installation

Debian 13, Ubuntu 24.04 or newer. FFmpeg 6 or later is needed, so Debian 12 is too old.

```sh
# to build
sudo apt install git build-essential pkg-config libfuse3-dev libmpcdec-dev libwavpack-dev \
                 libopusfile-dev libavcodec-dev libavformat-dev libavutil-dev
# to run
sudo apt install fuse3 musepack-tools python3

git clone https://github.com/cyberdickerchen/audio-format-vfs.git
cd audio-format-vfs
make
```

To try it without installing anything, mount a folder by hand:

```sh
mkdir /tmp/view
./audio-format-vfs --source ~/Music/Musepack /tmp/view -f -o ro  # stays in the foreground
fusermount3 -u /tmp/view                                         # in another terminal, to end it
```

To have it running permanently, install the systemd units:

```sh
sudo make install                                         # to /usr/local, or PREFIX=...
sudo editor /etc/audio-format-vfs/audio-format-vfs.conf   # list your folders, see below
sudo systemctl daemon-reload
sudo systemctl enable audio-format-vfs.target
sudo audio-format-vfs-sources sync                        # mounts every folder in the list
sudo systemctl enable --now audio-format-vfs-guard.timer
```

The result is under `/mnt/audio-format-vfs/`, one folder per source. Use that as the music folder in your
media server or player.

## Configuration

`/etc/audio-format-vfs/audio-format-vfs.conf`:

```
source   = /srv/music/Lossy          # one line per folder
optional = /mnt/nas/Music/More       # the same, for one that may be offline

format = f32       # WAV samples: f32 (recommended) or s16
rescan = 600       # seconds between scans for new folders
cache  = /var/cache/audio-format-vfs
mpcdec = /usr/bin/mpcdec
```

- After changing the list of folders, run `sudo audio-format-vfs-sources sync`. After changing another option,
  `sudo systemctl restart audio-format-vfs.target`.
- `optional` only means that the guard doesn't log it as a failure when the folder is away.
- `#` starts a comment at the beginning of a line or after a space; `/music/#1 Hits` is fine.
- Leave `format` at `f32`: lossy decoders produce peaks above full scale, which 16 bits would clip.
- Every source has its own process, so a dead network share doesn't affect the others. For the same reason,
  list each network share separately, and list a folder *inside* the share, not its mount point: an unmounted
  mount point is just an empty folder.
- Sources can't contain each other or `/mnt/audio-format-vfs`.

### Folder names

A source appears as `<mount>-<parent>-<folder>`, in lower case and with `_` for spaces and special characters:

```
/mnt/usb_ssd/Music/Lossy   ->  /mnt/audio-format-vfs/usb_ssd-music-lossy
/srv/music/Lossy           ->  /mnt/audio-format-vfs/root-music-lossy
```

`<mount>` is the last part of the mount point the folder is on (`root` for `/`); `<parent>` is left out when it
is the mount point itself. Accents are dropped; a part with letters that have no plain Latin form gets a short
hash instead, so that different names stay different. A clash gets `-2`.

Music libraries remember files by their path, so a name never changes once it is given, and isn't handed to
another source later. The names are kept in `/etc/audio-format-vfs/names`; delete a line there to free one.
Add a network share while it is mounted, unless it is in `/etc/fstab`: otherwise its name is made as if it
were on `/`. `audio-format-vfs-sources list` shows them all.

## Good to know

**New files.** Files in a folder that is already shown, and new folders in it, appear at once. Music added
somewhere below a folder that had nothing to show appears after the next scan (`rescan`). FUSE can't send change
notifications, though, so software that watches folders won't notice by itself: start its rescan by hand.

**Offline sources.** While a source can't be reached, its folders and files give I/O errors. They don't look
empty or deleted, because many programs would then remove the albums from their library. When the source is back,
everything works again by itself. Still, don't run a "remove missing files" clean-up while a source is offline.
(This needs a network mount that reports errors. NFS with the option `hard`, the default, waits for the server
instead; use `soft` or `softerr` for one that isn't always on.)

**Damaged files.** Damage that a decoder can detect gives an I/O error, not noise. Musepack files are checked once
with `mpcdec -c`, WMA files by decoding them once; damaged, cut off or copy-protected ones are refused. To list
them with the reason:

```sh
journalctl -u 'audio-format-vfs@*' | grep -E 'refused|open|DSF layout'
```

Musepack and WMA have no checksum over the audio, so some damage goes unnoticed. A cut Opus file just plays shorter, and
one with damage at the very beginning starts a moment late. The results are kept in the `cache` folder. If a good file is refused, for example after an update of the
decoder, delete the files in there and restart the target.

**It is still lossy.** Many programs will label these tracks "WAV" or "lossless". If yours has tags or collections,
marking the albums with their real format helps you find them again when a better edition turns up.

**Changed files.** A file that is replaced while it is being played gives an error until it is opened again. For about
a second after the replacement, the old length may still be shown.

**Only these four formats are shown.** Anything else (FLAC, MP3, WavPack with PCM audio, …) is left out, so if a folder is
mixed, keep the original in your library too. If two files differ only in the extension (`01.mpc`, `01.opus`), one of them
is shown.

## Who can read the files

The services run as root, and the mounted folders are readable for everybody, so that a media server with its own
user account can use them. **That means every local user can read every listed source**, whatever the permissions
of the original folder are. Don't list a folder that some users must not see.

Symlinks that lead out of a source are hidden for this reason. Links within a source work, up to two inside each
other.

In turn, root must be able to read the source. NFS exports with `root_squash`, or another user's sshfs or rclone
mount without `allow_other`, are the usual exceptions; there is a line in the journal when that happens.

When you start the program by hand as a normal user, only you can read the mount. Add `-o allow_other` to change
that, which needs `user_allow_other` in `/etc/fuse.conf`.

## Media servers: start order and Docker

If a service should find the folders at boot, let it start after them:

```sh
sudo systemctl edit audio-format-vfs@.service
#   [Unit]
#   Before=jellyfin.service
```

In Docker, bind the folder with propagation. Without it, a source mounted after the container started looks empty
inside: `-v /mnt/audio-format-vfs:/music:ro,rslave` (compose: `bind: {propagation: rslave}`).

## The guard

systemd restarts an instance that crashes. `audio-format-vfs-guard` (a timer, every 2 minutes) looks for one that is
alive but doesn't answer: it lists each mount and reads a piece of one track, with a time limit. If that hangs twice in a
row, it cuts this one FUSE connection and restarts the instance. It never touches other mounts, and it waits when
the source itself is what doesn't answer.

It also stops the instance of a source that was removed from the configuration without `sync`. Its messages are in
`journalctl -u audio-format-vfs-guard`.

## How it works

The virtual files have exact sizes, and the same position always returns the same bytes, no matter in which order a
program (or the kernel's read-ahead) asks for them. Each format needs something different for that:

- **Musepack:** seeking in libmpcdec isn't bit-exact, so it is not used. A jump backwards decodes from the start again, at
  about 900 times real time. The last 12 seconds are kept per open file.
- **Opus:** decoded in segments of 4 seconds, each with a second of warm-up before it. For music, the result is identical
  to decoding straight through. For speech at very low bit rates it can differ by up to 0.05 of full scale for some
  hundredths of a second.
- **WMA:** time stamps are only accurate to a millisecond, so the exact length comes from one full decode when a file is
  first seen. That takes a moment for a new collection. Jumping backwards works as with Musepack.
- **WavPack DSD:** lossless and exact by design.

Tags (APEv2, Vorbis comments, ASF) become an ID3v2 tag. Images and PDFs of an album folder are also shown in the disc
folders below it (`Album/CD1`), for programs that only look next to the tracks.

## Limitations

- Tags are cut off at 256 KB per file.
- WAV files end at 4 GiB: about 3.4 hours of 44.1 kHz stereo as float, twice that as `s16`. Longer files are refused.
- DSF has no layout for more than 6 channels, 5 channels with LFE, or 3 channels without a centre.
- Folders with many thousands of files are slow to list, above all on network shares. Many folders are no problem.
- Without `musepack-tools`, Musepack files are not checked for damage.
- Some rare Opus files announce more audio than they have. They end with a moment of silence and may repeat 20 ms at a
  4-second boundary.
- The mount point can't lie inside a source. A bind mount of the source elsewhere isn't recognised as the same folder.

## What it has been tested with

About 440 real files from public archives and many different encoders, compared with `mpcdec`, `opusdec`, `wvunpack` and
FFmpeg, in addition to generated files:

- Musepack SV7 and SV8, 32 to 48 kHz, mono and stereo
- Opus with 1 to 8 channels and all frame sizes
- WMA v1 and v2, Pro (mono to 7.1, up to 96 kHz, 24 bit) and Lossless (stereo, up to 24 bit)
- WavPack DSD64 to DSD512, mono to 5.1

Not tested: WMA Lossless with more than two channels, and other processors than x86-64. NFS and SMB were only
tested by stopping and restarting a server.

If a good file is refused or sounds wrong, please open an issue and say which program made it.

## Running the tests

```sh
sudo apt install ffmpeg wavpack
tests/behaviour.py          # links, damaged files, offline sources, files replaced while open
tests/scripts.py            # the two scripts, with a stand-in for systemctl
```

Both work as a normal user and leave an installation alone. To check the decoding, also with files of your own:

```sh
tests/make_test_files.sh /tmp/aff-src/gen       # generated files; copy some of yours to /tmp/aff-src as well
mkdir -p /tmp/aff-mnt
echo 'cache = /tmp/aff-cache' > /tmp/aff.conf
./audio-format-vfs -c /tmp/aff.conf --source /tmp/aff-src /tmp/aff-mnt -f -o ro &
until grep -q ' /tmp/aff-mnt ' /proc/self/mountinfo; do sleep 0.2; done
tests/verify.py /tmp/aff-mnt /tmp/aff-src --bin ./audio-format-vfs
fusermount3 -u /tmp/aff-mnt
```

`verify.py` compares whole and random reads with a straight decode, and the audio with an independent decoder where
one is installed.

## Upgrading and uninstalling

```sh
git pull && make
sudo make install                                    # keeps the configuration and the names
sudo systemctl daemon-reload
sudo systemctl restart audio-format-vfs.target
```

```sh
sudo make uninstall                                  # with the same PREFIX= as at installation
sudo rm -rf /etc/audio-format-vfs /var/cache/audio-format-vfs
```

`make uninstall` also removes your drop-ins for `audio-format-vfs@.service`.

## Related

- [sacd-iso-vfs](https://github.com/cyberdickerchen/sacd-iso-vfs) does the same for SACD ISO images: a folder of ISOs
  appears as albums of DSF files, stereo and multichannel.

## Licence

Copyright (C) 2026 cyberdickerchen. GPL-3.0-or-later, without any warranty; see `LICENSE`.

It links libmpcdec, libwavpack and libopusfile (BSD licences), libfuse3 (LGPL) and FFmpeg's libraries (LGPL, or GPL as
built by most distributions).
