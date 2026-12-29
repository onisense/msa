#!/usr/bin/env python3
"""Everything a new player needs before the port can be built: the game from their disc, its updates, the firmware.

  game_setup.py                      what is there and what is missing
  game_setup.py disc FOLDER          copy the game out of a disc dump
  game_setup.py update [01.06]       download the official updates up to this version and install them
  game_setup.py firmware PS3UPDAT.PUP RPCS3
  game_setup.py network               download Real-ESRGAN, which redraws the menu pictures (not needed to play)

The game and the firmware come from the player. The updates are the publisher's own packages, from their own address;
size and SHA-1 of each are written down here, so whatever arrives is checked before it is unpacked."""
import hashlib, json, os, shutil, subprocess, sys, urllib.error, urllib.request, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dlc, hd_ui, host
from host import missing_tools
from tongue import tr, decimal

ROOT = dlc.ROOT
TITLE = dlc.TITLE
DISC = os.path.join(ROOT, "vfs/disc/PS3_GAME")
LOADS = os.path.join(ROOT, "cache/updates")
ELF = os.path.join(ROOT, "elf")
FIRMWARE = os.path.join(ROOT, "firmware")
RPCS3_HOME = os.path.join(ROOT, "cache/rpcs3-home")               # our own, the player's emulator is left alone
MAIN = "USRDIR/ms3.psarc"
BASE = "http://b0.ww.np.dl.playstation.net/tppkg/np/BCUS98242/BCUS98242_T7/e40bbc2179d8d789/"
UPDATES = [  # version, bytes, SHA-1 without the last 32 bytes: that is how the packages are signed for
    ("01.01", 209765376, "dc6e248304a5bb2d7f299a79042e557a6e3c5e59"), ("01.02", 134176624, "31c739e8ecc5e9885b9fe31287ceb2387b1e56d5"),
    ("01.03", 11704192, "0a152551d25fde9daab544a0cd339309d33ffb3c"), ("01.04", 246061184, "3682389461d0af9fdb76d5958528d98086a5c04c"),
    ("01.05", 43421312, "65dd946868ffde0be85a12fb8f75db4c292e8d6c"), ("01.06", 35182368, "51cd86e4e9da8ad95c4837e65d9cc2589809e1d9")]
NEEDED = "01.06"                                                  # the port is made from this program
MODULES = ("libsre", "libfont", "libfontFT", "libfreetype")


class SetupError(Exception): pass
class Stopped(Exception): pass


def quiet(text, part=None): pass
def never(): return False


def read_sfo(path):
    try:
        with open(path, "rb") as f: return dlc.sfo(f.read(1 << 16))
    except (OSError, ValueError): return {}


# ------------------------------------------------------------------ the disc
def find_game(folder):
    """The PS3_GAME folder in or under the one the player pointed at."""
    todo = [(folder, 0)]
    while todo:
        d, deep = todo.pop(0)
        if os.path.isfile(os.path.join(d, MAIN)): return d
        if deep < 4:
            try: inside = sorted(e.path for e in os.scandir(d) if e.is_dir())
            except OSError: continue
            todo += [(p, deep + 1) for p in inside[:200]]
    return None


def look_nearby():
    """A dump that lies next to the port."""
    for e in sorted(os.scandir(os.path.dirname(ROOT)), key=lambda e: e.name):
        if e.is_dir() and os.path.realpath(e.path) != os.path.realpath(ROOT):
            found = find_game(e.path)
            if found and not trouble_with(found): return found
    return None


def trouble_with(game):
    """Why this folder cannot be used, or an empty text."""
    title = read_sfo(os.path.join(game, "PARAM.SFO")).get("TITLE_ID", "")
    if not title: return tr("в папке нет PARAM.SFO: диск скопирован не полностью")
    if title != TITLE: return tr("это другое издание игры ({}), порт сделан из американского {}").format(title, TITLE)
    with open(os.path.join(game, MAIN), "rb") as f:
        if f.read(4) != b"PSAR": return tr("файлы зашифрованы: диск нужно скопировать с расшифровкой")
    return ""


def disc_state():
    """The title of the installed game or None."""
    return read_sfo(os.path.join(DISC, "PARAM.SFO")).get("TITLE") if os.path.isfile(os.path.join(DISC, MAIN)) else None


def copy_disc(folder, say=quiet, stop=never):
    """The dump is only read. The copy takes its place once it is whole."""
    game = find_game(folder)
    if not game: raise SetupError(tr("здесь нет игры: нужна папка, внутри которой лежит PS3_GAME"))
    bad = trouble_with(game)
    if bad: raise SetupError(bad)
    if os.path.realpath(game) == os.path.realpath(DISC): raise SetupError(tr("это и есть папка порта, копировать нечего"))
    files = [(os.path.relpath(os.path.join(d, f), game), os.path.getsize(os.path.join(d, f))) for d, _, fs in os.walk(game) for f in fs]
    total, done, part = sum(n for _, n in files) or 1, 0, DISC + ".part"
    shutil.rmtree(part, ignore_errors=True)
    os.makedirs(part)
    try:
        roomy = False
        for name, size in sorted(files, key=lambda f: f[1], reverse=True):
            to = os.path.join(part, name)
            os.makedirs(os.path.dirname(to), exist_ok=True)
            if not host.clone(os.path.join(game, name), to):
                if not roomy and shutil.disk_usage(part).free < total - done + (1 << 30):
                    raise SetupError(tr("не хватает места: нужно {}").format(gb(total)))
                roomy = True
                with open(os.path.join(game, name), "rb") as a, open(to, "wb") as b:
                    while True:
                        if stop(): raise Stopped
                        piece = a.read(8 << 20)
                        if not piece: break
                        b.write(piece)
                        done += len(piece)
                        say(tr("Копирую игру: {} из {}").format(gb(done), gb(total)), done / total)
            else:
                done += size
                say(tr("Копирую игру: {} из {}").format(gb(done), gb(total)), done / total)
            if stop(): raise Stopped
        old = DISC + ".old"
        shutil.rmtree(old, ignore_errors=True)
        if os.path.isdir(DISC): os.rename(DISC, old)
        os.rename(part, DISC)
        shutil.rmtree(old, ignore_errors=True)
    finally:
        shutil.rmtree(part, ignore_errors=True)


def gb(n): return decimal(tr("{:.1f} ГБ").format(n / 1e9)) if n >= 1e9 else tr("{} МБ").format(round(n / 1e6))


# ------------------------------------------------------------------ updates
def version():
    """Installed update: «01.06», or an empty text."""
    v = read_sfo(os.path.join(dlc.GAME, "PARAM.SFO")).get("APP_VER", "")
    whole = v in [u[0] for u in UPDATES] and all(os.path.isfile(patch_file(u[0])) for u in UPDATES if u[0] <= v)
    return v if whole else ""


def patch_file(v): return os.path.join(dlc.GAME, "USRDIR", f"ms3patchv{v.replace('.', '')}.psarc")


def to_load(want=NEEDED):
    """The packages between what is installed and the wanted version."""
    have = version()
    return [u for u in UPDATES if have < u[0] <= want]


def address(v): return BASE + f"UP9000-BCUS98242_00-MS3APOCALYPSE000-A{v.replace('.', '')}-V0100-PE.pkg"


def checked(path, size, digest, stop=never):
    if not os.path.isfile(path) or os.path.getsize(path) != size: return False
    h, left = hashlib.sha1(), size - 32
    with open(path, "rb") as f:
        while left > 0:
            if stop(): raise Stopped
            piece = f.read(min(left, 4 << 20))
            if not piece: return False
            h.update(piece)
            left -= len(piece)
    return h.hexdigest() == digest


def load(v, size, digest, say=quiet, stop=never):
    return fetch(address(v), f"{v}.pkg", size, lambda p: checked(p, size, digest, stop), tr("обновление {}").format(v), lambda have: say(v, have), stop)


def fetch(url, name, size, good, what, say, stop=never):
    """Downloads one file; a broken download goes on from where it stopped."""
    path = os.path.join(LOADS, name)
    if good(path): return path
    os.makedirs(LOADS, exist_ok=True)
    part = path + ".part"
    if shutil.disk_usage(LOADS).free < size * 2 + (1 << 29): raise SetupError(tr("не хватает места: нужно {}").format(gb(size * 2)))
    for again in (True, False):
        have = os.path.getsize(part) if os.path.exists(part) else 0
        if have > size: os.remove(part); have = 0
        try:
            if have < size:
                ask = urllib.request.Request(url, headers={"User-Agent": "PS3-update", **({"Range": f"bytes={have}-"} if have else {})})
                with urllib.request.urlopen(ask, timeout=30) as r, open(part, "ab" if have and r.status == 206 else "wb") as f:
                    if r.status != 206: have = 0
                    while have < size:
                        if stop(): raise Stopped
                        piece = r.read(min(1 << 18, size - have))
                        if not piece: break
                        f.write(piece)
                        have += len(piece)
                        say(have)
        except (urllib.error.URLError, OSError) as e:
            if isinstance(e, OSError) and e.errno == errno.ENOSPC: raise SetupError(tr("кончилось место на диске"))
            raise SetupError(tr("сервер не отвечает. Скачанное сохранено, можно продолжить позже"))
        if have < size: raise SetupError(tr("связь прервалась. Скачанное сохранено, можно продолжить позже"))
        if good(part):
            os.replace(part, path)
            return path
        os.remove(part)                                           # an old half and a new one do not always fit: once more from the start
        if not again: raise SetupError(tr("{}: файл пришёл повреждённым").format(what))


def unpack(path, v):
    """Files of the update into the game's folder; PARAM.SFO last, so that a half never looks whole."""
    p = dlc.Pkg(path)
    if p.title() != TITLE: raise SetupError(tr("это обновление для другой игры"))
    if dlc.sfo(p.read("PARAM.SFO")).get("APP_VER") != v: raise SetupError(tr("в пакете другая версия"))
    top = os.path.realpath(dlc.GAME)
    for n in sorted(p.items, key=lambda n: n == "PARAM.SFO"):
        to = os.path.join(dlc.GAME, n)
        if n == "USRDIR/EBOOT.BIN":                               # the program itself: port.py setup takes it from here
            if v != NEEDED or os.path.exists(os.path.join(ELF, "EBOOT.elf")): continue
            to = os.path.join(ELF, "EBOOT.BIN")
        elif not os.path.realpath(to).startswith(top + os.sep): raise SetupError(tr("в пакете подозрительный путь"))
        os.makedirs(os.path.dirname(to), exist_ok=True)
        with open(to + ".part", "wb") as f: f.write(p.read(n))
        os.replace(to + ".part", to)


def update(want=NEEDED, say=quiet, stop=never):
    todo = to_load(want)
    total, before = sum(u[1] for u in todo) or 1, 0
    for v, size, digest in todo:
        path = load(v, size, digest, lambda _, have: say(tr("Скачиваю {}: {} из {}").format(nice(v), gb(before + have), gb(total)), (before + have) / total), stop)
        before += size
        say(tr("Устанавливаю {}").format(nice(v)), before / total)
        unpack(path, v)
        os.remove(path)
    return [u[0] for u in todo]


# ------------------------------------------------------------------ the network that redraws the menu pictures
def network(say=quiet, stop=never):
    """Real-ESRGAN from its authors' page on GitHub into cache/realesrgan: only the files that are used."""
    if hd_ui.net_ready(): return
    def good(path):
        if not os.path.isfile(path) or os.path.getsize(path) != hd_ui.NET_SIZE: return False
        with open(path, "rb") as f: return hashlib.file_digest(f, "sha256").hexdigest() == hd_ui.NET_SHA256
    path = fetch(hd_ui.NET_URL, "realesrgan.zip", hd_ui.NET_SIZE, good, "Real-ESRGAN",
                 lambda have: say(tr("Скачиваю: {} из {}").format(gb(have), gb(hd_ui.NET_SIZE)), have / hd_ui.NET_SIZE), stop)
    with zipfile.ZipFile(path) as z:
        for n in hd_ui.NET_FILES:
            to = os.path.join(hd_ui.NET, n)
            os.makedirs(os.path.dirname(to), exist_ok=True)
            with open(to + ".part", "wb") as f: f.write(z.read(n))
            if n == hd_ui.NET_FILES[0]: os.chmod(to + ".part", 0o755)
            os.replace(to + ".part", to)
    os.remove(path)


def nice(v): return v.lstrip("0")


# ------------------------------------------------------------------ firmware
def is_elf(path):
    try:
        with open(path, "rb") as f: return f.read(4) == b"\x7fELF"
    except OSError: return False


def firmware_state():
    """What port.py setup would still have to get: names of missing files."""
    return [n for n, p in [("EBOOT.elf", os.path.join(ELF, "EBOOT.elf"))] + [(m + ".prx", os.path.join(FIRMWARE, m + ".prx")) for m in MODULES] if not is_elf(p)]


def home(): return os.path.join(RPCS3_HOME, "app") if host.WINDOWS else os.path.join(RPCS3_HOME, "config", "rpcs3")


def own_copy(rpcs3):
    """On Windows RPCS3 keeps everything beside its program, so the port works with a copy of the program: the player's own stays as it is."""
    top, app = os.path.dirname(os.path.abspath(rpcs3)), home()
    if os.path.normcase(top) == os.path.normcase(app): return rpcs3
    skip = {"cache", "logs", "log", "config", "games", "game", "portable", "savestates", "captures", "screenshots", "patches", "recordings", "bdvd", "shaderlog"}
    def not_the_program(d, names):
        return [n for n in names if d == top and (n.lower() in skip or n.lower().startswith("dev_") or n.lower().endswith((".log", ".gz", ".iso", ".pkg", ".pup")))]
    shutil.copytree(top, app, ignore=not_the_program, dirs_exist_ok=True)
    return os.path.join(app, os.path.basename(rpcs3))


def firmware(pup, rpcs3, say=quiet, stop=never):
    """RPCS3 unpacks the firmware into a home of its own and decrypts what the port needs."""
    try:
        with open(pup, "rb") as f: good = f.read(7) == b"SCEUF\0\0"
    except OSError: good = False
    if not good: raise SetupError(tr("это не прошивка PS3: нужен файл PS3UPDAT.PUP"))
    if not os.path.isfile(rpcs3) or not os.access(rpcs3, os.X_OK): raise SetupError(tr("RPCS3 не запускается: сделай файл исполняемым"))
    env = {**os.environ, "XDG_CONFIG_HOME": os.path.join(RPCS3_HOME, "config"), "XDG_CACHE_HOME": os.path.join(RPCS3_HOME, "cache")}
    if host.WINDOWS:
        rpcs3 = own_copy(rpcs3)
        env["RPCS3_CONFIG_DIR"] = home()
    else:
        for d in (env["XDG_CONFIG_HOME"], env["XDG_CACHE_HOME"]): os.makedirs(d, exist_ok=True)

    def run(*args):
        p = host.start([rpcs3, "--headless", *args], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(3000):                                     # it often crashes on its way out: the files decide, not its code
            try: return p.wait(0.2)
            except subprocess.TimeoutExpired:
                if stop(): break
        host.stop(p, hard=True)
        p.wait()
        if stop(): raise Stopped
        raise SetupError(tr("RPCS3 не ответил за 10 минут"))
    flash = os.path.join(home(), "dev_flash/sys/external")
    say(tr("Распаковываю прошивку"), 0.1)
    if not os.path.isfile(os.path.join(flash, "libsre.sprx")): run("--installfw", os.path.abspath(pup))
    if not os.path.isfile(os.path.join(flash, "libsre.sprx")): raise SetupError(tr("RPCS3 не смог распаковать прошивку"))
    todo = [(os.path.join(flash, m + ".sprx"), os.path.join(FIRMWARE, m + ".sprx"), m + ".prx") for m in MODULES]
    todo.append((None, os.path.join(ELF, "EBOOT.BIN"), "EBOOT.elf"))
    for i, (src, at, made) in enumerate(todo):
        to = os.path.join(os.path.dirname(at), made)
        if is_elf(to): continue
        say(tr("Расшифровываю файлы для порта"), 0.4 + 0.12 * i)
        os.makedirs(os.path.dirname(at), exist_ok=True)
        if src: shutil.copyfile(src, at)
        if not os.path.isfile(at): raise SetupError(tr("сначала нужно обновление игры ") + nice(NEEDED))
        run("--decrypt", at)
        if not is_elf(to): raise SetupError(tr("RPCS3 не смог расшифровать {}").format(os.path.basename(at)))


def main(a):
    show = lambda text, part=None: print(f"\r{text}   ", end="", flush=True)
    if not a:
        print(tr("игра:      "), disc_state() or tr("нет"))
        print(tr("обновление:"), version() or tr("нет"), tr("| скачать:"), ", ".join(u[0] for u in to_load()) or tr("нечего"))
        print(tr("прошивка:  "), tr("не хватает ") + ", ".join(firmware_state()) if firmware_state() else tr("есть"))
        print(tr("программы: "), tr("не хватает ") + " ".join(missing_tools()) if missing_tools() else tr("есть"))
    elif a[0] == "disc" and len(a) == 2: copy_disc(a[1], show); print(tr("\nготово"))
    elif a[0] == "update" and len(a) <= 2: print(tr("\nустановлено:"), ", ".join(update(*a[1:], say=show)) or tr("нечего"))
    elif a[0] == "firmware" and len(a) == 3: firmware(a[1], a[2], show); print(tr("\nготово"))
    elif a == ["network"]: network(show); print(tr("\nготово"))
    else: sys.exit(__doc__)


if __name__ == "__main__":
    try: main(sys.argv[1:])
    except (SetupError, dlc.DlcError, OSError) as e: sys.exit("\n" + str(e))
