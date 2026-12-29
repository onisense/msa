#!/usr/bin/env python3
"""DLC for the port: install, list and remove packages the player already has.

  dlc.py show FILE.pkg          what is inside
  dlc.py install FILE.pkg|.rap
  dlc.py list
  dlc.py remove NAME            a package from the list

Only new files are ever written: a package that wants to replace a file of the game is refused (that is an update,
not DLC). What was installed is written down, so it can be taken out again.
Licenses are not touched. Free packs (license type 3) open by themselves; the port cannot open the others yet:
their .rap is only checked and kept where a console keeps it."""
import hashlib, json, os, re, struct, sys, weakref
import host
from tongue import tr

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TITLE = "BCUS98242"
GAME = os.path.join(ROOT, "vfs/dev_hdd0/game", TITLE)
EXDATA = os.path.join(ROOT, "vfs/gamedata/dev_hdd0/home/00000001/exdata")
STATE = os.path.join(ROOT, "dlc/installed.json")
ART = os.path.join(ROOT, "dlc/art")
RETAIL = bytes.fromhex("2E7B71D7C9C9A14EA3221F188828B8F8")      # the public key of the package format, the same for all
LIMIT = 4 << 30
SKIP = {"PARAM.SFO", "ICON0.PNG", "ICON1.PAM", "PIC0.PNG", "PIC1.PNG", "PIC2.PNG", "SND0.AT3", "PS3LOGO.DAT"}  # its page in the console's menu

# Which car a pack opens: the game's own table, /data/databases/vehicles.xml.
CARS = {1: "Italia Torquemada", 2: "Italia Tauromachia", 3: "Wulff DT566M Carbon Edition", 4: "Mirage 401 Carbon Edition",
        5: "Italia Areto Carbon Edition", 6: "Voodoo Acheron", 7: "Wasabi Kimachi", 8: "Mirage LX7", 9: "Monarch Vestige-R",
        10: "Falfer Tombstone", 11: "Jester Arclight", 12: "Patriot Surger", 13: "Wombat Darkwood", 14: "Wulff DT566M",
        15: "Mirage 401", 16: "Italia Areto", 17: "Patriot Pit Bull Carbon Edition", 18: "Patriot Pit Bull", 19: "Mojave Slugger",
        20: "Voodoo Iguana", 21: "Molotov Uradna-66", 22: "Patriot Wildtrek-X SE", 23: "Wasabi Hayato SE"}
KINDS = (("VEHICLEPACK", tr("Машины"), tr("Машина")), ("CUSTOMPACK", tr("Наборы оформления"), tr("Набор оформления")),
         ("LIVERYPACK", tr("Ливреи"), tr("Ливрея")), ("SWAPPARTPACK", tr("Детали"), tr("Набор деталей")), ("NPCHALLENGE", tr("Испытания"), tr("Испытание")))


class DlcError(Exception): pass


class Pkg:
    """A PS3 package: what it is called and its files."""
    def __init__(self, path):
        self.path, self.f = path, open(path, "rb")
        weakref.finalize(self, self.f.close)
        h = self.f.read(0x80)
        if len(h) < 0x80 or h[:4] != b"\x7fPKG": raise DlcError(tr("это не пакет PS3"))
        self.rev, kind = struct.unpack(">HH", h[4:8])
        count, = struct.unpack(">I", h[0x14:0x18])
        self.at, self.size = struct.unpack(">QQ", h[0x20:0x30])
        self.content = h[0x30:0x60].split(b"\0")[0].decode("latin1")
        self.digest, self.iv = h[0x60:0x70], int.from_bytes(h[0x70:0x80], "big")
        if kind != 1 or self.rev not in (0, 0x8000): raise DlcError(tr("пакет не для PS3"))
        if self.at + self.size > os.path.getsize(path): raise DlcError(tr("пакет скачан не до конца"))
        if not 0 < count <= 100000 or count * 32 > self.size: raise DlcError(tr("пакет повреждён"))
        self.items = {}
        table = self.data(0, count * 32)
        for i in range(count):
            name, name_len, off, size, flags, _ = struct.unpack(">IIQQII", table[i * 32:i * 32 + 32])
            if name_len > 1024 or name + name_len > self.size or off + size > self.size: raise DlcError(tr("пакет повреждён"))
            if flags & 0xff in (4, 18): continue                 # a folder
            try: n = self.data(name, name_len).decode("utf-8")
            except UnicodeDecodeError: raise DlcError(tr("пакет повреждён"))
            self.items[clean(n)] = (off, size)

    def data(self, off, size):
        """Bytes of the encrypted part. Both kinds of package are a key stream over the file."""
        if size > LIMIT: raise DlcError(tr("в пакете слишком большой файл"))
        first, skip = off // 16, off % 16
        self.f.seek(self.at + first * 16)
        raw = self.f.read((skip + size + 15) // 16 * 16)
        if len(raw) < skip + size: raise DlcError(tr("пакет скачан не до конца"))
        if self.rev:
            iv = (self.iv + first) % (1 << 128)
            try: return host.aes("ctr", RETAIL, raw, iv.to_bytes(16, "big"))[skip:skip + size]
            except ValueError: raise DlcError(tr("не удалось прочитать пакет: нужна программа openssl")) from None
        a, b = self.digest[:8], self.digest[8:]
        pad = a + a + b + b + bytes(24)
        key = b"".join(hashlib.sha1(pad + struct.pack(">Q", first + i)).digest()[:16] for i in range((len(raw) + 15) // 16))[:len(raw)]
        return (int.from_bytes(raw, "big") ^ int.from_bytes(key, "big")).to_bytes(len(raw), "big")[skip:skip + size]

    def read(self, name): return self.data(*self.items[name])

    def title(self):
        """The title id: PARAM.SFO knows it for sure, the content id nearly always."""
        if "PARAM.SFO" in self.items:
            t = sfo(self.read("PARAM.SFO")).get("TITLE_ID")
            if t: return t
        m = re.match(r"[A-Z]{2}\d{4}-([A-Z]{4}\d{5})_", self.content)
        return m[1] if m else ""


def clean(name):
    """A path inside the package, or an error: a package must not write outside the game's folder."""
    parts = name.replace("\\", "/").split("/")
    if name.startswith(("/", "\\")) or any(p in ("", ".", "..") or ":" in p or not p.isprintable() for p in parts): raise DlcError(tr("в пакете подозрительный путь"))
    return "/".join(parts)


def sfo(d):
    if d[:4] != b"\0PSF": return {}
    keys, data, n = struct.unpack("<III", d[8:20])
    out = {}
    for i in range(n):
        k, fmt, size, _, off = struct.unpack("<HHIII", d[20 + i * 16:36 + i * 16])
        if fmt == 0x204: out[d[keys + k:].split(b"\0")[0].decode("latin1")] = d[data + off:data + off + size].split(b"\0")[0].decode("utf-8", "replace")
    return out


def license_of(data):
    """0 not a protected file, 1 and 2 need the player's own license, 3 free."""
    return struct.unpack(">I", data[8:12])[0] & 3 if data[:4] == b"NPD\0" and len(data) >= 0x40 else 0


def content_of(data): return data[0x10:0x40].split(b"\0")[0].decode("latin1") if data[:4] == b"NPD\0" else ""


def state():
    try:
        with open(STATE, encoding="utf-8") as f: d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError): return {}


def save_state(d):
    os.makedirs(os.path.dirname(STATE), exist_ok=True)
    with open(STATE + ".tmp", "w", encoding="utf-8") as f: json.dump(d, f, ensure_ascii=False, indent=1)
    os.replace(STATE + ".tmp", STATE)


def install(path):
    """Returns (name in the list, new files)."""
    if path.lower().endswith(".rap"): return install_rap(path)
    p = Pkg(path)
    title = p.title()
    if title != TITLE: raise DlcError(tr("это пакет для {}, а игра здесь {}").format(title or tr('другой игры'), TITLE))
    if not os.path.isdir(os.path.join(GAME, "USRDIR")): raise DlcError(tr("сначала нужно обновление игры 01.06"))
    st = state()
    name = os.path.splitext(os.path.basename(path))[0]
    ours = {f: h for e in st.values() for f, h in e["files"].items()}
    todo = [n for n in p.items if n not in SKIP]
    if any(n.upper().endswith("EBOOT.BIN") for n in todo): raise DlcError(tr("это обновление или игра, а не DLC"))
    if not todo: raise DlcError(tr("в пакете нет файлов для игры"))
    lower = {f.lower() for f in walk(GAME)}
    for n in todo:
        if n not in ours and n.lower() in lower and not same(os.path.join(GAME, n), p, n): raise DlcError(tr("пакет меняет файл самой игры ({}): это не DLC").format(n))
    files, made = {}, []
    try:
        for n in todo:
            to, data = os.path.join(GAME, n), p.read(n)
            files[n] = hashlib.sha1(data).hexdigest()
            fresh = not os.path.exists(to)
            os.makedirs(os.path.dirname(to), exist_ok=True)
            if not os.path.realpath(to).startswith(os.path.realpath(GAME) + os.sep): raise DlcError(tr("в пакете подозрительный путь"))
            with open(to + ".part", "wb") as f: f.write(data)
            os.replace(to + ".part", to)
            if fresh: made.append(to)
            drop(to + ".dec")
        for e in st.values():                                   # a file belongs to the package that wrote it last
            for n in files: e["files"].pop(n, None)
        st = {k: e for k, e in st.items() if e["files"]}
        st[name] = {"content": p.content, "files": files}
        save_state(st)
    except BaseException:
        for to in made: drop(to)
        raise
    return name, len(made)


def install_rap(path):
    name = os.path.basename(path)
    with open(path, "rb") as f: data = f.read(17)
    if len(data) != 16: raise DlcError(tr("это не файл лицензии: в .rap ровно 16 байт"))
    if not re.fullmatch(r"[A-Z]{2}\d{4}-[A-Z]{4}\d{5}_\d\d-[A-Z0-9]{16}\.rap", name, re.I): raise DlcError(tr("имя .rap должно быть как у набора, например UP9000-BCUS98242_00-MSADLCVEHPK00001.rap"))
    os.makedirs(EXDATA, exist_ok=True)
    to = os.path.join(EXDATA, name[:-4].upper() + ".rap")
    fresh = not os.path.exists(to)
    with open(to + ".part", "wb") as f: f.write(data)
    os.replace(to + ".part", to)
    return name[:-4].upper(), int(fresh)


def remove(name):
    st = state()
    if name not in st: raise DlcError(tr("такого пакета в списке нет"))
    left = 0
    for n, h in st[name]["files"].items():
        to = os.path.join(GAME, clean(n))
        try:
            with open(to, "rb") as f: mine = hashlib.sha1(f.read()).hexdigest() == h
        except FileNotFoundError: continue
        if not mine: left += 1; continue                        # changed since: not ours any more
        drop(to); drop(to + ".dec")
    del st[name]
    save_state(st)
    return left


def packs():
    """Every pack the game knows: [(kind, number, name, installed, license)] in the order of the page."""
    have = {}
    folder = os.path.join(GAME, "USRDIR")
    for f in os.listdir(folder) if os.path.isdir(folder) else ():
        m = re.fullmatch(r"([A-Z]+?)(\d\d)\.edat", f, re.I)
        if m:
            with open(os.path.join(folder, f), "rb") as h: have[m[1].upper(), int(m[2])] = license_of(h.read(0x80))
    count = {"VEHICLEPACK": range(1, 26), "CUSTOMPACK": range(1, 13), "LIVERYPACK": range(1, 16), "SWAPPARTPACK": range(1, 4), "NPCHALLENGE": range(8)}
    names = NAMES
    return [(k, i, names.get((k, i)) or f"{one} {i if k != 'NPCHALLENGE' else i + 1}", (k, i) in have, have.get((k, i), 0))
            for k, _, one in KINDS for i in count[k]]


# The names of the liveries are the wiki's; the ones it does not know keep their number.
NAMES = {**{("VEHICLEPACK", i): n for i, n in CARS.items()},
         **{("LIVERYPACK", i): n for i, n in {3: "Launch Livery", 6: "The Rock", 7: "Evolution Studios", 9: tr("Летняя"), 10: tr("Хэллоуин"), 11: tr("Зимняя"),
                                               12: tr("Новый год"), 13: tr("Китайский Новый год"), 14: tr("День святого Валентина")}.items()},
         ("SWAPPARTPACK", 1): tr("Диски, набор 1"), ("SWAPPARTPACK", 2): tr("Диски, набор 2")}


def picture(kind, i):
    p = os.path.join(ART, f"{kind}{i:02d}.jpg")
    return p if os.path.exists(p) else ""


def walk(top):
    for d, _, fs in os.walk(top):
        for f in fs: yield os.path.relpath(os.path.join(d, f), top).replace(os.sep, "/")


def same(path, p, n):
    try:
        if os.path.getsize(path) != p.items[n][1]: return False
        with open(path, "rb") as f: return f.read() == p.read(n)
    except OSError: return False


def drop(path):
    try: os.remove(path)
    except FileNotFoundError: pass


def main(a):
    if a[:1] == ["show"] and len(a) == 2:
        p = Pkg(a[1]); print(p.content, p.title())
        for n, (_, size) in p.items.items():
            lic = license_of(p.read(n)[:0x80]) if n.lower().endswith((".edat", ".sdat")) else 0
            print(f"{size:>10}  {n}" + (tr("  лицензия {}").format(lic) if lic else ""))
    elif a[:1] == ["install"] and len(a) == 2: print(tr("%s: новых файлов %d") % install(a[1]))
    elif a == ["list"]:
        for n, e in state().items(): print(tr("{}: файлов {}").format(n, len(e['files'])))
        for k, i, n, on, lic in packs(): print("+" if on else "-", f"{k}{i:02d}", n, "" if not on or lic in (0, 3) else tr("(закрыт)"))
    elif a[:1] == ["remove"] and len(a) == 2: print(tr("не тронуто изменённых файлов:"), remove(a[1]))
    else: sys.exit(__doc__)


if __name__ == "__main__":
    try: main(sys.argv[1:])
    except (DlcError, OSError) as e: sys.exit(str(e))
