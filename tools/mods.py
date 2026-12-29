#!/usr/bin/env python3
"""Mods for the port. The game's own files are only read.

  mods.py scan  FOLDER                      what each mod in the folder replaces
  mods.py build OUT.psarc MOD[=VARIANT] ... one ms3patchv0106.psarc with the chosen mods; the later mod wins

A mod is an archive (zip, 7z), a folder, a single file of the game under its own name (vehicledefs.xml) or a ready ms3patchv0106.psarc. Of a ready psarc only the files
that differ from the original 01.06 are taken, so several such mods work together."""
import difflib, hashlib, io, json, os, re, shutil, struct, subprocess, sys, tempfile, weakref, xml.dom.minidom, xml.parsers.expat, zipfile, zlib
from concurrent.futures import ThreadPoolExecutor
import edition, host
from tongue import tr

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DISC = os.path.join(ROOT, "vfs/disc/PS3_GAME/USRDIR/ms3.psarc")
PATCH = "ms3patchv0106.psarc"


def _follow(e):
    global UPD, BASE
    UPD = os.path.join(ROOT, "vfs/dev_hdd0/game", e.title, "USRDIR/ms3patchv01%02d.psarc")
    BASE = UPD % 6
edition.follow(_follow)


FOLDER = os.path.join(os.path.dirname(ROOT), "mods")
NOTES = os.path.join(ROOT, "cache/mods.json")
KINDS = (".zip", ".7z", ".psarc", ".rar")
LOOSE = (".xml", ".cfg", ".csv", ".rpk", ".gtf", ".dec", ".ins", ".liv", ".vsb", ".aeb", ".aes", ".ait")   # single files of the game
TEXTS = (".xml", ".cfg")       # changed by several mods, such a file gets the changes of all of them
SKIP = (".txt", ".png", ".jpg", ".exe", ".url", ".md", ".pdf")


class Psarc:
    def __init__(self, path):
        self.path, self.f = path, open(path, "rb")
        weakref.finalize(self, self.f.close)
        magic, self.ver, self.comp, toc, es, n, self.bs, self.flags = struct.unpack(">4sI4sIIIII", self.f.read(32))
        if magic != b"PSAR" or self.comp != b"zlib" or es != 30:
            raise ValueError(tr("не архив игры: ") + os.path.basename(path))
        t = self.f.read(toc - 32)
        rows = [(t[i:i + 16], int.from_bytes(t[i + 16:i + 20], "big"), int.from_bytes(t[i + 20:i + 25], "big"),
                 int.from_bytes(t[i + 25:i + 30], "big")) for i in range(0, n * 30, 30)]
        w = 2 if self.bs <= 65536 else 3
        z = t[n * 30:]
        self.z = [int.from_bytes(z[i:i + w], "big") for i in range(0, len(z) - w + 1, w)]
        self.rows = rows
        self.names = self._data(rows[0]).decode("latin1").split("\n")
        self.files = dict(zip(self.names, rows[1:]))

    def blocks(self, row):
        """Stored blocks of one file, as they lie in the archive: [(size field, bytes)]"""
        _, k, size, off = row
        out, left = [], size
        self.f.seek(off)
        while left > 0:
            s = self.z[k]; k += 1
            out.append((s, self.f.read(s or min(self.bs, left) if s else self.bs)))
            left -= self.bs
        return out

    def _data(self, row):
        out, left = [], row[2]
        for s, d in self.blocks(row):
            want = min(self.bs, left)
            if len(d) != want or d[:1] == b"\x78":
                try: d = zlib.decompress(d)
                except zlib.error: pass
            out.append(d); left -= want
        return b"".join(out)[:row[2]]

    def read(self, name): return self._data(self.files[name])


def pack(path, base, changes, level=9):
    """base with files replaced or added; blocks that did not change are copied as they are."""
    names = [n for n in base.names] + sorted(n for n in changes if n not in base.files)
    bs = base.bs
    def press(d):
        c = zlib.compress(d, level)
        return (len(c), c) if len(c) < len(d) else (len(d) % bs, d)
    pool = ThreadPoolExecutor(os.cpu_count())               # zlib works outside the interpreter lock
    def squeeze(data): return list(pool.map(press, (data[i:i + bs] for i in range(0, len(data), bs))))
    items = [(b"\0" * 16, *(lambda m: (len(m), squeeze(m)))("\n".join(names).encode("latin1")))]
    for n in names:
        if n in changes: items.append((hashlib.md5(n.upper().encode("latin1")).digest(), len(changes[n]), squeeze(changes[n])))
        else: r = base.files[n]; items.append((r[0], r[2], base.blocks(r)))
    w = 2 if bs <= 65536 else 3
    toc = 32 + 30 * len(items) + w * sum(len(b) for _, _, b in items)
    rows, sizes, off = b"", b"", toc
    for h, size, bl in items:
        rows += h + struct.pack(">I", len(sizes) // w) + size.to_bytes(5, "big") + off.to_bytes(5, "big")
        for s, d in bl: sizes += s.to_bytes(w, "big"); off += len(d)
    tmp = path + ".part"
    with open(tmp, "wb") as f:
        f.write(struct.pack(">4sI4sIIIII", b"PSAR", base.ver, b"zlib", toc, 30, len(items), bs, base.flags) + rows + sizes)
        for _, _, bl in items:
            for _, d in bl: f.write(d)
    pool.shutdown()
    os.replace(tmp, path)


def slurp(path):
    with open(path, "rb") as f: return f.read()


def game_index():
    """Every file of the game, and the full names behind each bare file name."""
    full, bare = {}, {}
    for p in [DISC] + [UPD % i for i in range(1, 7)]:
        for n in Psarc(p).names: full[n.lower()] = n
    for n in full.values(): bare.setdefault(n.rsplit("/", 1)[1].lower(), []).append(n)
    return full, bare, {n.split("/")[1].lower() for n in full.values() if n.count("/") > 1}


def unpack(src, into):
    """Links and special files are dropped afterwards."""
    host.unpack(src, into)


def place(rel, index):
    """(variant, name in the game) of a file of a mod, or None"""
    full, bare, tops = index
    parts = rel.split("/")
    for i, p in enumerate(parts[:-1]):
        if p.lower() in tops:
            n = "/" + "/".join(parts[i:])
            return "/".join(parts[:i]), full.get(n.lower(), n)
    hit = bare.get(parts[-1].lower(), [])
    return ("/".join(parts[:-1]), hit[0]) if len(hit) == 1 else None


def load(src, index, base):
    """{variant: {name in the game: bytes}}, [files nobody knows where to put]"""
    out, odd = {}, []
    if src.lower().endswith(".psarc"): return {"": diff(src, base)}, odd
    if not os.path.isdir(src):                              # a file of the game as it is, also one that is itself a zip (camera settings)
        name = os.path.basename(src).lower()
        hit = index[1].get(name) or index[1].get(re.sub(r" ?\(\d+\)(?=\.\w+$)", "", name), [])          # "vehicledefs (1).xml"
        if len(hit) == 1: return {"": {hit[0]: rezip(slurp(src), hit[0])}}, odd
        if name.endswith(LOOSE): return {}, hit
    with tempfile.TemporaryDirectory(prefix="ms3mod-") as tmp:
        if os.path.isdir(src): tmp = src
        else: unpack(src, tmp)
        for d, sub, fs in os.walk(tmp):
            sub[:] = sorted(x for x in sub if not os.path.islink(os.path.join(d, x)))
            for f in sorted(fs):
                p = os.path.join(d, f); rel = os.path.relpath(p, tmp).replace(os.sep, "/")
                if os.path.islink(p) or not os.path.isfile(p): continue
                if f.lower().endswith(".psarc"): out[os.path.dirname(rel)] = diff(p, base); continue
                to = place(rel, index)
                if to: out.setdefault(to[0], {})[to[1]] = slurp(p)
                elif not f.lower().endswith(SKIP): odd.append(rel)
    return {k: v for k, v in out.items() if v}, odd


def rezip(data, name):
    """The game's own zips have no outer folder named after the archive; people's often do."""
    if not name.lower().endswith(".zip"): return data
    z = zipfile.ZipFile(io.BytesIO(data)); top = name.rsplit("/", 1)[1][:-4].lower() + "/"
    files = [i for i in z.infolist() if not i.is_dir()]
    if not files or not all(i.filename.lower().startswith(top) for i in files): return data
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as o:
        for i in files:
            n = zipfile.ZipInfo(i.filename[len(top):], i.date_time); n.compress_type = i.compress_type
            o.writestr(n, z.read(i))
    return out.getvalue()


def diff(path, base):
    p = Psarc(path)
    def same(n): return n in base.files and p.files[n][2] == base.files[n][2] and p.read(n) == base.read(n)
    return {n: p.read(n) for n in p.names if not same(n)}


def stamp(path):
    """Changes when the mod does."""
    if not os.path.isdir(path): s = os.stat(path); return [s.st_mtime_ns, s.st_size]
    all_ = [os.stat(os.path.join(d, f)) for d, _, fs in os.walk(path) for f in fs if os.path.exists(os.path.join(d, f))]
    return [max((s.st_mtime_ns for s in all_), default=0), sum(s.st_size for s in all_)]


def listing(folder=None):
    """{file name: {"variants": {name: [files of the game]}, "odd": [...], "error": text}}. What was read once is remembered."""
    folder = folder or FOLDER
    try:
        with open(NOTES, encoding="utf-8") as f: old = json.load(f)
    except (OSError, ValueError): old = {}
    out, index, base = {}, None, None
    rules = [stamp(__file__), stamp(BASE) if os.path.exists(BASE) else None]
    for f in sorted(os.listdir(folder), key=str.lower) if os.path.isdir(folder) else ():
        p = os.path.join(folder, f)
        if f.startswith(".") or not (os.path.isdir(p) or f.lower().endswith(KINDS + LOOSE)): continue
        key = stamp(p) + rules
        if isinstance(old, dict) and old.get(p, {}).get("key") == key: out[f] = old[p]; continue
        note = {"key": key, "variants": {}, "odd": [], "error": ""}
        try:
            if index is None: index, base = game_index(), Psarc(BASE)
            v, note["odd"] = load(p, index, base)
            note["variants"] = {k: sorted(files) for k, files in v.items()}
            if not v: note["error"] = "Внутри нет файлов для этой игры" if not f.lower().endswith(LOOSE) else \
                "В игре несколько файлов с таким именем, нужен архив с папками" if note["odd"] else "В игре нет файла с таким именем"
        except FileNotFoundError as x: note["error"] = "Не найдено: " + os.path.basename(str(x.filename))
        except (ValueError, struct.error, IndexError, OSError, subprocess.CalledProcessError, zipfile.BadZipFile, zlib.error): note["error"] = "Файл не читается"
        out[f] = note
    os.makedirs(os.path.dirname(NOTES), exist_ok=True)
    keep = {p: n for p, n in old.items() if os.path.dirname(p) != folder and os.path.exists(p)} if isinstance(old, dict) else {}
    with open(NOTES + ".tmp", "w", encoding="utf-8") as f: json.dump({**keep, **{os.path.join(folder, n): v for n, v in out.items()}}, f, ensure_ascii=False)
    os.replace(NOTES + ".tmp", NOTES)
    return out


def add(path, folder=None):
    """A copy of the mod in the folder. One with the same name and other contents gets a number."""
    folder = folder or FOLDER
    os.makedirs(folder, exist_ok=True)
    if os.path.realpath(os.path.dirname(path)) == os.path.realpath(folder): return os.path.basename(path)
    if not path.lower().endswith(KINDS + LOOSE): raise ValueError(tr("подходят zip, 7z, rar, psarc и отдельные файлы игры, например vehicledefs.xml"))
    name, k = os.path.basename(path), 1
    stem, ext = os.path.splitext(name)
    while os.path.exists(os.path.join(folder, name)):
        if slurp(os.path.join(folder, name)) == slurp(path): return name
        k += 1; name = f"{stem} ({k}){ext}"
    shutil.copyfile(path, os.path.join(folder, name) + ".part")
    os.replace(os.path.join(folder, name) + ".part", os.path.join(folder, name))
    return name


def together(high, old, low):
    """A three-way merge by lines, as `git merge-file --ours` does it: where both changed the same place, the first one's lines stay."""
    a, o, b = (t.splitlines(True) for t in (high, old, low))
    def changes(new): return [op[1:] for op in difflib.SequenceMatcher(None, o, new, False).get_opcodes() if op[0] != "equal"]
    mine, theirs, out, at = changes(a), changes(b), [], 0
    while mine or theirs:
        first = min(c[0][0] for c in (mine, theirs) if c)
        end, took = first, {0: [], 1: []}
        while True:                                               # everything that touches this stretch belongs to it
            more = False
            for k, c in enumerate((mine, theirs)):
                while c and (c[0][0] < end or c[0][0] == first or (c[0][0] == end and took[1 - k])):
                    took[k].append(c.pop(0)); end = max(end, took[k][-1][1]); more = True
            if not more: break
        out += o[at:first]
        k = 0 if took[0] else 1
        new, (o1, _, n1, _), (_, o2, _, n2) = (a, b)[k], took[k][0], took[k][-1]
        out += new[n1 - (o1 - first):n2 + (end - o2)]
        at = end
    return "".join(out + o[at:])


def merge(name, low, high, base):
    """Two mods changed one text file: the changes of both, the higher mod's where they meet. None: it cannot be done."""
    import profile_mod
    if not name.lower().endswith(TEXTS) or low == high: return None
    try:
        three = [d.decode("utf-8-sig").replace("\r\n", "\n") for d in (high, profile_mod.newest(name.lower(), base)[1], low)]
        text = together(*[t if t.endswith("\n") else t + "\n" for t in three])
        if name.lower().endswith(".xml"): xml.dom.minidom.parseString(text.encode())
    except (OSError, KeyError, StopIteration, ValueError, subprocess.CalledProcessError, xml.parsers.expat.ExpatError): return None
    head = b"\xef\xbb\xbf" if high.startswith(b"\xef\xbb\xbf") else b""
    return head + (text.replace("\n", "\r\n") if b"\r\n" in high else text).encode("utf-8")


def build(out, chosen, say=lambda text: None):
    """chosen: [(path, variant)]; the later mod wins, but text files that several mods change are put together. Returns how many files changed."""
    index, base, changes = game_index(), Psarc(BASE), {}
    for src, want in chosen:
        v, _ = load(src, index, base)
        if want not in v and len(v) != 1: raise ValueError(tr("{}: выбери вариант: {}").format(os.path.basename(src), ', '.join(v)))
        new = v[want] if want in v else next(iter(v.values()))
        for n in sorted(set(new) & set(changes)):
            both = merge(n, changes[n], new[n], base)
            if both is None: say(tr("заменён другим модом: ") + n)
            else: new = {**new, n: both}
        changes.update(new)
    pack(out, base, changes)
    return len(changes)


def main(a):
    if len(a) < 2 or a[0] not in ("scan", "build"): sys.exit(__doc__)
    if a[0] == "scan":
        index, base = game_index(), Psarc(BASE)
        for f in sorted(os.listdir(a[1])):
            p = os.path.join(a[1], f)
            if not (os.path.isdir(p) or f.lower().endswith(KINDS + LOOSE)): continue
            try: v, odd = load(p, index, base)
            except (ValueError, subprocess.CalledProcessError) as x: print(tr("{}: не читается ({})").format(f, x)); continue
            print(tr("{}: вариантов {}").format(f, len(v)))
            for k, files in v.items(): print(tr("   [{}] файлов {}: {}").format(k or tr('основной'), len(files), ', '.join(list(files)[:3])))
            if odd: print(tr("   непонятно, куда положить:"), ", ".join(odd[:5]))
        return
    chosen = [m.partition("=")[::2] for m in a[2:]]
    try: print(tr("{}: изменено файлов {}").format(a[1], build(a[1], chosen, print)))
    except ValueError as x: sys.exit(str(x))


if __name__ == "__main__": main(sys.argv[1:])
