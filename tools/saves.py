#!/usr/bin/env python3
"""Saves of the port: list, back up, install. Whatever is replaced is backed up first.

  saves.py list                 the current save, the backups and the saves found in the folder ../saves
  saves.py backup [NAME]
  saves.py use SOURCE           a backup, a folder, or a zip/7z with a save of the game

A save copied from a PS3 is encrypted; the port (like RPCS3) keeps plain files, so it is decrypted on the way in."""
import hashlib, hmac, os, re, shutil, struct, subprocess, sys, tempfile, time, zipfile
import edition, host
from tongue import tr

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SAVES = os.path.join(ROOT, "vfs/gamedata/dev_hdd0/home/00000001/savedata")


def _follow(e):
    global SAVE
    SAVE = os.path.join(SAVES, e.lead)
edition.follow(_follow)


BACKUPS = os.path.join(ROOT, "saves")
FOLDER = os.path.join(os.path.dirname(ROOT), "saves")
DATA = "AUTOSAVE.DAT"
MAGIC = bytes.fromhex("a2f5da01")                      # how this game's plain save begins
# Public constants of the console's save container, as in pfdtool; FILE_ID is this game's own.
SYSCON = bytes.fromhex("D413B89663E1FE9F75143D3BB4565274")
KEYGEN = bytes.fromhex("6B1ACEA246B745FD8F93763B920594CD53483B82")
FILE_ID = bytes.fromhex("17FD23A15B0946C1DB35BBE5AC928F77")


class SaveError(Exception): pass


def slurp(p):
    with open(p, "rb") as f: return f.read()


def decrypt(pfd, name, data):
    if len(pfd) < 0x78 or pfd[4:8] != b"PFDB": raise SaveError(tr("рядом с сейвом нет исправного PARAM.PFD"))
    ver = struct.unpack(">Q", pfd[8:16])[0]
    sig = _cbc(SYSCON, pfd[16:32], pfd[32:96])
    real = hmac.new(KEYGEN, sig[40:60], hashlib.sha1).digest() if ver == 4 else sig[40:60]
    cap, reserved, used = struct.unpack(">QQQ", pfd[0x60:0x78])
    if cap > 4096 or used > reserved or reserved > 4096: raise SaveError(tr("PARAM.PFD повреждён"))
    if hmac.new(real, pfd[0x60:0x78 + cap * 8], hashlib.sha1).digest() != sig[20:40]: raise SaveError(tr("PARAM.PFD повреждён"))
    at = 0x78 + cap * 8
    for i in range(used):
        e = pfd[at + i * 272:at + i * 272 + 272]
        if e[8:73].split(b"\0")[0].decode("latin1") != name: continue
        size = struct.unpack(">Q", e[264:272])[0]
        it = iter(FILE_ID); fixed = {1: 11, 2: 15, 5: 14, 8: 10}
        hk = bytes(fixed[k] if k in fixed else next(it) for k in range(20))
        if hmac.new(hk, data, hashlib.sha1).digest() != e[144:164]: raise SaveError(tr("сейв повреждён: не сходится контрольная сумма"))
        key = _cbc(SYSCON, hk[:16], e[80:144])[:16]
        n = len(data) // 16
        ctr = _aes("ecb", key, b"".join(struct.pack(">QQ", k, 0) for k in range(n)))
        out = _aes("ecb", key, data[:n * 16], decrypt=True)
        return (int.from_bytes(out, "big") ^ int.from_bytes(ctr, "big")).to_bytes(n * 16, "big")[:size]
    raise SaveError(tr("в PARAM.PFD нет ") + name)


def _aes(*a, **kw):
    try: return host.aes(*a, **kw)
    except ValueError: raise SaveError(tr("не удалось расшифровать сейв")) from None


def _cbc(key, iv, data): return _aes("cbc", key, data, iv, True)


def find(top):
    """The folder of this game's save inside an unpacked archive"""
    hits = [d for d, _, fs in os.walk(top) if DATA in fs]
    own = [d for d in hits if os.path.basename(d) == os.path.basename(SAVE)] or [d for d in hits if os.path.basename(d) in edition.EDITIONS]
    if own or len(hits) == 1: return (own or hits)[0]
    raise SaveError(tr("здесь нет сейва MotorStorm Apocalypse"))


def read(src):
    """{file: plain contents} in the port's own form"""
    with tempfile.TemporaryDirectory(prefix="ms3save-") as tmp:
        if not os.path.isdir(src):
            try: host.unpack(src, tmp)
            except (OSError, subprocess.SubprocessError, zipfile.BadZipFile):
                if not os.listdir(tmp): raise SaveError(tr("архив не открывается")) from None             # one bad file must not spoil the rest
        d = find(src if os.path.isdir(src) else tmp)
        def get(n):
            p = os.path.join(d, n)
            return slurp(p) if os.path.isfile(p) and not os.path.islink(p) else None
        data = get(DATA)
        if data[:4] != MAGIC: data = decrypt(get("PARAM.PFD") or b"", DATA, data)
        if data[:4] != MAGIC: raise SaveError(tr("это не сейв MotorStorm Apocalypse"))
        out = {DATA: data, "PARAM.PFD": (DATA + "\n").encode()}
        for n in ("PARAM.SFO", "ICON0.PNG"):
            v = get(n)
            if v is None and os.path.isfile(os.path.join(SAVE, n)): v = slurp(os.path.join(SAVE, n))
            if v is not None: out[n] = v
        if "PARAM.SFO" not in out: raise SaveError(tr("рядом с сейвом нет PARAM.SFO"))
        return out


def running():
    return host.game_running()


def backup(name=""):
    if not os.path.isfile(os.path.join(SAVE, DATA)): return None
    name = re.sub(r'[/\\\0\n]', " ", name).strip(" .")[:60]
    to = os.path.join(BACKUPS, time.strftime("%Y-%m-%d %H-%M-%S") + (f" {name}" if name else ""))
    k, base = 1, to
    while os.path.exists(to): k += 1; to = f"{base} ({k})"
    os.makedirs(BACKUPS, exist_ok=True); shutil.copytree(SAVE, to)
    if slurp(os.path.join(to, DATA)) != slurp(os.path.join(SAVE, DATA)): raise SaveError(tr("копия не совпала с сейвом"))
    return to


def use(src):
    if running(): raise SaveError(tr("сначала закрой игру"))
    files = read(src); kept = backup(tr("перед заменой"))
    new, old = SAVE + ".new", SAVE + ".old"
    for d in (new, old): shutil.rmtree(d, ignore_errors=True)
    os.makedirs(new)
    for n, v in files.items():
        with open(os.path.join(new, n), "wb") as f: f.write(v); f.flush(); os.fsync(f.fileno())
    if os.path.isdir(SAVE): os.rename(SAVE, old)
    os.rename(new, SAVE); shutil.rmtree(old, ignore_errors=True)
    return kept


def listing():
    def date(p): return time.strftime(tr("%d.%m.%Y %H:%M"), time.localtime(os.path.getmtime(p)))
    now = os.path.join(SAVE, DATA)
    out = [("now", tr("Текущий сейв"), date(now), SAVE)] if os.path.isfile(now) else []
    if os.path.isdir(BACKUPS):
        out += [("backup", n, date(os.path.join(BACKUPS, n, DATA)), os.path.join(BACKUPS, n)) for n in sorted(os.listdir(BACKUPS), reverse=True)
                if os.path.isfile(os.path.join(BACKUPS, n, DATA))]
    if os.path.isdir(FOLDER):
        for n in sorted(os.listdir(FOLDER)):
            p = os.path.join(FOLDER, n)
            if n.lower().endswith((".zip", ".7z", ".rar")) or os.path.isdir(p): out.append(("file", os.path.splitext(n)[0] if os.path.isfile(p) else n, date(p), p))
    return out


if __name__ == "__main__":
    a = sys.argv[1:]
    try:
        if a[:1] == ["list"]:
            for kind, name, when, p in listing(): print(f"{kind:7} {when}  {name}")
        elif a[:1] == ["backup"]: print(backup(" ".join(a[1:])) or tr("сейва ещё нет"))
        elif a[:1] == ["use"] and len(a) == 2: print(tr("прежний сейв:"), use(a[1]) or tr("не было"))
        else: sys.exit(__doc__)
    except SaveError as x: sys.exit(str(x))
