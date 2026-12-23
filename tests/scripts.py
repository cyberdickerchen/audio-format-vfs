#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks audio-format-vfs-sources and audio-format-vfs-guard with copies that use a temporary folder and a
stand-in for systemctl. Needs no root and touches no installation.

usage: scripts.py [--dir TMPDIR]
"""
import argparse, importlib.machinery, importlib.util, json, os, re, shutil, subprocess, sys, tempfile, time

ap = argparse.ArgumentParser()
ap.add_argument("--dir")
args = ap.parse_args()
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
N = "audio-format-vfs"
T = os.path.realpath(tempfile.mkdtemp(prefix="afv-", dir=args.dir))
fails = passed = 0


def check(what, ok, got=""):
    global fails, passed
    passed += bool(ok)
    fails += not ok
    print(("ok    " if ok else "FAIL  ") + what + ("" if ok else f"  ({got})"), flush=True)


def patched(name):
    s = open(f"{HERE}/{name}", encoding="utf-8").read()
    for a, b in ((f"'/etc/{N}", f"'{T}/etc"), ("'/etc/systemd/", f"'{T}/etc/systemd/"), ("'/run/", f"'{T}/run/"), (f"'/mnt/{N}'", f"'{T}/mnt'"),
                 (f"'/usr/local/bin/{N}-sources'", f"'{T}/{N}-sources'"), ("os.geteuid()", "0")):
        s = s.replace(a, b)
    left = re.findall(r"'/(?:etc|run|mnt|usr/local)/[^']*'", s)
    left = [x for x in left if not x.startswith(f"'{T}/")
            and x not in ("'/etc/fstab'", f"'/usr/local/bin/{N}'", "'/mnt/data'")]     # read, never run, a comment
    if left:
        sys.exit(f"{name}: paths of the real system left in the copy: {left}")
    p = f"{T}/{name}"
    with open(p, "w", encoding="utf-8") as f:
        f.write(s)
    os.chmod(p, 0o755)
    return p


def load(path, name):
    loader = importlib.machinery.SourceFileLoader(name, path)
    m = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(m)
    return m


def conf(text, raw=None):
    with open(T + "/etc/" + N + ".conf", "wb") as f:
        f.write(raw if raw is not None else text.encode())


def sources(*a):
    return subprocess.run([sys.executable, T + f"/{N}-sources", *a], capture_output=True, text=True,
                          env={**os.environ, "PATH": T + "/bin:" + os.environ["PATH"]}, timeout=60)


def calls():
    p = T + "/calls"
    c = open(p).read() if os.path.exists(p) else ""
    open(p, "w").close()
    return c


try:
    for d in ("etc", "run", "mnt", "bin"):
        os.makedirs(f"{T}/{d}")
    with open(T + "/bin/systemctl", "w") as f:
        f.write(f'#!/bin/sh\necho "$@" >> {T}/calls\ncase "$1" in\n'
                f'list-units) cat {T}/units 2>/dev/null;;\n'
                f'show) echo ActiveState=active; echo UnitFileState=enabled; echo ActiveEnterTimestampMonotonic=1;;\nesac\n')
    os.chmod(T + "/bin/systemctl", 0o755)
    src = load(patched(f"{N}-sources"), "sources")

    # ---- names
    src.mount_points = lambda: {"/", "/mnt/usb_ssd", "/mnt/nas/Big Share"}
    for path, want in (("/srv/music/Lossy", "root-music-lossy"), ("/mnt/usb_ssd/Music/Lossy", "usb_ssd-music-lossy"),
                       ("/mnt/usb_ssd/Lossy", "usb_ssd-lossy"), ("/mnt/usb_ssd", "usb_ssd"),
                       ("/mnt/nas/Big Share/A/B", "big_share-a-b"), ("/mnt/usb_ssd2/X", "root-usb_ssd2-x"),
                       ("/srv/m/Björk", "root-m-bjork"), ("/srv/m/#1's", "root-m-_1_s")):
        check(f"name of {path}", src.derive_name(path) == want, src.derive_name(path))
    a, b = src.derive_name("/srv/m/Rock 日本"), src.derive_name("/srv/m/Rock 中国")
    check("names in other scripts stay apart and valid", a != b and src.NAME_OK.fullmatch(a) and src.NAME_OK.fullmatch(b), (a, b))

    # ---- config
    for text, word in (("source = relative/path\n", "bad line"), ("sauce = /x\n", "bad line"),
                       ("source = /a\nsource = /a/b\n", "inside each other"), ("source = /a\noptional = /a/\n", "listed twice"),
                       (f"source = {T}/mnt/x\n", "must not contain"), ("source = /\n", "must not contain")):
        conf(text)
        r = sources("list")
        check(f"refused with a reason: {text.strip()!r}", r.returncode and word in r.stderr and "Traceback" not in r.stderr, r.stderr)
    conf("", b"source = /caf\xe9\n")
    r = sources("list")
    check("a config that isn't UTF-8 is refused with a reason", r.returncode and "UTF-8" in r.stderr, r.stderr)
    conf("", "﻿Source = /srv/#1 Hits/A   # comment\n# x\noptional=/srv/B\ncache = /c\n".encode())
    r = sources("list")
    check("byte order mark, comments, '#' in a path, other options",
          [l.split("\t")[1:] for l in r.stdout.splitlines()] == [["required", "/srv/#1 Hits/A"], ["optional", "/srv/B"]], r)

    # ---- sync and prune
    calls()
    r = sources("sync")
    c = calls()
    names = dict(reversed(l.rstrip("\n").split("\t")) for l in open(T + "/etc/names"))
    na, nb = names["/srv/#1 Hits/A"], names["/srv/B"]
    check("sync starts every source and stores the names", f"enable --now {N}@{na}.service" in c and f"{N}@{nb}.service" in c, c)
    with open(T + "/units", "w") as f:
        f.write(f"{N}@{na}.service loaded active running x\n{N}@{nb}.service loaded active running x\n")
    conf("optional = /srv/B\n")
    r = sources("prune", "--guard")
    check("the guard's prune leaves a config alone that was just edited", "stop" not in calls())
    for p in (N + ".conf", "names"):
        os.utime(f"{T}/etc/{p}", (time.time() - 300,) * 2)
    r = sources("prune", "--guard")
    c = calls()
    check("... stops the removed source later, and only that", f"stop --no-block {N}@{na}.service" in c and nb not in c.split("stop", 1)[1], c)
    conf("optional = /srv/B\nsource = /srv/#1 Hits/A\n")
    sources("sync")
    check("a source keeps its name when it returns or the order changes",
          dict(reversed(l.rstrip("\n").split("\t")) for l in open(T + "/etc/names")) == names)
    os.rename(T + "/etc/names", T + "/etc/names.away")
    calls()
    r = sources("sync")
    check("sync refuses to guess when the names file is missing", r.returncode and "stop" not in calls(), r.stderr)
    os.rename(T + "/etc/names.away", T + "/etc/names")

    # ---- guard: what it does with each kind of answer
    g = load(patched(f"{N}-guard"), "guard")
    S = T + "/src"
    os.makedirs(S + "/x")
    restarts = []
    g.unit_state = lambda u: (True, 9999)
    g.recover = lambda u, m: (restarts.append(u), (False, "test"))[1]
    g.log = lambda m: None

    def runs(n, answer, src=S):
        st, restarts[:] = {}, []
        g.probe = lambda m: answer
        for i in range(n):
            ok, detail = g.check("m", src, st, time.time() + i * 4000)
        return ok, detail, len(restarts)

    check("guard: a good probe", runs(3, (True, "read x")) == (True, "read x", 0))
    check("guard: a hung mount is restarted after the second time", runs(1, (False, "probe hung > 45s"))[2] == 0
          and runs(2, (False, "probe hung > 45s"))[2] == 1)
    check("guard: a dead connection too", runs(2, (False, "OSError: [Errno 107]"))[2] == 1)
    for a in ("probe hung > 45s", "answers with an error: Input/output error", "not mounted"):
        check(f"guard: source away, '{a[:20]}': waits", runs(5, (False, a), T + "/gone")[1:] == ("source offline", 0))
    check("guard: an error although the source is there: one restart only", runs(6, (False, "answers with an error: x"))[2] == 1)
    r = load(patched(f"{N}-guard"), "guard2")
    r.fuse_connection = lambda m: "1"
    v = T + "/view/A"
    os.makedirs(v)
    check("guard probe: an empty mount is fine", r.probe(T + "/view")[0])
    open(v + "/a.wav", "wb").write(b"x" * 100000)
    check("guard probe: reads a file", r.probe(T + "/view") == (True, "read 'A/a.wav'"), r.probe(T + "/view"))
    if os.geteuid():
        os.chmod(v + "/a.wav", 0)
        check("guard probe: a refused file is not a failure", r.probe(T + "/view")[0], r.probe(T + "/view"))
    check("guard probe: a missing folder is an answer", r.probe(T + "/none")[1].startswith("answers with an error"))
    check("the copies left the state files alone", not os.path.exists(T + "/run/" + N + "-guard.json"))
finally:
    shutil.rmtree(T, ignore_errors=True)
print(f"{passed} passed, {fails} failed")
sys.exit(1 if fails else 0)
