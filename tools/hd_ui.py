#!/usr/bin/env python3
"""Sharper menu pictures for the launcher's own mod: reads the menu art out of this copy of the game, has hd_ui
(hd_ui.c, built on first use) redraw it larger and writes one pack for PS3RECOMP_HD_TEXTURES. The game's files
are only read, and the pack holds pictures of the game: it is made here and is not to be handed on.

    hd_ui.py OUT [THREADS]        progress in percent on stdout"""
import os, shutil, struct, subprocess, sys, tempfile, zlib
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, "hd_ui.c")
sys.path.insert(0, HERE)
import host, mods, profile_mod

PACKS = ("be", "common", "common_paused", "fe", "customisation", "loading", "unlocks", "festivalprogression")
ROOMS = ("lobby_01", "lobby_02", "lobby_04", "rookie_01", "rookie_02", "rookie_03", "survivor_01", "survivor_02", "vet_01", "vet_02")  # drawn scenes behind the menus
KINDS = {9: 1, 10: 2, 11: 3}
# Real-ESRGAN (github.com/xinntao/Real-ESRGAN, v0.2.5.0): a network that redraws drawings. Used when it lies here, runs on the video card.
NET = os.path.join(HERE, "..", "cache", "realesrgan")
NET_URL = "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesrgan-ncnn-vulkan-20220424-ubuntu.zip"
NET_SIZE, NET_SHA256 = 46931474, "e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96"
NET_FILES = ("realesrgan-ncnn-vulkan", "models/realesrgan-x4plus-anime.bin", "models/realesrgan-x4plus-anime.param",
             "models/realesr-animevideov3-x2.bin", "models/realesr-animevideov3-x2.param")
PORTION = 8e6           # pixels a time: larger ones take gigabytes on the way
SMALLEST = 13           # frames are put together from tiles of 4 and 8: larger ones would show their seams


def pictures(names=PACKS):
    """(name, w, h, kind, levels, bytes) of every picture in the menu packs, each once."""
    base, seen = mods.Psarc(mods.BASE), set()
    files = ["/ui/art/ui_art_%s.rpk" % n for n in names] + (["/worlds/gui_background_%s.rpk" % n for n in ROOMS] if names is PACKS else [])
    for file in files:
        rpk = profile_mod.Rpk(profile_mod.newest(file, base)[1])
        for key, data, _, short, *_ in rpk.items:
            if key >> 48 != 5: continue
            w, h, deep, fmt = struct.unpack_from(">4H", data, 28)
            pixels = data[43:]
            if fmt not in KINDS or deep > 1 or min(w, h) < SMALLEST or pixels in seen: continue
            name = rpk.name(short[0]) if short else "%x" % key
            if name.endswith("_centre.dds"): continue               # photographs of the tracks, full size already
            seen.add(pixels)
            yield name, w, h, KINDS[fmt], data[36], pixels


def tool():
    """The program that does the work, built when it is missing or older than its source."""
    source, made = SOURCE, os.path.join(HERE, "..", "build", "hd_ui" + host.EXT)
    if not os.path.exists(made) or os.path.getmtime(made) < os.path.getmtime(source):
        cc = os.environ.get("CC") or next((c for c in ("cc", "clang", "gcc") if host.which(c)), "cc")
        os.makedirs(os.path.dirname(made), exist_ok=True)
        subprocess.run([host.which(cc) or cc, "-O3", "-march=native", "-ffast-math", "-fopenmp", "-o", made + ".new", source] + (["-static"] if host.WINDOWS else ["-lm"]),
                       check=True, env=host.environment(), **host.QUIET)
        os.replace(made + ".new", made)
    return made


def net_ready():
    return all(os.path.exists(os.path.join(NET, f)) for f in NET_FILES)


def _unpack_png(path):
    """A PNG's rows as they are inside, after its size; hd_ui undoes the rest."""
    with open(path, "rb") as f: d = f.read()
    at, z = 8, []
    while at < len(d):
        n, name = struct.unpack_from(">I4s", d, at)
        if name == b"IHDR": w, h, bits, colour, _, _, laced = struct.unpack_from(">IIBBBBB", d, at + 8)
        elif name == b"IDAT": z.append(memoryview(d)[at + 8:at + 8 + n])
        at += n + 12
    if (bits, colour, laced) != (8, 2, 0): raise RuntimeError("unexpected PNG: " + path)
    with open(path[:-4] + ".raw", "wb") as f: f.write(struct.pack("<2I", w, h)); f.write(zlib.decompress(b"".join(z)))
    os.remove(path)


def _network(folder, name, scale):
    """Every sheet in folder, drawn anew, larger, under the same name as .raw."""
    if not os.listdir(folder): return
    made = folder + ".large"
    os.mkdir(made)
    r = subprocess.run([os.path.join(NET, "realesrgan-ncnn-vulkan"), "-i", folder, "-o", made, "-m", os.path.join(NET, "models"), "-n", name, "-s", str(scale)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    if r.returncode or len(os.listdir(made)) != len(os.listdir(folder)): raise RuntimeError("Real-ESRGAN: " + r.stderr.decode(errors="replace")[-300:])
    with ThreadPoolExecutor(4) as pool: list(pool.map(_unpack_png, [os.path.join(made, f) for f in os.listdir(made)]))
    shutil.rmtree(folder)
    os.rename(made, folder)


def _join(parts, out):
    """One pack out of several: entries sorted by hash, then the pictures."""
    rows = []
    for p in parts:
        with open(p, "rb") as f:
            n, = struct.unpack("<8xI4x", f.read(16))
            rows += [(*struct.unpack("<Q4H2IQ", f.read(32)), p) for _ in range(n)]
    rows = sorted({r[0]: r for r in rows}.values())
    at = (16 + 32 * len(rows) + 4095) & ~4095
    with open(out, "wb") as o:
        o.write(b"MSHDUI1\0" + struct.pack("<2I", len(rows), 0))
        start = at
        for r in rows: o.write(struct.pack("<Q4H2IQ", *r[:7], at)); at += r[6]
        o.seek(start)
        files = {p: open(p, "rb") for p in parts}
        for r in rows: files[r[8]].seek(r[7]); o.write(files[r[8]].read(r[6]))
        for f in files.values(): f.close()


def draw(out, threads, say, records):
    """The same pack with the outlines of the network."""
    parts, total, done = [], sum(w * h for w, h, _ in records), 0
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(out))) as top:
        while records:
            n = size = 0
            while n < len(records) and (not n or size + records[n][0] * records[n][1] <= PORTION): size += records[n][0] * records[n][1]; n += 1
            work, parts = os.path.join(top, "sheets"), parts + [os.path.join(top, "%d.part" % len(parts))]
            for k in "ca": os.makedirs(os.path.join(work, k))
            with open(os.path.join(top, "list"), "wb") as f: f.writelines(r[2] for r in records[:n])
            subprocess.run([tool(), "sheets", f.name, work], check=True, **host.QUIET)
            _network(os.path.join(work, "c"), "realesrgan-x4plus-anime", 4)
            _network(os.path.join(work, "a"), "realesr-animevideov3", 2)
            subprocess.run(**host.gently([tool(), f.name, parts[-1], str(threads), work]), check=True, stdout=subprocess.DEVNULL)
            shutil.rmtree(work)
            records, done = records[n:], done + size
            say(int(done * 100 / total))
        _join(parts, out + ".new")


def build(out, threads=None, say=lambda percent: None, names=PACKS, only=None, network=None):
    """network: None uses it when it is there; if it fails, the way without it still works."""
    out, threads = os.path.abspath(out), threads or max(1, (os.cpu_count() or 4) - 2)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    records = [(w, h, struct.pack("<5I", w, h, kind, levels, len(pixels)) + pixels) for name, w, h, kind, levels, pixels in pictures(names) if not only or only(name)]
    if net_ready() if network is None else network:
        try:
            draw(out, threads, say, records)
            return os.replace(out + ".new", out)
        except (OSError, RuntimeError, subprocess.SubprocessError, zlib.error) as e:
            print("hd_ui: %s; going on without the network" % e, file=sys.stderr)
    listed = out + ".list"
    try:
        with open(listed, "wb") as f: f.writelines(r[2] for r in records)
        p = subprocess.Popen(**host.gently([tool(), listed, out + ".new", str(threads)]), stdout=subprocess.PIPE, text=True)
        last = -1
        for line in p.stdout:
            if line.strip().isdigit() and int(line) != last: last = int(line); say(last)
        if p.wait(): raise RuntimeError("hd_ui: %d" % p.returncode)
    finally:
        if os.path.exists(listed): os.remove(listed)
    os.replace(out + ".new", out)


if __name__ == "__main__":
    build(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else None, lambda n: print(n, flush=True))
