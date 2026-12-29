#!/usr/bin/env python3
"""The editions of the game the port can be made from, and which one is installed (the disc in vfs/disc says it).

The program of update 01.06 is the same in all four, instruction for instruction and address for address (compared 2026-12-29): only about 140 bytes of text
differ, such as the title id, the list of languages and a mark of the region. So one translation and one build fit all of them; the updates, the folder
of the game, its saves and its program file are each edition's own."""
import os, struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIRST = "BCUS98242"                                # the one the port was made from
STAMP = 0x10a8370                                  # where the program of 01.06 carries its build's own number
SERVER = "http://b0.ww.np.dl.playstation.net/tppkg/np/"
V = ("01.01", "01.02", "01.03", "01.04", "01.05", "01.06")


class Edition:
    def __init__(self, title, region, maker, folder, stamp, updates, lead=None):
        self.title, self.region, self.maker, self.folder, self.stamp, self.lead = title, region, maker, folder, bytes.fromhex(stamp), lead or title
        self.updates = [(v, size, sha1) for v, (size, sha1, _) in zip(V, updates)]           # SHA-1 without the last 32 bytes, as the packages are signed for
        self.revision = {v: r for v, (_, _, r) in zip(V, updates)}

    def address(self, v):
        return f"{SERVER}{self.title}/{self.folder}/{self.maker}-{self.title}_00-MS3APOCALYPSE000-A{v.replace('.', '')}-V{self.revision[v]}-PE.pkg"


EDITIONS = {e.title: e for e in (
    Edition("BCUS98242", "USA", "UP9000", "BCUS98242_T7/e40bbc2179d8d789", "5dd4e3f0b9afb32033260686a5720f24bc2e71d7", [
        (209765376, "dc6e248304a5bb2d7f299a79042e557a6e3c5e59", "0100"), (134176624, "31c739e8ecc5e9885b9fe31287ceb2387b1e56d5", "0100"),
        (11704192, "0a152551d25fde9daab544a0cd339309d33ffb3c", "0100"), (246061184, "3682389461d0af9fdb76d5958528d98086a5c04c", "0100"),
        (43421312, "65dd946868ffde0be85a12fb8f75db4c292e8d6c", "0100"), (35182368, "51cd86e4e9da8ad95c4837e65d9cc2589809e1d9", "0100")]),
    Edition("BCES00484", "Europe", "EP9000", "BCES00484_T7/47d0f0ea0691583c", "21484049e682289b31c3c66cab2e546392db0a3f", [
        (210567728, "7a4b36589d9e4f0a2ae0db51580485499aeeeb87", "0101"), (134978992, "b6440dbf2b0dcb94edb34e19e891147093667e34", "0100"),
        (12506544, "3dc14b5b7e11248a599ab16bc5fd428e778dc5a7", "0100"), (246484704, "03187c9ebc86a78b89ccd89a506358e06d725a7b", "0100"),
        (44228672, "e89a7dace073fa22f6e9f3896d72c2eb1d6a9b30", "0100"), (35984688, "7221b97a9fddb2b932835d67c24d1425cb37f64f", "0100")]),
    Edition("BCES01104", "Europe", "EP9000", "BCES01104_T8/39a5c54439549d0f", "8296b4e65e14dab89a254a17d4a9c1bd1cc009cf", [
        (210567728, "6db5ac72cfb39b1a8cb2a2688a34ac1baf35de0a", "0101"), (134978912, "5d1f33f971b88800e51420a50e16b90bbc6b42a1", "0100"),
        (12506512, "344dbdd793464732041484bdc1d780ae5c1fb830", "0100"), (246863504, "03c6f271c7fe8c57636e2bc68d25b5b39cf1de3b", "0101"),
        (44228624, "0306bace8c9699e5825deb7adbf1fefbd6bcb1ce", "0100"), (35984832, "443bb31e875873a10d20fd3552e6bab6aac972bd", "0100")], lead="BCES00484"),
    Edition("BCAS20160", "Asia", "HP9000", "BCAS20160_T5/d1234b4186613ec3", "a73cf0be83d68cd317a0bd9fc4cadd92aa8c13e3", [
        (213128592, "96c3ce18c762f39565f1baa2ff1b876bab933bf6", "0100"), (137539776, "efe469132af73bd2aee08c85cfdb4230c653ba2c", "0100"),
        (15086368, "6d2faaa17ead869a4c5eeba2dc8444e3cb8e1632", "0100"), (249424336, "98896567b938e50d938a0c04a81114825fdcdd9e", "0100"),
        (46789472, "6b99a7326d044c4bcaab08c7d51849fb55ce324d", "0100"), (38545696, "a0576ba736961e03527f9a18dc485231fda078a0", "0100")]))}


def sfo(d):
    """The texts of a PARAM.SFO."""
    if d[:4] != b"\0PSF": return {}
    keys, data, n = struct.unpack("<III", d[8:20])
    out = {}
    for i in range(n):
        k, fmt, size, _, off = struct.unpack("<HHIII", d[20 + i * 16:36 + i * 16])
        if fmt == 0x204: out[d[keys + k:].split(b"\0")[0].decode("latin1")] = d[data + off:data + off + size].split(b"\0")[0].decode("utf-8", "replace")
    return out


def installed(root=None):
    """The title id of the disc in vfs/disc, or an empty text."""
    try:
        with open(os.path.join(root or ROOT, "vfs/disc/PS3_GAME/PARAM.SFO"), "rb") as f: t = sfo(f.read(1 << 16)).get("TITLE_ID", "")
    except (OSError, ValueError, struct.error): return ""
    return t if t in EDITIONS else ""


def now(root=None): return EDITIONS[installed(root) or FIRST]


def program(path):
    """The edition a decrypted EBOOT.elf belongs to, or an empty text."""
    try:
        with open(path, "rb") as f:
            f.seek(STAMP)
            stamp = f.read(20)
    except OSError: return ""
    return next((e.title for e in EDITIONS.values() if e.stamp == stamp), "")


def swap(old, new, root):
    """Another disc took the place of the first: the program and the unpacked files on hdd1 are put away under the old title, and those of the new one come back.
    The game names its unpacked files by the name alone, so two editions must not share them."""
    elf, vfs = os.path.join(root, "elf"), os.path.join(root, "vfs")
    was = program(os.path.join(elf, "EBOOT.elf")) or old
    if was and was != new:
        for n in ("EBOOT.elf", "EBOOT.BIN"):
            if os.path.exists(os.path.join(elf, n)):
                os.makedirs(os.path.join(elf, was), exist_ok=True)
                os.replace(os.path.join(elf, n), os.path.join(elf, was, n))
    for n in ("EBOOT.elf", "EBOOT.BIN"):
        kept = os.path.join(elf, new, n)
        if os.path.exists(kept) and not os.path.exists(os.path.join(elf, n)): os.replace(kept, os.path.join(elf, n))
    if old and old != new:
        hdd, kept = os.path.join(vfs, "dev_hdd1"), os.path.join(vfs, "dev_hdd1.")
        if os.path.isdir(hdd) and not os.path.exists(kept + old): os.rename(hdd, kept + old)
        if os.path.isdir(kept + new) and not os.path.exists(hdd): os.rename(kept + new, hdd)
        os.makedirs(hdd, exist_ok=True)


_told = []


def follow(tell):
    """tell(edition) now and whenever another disc is installed: modules keep their paths up to date with it."""
    _told.append(tell)
    tell(now())


def changed():
    e = now()
    for tell in _told: tell(e)
