#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check a mounted audio-format-vfs tree against its source folder.

usage: verify.py MOUNTED_DIR SOURCE_DIR [--bin ./audio-format-vfs] [--reads 300]

For every presented file (.wav / .dsf) under MOUNTED_DIR:
  1. a whole read through the mount equals `audio-format-vfs --dump <source>`
  2. N random reads (offset + length) through the mount equal the same bytes (seek consistency);
     they come first and past the page cache, so the filesystem really answers them
  3. against an independent reference, when the tool is installed:
       .mpc  -> mpcdec -r (16 bit): every float sample rounds to mpcdec's value (except clipped overs)
       .wv   -> wvunpack (DSF): the DSD data region is byte-identical
       .opus -> ffmpeg's native Opus decoder: max difference < 1e-3, below 24 kbit/s (speech) 0.06; libopus
                through ffmpeg is tried too, and a shift of up to 4 samples is allowed
       .wma  -> ffmpeg: identical (same decoder library)
  4. files named *5.1-tones* / *7.1-tones*: each WAV channel carries the expected tone (channel order)
"""
import argparse, array, os, random, shutil, struct, subprocess, sys

SRC_EXT = {".wav": (".mpc", ".opus", ".wma"), ".dsf": (".wv",)}


def wav_parts(b):
    p, fmt = 12, None
    while p + 8 <= len(b):
        cid, sz = b[p:p+4], struct.unpack("<I", b[p+4:p+8])[0]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", b[p+8:p+24])
        if cid == b"data":
            return fmt, b[p+8:p+8+sz]
        p += 8 + sz + (sz & 1)
    raise ValueError("no data chunk")


def dsf_data(b):
    size = struct.unpack("<Q", b[28+52+4:28+52+12])[0] - 12
    return b[92:92+size], struct.unpack("<Q", b[28+36:28+44])[0], struct.unpack("<I", b[28+24:28+28])[0]


def ref_check(src, virt):
    ext = os.path.splitext(src)[1].lower()
    if ext == ".mpc" and shutil.which("mpcdec"):
        fmt, data = wav_parts(virt)
        ref = subprocess.run(["mpcdec", "-r", src, "-"], capture_output=True).stdout
        a, r = array.array("f", data), array.array("h", ref)
        if len(a) != len(r):
            return f"FAIL length {len(a)} vs mpcdec {len(r)}"
        bad = sum(1 for x, y in zip(a, r) if max(-32768, min(32767, round(x * 32768))) != y)
        return "ok (= mpcdec)" if bad == 0 else f"FAIL {bad} values differ from mpcdec"
    if ext == ".wv" and shutil.which("wvunpack"):
        ref = subprocess.run(["wvunpack", "-q", "-y", "--dsf", src, "-o", "-"], capture_output=True).stdout   # always DSF
        (vd, vs, ch), (rd, rs, _) = dsf_data(virt), dsf_data(ref)
        if vs != rs:
            return f"FAIL sample count {vs} vs {rs}"
        n = vs // 8          # bytes per channel; compare the real audio, not the block padding
        blocks = (n + 4095) // 4096
        for g in range(blocks):
            for c in range(ch):
                o = (g * ch + c) * 4096
                k = min(4096, n - g * 4096)
                if vd[o:o+k] != rd[o:o+k]:
                    return f"FAIL DSD data differs in block {g} channel {c}"
        return "ok (= wvunpack DSF)"
    if ext in (".opus", ".wma") and shutil.which("ffmpeg"):
        fmt, data = wav_parts(virt)
        a, ch = array.array("f", data), fmt[1]

        def ffmpeg(*dec):
            cmd = ["ffmpeg", "-nostdin", "-v", "error", *dec, "-request_sample_fmt", "flt", "-i", src, "-f", "f32le", "-"]
            return array.array("f", subprocess.run(cmd, capture_output=True).stdout)

        if ext == ".wma":
            r = ffmpeg()
            return "ok (= ffmpeg)" if a == r else f"FAIL differs from ffmpeg ({len(a)} vs {len(r)} values)"

        def diff(r, k):       # our sample i against the reference's i + k
            x, y = (a, r[k * ch:]) if k >= 0 else (a[-k * ch:], r)
            return max((abs(p - q) for p, q in zip(x, y)), default=9)
        best, lengths = 9, []
        # two decoders: either may be the odd one out (FFmpeg's own with long frames and speech, where it
        # also runs a few samples off; its libopus wrapper elsewhere)
        for dec in ("opus", "libopus"):
            r = ffmpeg("-c:a", dec)
            lengths.append(len(r))
            if len(r) == len(a) and best >= 1e-3:
                m = diff(r, 0)
                best = min([best, m] + ([diff(r, k) for k in range(-4, 5)] if m >= 1e-3 else []))
        if len(a) not in lengths:
            return f"FAIL length {len(a)} vs ffmpeg {lengths} (values)"
        limit = 1e-3 if os.path.getsize(src) * 8 * 48000 * ch / len(a) > 24000 else 6e-2    # low-bitrate speech
        return f"ok (max diff to ffmpeg {best:.1e})" if best < limit else f"FAIL max diff {best:.1e}"
    return "skipped (reference tool not installed)"


def tones_check(virt):
    fmt, data = wav_parts(virt)
    ch, rate = fmt[1], fmt[2]
    a = array.array("f", data)
    want = [200, 300, 400, 50, 600, 700, 800, 900][:ch]   # WAV order FL FR FC LFE BL BR SL SR
    out = []
    for c in range(len(want)):
        x = a[c::ch][rate:rate * 8]
        zc = sum(1 for i in range(1, len(x)) if (x[i-1] < 0) != (x[i] < 0))
        f = zc / 2 / (len(x) / rate)
        out.append(abs(f - want[c]) < 5)
    return "ok (channel order)" if all(out) else "FAIL channel order"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mount"); ap.add_argument("source")
    ap.add_argument("--bin", default=shutil.which("audio-format-vfs") or "./audio-format-vfs")
    ap.add_argument("--reads", type=int, default=300)
    args = ap.parse_args()
    fails = checked = 0

    def walk_error(e):
        raise SystemExit(f"cannot read {e.filename}: {e.strerror} (run as a user that can read the mount)")

    for d, _, files in os.walk(args.mount, onerror=walk_error):
        for f in sorted(files):
            base, ext = os.path.splitext(f)
            if ext.lower() not in SRC_EXT:
                continue
            rel = os.path.relpath(os.path.join(d, base), args.mount)
            sdir, stem = os.path.split(os.path.join(args.source, rel))
            cands = {n.lower(): n for n in os.listdir(sdir)} if os.path.isdir(sdir) else {}
            src = next((os.path.join(sdir, cands[(stem + e).lower()]) for e in SRC_EXT[ext.lower()]
                        if (stem + e).lower() in cands), None)   # source extensions in any case
            if not src:
                print(f"{rel}{ext}: FAIL no source file found for it")
                fails += 1
                continue
            path = os.path.join(d, f)
            ref = subprocess.run([args.bin, "--dump", src], capture_output=True).stdout
            checked += 1
            if not ref:
                print(f"{rel}{ext}: FAIL {args.bin} --dump gave nothing")
                fails += 1
                continue
            try:
                fd = os.open(path, os.O_RDONLY)
                rnd, bad = random.Random(1), 0
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)          # no read-ahead
                offs = []
                if src.lower().endswith(".opus"):      # just before a segment's warm-up, then into the segment
                    fmt = wav_parts(ref)[0]
                    head, ba = ref.index(b"data") + 8, fmt[4]
                    offs = [head + int((n * 4 + t) * 48000) * ba for n in range(1, 4) for t in (2.92, 4.05)]
                for off in offs:
                    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                    if os.pread(fd, 4096, off) != ref[off:off+4096]:
                        bad += 1
                for _ in range(args.reads):
                    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)    # drop what is cached
                    off = rnd.randrange(len(ref)); n = rnd.randrange(1, 300000)
                    if os.pread(fd, n, off) != ref[off:off+n]:
                        bad += 1
                os.close(fd)
                with open(path, "rb") as fh:
                    whole = fh.read()
            except OSError as e:
                print(f"{rel}{ext}: FAIL {e.strerror} (refused? see the log of the mount)")
                fails += 1
                continue
            res = [("whole read", whole == ref), (f"{args.reads} random reads", bad == 0)]
            line = f"{rel}{ext}: " + ", ".join(f"{k} {'ok' if v else 'FAIL'}" for k, v in res)
            line += "; reference: " + ref_check(src, whole)
            if "5.1-tones" in f or "7.1-tones" in f:
                line += "; " + tones_check(whole)
            print(line)
            fails += ("FAIL" in line)
    if not checked:
        sys.exit("no presented files found to check")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
