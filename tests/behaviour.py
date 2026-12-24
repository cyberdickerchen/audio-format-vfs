#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Everything around the decoding, on a temporary mount: links, damaged files, sources that go away,
files replaced while open. Any user can run it; it touches no installation.

usage: behaviour.py [--bin ./audio-format-vfs] [--dir TMPDIR]     (needs ffmpeg; mpcenc for the Musepack part)
"""
import argparse, errno, os, shutil, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./audio-format-vfs")
ap.add_argument("--dir")
args = ap.parse_args()
BIN = os.path.abspath(args.bin)
T = os.path.realpath(tempfile.mkdtemp(prefix="afv-", dir=args.dir))
SRC, M = T + "/disk/src", T + "/mnt"
fails = passed = 0


def check(what, ok, got=""):
    global fails, passed
    passed += bool(ok)
    fails += not ok
    print(("ok    " if ok else "FAIL  ") + what + ("" if ok else f"  ({got})"), flush=True)


def run(*cmd):
    subprocess.run(cmd, check=True, stdin=subprocess.DEVNULL)


def err(f, *a):
    """The errno f(*a) fails with, 0 if it works."""
    try:
        f(*a)
        return 0
    except OSError as e:
        return e.errno


def cat(path):
    with open(path, "rb") as f:
        return f.read()


def mounted():
    return any(l.split(" ")[4] == M for l in open("/proc/self/mountinfo", errors="surrogateescape"))


proc = None


def up(source=SRC, conf=""):
    global proc
    with open(T + "/conf", "w") as f:
        f.write(f"cache = {T}/cache\n{conf}")
    log = open(T + "/log", "a")
    proc = subprocess.Popen([BIN, "-c", T + "/conf", "--source", source, M, "-f", "-o", "ro"], stdout=log, stderr=log)
    for _ in range(100):
        if mounted() or proc.poll() is not None:
            break
        time.sleep(0.05)
    time.sleep(0.5)


def down():
    subprocess.run(["fusermount3", "-u", M], stderr=subprocess.DEVNULL)
    try:
        return proc.wait(5)
    except subprocess.TimeoutExpired:
        proc.terminate()       # another mount namespace (a container) still holds a copy of the mount
    try:
        return proc.wait(20)
    except subprocess.TimeoutExpired:
        proc.kill()
        return "hangs"


def opus(path, seconds, freq):
    run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", f"sine=f={freq}:d={seconds}", "-c:a", "libopus", path)


try:
    os.makedirs(SRC + "/Album/CD1")
    os.makedirs(M)
    os.makedirs(T + "/outside")
    opus(SRC + "/Album/CD1/a.opus", 6, 440)
    opus(T + "/outside/secret.opus", 3, 300)
    opus(T + "/b.opus", 9, 600)
    open(SRC + "/Album/cover.jpg", "wb").write(b"cover")
    open(T + "/outside/secret.jpg", "wb").write(b"secret")

    # ---- links and special files
    d = SRC + "/Links"
    os.makedirs(d)
    shutil.copy(SRC + "/Album/CD1/a.opus", d + "/real.opus")
    os.symlink("../Album/CD1/a.opus", d + "/inside.opus")
    os.symlink(T + "/outside/secret.opus", d + "/out.opus")
    os.symlink(T + "/outside/secret.jpg", d + "/out.jpg")
    os.symlink("/dev/zero", d + "/zero.jpg")
    os.symlink("nowhere", d + "/dead.jpg")
    os.mkfifo(d + "/fifo.wv")
    os.mkfifo(d + "/fifo.jpg")
    os.symlink(T + "/outside", SRC + "/outdir")
    os.symlink(M + "/Album", SRC + "/selfdir")
    os.symlink(M, SRC + "/selfroot")
    os.symlink("..", d + "/up")
    up()
    r = subprocess.run(["ls", M, M + "/Links"], capture_output=True, text=True, timeout=30)
    check("only links that stay in the source are shown", sorted(r.stdout.split()) ==
          sorted([M + ":", "Album", "Links", M + "/Links:", "inside.wav", "real.wav"]), r.stdout + r.stderr)
    for n in ("Links/out.wav", "Links/out.jpg", "Links/zero.jpg", "Links/fifo.dsf", "Links/fifo.jpg", "outdir",
              "outdir/secret.wav", "selfdir", "selfdir/CD1", "selfroot"):
        r = subprocess.run(["stat", f"{M}/{n}"], capture_output=True, text=True, timeout=30)
        check(f"{n} can't be reached by name either", "No such file" in r.stderr, r.stderr or r.stdout)
    check("the album's cover appears in its disc folder", cat(M + "/Album/CD1/cover.jpg") == b"cover")
    check("the mount is read-only", err(open, M + "/Album/x", "w") in (errno.EROFS, errno.EACCES))

    # ---- replaced while open
    f, v = SRC + "/Links/real.opus", M + "/Links/real.wav"
    old = cat(v)
    fd = os.open(v, os.O_RDONLY)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
    os.pread(fd, 4096, 0)
    shutil.copy(T + "/b.opus", f + ".new")
    os.rename(f + ".new", f)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    check("a replaced file: the old handle gets an I/O error", err(os.pread, fd, 65536, 500000) == errno.EIO)
    os.close(fd)
    time.sleep(2)
    want = subprocess.run([BIN, "--dump", f], capture_output=True).stdout
    check("a replaced file: opened again, it is the new one", cat(v) == want and want != old)

    # ---- damaged files
    run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=9", "-c:a", "wmav2", T + "/w.wma")
    b = cat(T + "/w.wma")
    head = int.from_bytes(b[16:24], "little") + 50           # cut between two packets: every packet decodes
    open(SRC + "/Album/cut.wma", "wb").write(b[:head + 3200 * ((len(b) - head) // 3200 * 2 // 3)])
    c = bytearray(b)                                         # announces more data than it has, but is as long as it says
    at = int.from_bytes(b[16:24], "little") + 16
    c[at:at + 8] = (int.from_bytes(b[at:at + 8], "little") + 3200).to_bytes(8, "little")
    open(SRC + "/Album/whole.wma", "wb").write(c)
    open(SRC + "/Album/good.wma", "wb").write(b)
    shutil.copy(T + "/w.wma", SRC + "/Album/notmpc.mpc")
    if shutil.which("mpcenc") and shutil.which("mpcdec"):
        run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=20", "-ar", "44100", "-ac", "2", T + "/s.wav")
        subprocess.run(["mpcenc", "--silent", "--overwrite", T + "/s.wav", T + "/s.mpc"], capture_output=True)
    if os.path.exists(T + "/s.mpc"):            # some builds of mpcenc crash
        c = bytearray(cat(T + "/s.mpc"))
        c[len(c) // 2:len(c) // 2 + 3000] = b"\xff" * 3000
        open(SRC + "/Album/bad.mpc", "wb").write(c)
        check("a damaged Musepack file is refused", err(cat, M + "/Album/bad.wav") == errno.EIO)
        items = b"".join((60000).to_bytes(4, "little") + bytes(4) + b"Key%d\0" % i + b"x" * 60000 for i in range(200))
        foot = b"APETAGEX" + (2000).to_bytes(4, "little") + (len(items) + 32).to_bytes(4, "little") \
            + (200).to_bytes(4, "little") + bytes(12)
        open(SRC + "/Album/bigtag.mpc", "wb").write(cat(T + "/s.mpc") + items + foot)
        shutil.copy(T + "/s.mpc", SRC + "/Album/notag.mpc")
        more = os.stat(M + "/Album/bigtag.wav").st_size - os.stat(M + "/Album/notag.wav").st_size
        check("an absurdly large tag is cut down", 0 < more < 300000, more)
    check("a cut WMA file is refused", err(cat, M + "/Album/cut.wav") == errno.EIO)
    check("a file that isn't what its name says is refused", err(cat, M + "/Album/notmpc.wav") == errno.EIO)
    check("a complete WMA file with a wrong packet count is not", err(cat, M + "/Album/whole.wav") == 0)
    if shutil.which("wavpack"):
        run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=2", T + "/p.wav")
        run("wavpack", "-q", "-y", T + "/p.wav", "-o", SRC + "/Album/pcm.wv")
        check("PCM WavPack is not shown", "pcm.dsf" not in os.listdir(M + "/Album"))
        if shutil.which("cc"):
            run("cc", "-O2", "-o", T + "/gen", os.path.join(os.path.dirname(os.path.abspath(__file__)), "dsd_gen.c"), "-lm")
            run(T + "/gen", T + "/d.dsf", "1", "2", "2", "3")
            run("wavpack", "-q", "-y", T + "/d.dsf", "-o", T + "/d.wv")
            c = bytearray(cat(T + "/d.wv"))
            c[len(c) // 2] ^= 16
            open(SRC + "/Album/dsd.wv", "wb").write(c)
            check("damaged WavPack DSD gives an I/O error, not silence", err(cat, M + "/Album/dsd.dsf") == errno.EIO)
            shutil.copy(T + "/d.wv", SRC + "/Album/dsdgood.wv")
            check("intact WavPack DSD is played", err(cat, M + "/Album/dsdgood.dsf") == 0)
            c = bytearray(cat(T + "/d.wv"))
            c[int.from_bytes(c[4:8], "little") // 2] ^= 16
            open(SRC + "/Album/dsdstart.wv", "wb").write(c)
            check("damage in its first block does too, not a track without its start",
                  err(cat, M + "/Album/dsdstart.dsf") == errno.EIO)

    # ---- the cached length belongs to one size and one time, not to a combination of both
    run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=3", "-c:a", "wmav2", T + "/w3.wma")
    f, v = SRC + "/Album/len.wma", M + "/Album/len.wav"
    shutil.copy(T + "/w3.wma", f)
    os.utime(f, (1700000000, 1700000000))
    short = len(cat(v))
    os.unlink(f)
    shutil.copy(T + "/w.wma", f)
    t = os.stat(T + "/w3.wma").st_size ^ 1700000000 ^ os.stat(f).st_size
    os.utime(f, (t, t))
    down(), up()                                # the length is remembered on disk
    check("a longer file never gets the length of the one before", len(cat(v)) > 2 * short)

    # ---- an Opus stream that announces 60 ms more than it has (as some encoders write it)
    c = bytearray(cat(SRC + "/Album/CD1/a.opus"))
    at = c.rindex(b"OggS")
    c[at + 6:at + 14] = (int.from_bytes(c[at + 6:at + 14], "little") + 2880).to_bytes(8, "little")
    c[at + 5] &= ~4                              # not marked as the last page: the position isn't an end trim
    c[at + 22:at + 26] = bytes(4)
    crc = 0
    for x in c[at:]:
        crc ^= x << 24
        for _ in range(8):
            crc = (crc << 1 ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else crc << 1
    c[at + 22:at + 26] = crc.to_bytes(4, "little")
    open(SRC + "/Album/longer.opus", "wb").write(c)
    n = os.stat(M + "/Album/longer.wav").st_size
    check("an Opus file that announces too much plays to its end", err(cat, M + "/Album/longer.wav") == 0
          and n > os.stat(M + "/Album/CD1/a.wav").st_size and len(cat(M + "/Album/longer.wav")) == n)

    # ---- tags
    run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=2", "-c:a", "wmav2", "-metadata", "title=T\u00eftle",
        "-metadata", "WM/Year=1987", SRC + "/Album/tags.wma")
    run("ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=2", "-c:a", "libopus", "-metadata", "artist=Some One",
        "-metadata", "discnumber=2", SRC + "/Album/otags.opus")
    x, y = cat(M + "/Album/tags.wav"), cat(M + "/Album/otags.wav")
    check("tags arrive (WMA)", b"TIT2" in x and "T\u00eftle".encode() in x and b"TDRC" in x and b"1987" in x)
    check("tags arrive (Opus)", b"TPE1" in y and b"Some One" in y and b"TPOS" in y)
    check("a good file next to them works", err(cat, M + "/Album/good.wav") == 0)
    check("refused files don't hide their folder", "good.wav" in os.listdir(M + "/Album"))

    # ---- deleted while open
    shutil.copy(T + "/b.opus", SRC + "/Album/del.opus")
    fd = os.open(M + "/Album/del.wav", os.O_RDONLY)
    os.pread(fd, 4096, 0)
    os.remove(SRC + "/Album/del.opus")
    time.sleep(11)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    check("a file deleted while open can be read to its end", err(os.pread, fd, 65536, 1000000) == 0)
    os.close(fd)

    # ---- the source goes away and comes back
    names = sorted(os.listdir(M + "/Album"))
    os.rename(T + "/disk/src", T + "/disk/away")
    seen = set()
    end = time.time() + 12.5                    # past the kernel's 10 s caches
    while time.time() < end:
        for p in (M, M + "/Album", M + "/Album/CD1"):
            e = err(os.listdir, p)
            seen.add(errno.errorcode.get(e, "listed"))
        time.sleep(0.5)
    check("source away: listings give I/O errors, never an empty or missing folder", seen == {"EIO"}, seen)
    check("source away: files give I/O errors", err(os.stat, M + "/Album/CD1/a.wav") == errno.EIO)
    os.rename(T + "/disk/away", T + "/disk/src")
    check("source back: everything is there again", sorted(os.listdir(M + "/Album")) == names)
    check("source back: names that never existed are just missing", err(os.stat, M + "/Album/none.wav") == errno.ENOENT)
    check("ends cleanly", down() == 0)

    # ---- the source isn't there at the start
    os.rename(T + "/disk/src", T + "/disk/away")
    up()
    t = time.time()
    r = subprocess.Popen(["ls", M], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(1)
    check("source missing at the start: mounted all the same", mounted() and proc.poll() is None)
    os.rename(T + "/disk/away", T + "/disk/src")
    out, _ = r.communicate(timeout=60)
    check("... and served as soon as it is there", "Album" in out, out)
    down()

    # ---- refused configurations
    r = subprocess.run([BIN, "-c", T + "/conf", "--source", T, M, "-f"], capture_output=True, timeout=30)
    check("a mount point inside the source is refused", r.returncode not in (0, None) and not mounted(), r.returncode)
    os.symlink(T, T + "/link")
    r = subprocess.run([BIN, "-c", T + "/conf", "--source", T + "/link", M, "-f"], capture_output=True, timeout=30)
    check("... also through a symlink", r.returncode not in (0, None) and not mounted(), r.returncode)

    # ---- 16 bit
    up(conf="Format = S16\n")
    check("format = s16 gives 16-bit files", cat(M + "/Album/CD1/a.wav")[34:36] == b"\x10\x00")
    down()
finally:
    if proc and proc.poll() is None:
        down()
    if not mounted():
        shutil.rmtree(T, ignore_errors=True)
print(f"{passed} passed, {fails} failed")
sys.exit(1 if fails else 0)
