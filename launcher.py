#!/usr/bin/env python3
"""MotorStorm Apocalypse recomp — лаунчер порта для Windows и Linux (Qt, PySide6).

Главная кнопка зовёт ту же программу, что и терминал:
  Подготовить -> tools/port.py setup   (лифт PPU/PRX/SPU, vfs/)
  Собрать     -> tools/port.py build
  Играть      -> tools/port.py run <секунды> [VAR=значение ...]
Что на Windows и Linux делается по-разному, лежит в tools/host.py.
Вывод идёт на страницу «Журнал» и в logs/port-<время>.log. Настройки: launcher.json рядом.
"""
import gc
import html
import ipaddress
import json
import math
import os
import queue
import random
import re
import shlex
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools"))
import dlc
import edition
import game_setup
import host
import mods
import profile_mod
import rpcn
import hd_ui
import runs
import saves
import tongue
import wheel
from tongue import decimal, plural, tr

try:
    from PySide6.QtCore import (Property, QEasingCurve, QEvent, QObject, QPointF, QRect, QRectF, QRegularExpression, QSize,
                                Qt, QTimer, Signal)
    from PySide6.QtGui import (QBrush, QColor, QFont, QIcon, QImage, QIntValidator, QLinearGradient,
                               QPainter, QPainterPath, QPalette, QPen, QPixmap, QRegularExpressionValidator, QTransform)
    from PySide6.QtWidgets import (QAbstractButton, QApplication, QButtonGroup, QFileDialog, QFrame,
                                   QGridLayout, QHBoxLayout, QLabel, QLineEdit, QMenu, QPlainTextEdit, QPushButton,
                                   QScrollArea, QSizePolicy, QStackedWidget, QVBoxLayout, QWidget)
    from shiboken6 import isValid
except ImportError:
    sys.exit(tr("Лаунчеру нужен PySide6: запусти его через start.sh, он всё поставит.\n"
                "Без лаунчера игра запускается так: python3 tools/port.py run 0"))

ROOT = os.path.dirname(os.path.abspath(__file__))
CFG = os.path.join(ROOT, "launcher.json")
EXE = host.EXE
PORT = [host.python(), "-X", "utf8", "tools/port.py"]
ART = os.path.join(ROOT, "vfs", "disc", "PS3_GAME", "PIC1.PNG")
ICON = os.path.join(ROOT, "vfs", "disc", "PS3_GAME", "ICON0.PNG")

# Профиль игрока: картинка и собранный из неё мод. Файлы игры не меняются.
AVATAR = os.path.join(ROOT, "profile", "avatar.png")
PROFILE_MOD = os.path.join(ROOT, "profile", mods.PATCH)
MODS_BUILD = os.path.join(ROOT, "profile", "mods.psarc")              # включённые моды одним файлом
HD_BUILD = os.path.join(ROOT, "profile", "hd_ui.bin")                 # увеличенные картинки меню


def update_file(): return f"/dev_hdd0/game/{edition.now().title}/USRDIR/{mods.PATCH}"      # его место внутри игры


CHECKS = [  # (подпись, путь, что делать, если нет: own — страница «Установка»)
    (tr("Файлы диска"), "vfs/disc/PS3_GAME/USRDIR/ms3.psarc", "own"),
    (tr("Обновление 1.06"), "vfs/dev_hdd0/game/{title}/USRDIR/ms3patchv0106.psarc", "own"),
    (tr("Программа игры"), "elf/EBOOT.elf", "own"),
    (tr("Прошивка"), "firmware/libfreetype.prx", "own"),
    (tr("Код ps3recomp"), "repo/CMakeLists.txt", "setup"),
    (tr("Переведённый код игры"), "recompiled/ppu_recomp.h", "setup"),
    (tr("Переведённая прошивка"), "recompiled_prx/libfreetype/libfreetype_exports.c", "setup"),
    (tr("Переведённый код SPU"), "port/spu/pm_register.c", "setup"),
    (tr("Готовая сборка"), "build/port/MotorStormRecomp" + host.EXT, "build"),
]

TOGGLES = [  # (ключ, раздел, подпись, пояснение, переменная, значение вкл, значение выкл / None = не задавать)
    ("fullscreen", "start", tr("Полный экран"), "", "PS3RECOMP_VK_FULLSCREEN", "1", None),
    ("between", "screen", tr("Дорисовывать кадры"), tr("Держит выбранный fps, даже если игра считает меньше"), None, None, None),
    ("ahead", "screen", tr("Меньше задержка"), tr("При дорисовке: руль отзывчивее, движение чуть грубее"), None, None, None),
    ("fps_hud", "screen", tr("Показывать fps в игре"), tr("Слева сверху"), "PS3RECOMP_VK_FPS_HUD", None, "0"),
    ("bench", "screen", tr("Подробная панель"), tr("Статтеры, график, нагрузка на процессор, SPU и видеокарту"), None, None, None),
    ("skip_intro", "start", tr("Пропускать заставку"), tr("Без логотипа и вступительного ролика, сразу к главному меню"), "MSA_SKIP_INTRO", "1", None),
    ("cursor", "menu", tr("Мышь в меню игры"), tr("Наведение подсвечивает пункт, левая кнопка выбирает, правая возвращает назад, колесо листает"), "MSA_CURSOR", None, "0"),
    ("sharp_ui", "menu", tr("Чёткое меню"), tr("Буквы и значки в меню и гонке без размытия. Первый запуск дольше минут на десять"), None, None, None),
    ("motion_blur", "effects", tr("Размытие в движении"), "", "MSA_MOTION_BLUR", None, "0"),
    ("ssao", "effects", tr("Мягкие тени"), "SSAO", "MSA_SSAO", None, "0"),
    ("guest_shaders", "debug", tr("Шейдеры игры"), tr("Без них картинка неполная"), "PS3RECOMP_VK_GUEST_PROGRAMS", "1", "0"),
    ("verbose", "debug", tr("Подробный журнал"), tr("Игра идёт медленнее"), "PS3_VERBOSE", "1", "0"),
    ("game_log", "debug", tr("Сообщения самой игры"), "", "PS3_GAME_LOG", "1", None),
    ("hang_dump", "debug", tr("Снимки потоков при зависании"), tr("С 30-й секунды, каждые 15 с"), "PS3_HANG_DUMP", "30", None),
    ("lenient_hle", "debug", tr("Пропускать неизвестные функции системы"), tr("Обычно это ошибка"), "PS3_HLE_UNRESOLVED", "ok", None),
]

# Клавиши. "k26" клавиша, "s26" она же с Shift, "m1" кнопка мыши; числа — SDL scancode, то есть место на
# клавиатуре: раскладка не важна. Игра получает их в PAD_KEYS.
ACTIONS = [  # (имя в PAD_KEYS, кнопка геймпада, по умолчанию)
    ("gas", "R2", ["m1", "s26"]), ("brake", "L2", ["m3", "s22"]),
    ("steer_left", tr("Левый стик влево"), ["k4"]), ("steer_right", tr("Левый стик вправо"), ["k7"]),
    ("lean_forward", tr("Левый стик вверх"), ["k26"]), ("lean_back", tr("Левый стик вниз"), ["k22"]),
    ("cross", tr("Крестик"), ["k44"]), ("circle", tr("Кружок"), ["k41", "k42"]),
    ("square", tr("Квадрат"), ["k9"]), ("triangle", tr("Треугольник"), ["k21"]), ("l1", "L1", ["k20"]), ("r1", "R1", ["k8"]), ("r3", "R3", ["k6"]),
    ("start", "Start", ["k40", "k88"]), ("select", "Select", ["k43"]),
    ("up", tr("Крестовина вверх"), ["k82"]), ("down", tr("Крестовина вниз"), ["k81"]),
    ("left", tr("Крестовина влево"), ["k80"]), ("right", tr("Крестовина вправо"), ["k79"]),
    ("look_up", tr("Правый стик вверх"), ["k12"]), ("look_down", tr("Правый стик вниз"), ["k14"]),
    ("look_left", tr("Правый стик влево"), ["k13"]), ("look_right", tr("Правый стик вправо"), ["k15"]),
]
# Что эти кнопки делают в гонке: /data/control_configs/controlconfigs.xml игры, схема выбирается в её настройках.
SCHEMES = [("New", tr("Новая")), ("Standard", tr("Стандартная")), ("Aggressive", tr("Агрессивная")), ("Old School", tr("Старая школа")), ("Sticks", tr("Джойстики"))]
MEANS = {
    "New": {"gas": "gas", "brake": "brake", "cross": "boost", "l1": "handbrake", "square": "hit_left", "circle": "hit_right",
            "triangle": "look_at", "r1": "camera", "r3": "look_back"},
    "Standard": {"gas": "gas", "brake": "brake", "cross": "boost", "circle": "handbrake", "l1": "hit_left", "r1": "hit_right",
                 "square": "look_at", "triangle": "camera", "r3": "look_back"},
    "Aggressive": {"gas": "gas", "brake": "brake", "cross": "boost", "circle": "handbrake", "look_left": "hit_left", "look_right": "hit_right",
                   "l1": "view_left", "r1": "view_right", "square": "look_at", "triangle": "camera", "r3": "look_back", "look_up": "", "look_down": ""},
    "Old School": {"cross": "gas", "square": "brake", "gas": "boost", "circle": "handbrake", "l1": "hit_left", "r1": "hit_right",
                   "brake": "look_at", "triangle": "camera", "r3": "look_back"},
    "Sticks": {"look_up": "gas", "look_down": "brake", "gas": "boost", "brake": "handbrake", "look_left": "hit_left", "look_right": "hit_right",
               "l1": "view_left", "r1": "view_right", "square": "look_at", "triangle": "camera", "cross": "look_back", "circle": "", "r3": ""},
}
SAME = {"steer_left": "left", "steer_right": "right", "lean_forward": "forward", "lean_back": "back", "start": "pause", "select": "reset",
        "up": "menu_up", "down": "menu_down", "left": "menu_left", "right": "menu_right",
        "look_up": "view_up", "look_down": "view_down", "look_left": "view_left", "look_right": "view_right"}
GROUPS = [  # (название, цвет, [(что делает, подпись)])
    (tr("Езда"), "A8DDB5", [("gas", tr("Газ")), ("brake", tr("Тормоз")), ("left", tr("Влево")), ("right", tr("Вправо")), ("boost", tr("Ускорение")), ("handbrake", tr("Ручник")),
                        ("forward", tr("Наклон вперёд")), ("back", tr("Наклон назад"))]),
    (tr("Гонка"), "F4B6A6", [("hit_left", tr("Удар влево")), ("hit_right", tr("Удар вправо")), ("reset", tr("Вернуться на трассу")), ("pause", tr("Пауза"))]),
    (tr("Камера"), "A9CBF5", [("camera", tr("Сменить вид")), ("look_at", tr("Смотреть на событие")), ("look_back", tr("Смотреть назад")), ("view_left", tr("Обзор влево")),
                          ("view_right", tr("Обзор вправо")), ("view_up", tr("Обзор вверх")), ("view_down", tr("Обзор вниз"))]),
    (tr("Меню и трюки"), "CDBBF2", [("menu_up", tr("Вверх, трюк")), ("menu_down", tr("Вниз, трюк")), ("menu_left", tr("Влево, насмешка")), ("menu_right", tr("Вправо, насмешка")), ("", tr("Только в меню"))]),
]
IN_MENU = {"cross": tr("в меню: выбрать"), "circle": tr("в меню: назад")}


def key_plan(scheme):
    """Действия по группам для выбранной схемы: [(название, цвет, [(имя, подпись)])]."""
    means = {**SAME, **MEANS[scheme]}
    return [(head, color, [(n, text) for does, text in rows for n, _, _ in ACTIONS if means.get(n, "") == does]) for head, color, rows in GROUPS]


F11 = 68
TAKEN = {66: tr("F9 занята: она меняет вид счётчика"), 67: tr("F10 занята: она запускает тест скорости"), F11: tr("F11 занята: она включает полный экран")}
KEY_NAMES = {**{4 + i: c for i, c in enumerate("ABCDEFGHIJKLMNOPQRSTUVWXYZ")}, **{30 + i: c for i, c in enumerate("1234567890")},
             **{58 + i: f"F{i + 1}" for i in range(12)}, **{89 + i: f"Num {i + 1}" for i in range(9)},
             40: "Enter", 41: "Esc", 42: "Backspace", 43: "Tab", 44: tr("Пробел"), 45: "-", 46: "=", 47: "[", 48: "]", 49: "\\",
             51: ";", 52: "'", 53: "`", 54: ",", 55: ".", 56: "/", 57: "Caps Lock", 70: "PrtSc", 71: "Scroll Lock", 72: "Pause",
             73: "Insert", 74: "Home", 75: "Page Up", 76: "Delete", 77: "End", 78: "Page Down", 79: "→", 80: "←", 81: "↓",
             82: "↑", 83: "Num Lock", 84: "Num /", 85: "Num *", 86: "Num -", 87: "Num +", 88: "Num Enter", 98: "Num 0",
             99: "Num .", 100: "<", 224: "Ctrl", 225: "Shift", 226: "Alt", 227: "Super", 228: tr("Ctrl справа"),
             229: tr("Shift справа"), 230: tr("Alt справа"), 231: tr("Super справа")}
MOUSE_NAMES = {1: tr("ЛКМ"), 2: tr("СКМ"), 3: tr("ПКМ"), 4: tr("Мышь 4"), 5: tr("Мышь 5")}
# Код клавиши в Linux (evdev) -> SDL scancode.
EVDEV = {1: 41, 12: 45, 13: 46, 14: 42, 15: 43, 26: 47, 27: 48, 28: 40, 29: 224, 39: 51, 40: 52, 41: 53, 42: 225, 43: 49, 51: 54,
         52: 55, 53: 56, 54: 229, 55: 85, 56: 226, 57: 44, 58: 57, 69: 83, 70: 71, 71: 95, 72: 96, 73: 97, 74: 86, 75: 92, 76: 93,
         77: 94, 78: 87, 79: 89, 80: 90, 81: 91, 82: 98, 83: 99, 86: 100, 87: 68, 88: 69, 96: 88, 97: 228, 98: 84, 99: 70, 100: 230,
         102: 74, 103: 82, 104: 75, 105: 80, 106: 79, 107: 77, 108: 81, 109: 78, 110: 73, 111: 76, 119: 72, 125: 227, 126: 231,
         **{2 + i: 30 + i for i in range(10)}, **{59 + i: 58 + i for i in range(10)},
         **{base + i: 4 + ord(c) - 97 for base, row in ((16, "qwertyuiop"), (30, "asdfghjkl"), (44, "zxcvbnm")) for i, c in enumerate(row)}}


# Windows отдаёт коды клавиатуры PC: первые 88 те же, у остальных своя таблица.
WINDOWS_KEYS = {0x11C: 96, 0x11D: 97, 0x135: 98, 0x137: 99, 0x138: 100, 0x147: 102, 0x148: 103, 0x149: 104, 0x14B: 105, 0x14D: 106,
                0x14F: 107, 0x150: 108, 0x151: 109, 0x152: 110, 0x153: 111, 0x45: 119, 0x145: 69, 0x15B: 125, 0x15C: 126}


def scancode(native):
    return EVDEV.get((WINDOWS_KEYS.get(native, native) if native < 0x100 or native in WINDOWS_KEYS else 0) if host.WINDOWS else native - 8)


def key_name(code):
    if not code:
        return "—"
    n = int(code[1:])
    return MOUSE_NAMES.get(n, tr("Мышь {}").format(n)) if code[0] == "m" else ("Shift + " if code[0] == "s" else "") + KEY_NAMES.get(n, f"№ {n}")


def clean_keys(cfg):
    """Две ячейки на действие. Старая настройка «поменять газ и тормоз местами» переходит сюда же."""
    saved = cfg.get("keys") if isinstance(cfg.get("keys"), dict) else {}
    out = {}
    taken = {c for v in saved.values() if isinstance(v, list) for c in v}
    for name, _, default in ACTIONS:
        v = saved.get(name, [c for c in default if c not in taken])     # новое действие не отбирает занятую клавишу
        v = [c for c in v if isinstance(c, str) and re.fullmatch(r"m[1-5]|[ks](?!0)\d{1,3}", c) and int(c[1:]) < 512] if isinstance(v, list) else default
        out[name] = (v + ["", ""])[:2]
    if cfg.pop("mouse_swap", False) and not saved:
        out["gas"][0], out["brake"][0] = "m3", "m1"
    return out


def clean_mods(saved):
    """Список модов по порядку: чем выше, тем главнее."""
    out = {}
    for m in saved if isinstance(saved, list) else ():
        if isinstance(m, dict) and isinstance(m.get("name"), str) and os.path.basename(m["name"]) == m["name"] not in ("", ".", ".."):
            out.setdefault(m["name"], {"name": m["name"], "on": bool(m.get("on")), "variant": str(m.get("variant") or ""), "color": clean_color(m.get("color"))})
    return list(out.values())


def pastel(used=()):
    """Случайный пастельный цвет, как можно меньше похожий на уже занятые."""
    def far(a, b):
        (r1, g1, b1), (r2, g2, b2) = QColor(a).getRgb()[:3], QColor(b).getRgb()[:3]
        r = (r1 + r2) / 2                   # разница на глаз, а не просто по числам
        return (2 + r / 256) * (r1 - r2) ** 2 + 4 * (g1 - g2) ** 2 + (2 + (255 - r) / 256) * (b1 - b2) ** 2
    some = [QColor.fromHslF(random.random(), random.uniform(0.6, 0.95), random.uniform(0.74, 0.84)).name() for _ in range(60 if used else 1)]
    return max(some, key=lambda c: min((far(c, "#" + u) for u in used), default=0))[1:].upper()


# Серверы: DNS сервера сообщества отвечает на имена, которые спрашивает игра, своим адресом (PS3_NET_DNS).
MWO = {"id": "mwo", "name": "MotorStorm World Online", "dns": "67.222.156.250",
       "link": "https://discord.gg/motorstorm-world-online-1050059057274306610", "color": "9ED8C6"}
MWO_ART = os.path.join(ROOT, "servers", "motorstorm-world-online.png")     # картинка их Discord
SERVER_ART = os.path.join(ROOT, "profile", "servers")                      # картинки своих: <id>.png


def clean_dns(text):
    """«1.2.3.4» или «1.2.3.4:53», иначе None."""
    host, _, port = str(text).strip().partition(":")
    try:
        host = str(ipaddress.IPv4Address(host))
    except ValueError:
        return None
    if not port:
        return host if str(text).strip()[-1:] != ":" else None
    return f"{host}:{int(port)}" if re.fullmatch(r"[0-9]{1,5}", port) and 0 < int(port) < 65536 else None


def clean_link(text):
    """Ссылка на сообщество: только https. «discord.gg/имя» тоже годится."""
    text = str(text or "").strip()
    text = "https://" + text if re.match(r"(www\.)?discord\.(gg|com)/", text) else text
    return text if re.fullmatch(r"https://[A-Za-z0-9.-]+(:\d+)?(/[^\s\"'<>\\]*)?", text) else ""


def server_art(name):
    return MWO_ART if name == MWO["id"] else os.path.join(SERVER_ART, name + ".png")


def square(path):
    """Середина картинки квадратом 128×128 или None."""
    image = QImage(path)
    side = min(image.width(), image.height())
    return image.copy((image.width() - side) // 2, (image.height() - side) // 2, side, side).scaled(
        128, 128, Qt.IgnoreAspectRatio, Qt.SmoothTransformation) if side else None


def clean_servers(saved):
    out = {}
    for s in saved if isinstance(saved, list) else ():
        if isinstance(s, dict) and re.fullmatch(r"[0-9a-f]{8}", str(s.get("id"))) and str(s.get("name") or "").strip() and clean_dns(s.get("dns")):
            out[s["id"]] = {"id": s["id"], "name": str(s["name"]).strip()[:40], "dns": clean_dns(s["dns"]), "link": clean_link(s.get("link")),
                            "color": clean_color(s.get("color")) or pastel()}
    return list(out.values())


def short(text, n=46):
    return text if len(text) <= n else text[:n - 1].rstrip() + "…"


NO_LIMIT, AUTO = "без лимита", "авто"
FPS_LIMITS = [("30", "30"), ("60", "60"), ("120", "120"), ("144", "144"), (NO_LIMIT, tr("Нет"))]  # PS3_FPS_LIMIT

# Язык игры (PS3_LANG): языки этого издания. Для остальных игра показывает английский.
SYSTEM = ""
GAME_LANGS = [(SYSTEM, tr("Как в системе")), ("en", "English"), ("ru", "Русский"), ("de", "Deutsch"), ("fr", "Français"), ("es", "Español"), ("it", "Italiano"),
              ("pt", "Português"), ("nl", "Nederlands"), ("pl", "Polski"), ("sv", "Svenska"), ("da", "Dansk"), ("no", "Norsk"), ("fi", "Suomi"), ("ko", "한국어")]

# Высота кадра (PS3RECOMP_RES_HEIGHT). Больше экрана — кадр ужимается, и края становятся глаже.
RESOLUTIONS = [("720", "1280×720"), ("1080", "1920×1080"), ("1440", "2560×1440"), ("2160", "4K")]

# Форма картинки (PS3RECOMP_ASPECT): в гонке по бокам видно больше, меню остаются посередине.
ASPECTS = [("16:9", "16:9"), ("21:9", "21:9"), ("32:9", "32:9"), ("auto", tr("По экрану"))]
# Сглаживание (PS3RECOMP_AA) и дальность прорисовки (profile_mod.FAR).
SMOOTH = [("off", tr("Нет")), ("edges", tr("Обычное")), ("smaa", "SMAA"), ("fsr", "FSR 3.1")]
FAR = [(0, tr("Обычная")), (1, tr("Больше")), (2, tr("Максимум"))]

# Цвет счётчика fps в игре (PS3RECOMP_VK_FPS_COLOR): готовые, первый — как был всегда.
HUD_COLORS = ("00FF00", "FFFFFF", "FFD400", "FF8A00", "FF3B30", "FF4FC3", "9B6BFF", "35C3FF")
# Те же буквы, что рисует игра (rsx_vk_fps_hud.h).
HUD_GLYPHS = {"F": (31, 16, 16, 30, 16, 16, 16), "P": (30, 17, 17, 30, 16, 16, 16), "S": (15, 16, 16, 14, 1, 1, 30),
              "6": (14, 16, 16, 30, 17, 17, 14), "0": (14, 17, 19, 21, 25, 17, 14)}


def clean_color(text):
    """«#f80» и «ff8800» -> «FF8800», не цвет -> None."""
    m = re.fullmatch(r"\s*#?([0-9a-fA-F]{6}|[0-9a-fA-F]{3})\s*", str(text))
    if not m:
        return None
    c = m[1] if len(m[1]) == 6 else "".join(2 * x for x in m[1])
    return c.upper()


NICK = r"[A-Za-z][A-Za-z0-9_-]{2,15}"             # правила имён PSN: других игра и сервер не примут
NO_COLOR = "FFFFFF"                                # так ник рисует сама игра

DEFAULTS = {"lang": "", "game_lang": SYSTEM, "nick": "", "nick_color": NO_COLOR, "rpcs3": "", "pup": "", "seconds": 0, "gpu": AUTO, "fps_limit": "60", "extra": "", "fullscreen": False, "skip_intro": False, "cursor": True, "sharp_ui": True, "mods": [], "servers": [], "server": MWO["id"], "online": False, "between": True, "ahead": True, "fps_hud": True, "bench": True, "fps_color": HUD_COLORS[0],
            "aspect": "16:9", "smooth": "edges", "far": 0, "wheel": False, "wheel_force": 30, "wheel_invert": False, "wheel_maps": {},
            "motion_blur": True, "ssao": True, "resolution": "1080", "keys": {}, "scheme": "New", "guest_shaders": True,
            "verbose": False, "game_log": False, "hang_dump": False, "lenient_hle": False}

# Только оттенки серого.
BG, CARD, FIELD, LINE, OFF, MUTED, TEXT, WHITE, INK = (
    "#060606", "#171717", "#292929", "#2c2c2c", "#4a4a4a", "#b6b6b6", "#ffffff", "#ffffff", "#060606")

# Страница Dev — единственная цветная: у каждого показателя свой цвет (набор проверен на различимость).
BLUE, ORANGE, AQUA, YELLOW, PINK = "#338ced", "#e66d26", "#00a888", "#d28e05", "#e24d8b"

QSS = f"""
* {{ color: {TEXT}; outline: none; }}
QLabel {{ font-size: 17px; }}
#card {{ background: {CARD}; border-radius: 26px; }}
#line {{ background: {LINE}; }}
#head {{ font-size: 15px; font-weight: 600; color: {MUTED}; padding: 0 0 2px 24px; }}
#hint {{ font-size: 14px; color: {MUTED}; }}
#title {{ font-size: 24px; font-weight: 700; }}
#big {{ font-size: 34px; font-weight: 700; }}
#name {{ font-size: 19px; font-weight: 600; }}
#key {{ background: {FIELD}; border-radius: 11px; padding: 6px 13px; font-size: 14px; }}
#track {{ background: {CARD}; border-radius: 26px; }}
#trackIn {{ background: {FIELD}; border-radius: 22px; }}
#side {{ background: transparent; }}
#thumb {{ background: {WHITE}; border-radius: 22px; }}
#thumbIn {{ background: {WHITE}; border-radius: 18px; }}
#seg {{ background: transparent; border: 2px solid transparent; border-radius: 18px; padding: 0 16px; color: {MUTED}; font-size: 16px; font-weight: 600; }}
#side #seg {{ text-align: left; padding: 0 22px; border-radius: 22px; font-size: 18px; }}
#seg:hover {{ color: {TEXT}; }}
#seg:checked {{ color: {INK}; }}
#seg:focus {{ border-color: {MUTED}; }}
QLineEdit {{ background: {FIELD}; border: 2px solid transparent; border-radius: 21px; padding: 0 16px; min-height: 38px;
             selection-background-color: {WHITE}; selection-color: {INK}; }}
QLineEdit:focus {{ border-color: {WHITE}; }}
QPlainTextEdit {{ background: transparent; border: none; selection-background-color: {WHITE}; selection-color: {INK}; }}
QScrollArea, #clear {{ background: transparent; border: none; }}
QScrollBar:vertical {{ background: transparent; width: 10px; margin: 0; }}
QScrollBar:horizontal {{ background: transparent; height: 10px; margin: 0; }}
QScrollBar::handle {{ background: {OFF}; border-radius: 5px; min-height: 48px; min-width: 48px; }}
QScrollBar::handle:hover {{ background: {MUTED}; }}
QScrollBar::add-line, QScrollBar::sub-line {{ width: 0; height: 0; }}
QScrollBar::add-page, QScrollBar::sub-page {{ background: transparent; }}
QMenu {{ background: {FIELD}; border: 1px solid {OFF}; border-radius: 18px; padding: 6px; }}
QMenu::item {{ background: transparent; border-radius: 13px; padding: 12px 18px; }}
QMenu::item:selected {{ background: {OFF}; }}
QMenu::item:checked {{ background: {WHITE}; color: {INK}; }}
QMenu::indicator {{ width: 0; }}
"""


def load_cfg():
    try:
        with open(CFG, encoding="utf-8") as f:
            saved = json.load(f)
            if not isinstance(saved, dict):
                return dict(DEFAULTS)
            if saved.pop("edges", True) is False:          # до выбора сглаживания был один переключатель
                saved.setdefault("smooth", "off")
            return {**DEFAULTS, **saved}
    except (OSError, ValueError):
        return dict(DEFAULTS)


def list_gpus():
    """Vulkan-устройства (в игру передаётся имя: её порядок может быть другим)."""
    return [f"{i}: {n}" for i, n in enumerate(host.gpus())]


def gpu_name(value):
    """«1: NVIDIA GeForce RTX 4060 Laptop GPU» -> «GeForce RTX 4060»."""
    if value == AUTO:
        return tr("Авто")
    name = re.sub(r"\s*\(.*?\)", "", value.split(":", 1)[-1])
    return re.sub(r"^\s*(NVIDIA|AMD|Intel)\s+|\s+Laptop GPU$", "", name.strip()).strip() or value


def next_step(root=ROOT):
    """Чего не хватает: (own | setup | build | play, подписи недостающего)."""
    missing = [(name, kind) for name, path, kind in CHECKS if not os.path.exists(os.path.join(root, path.format(title=edition.now().title)))]
    for kind in ("own", "setup", "build"):
        names = [name for name, k in missing if k == kind]
        if names:
            return kind, names
    return "play", []


# ---------------------------------------------------------------------- детали интерфейса
class Clock(QObject):
    """Один точный таймер на все анимации, в такт экрану. Свои у Qt идут 60 раз в секунду на любом мониторе."""

    def __init__(self):
        super().__init__()
        self.jobs = {}
        self.timer = QTimer(self, timerType=Qt.PreciseTimer)
        self.timer.timeout.connect(self.tick)

    def add(self, key, job):
        self.jobs[key] = job           # то же свойство ещё едет: новое движение заменяет старое
        if not self.timer.isActive():
            window = QApplication.activeWindow()
            screen = window.screen() if window else QApplication.primaryScreen()
            hz = min(360, max(60, round(screen.refreshRate()))) if screen else 60
            self.timer.start(max(2, 1000 // hz))

    def drop(self, key):
        self.jobs.pop(key, None)

    def tick(self):
        now = time.perf_counter()
        for key, job in list(self.jobs.items()):
            if self.jobs.get(key) is job and not job.step(now) and self.jobs.get(key) is job:
                del self.jobs[key]
        if not self.jobs:
            self.timer.stop()


class Tidy(QTimer):
    """Python frees rings of objects from whichever thread happens to allocate. With Qt's objects among them and the window being painted in the
    main thread that crashed the launcher, so it happens here: in the main thread, between events, while nothing moves."""

    def __init__(self, parent):
        super().__init__(parent, interval=2000)
        gc.disable()
        self.timeout.connect(self.tidy)
        self.start()

    def tidy(self):
        if gc.get_count()[0] > 2000 and not (CLOCK and isValid(CLOCK) and CLOCK.jobs):
            gc.collect()


class Anim(QObject):
    """Ведёт свойство объекта от начала к концу: числа и прямоугольники."""
    finished = Signal()
    valueChanged = Signal(object)

    def __init__(self, obj, prop, start, end, ms, curve):
        super().__init__(obj)
        self.obj, self.prop, self.a, self.b = obj, prop, start, end
        self.t0, self.s, self.curve = time.perf_counter(), ms / 1000, QEasingCurve(curve)

    def at(self, t):
        a, b = self.a, self.b
        if isinstance(b, QRect):
            return QRect(*(round(x + (y - x) * t) for x, y in zip(a.getRect(), b.getRect())))
        v = a + (b - a) * t
        return round(v) if isinstance(b, int) else v

    def step(self, now):
        if not isValid(self) or not isValid(self.obj):
            return False
        t = min(1.0, (now - self.t0) / self.s)
        v = self.b if t >= 1 else self.at(self.curve.valueForProgress(t))
        self.obj.setProperty(self.prop, v)
        self.valueChanged.emit(v)
        if t < 1:
            return True
        self.finished.emit()
        if isValid(self):
            self.deleteLater()
        return False


CLOCK = None


def clock():
    global CLOCK
    if CLOCK is None or not isValid(CLOCK):
        CLOCK = Clock()
    return CLOCK


def animate(obj, prop, end, ms=180, curve=QEasingCurve.OutCubic, start=None):
    a = Anim(obj, prop, obj.property(prop) if start is None else start, end, ms, curve)
    clock().add((id(obj), prop), a)
    return a


def mix(a, b, t):
    a, b = QColor(a), QColor(b)
    return QColor(*(round(x + (y - x) * t) for x, y in zip(a.getRgb()[:3], b.getRgb()[:3])))


def label(text="", name=None, wrap=False):
    w = QLabel(text)
    w.setTextFormat(Qt.PlainText)
    if name:
        w.setObjectName(name)
    w.setWordWrap(wrap)
    return w


class Pill(QPushButton):
    """Закруглённая кнопка; наведение и нажатие меняют тон плавно."""

    def __init__(self, text, on_click=None, primary=False, height=44):
        super().__init__(text)
        self._t = 0.0
        self.primary = primary
        self.setFixedHeight(height)
        self.setCursor(Qt.PointingHandCursor)
        f = self.font()
        f.setPixelSize(20 if height > 52 else 16)
        f.setWeight(QFont.DemiBold)
        self.setFont(f)
        if on_click:
            self.clicked.connect(lambda: on_click())

    def sizeHint(self):
        return QSize(self.fontMetrics().horizontalAdvance(self.text()) + self.height() + 4, self.height())

    def set_primary(self, on):
        self.primary = on
        self.update()

    def _get(self): return self._t
    def _set(self, v): self._t = v; self.update()
    hover = Property(float, _get, _set)

    def enterEvent(self, e): animate(self, "hover", 1.0); super().enterEvent(e)
    def leaveEvent(self, e): animate(self, "hover", 0.0); super().leaveEvent(e)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        if not self.isEnabled():
            bg, fg = QColor(FIELD), QColor(MUTED)
        elif self.primary:
            bg, fg = mix(WHITE, "#d4d4d4", self._t), QColor(INK)
        else:
            bg, fg = mix(FIELD, OFF, self._t), QColor(TEXT)
            if self.tint:
                bg, fg = mix(CARD, self.tint, 0.2 + 0.14 * self._t), QColor(self.tint)
        inset = 1.5 if self.isDown() else 0.0
        r = QRectF(self.rect()).adjusted(inset, inset, -inset, -inset)
        p.setPen(Qt.NoPen)
        p.setBrush(bg)
        p.drawRoundedRect(r, r.height() / 2, r.height() / 2)
        if self.hasFocus() and self.focus_ring:
            p.setBrush(Qt.NoBrush)
            p.setPen(QPen(QColor(INK if self.primary else WHITE), 2))
            q = r.adjusted(3, 3, -3, -3)
            p.drawRoundedRect(q, q.height() / 2, q.height() / 2)
        p.setPen(fg)
        p.setFont(self.font())
        p.drawText(self.rect(), Qt.AlignCenter, self.text())

    focus_ring = False
    tint = None                             # свой цвет вместо серого

    def focusInEvent(self, e):
        self.focus_ring = e.reason() in (Qt.TabFocusReason, Qt.BacktabFocusReason)
        super().focusInEvent(e)


class Switch(QAbstractButton):
    def __init__(self, name, on, color=WHITE):
        super().__init__()
        self.color, self.off = color, OFF if color == WHITE else mix(CARD, color, 0.36).name()
        self.setCheckable(True)
        self.setChecked(on)
        self.setAccessibleName(name)
        self.setFixedSize(58, 34)
        self.setFocusPolicy(Qt.TabFocus)
        self.setCursor(Qt.PointingHandCursor)
        self._t = float(on)
        self.toggled.connect(lambda v: animate(self, "pos_", float(v), 200))

    def _get(self): return self._t
    def _set(self, v): self._t = v; self.update()
    pos_ = Property(float, _get, _set)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(mix(self.off, self.color, self._t))
        p.drawRoundedRect(QRectF(1, 1, 56, 32), 16, 16)
        if self.hasFocus():
            p.setPen(QPen(mix(TEXT, self.off, self._t), 1.5))
            p.setBrush(Qt.NoBrush)
            p.drawRoundedRect(QRectF(3.5, 3.5, 51, 27), 13.5, 13.5)
        p.setPen(Qt.NoPen)
        p.setBrush(mix(TEXT if self.color == WHITE else self.color, INK, self._t))
        p.drawEllipse(QRectF(5 + 24 * self._t, 5, 24, 24))


class Segmented(QFrame):
    """Переключатель с белой плашкой, которая переезжает к выбранному пункту."""
    changed = Signal(int)

    def __init__(self, names, index=0, inner=False, side=False):
        super().__init__()
        self.setObjectName("side" if side else "trackIn" if inner else "track")
        if not side:
            self.setFixedHeight(44 if inner else 52)
        self.thumb = QFrame(self)
        self.thumb.setObjectName("thumbIn" if inner else "thumb")
        box = QVBoxLayout(self) if side else QHBoxLayout(self)
        m = 0 if side else 4
        box.setContentsMargins(m, m, m, m)
        box.setSpacing(4 if side else 0)
        self.group = QButtonGroup(self)
        for i, name in enumerate(names):
            b = QPushButton(name)
            b.setObjectName("seg")
            b.setCheckable(True)
            b.setCursor(Qt.PointingHandCursor)
            b.setFocusPolicy(Qt.TabFocus)
            b.setMinimumWidth(60 if inner else 130)
            if side:
                b.setFixedHeight(48)
            b.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Expanding)
            self.group.addButton(b, i)
            box.addWidget(b)
        self.group.button(index).setChecked(True)
        self.group.idToggled.connect(self._moved)

    def index(self): return self.group.checkedId()
    def select(self, i): self.group.button(i).setChecked(True)

    def _moved(self, i, on):
        if on:
            animate(self.thumb, "geometry", self.group.button(i).geometry(), 260, QEasingCurve.OutQuint)
            self.changed.emit(i)

    def resizeEvent(self, e):
        super().resizeEvent(e)
        self.layout().activate()
        self.thumb.setGeometry(self.group.checkedButton().geometry())


class Dropdown(Pill):
    changed = Signal(str)

    def __init__(self, name, value, title):
        super().__init__("", height=42)
        self.title, self.options = title, [value]
        self.setAccessibleName(name)
        self.menu_ = QMenu(self)
        self.menu_.setWindowFlags(Qt.Popup | Qt.FramelessWindowHint | Qt.NoDropShadowWindowHint)
        self.menu_.setAttribute(Qt.WA_TranslucentBackground)
        self.clicked.connect(self._open)
        self.set_value(value)

    def set_value(self, value):
        self.value = value
        self.setText(self.title(value) + "   ▾")
        self.updateGeometry()

    def _pick(self, value):
        self.set_value(value)
        self.changed.emit(value)

    def _open(self):
        self.menu_.clear()
        for v in self.options:
            act = self.menu_.addAction(self.title(v), lambda v=v: self._pick(v))
            act.setCheckable(True)
            act.setChecked(v == self.value)
        self.menu_.popup(self.mapToGlobal(self.rect().bottomLeft()))


class Row(QWidget):
    """Строка карточки: подпись слева, элемент справа. Щелчок по строке жмёт переключатель."""

    def __init__(self, text, control=None, hint="", controls=()):
        super().__init__()
        self.control = control
        box = QHBoxLayout(self)
        box.setContentsMargins(24, 12, 20, 12)
        box.setSpacing(8)
        texts = QVBoxLayout()
        texts.setSpacing(3)
        texts.addWidget(label(text))
        if hint:
            texts.addWidget(label(hint, "hint", True))
        box.addLayout(texts, 1)
        for w in ([control] if control else []) + list(controls):
            box.addWidget(w, 0, Qt.AlignVCenter)
        self.setMinimumHeight(68)
        self._t = 0.0
        if isinstance(control, Switch):
            self.setCursor(Qt.PointingHandCursor)

    def _get(self): return self._t
    def _set(self, v): self._t = v; self.update()
    hover = Property(float, _get, _set)

    def enterEvent(self, e): isinstance(self.control, Switch) and animate(self, "hover", 1.0, 140); super().enterEvent(e)
    def leaveEvent(self, e): isinstance(self.control, Switch) and animate(self, "hover", 0.0, 220); super().leaveEvent(e)

    def paintEvent(self, _):
        if self._t > 0:                # строку, которая целиком нажимается, видно под курсором
            p = QPainter(self)
            p.setRenderHint(QPainter.Antialiasing)
            p.setPen(Qt.NoPen)
            p.setBrush(mix(CARD, FIELD, self._t * 0.75))
            p.drawRoundedRect(QRectF(self.rect()).adjusted(7, 3, -7, -3), 18, 18)

    def mouseReleaseEvent(self, e):
        if isinstance(self.control, Switch) and e.button() == Qt.LeftButton and self.rect().contains(e.position().toPoint()):
            self.control.click()


def card(rows):
    w = QFrame()
    w.setObjectName("card")
    box = QVBoxLayout(w)
    box.setContentsMargins(0, 6, 0, 6)
    box.setSpacing(0)
    for i, row in enumerate(rows):
        if i:
            line = QFrame()
            line.setObjectName("line")
            line.setFixedHeight(1)
            holder = QHBoxLayout()
            holder.setContentsMargins(24, 0, 24, 0)
            holder.addWidget(line)
            box.addLayout(holder)
        box.addWidget(row)
    return w


class StepRow(QWidget):
    """Шаг установки: готов или нет, что с ним и ход работы."""

    def __init__(self, text, controls):
        super().__init__()
        self.done, self.busy = False, False
        box = QHBoxLayout(self)
        box.setContentsMargins(64, 14, 20, 14)
        box.setSpacing(8)
        texts = QVBoxLayout()
        texts.setSpacing(4)
        texts.addWidget(label(text))
        self.hint = label("", "hint", True)
        texts.addWidget(self.hint)
        self.bar = Progress()
        self.bar.hide()
        texts.addWidget(self.bar)
        box.addLayout(texts, 1)
        for w in controls:
            box.addWidget(w, 0, Qt.AlignVCenter)
        self.setMinimumHeight(76)

    def show_state(self, done, text, part=None):
        self.done, self.busy = done, part is not None
        self.hint.setText(text)
        self.bar.setVisible(self.busy)
        if self.busy:
            animate(self.bar, "value", float(part), 200)
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        r = QRectF(23, self.height() / 2 - 13, 26, 26)
        if self.done:
            p.setPen(Qt.NoPen)
            p.setBrush(QColor("#A8DDB5"))
            p.drawEllipse(r)
            p.setPen(QPen(QColor(INK), 3.4, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin))
            p.drawPolyline([r.topLeft() + QPointF(7.5, 13.5), r.topLeft() + QPointF(11.5, 17.5), r.topLeft() + QPointF(18.5, 9)])
        else:
            p.setBrush(Qt.NoBrush)
            p.setPen(QPen(QColor(WHITE if self.busy else "#6a6a6a"), 3.2))
            p.drawEllipse(r.adjusted(1.6, 1.6, -1.6, -1.6))


class ModRow(Row):
    """Мод в списке: берётся мышью за любое пустое место, с клавиатуры двигается стрелками."""

    def __init__(self, name, color, on, controls):
        super().__init__(name, hint=" ", controls=controls + [on])
        self.name, self.color, self.switch, self.press, self.held = name, "#" + color, on, None, False
        self.layout().setContentsMargins(62, 12, 20, 12)
        self.layout().setSpacing(12)
        self.setFocusPolicy(Qt.TabFocus)
        self.setCursor(Qt.OpenHandCursor)
        for w in controls:
            w.setCursor(Qt.PointingHandCursor)
            w.tint = self.color
        on.toggled.connect(self.paint_name)
        self.paint_name(on.isChecked())

    def paint_name(self, on):
        """Название цветом мода; у выключенного он приглушён, но читается."""
        self.findChild(QLabel).setStyleSheet(f"color: {mix(CARD, self.color, 1.0 if on else 0.8).name()}")
        self.findChild(QLabel, "hint").setStyleSheet(f"color: {mix(CARD, self.color, 0.82 if on else 0.72).name()}")
        self.update()

    def enterEvent(self, e): animate(self, "hover", 1.0, 140); super().enterEvent(e)
    def leaveEvent(self, e): self.held or animate(self, "hover", 0.0, 220); super().leaveEvent(e)
    def focusInEvent(self, e): self.update(); super().focusInEvent(e)
    def focusOutEvent(self, e): self.update(); super().focusOutEvent(e)

    def mousePressEvent(self, e):
        if e.button() == Qt.LeftButton:
            self.press = e.position().toPoint()

    def mouseMoveEvent(self, e):
        if self.press is None or not e.buttons() & Qt.LeftButton:
            return
        if not self.held and (e.position().toPoint() - self.press).manhattanLength() >= 5:
            self.held = True
            self.setCursor(Qt.ClosedHandCursor)
            self.parent().take(self, self.press.y())
        if self.held:
            self.parent().carry(e.globalPosition().toPoint())

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.LeftButton:
            self.press = None
            if self.held:
                self.held = False
                self.setCursor(Qt.OpenHandCursor)
                self.parent().drop()
                if not self.rect().contains(self.mapFromGlobal(e.globalPosition().toPoint())):
                    animate(self, "hover", 0.0, 220)

    def keyPressEvent(self, e):
        step = {Qt.Key_Up: -1, Qt.Key_Down: 1}.get(e.key())
        if step:
            self.parent().shift(self, step)
        else:
            super().keyPressEvent(e)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        alive = 1.0 if self.switch.isChecked() else 0.35
        base = mix(CARD, self.color, 0.09 * alive)
        r = QRectF(self.rect()).adjusted(1, 1, -1, -1)
        p.setPen(QPen(QColor(self.color if self.held else WHITE), 2) if self.held or self.hasFocus() else Qt.NoPen)
        p.setBrush(mix(base, FIELD, self._t * (1.0 if self.held else 0.6)))
        p.drawRoundedRect(r, 22, 22)
        p.setPen(Qt.NoPen)
        p.setBrush(mix(CARD, self.color, alive))
        p.drawRoundedRect(QRectF(16, 16, 7, self.height() - 32), 3.5, 3.5)
        p.setBrush(mix(mix(CARD, self.color, 0.45), self.color, self._t))
        for i in range(6):                  # точки: за это можно взять
            p.drawEllipse(QPointF(38 + 8 * (i % 2), self.height() / 2 + 8 * (i // 2 - 1)), 2.1, 2.1)


class ModList(QWidget):
    """Строки, которые можно перетаскивать: остальные плавно расступаются."""
    GAP = 8

    def __init__(self, rows, on_order):
        super().__init__()
        self.rows, self.on_order, self.held, self.goals = rows, on_order, None, {}
        for row in rows:
            row.setParent(self)
        self.setMinimumHeight(1)

    def tall(self, row):
        return max(row.minimumHeight(), row.layout().totalHeightForWidth(self.width()))

    def arrange(self, smooth=False):
        y = 0
        for i, row in enumerate(self.rows):
            goal = QRect(0, y, self.width(), self.tall(row))
            y = goal.bottom() + 1 + self.GAP
            row.setAccessibleName(tr("{}, место {} из {}. Стрелки вверх и вниз меняют порядок").format(row.name, i + 1, len(self.rows)))
            if row is self.held or self.goals.get(row) == goal:
                continue
            self.goals[row] = goal
            if smooth:
                animate(row, "geometry", goal, 200)
            else:
                clock().drop((id(row), "geometry"))
                row.setGeometry(goal)
        self.setFixedHeight(max(1, y - self.GAP))

    def resizeEvent(self, e):
        super().resizeEvent(e)
        if e.size().width() != e.oldSize().width():
            self.arrange()

    def take(self, row, at):
        self.held, self.at, self.was, self.point = row, at, list(self.rows), None
        clock().drop((id(row), "geometry"))
        self.goals.pop(row, None)
        row.raise_()
        self.scroll = self.parent()
        while self.scroll and not isinstance(self.scroll, QScrollArea):
            self.scroll = self.scroll.parent()
        self.time, self.rest = time.perf_counter(), 0.0
        clock().add((id(self), "carry"), self)

    def carry(self, point):
        """Строка идёт за мышью, а место ей выбирается ближайшее."""
        self.point, row = point, self.held
        top = max(0, min(self.height() - row.height(), self.mapFromGlobal(point).y() - self.at))
        row.move(0, top)
        others = [r for r in self.rows if r is not row]
        places = [0]
        for r in others:
            places.append(places[-1] + self.tall(r) + self.GAP)
        i = min(range(len(places)), key=lambda k: abs(places[k] - top))
        if self.rows.index(row) != i:
            self.rows = others[:i] + [row] + others[i:]
            self.arrange(True)

    def step(self, now):
        """У края страницы список прокручивается сам."""
        if not isValid(self) or not self.held:
            return False
        gone, self.time = now - self.time, now
        if self.point and self.scroll:
            view = self.scroll.viewport()
            y = view.mapFromGlobal(self.point).y()
            push = min(0, y - 60) + max(0, y - view.height() + 60)
            if push:
                bar = self.scroll.verticalScrollBar()
                self.rest += max(-60, min(60, push)) * 14 * gone
                whole = int(self.rest)
                self.rest -= whole
                bar.setValue(bar.value() + whole)
                self.carry(self.point)
        return True

    def drop(self):
        self.held = None
        self.arrange(True)
        if self.rows != self.was:
            self.on_order([r.name for r in self.rows])
            self.arrange(True)              # подписи поменялись, высота строк тоже могла

    def shift(self, row, step):
        i = self.rows.index(row)
        if self.held or not 0 <= i + step < len(self.rows):
            return
        self.rows[i], self.rows[i + step] = self.rows[i + step], row
        self.on_order([r.name for r in self.rows])
        row.raise_()
        self.arrange(True)
        if (area := self.window().findChild(SmoothScroll, "mods")):
            area.ensureVisible(0, self.y() + self.goals[row].center().y(), 0, 90)


class Fade(QWidget):
    """Плавное исчезновение карточек у края прокрутки вместо ровного среза."""

    def __init__(self, parent, top, over=BG):
        super().__init__(parent)
        self.top, self.over = top, over
        self.setAttribute(Qt.WA_TransparentForMouseEvents)

    def paintEvent(self, _):
        g = QLinearGradient(0, 0, 0, self.height())
        g.setColorAt(0 if self.top else 1, QColor(self.over))
        clear = QColor(self.over)
        clear.setAlpha(0)
        g.setColorAt(1 if self.top else 0, clear)
        QPainter(self).fillRect(self.rect(), g)


class SmoothScroll(QScrollArea):
    """Колесо мыши прокручивает плавно; тачпад и так даёт мелкие шаги."""

    def __init__(self, inner, over=BG):
        super().__init__()
        self.setWidgetResizable(True)
        self.setHorizontalScrollBarPolicy(Qt.ScrollBarAlwaysOff)
        self.viewport().setAutoFillBackground(False)
        inner.setObjectName("clear")
        self.setWidget(inner)
        self._goal = self._pos = 0.0
        self._was, self._put = 0.0, None        # время прошлого шага и что он поставил
        self.fades = Fade(self, True, over), Fade(self, False, over)
        self.verticalScrollBar().valueChanged.connect(self._edges)
        self.verticalScrollBar().rangeChanged.connect(self._edges)

    def _edges(self, *_):
        bar, w = self.verticalScrollBar(), self.viewport().width() - 10
        self.fades[0].setGeometry(0, 0, w, 28)
        self.fades[1].setGeometry(0, self.height() - 28, w, 28)
        self.fades[0].setVisible(bar.value() > bar.minimum())
        self.fades[1].setVisible(bar.value() < bar.maximum())

    def resizeEvent(self, e):
        super().resizeEvent(e)
        self._edges()

    def wheelEvent(self, e):
        if not e.pixelDelta().isNull() or not e.angleDelta().y():
            return super().wheelEvent(e)
        bar = self.verticalScrollBar()
        if self._put is None or self._put != bar.value():
            self._pos = self._goal = float(bar.value())
            self._put, self._was = bar.value(), time.perf_counter()
        self._goal = max(bar.minimum(), min(bar.maximum(), self._goal - e.angleDelta().y() * 1.2))
        clock().add((id(self), "scroll"), self)
        e.accept()

    def step(self, now):
        """Догоняет цель тем быстрее, чем она дальше: частые щелчки колеса сливаются в одно движение без рывков."""
        if not isValid(self):
            return False
        bar = self.verticalScrollBar()
        if bar.value() != self._put:            # бегунок взяли мышью или нажали Page Down
            self._put = None
            return False
        self._pos += (self._goal - self._pos) * (1 - math.exp((self._was - now) / 0.075))
        self._was = now
        done = abs(self._goal - self._pos) < 0.5
        self._put = round(self._goal if done else self._pos)
        bar.setValue(self._put)
        if done:
            self._put = None
        return not done


class Flip(QWidget):
    """Смена страницы: два снимка, прежний тает, новый подъезжает. Сами страницы в это время не рисуются."""

    def __init__(self, stack, old, new, way):
        super().__init__(stack)
        self.old, self.new, self.way, self._t = old, new, way, 0.0
        self.setAttribute(Qt.WA_OpaquePaintEvent)
        self.setAttribute(Qt.WA_TransparentForMouseEvents)
        self.setGeometry(stack.rect())
        self.show()
        self.raise_()
        animate(self, "t", 1.0, 260, QEasingCurve.OutCubic, 0.0).finished.connect(self.deleteLater)

    def _get(self): return self._t
    def _set(self, v): self._t = v; self.update()
    t = Property(float, _get, _set)

    def paintEvent(self, _):
        p = QPainter(self)
        p.fillRect(self.rect(), QColor(BG))
        p.setOpacity(max(0.0, 1 - 2 * self._t))
        p.drawPixmap(QPointF(0, -18 * self.way * self._t), self.old)
        p.setOpacity(self._t)
        p.drawPixmap(QPointF(0, 36 * self.way * (1 - self._t)), self.new)


def flip(stack, i):
    """Показать страницу i с переходом."""
    before = stack.currentIndex()
    if i == before or not stack.isVisible():
        return stack.setCurrentIndex(i)
    for f in stack.findChildren(Flip, options=Qt.FindDirectChildrenOnly):
        f.hide()
        f.deleteLater()
    old = stack.currentWidget().grab()
    stack.setCurrentIndex(i)
    Flip(stack, old, stack.currentWidget().grab(), 1 if i > before else -1)


class Art(QWidget):
    """Заставка с диска игры в оттенках серого, обрезанная под скруглённую карточку."""

    def __init__(self, path):
        super().__init__()
        image = QImage(path)
        self.image = image if image.isNull() else image.convertToFormat(QImage.Format_Grayscale8)
        self.cache = None
        self.setMinimumHeight(240)
        self.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Expanding)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHints(QPainter.Antialiasing | QPainter.SmoothPixmapTransform)
        path = QPainterPath()
        path.addRoundedRect(QRectF(self.rect()), 32, 32)
        if self.image.isNull():
            p.fillPath(path, QColor(CARD))
            f = self.font()
            f.setPixelSize(44)
            f.setWeight(QFont.DemiBold)
            p.setFont(f)
            p.setPen(QColor(TEXT))
            p.drawText(self.rect(), Qt.AlignCenter, "MotorStorm\nApocalypse")
            return
        ratio = self.devicePixelRatioF()
        size = self.size() * ratio
        if self.cache is None or self.cache.size() != size:
            big = self.image.scaled(size, Qt.KeepAspectRatioByExpanding, Qt.SmoothTransformation)
            # Логотип внизу картинки: лишнюю высоту срезаем в основном сверху.
            self.cache = QPixmap.fromImage(big.copy((big.width() - size.width()) // 2,
                                                    int((big.height() - size.height()) * 0.85),
                                                    size.width(), size.height()))
            self.cache.setDevicePixelRatio(ratio)
        p.setClipPath(path)
        p.drawPixmap(0, 0, self.cache)


class Packs(QWidget):
    """Наборы DLC плиткой: картинка, название, стоит или нет. Рисуется только то, что видно."""
    GAP, TEXT = 16, 58

    def __init__(self, name, items):       # [(название, путь к картинке, стоит, пометка)]
        super().__init__()
        self.items, self.cache = items, {}
        self.setAccessibleName(name + ": " + ", ".join(f"{n} — {note}" for n, _, _, note in items))
        self.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Fixed)

    def grid(self):
        n = max(2, (self.width() + self.GAP) // 260)
        w = (self.width() - self.GAP * (n - 1)) / n
        return n, w, round(w * 9 / 16)

    def resizeEvent(self, e):
        super().resizeEvent(e)
        n, _, h = self.grid()
        self.setFixedHeight(-(-len(self.items) // n) * (h + self.TEXT))
        self.cache.clear()

    def picture(self, i, w, h):
        if i not in self.cache:
            ratio, image = self.devicePixelRatioF(), QImage(self.items[i][1] or ICON)
            if not image.isNull():
                size = QSize(math.ceil(w * ratio), math.ceil(h * ratio))
                image = image.scaled(size, Qt.KeepAspectRatioByExpanding, Qt.SmoothTransformation)
                image = image.copy((image.width() - size.width()) // 2, (image.height() - size.height()) // 2, size.width(), size.height())
                image.setDevicePixelRatio(ratio)
            self.cache[i] = QPixmap.fromImage(image)
        return self.cache[i]

    def paintEvent(self, e):
        p = QPainter(self)
        p.setRenderHints(QPainter.Antialiasing | QPainter.SmoothPixmapTransform)
        n, w, h = self.grid()
        big, small = self.font(), self.font()
        big.setPixelSize(16)
        big.setWeight(QFont.DemiBold)
        small.setPixelSize(14)
        for i, (name, _, on, note) in enumerate(self.items):
            box = QRectF((i % n) * (w + self.GAP), (i // n) * (h + self.TEXT), w, h)
            if not box.adjusted(0, 0, 0, self.TEXT).intersects(QRectF(e.rect())):
                continue
            path = QPainterPath()
            path.addRoundedRect(box, 20, 20)
            p.fillPath(path, QColor(CARD))
            p.save()
            p.setClipPath(path)
            p.setOpacity(1.0 if on else 0.45)
            p.drawPixmap(box.topLeft(), self.picture(i, w, h))
            p.restore()
            for font, color, text, y in ((big, TEXT if on else MUTED, name, 7), (small, MUTED, note, 28)):
                p.setFont(font)
                p.setPen(QColor(color))
                line = QRectF(box.x() + 6, box.bottom() + y, w - 12, 20)
                p.drawText(line, Qt.AlignLeft | Qt.AlignVCenter, p.fontMetrics().elidedText(text, Qt.ElideRight, int(line.width())))


class Progress(QWidget):
    def __init__(self):
        super().__init__()
        self.setFixedHeight(6)
        self._v = 0.0

    def _get(self): return self._v
    def _set(self, v): self._v = v; self.update()
    value = Property(float, _get, _set)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(FIELD))
        p.drawRoundedRect(QRectF(self.rect()), 3, 3)
        if self._v > 0:
            p.setBrush(QColor(WHITE))
            p.drawRoundedRect(QRectF(0, 0, max(6.0, self.width() * self._v), 6), 3, 3)


class Sheet(QWidget):
    """Вопрос или сообщение поверх окна."""

    def __init__(self, parent, title, text, yes, on_yes=None, no=None, content=None):
        super().__init__(parent)
        self.setGeometry(parent.rect())
        self.on_yes, self.back_to = on_yes, parent.focusWidget()
        box = QFrame(self)
        box.setObjectName("card")
        box.setFixedWidth(500)
        inner = QVBoxLayout(box)
        inner.setContentsMargins(32, 30, 32, 28)
        inner.setSpacing(14)
        inner.addWidget(label(title, "title", True))
        if text:
            inner.addWidget(label(text, None, True))
        if content:
            inner.addWidget(content)
        inner.addSpacing(8)
        buttons = QHBoxLayout()
        buttons.addStretch()
        if no:
            buttons.addWidget(Pill(no, self.close_))
        ok = Pill(yes, self._yes, primary=True)
        buttons.addWidget(ok)
        inner.addLayout(buttons)
        outer = QVBoxLayout(self)
        outer.addWidget(box, 0, Qt.AlignCenter)
        parent.body.setEnabled(False)
        self._t = 0.0
        self.show()
        animate(self, "dim", 1.0, 200)
        ok.setFocus()

    def _get(self): return self._t
    def _set(self, v): self._t = v; self.update()
    dim = Property(float, _get, _set)

    def _yes(self):
        self.close_()
        if self.on_yes:
            self.on_yes()

    def close_(self):
        self.parent().body.setEnabled(True)
        self.parent().sheet = None
        if self.back_to and isValid(self.back_to):      # its row may have been made anew meanwhile
            self.back_to.setFocus(Qt.OtherFocusReason)
        self.hide()
        self.deleteLater()

    def keyPressEvent(self, e):
        if e.key() == Qt.Key_Escape:
            self.close_()

    def paintEvent(self, _):
        QPainter(self).fillRect(self.rect(), QColor(0, 0, 0, round(190 * self._t)))


class KeySheet(Sheet):
    """Ждёт клавишу или кнопку мыши."""

    def __init__(self, parent, action, current, on_code):
        super().__init__(parent, action, tr("Нажми клавишу или кнопку мыши."), tr("Отмена"), None, tr("Убрать") if current else None)
        self.on_code, self.shift = on_code, None
        self.note = self.findChildren(QLabel)[1]
        for b in self.findChildren(Pill):
            b.setFocusPolicy(Qt.NoFocus)
            if b.text() == tr("Убрать"):
                b.clicked.disconnect()
                b.clicked.connect(lambda: self.done(""))
        self.setFocusPolicy(Qt.StrongFocus)
        self.setFocus()

    def done(self, code):
        if self.parent().sheet is not self:
            return                     # уже выбрано: это отпускают Shift
        self.close_()
        self.on_code(code)

    @staticmethod
    def scancode(e):
        code = scancode(e.nativeScanCode())
        if code is None:               # окружение не сообщает место клавиши: хотя бы буквы и главное
            k = e.key()
            code = {Qt.Key_Space: 44, Qt.Key_Escape: 41, Qt.Key_Return: 40, Qt.Key_Tab: 43, Qt.Key_Backspace: 42, Qt.Key_Shift: 225,
                    Qt.Key_Backtab: 43, Qt.Key_Control: 224, Qt.Key_Alt: 226, Qt.Key_Up: 82, Qt.Key_Down: 81, Qt.Key_Left: 80,
                    Qt.Key_Right: 79, Qt.Key_F9: 66, Qt.Key_F10: 67, Qt.Key_F11: F11}.get(k)
            if code is None and Qt.Key_A <= k <= Qt.Key_Z:
                code = 4 + k - Qt.Key_A
        return code

    def event(self, e):                # раньше обычной обработки: Tab тоже клавиша
        if e.type() == QEvent.ShortcutOverride:
            e.accept()
            return True
        if e.type() == QEvent.KeyPress:
            code = None if e.isAutoRepeat() else self.scancode(e)
            if code in TAKEN:
                self.note.setText(TAKEN[code] + tr(". Нажми другую."))
            elif code in (225, 229):
                self.shift = code      # одна или вместе с другой, станет ясно дальше
            elif code:
                self.done(("s" if self.shift else "k") + str(code))
            return True
        if e.type() == QEvent.KeyRelease:
            if self.shift and not e.isAutoRepeat() and self.scancode(e) == self.shift:
                self.done(f"k{self.shift}")
            return True
        return super().event(e)

    def mousePressEvent(self, e):
        n = {Qt.LeftButton: 1, Qt.MiddleButton: 2, Qt.RightButton: 3, Qt.BackButton: 4, Qt.ForwardButton: 5}.get(e.button())
        if n:
            self.done(f"m{n}")


class KeyMap(QWidget):
    """Клавиатура и мышь: занятые клавиши цветом своей группы. Щелчок по клавише предлагает действие."""
    picked = Signal(str)                    # код клавиши
    over = Signal(str)                      # действие под курсором
    ROWS = [[(41, 1), (0, 1), *((58 + i, 1) for i in range(4)), (0, .5), *((62 + i, 1) for i in range(4)), (0, .5), *((66 + i, 1) for i in range(4))],
            [(53, 1), *((30 + i, 1) for i in range(10)), (45, 1), (46, 1), (42, 2)],
            [(43, 1.5), *((c, 1) for c in (20, 26, 8, 21, 23, 28, 24, 12, 18, 19, 47, 48)), (49, 1.5)],
            [(57, 1.75), *((c, 1) for c in (4, 22, 7, 9, 10, 11, 13, 14, 15, 51, 52)), (40, 2.25)],
            [(225, 2.25), *((c, 1) for c in (29, 27, 6, 25, 5, 17, 16, 54, 55, 56)), (229, 2.75), (0, 1.5), (82, 1)],
            [(224, 1.5), (227, 1.25), (226, 1.25), (44, 6.5), (230, 1.5), (231, 1.25), (228, 1.75), (0, .5), (80, 1), (81, 1), (79, 1)]]
    WIDE, TALL = 18.5, 6.25
    SMALL = {42: "⌫", 43: "Tab", 57: "Caps", 40: "Enter", 224: "Ctrl", 228: "Ctrl", 225: "Shift", 229: "Shift", 226: "Alt", 230: "Alt", 227: "❖", 231: "❖", 44: tr("Пробел")}

    def __init__(self):
        super().__init__()
        self.setMouseTracking(True)
        self.setAccessibleName(tr("Клавиатура и мышь"))
        self.owner, self.lit, self.at = {}, "", None       # код -> (действие, цвет, подпись)
        self.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Fixed)

    def show_keys(self, owner):
        self.owner = owner
        self.update()

    def light(self, name):
        if name != self.lit:
            self.lit = name
            self.update()

    def unit(self): return min(50.0, (self.width() - 40) / self.WIDE)

    def resizeEvent(self, e):
        self.setFixedHeight(round(self.unit() * self.TALL) + 40)
        super().resizeEvent(e)

    def shapes(self):
        """[(код, прямоугольник)]"""
        u = self.unit()
        x0, out = (self.width() - u * self.WIDE) / 2, []
        for j, row in enumerate(self.ROWS):
            x, y = 0.0, j + (.25 if j else 0)
            for code, w in row:
                if code:
                    out.append((f"k{code}", QRectF(x0 + x * u, 20 + y * u, w * u, u).adjusted(2, 2, -2, -2)))
                x += w
        m = QRectF(x0 + 15.8 * u, 20 + .1 * u, 2.4 * u, 3.7 * u)
        w, h = m.width(), m.height()
        for code, x, y, ww, hh in (("m1", 0, 0, .39, .42), ("m2", .41, .08, .18, .26), ("m3", .61, 0, .39, .42), ("m5", -.09, .48, .09, .15), ("m4", -.09, .65, .09, .15)):
            out.append((code, QRectF(m.x() + x * w, m.y() + y * h, ww * w, hh * h)))
        return out, m

    def owner_of(self, code):
        return self.owner.get(code) or self.owner.get("s" + code[1:])

    def code_at(self, pos):
        return next((c for c, r in self.shapes()[0] if r.adjusted(-2, -2, 2, 2).contains(pos)), None)

    def mouseMoveEvent(self, e):
        code = self.code_at(e.position())
        if code != self.at:
            self.at = code
            own = self.owner_of(code) if code else None
            self.over.emit(own[0] if own else "")
            free = code and int(code[1:]) not in TAKEN or code and code[0] == "m"
            self.setCursor(Qt.PointingHandCursor if free else Qt.ArrowCursor)
            self.setToolTip("" if not code else f"{key_name(code)}: {own[2] if own else tr('свободна') if free else TAKEN[int(code[1:])].split(': ')[-1]}")
            self.update()

    def leaveEvent(self, e):
        self.at = None
        self.over.emit("")
        self.update()

    def mouseReleaseEvent(self, e):
        code = self.code_at(e.position())
        if code and e.button() == Qt.LeftButton and not (code[0] == "k" and int(code[1:]) in TAKEN):
            self.picked.emit(code)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(CARD))
        p.drawRoundedRect(QRectF(self.rect()), 26, 26)
        keys, mouse = self.shapes()
        p.setBrush(QColor(FIELD))
        p.drawRoundedRect(mouse, mouse.width() * .46, mouse.width() * .46)
        u, f = self.unit(), self.font()
        f.setWeight(QFont.DemiBold)
        for code, r in keys:
            own, button = self.owner_of(code), code[0] == "m"
            color = QColor("#" + own[1]) if own else QColor("#3a3a3a" if button else FIELD)
            if code == self.at:
                color = color.lighter(108 if own else 135)
            dim = self.lit and self.lit not in [(self.owner.get(k) or [""])[0] for k in (code, "s" + code[1:])]
            p.setOpacity(.35 if dim else 1)
            p.setPen(Qt.NoPen)
            p.setBrush(color)
            radius = min(r.width(), r.height()) * (.5 if button and code not in ("m1", "m3") else .24)
            if code in ("m1", "m3"):        # верх мыши скруглён как она сама
                body, side = QPainterPath(), QPainterPath()
                body.addRoundedRect(mouse.adjusted(3, 3, -3, -3), mouse.width() * .43, mouse.width() * .43)
                side.addRoundedRect(r.adjusted(0, 0, 0, 0), 5, 5)
                p.drawPath(body.intersected(side))
            else:
                p.drawRoundedRect(r, radius, radius)
            if button:
                continue
            n = int(code[1:])
            text = self.SMALL.get(n) or KEY_NAMES.get(n, "")
            f.setPixelSize(max(9, round(u * (.36 if len(text) == 1 else .27))))
            p.setFont(f)
            p.setPen(QColor(INK) if own else QColor(OFF if n in TAKEN else MUTED))
            p.drawText(r, Qt.AlignCenter, text)


class PadIcon(QWidget):
    """Кнопка геймпада PlayStation: та, которую игра рисует в подсказках."""
    SHAPES = {"cross": "#8FB4F0", "circle": "#F28B82", "square": "#EC9FCB", "triangle": "#6FD3B5"}
    ARROWS = {"up": -90, "down": 90, "left": 180, "right": 0}
    STICKS = {"steer_left": ("L", 180), "steer_right": ("L", 0), "lean_forward": ("L", -90), "lean_back": ("L", 90),
              "look_left": ("R", 180), "look_right": ("R", 0), "look_up": ("R", -90), "look_down": ("R", 90), "r3": ("R3", None)}
    BODY, EDGE, INK_ = "#0d0d0d", "#6a6a6a", "#ffffff"

    def __init__(self, name):
        super().__init__()
        self.name = name
        self.setFixedSize(42, 42)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.translate(21, 21)
        n, edge = self.name, QPen(QColor(self.EDGE), 2.6, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin)
        p.setPen(edge)
        p.setBrush(QColor(self.BODY))
        if n in self.SHAPES:
            p.drawEllipse(QRectF(-17.5, -17.5, 35, 35))
            p.setBrush(Qt.NoBrush)
            p.setPen(QPen(QColor(self.SHAPES[n]), 3.6, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin))
            if n == "cross":
                p.drawLine(QPointF(-6.5, -6.5), QPointF(6.5, 6.5))
                p.drawLine(QPointF(-6.5, 6.5), QPointF(6.5, -6.5))
            elif n == "circle":
                p.drawEllipse(QRectF(-7.5, -7.5, 15, 15))
            elif n == "square":
                p.drawRoundedRect(QRectF(-6.8, -6.8, 13.6, 13.6), 1.5, 1.5)
            else:
                p.drawPolygon([QPointF(0, -8.6), QPointF(8.2, 5.4), QPointF(-8.2, 5.4)])
        elif n in ("l1", "r1", "gas", "brake"):
            body = QPainterPath()
            if n in ("l1", "r1"):           # плоская кнопка, внешний угол скруглён сильнее
                body.moveTo(-18, 8)
                body.lineTo(-18, 0)
                body.quadTo(-18, -11, -7, -11)
                body.lineTo(13, -11)
                body.quadTo(18, -11, 18, -6)
                body.lineTo(18, 8)
                body.quadTo(18, 11, 15, 11)
                body.lineTo(-15, 11)
                body.quadTo(-18, 11, -18, 8)
            else:                           # курок: выше и сужается кверху
                body.moveTo(-16, 12)
                body.lineTo(-16, 1)
                body.quadTo(-15, -17, 1, -17)
                body.lineTo(9, -17)
                body.quadTo(15, -17, 15, -11)
                body.lineTo(16, 12)
                body.quadTo(16, 16, 12, 16)
                body.lineTo(-12, 16)
                body.quadTo(-16, 16, -16, 12)
            if n in ("r1", "gas"):
                body = QTransform.fromScale(-1, 1).map(body)
            p.drawPath(body)
            self.text(p, {"gas": "R2", "brake": "L2"}.get(n, n.upper()), 13)
        elif n in self.ARROWS:
            arm = QPainterPath()
            for r in (QRectF(-6.5, -18, 13, 36), QRectF(-18, -6.5, 36, 13)):
                one = QPainterPath()
                one.addRoundedRect(r, 4.5, 4.5)
                arm = arm.united(one)
            p.drawPath(arm)
            p.rotate(self.ARROWS[n])
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(self.INK_))
            p.drawPolygon([QPointF(14.8, 0), QPointF(8, -3.8), QPointF(8, 3.8)])
        elif n in self.STICKS:
            text, turn = self.STICKS[n]
            p.drawEllipse(QRectF(-12, -12, 24, 24))
            self.text(p, text, 11)
            p.setPen(QPen(QColor(self.INK_), 1.4, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin))
            p.setBrush(QColor(self.INK_))
            for a in (0, 90, 180, 270) if turn is None else (turn,):      # нажать: стрелки внутрь
                p.save()
                p.rotate(a)
                p.drawPolygon([QPointF(16, 0), QPointF(19, -2), QPointF(19, 2)] if turn is None else [QPointF(20, 0), QPointF(16.2, -3.6), QPointF(16.2, 3.6)])
                p.restore()
        else:                               # Start — треугольник, Select — брусок
            p.drawRoundedRect(QRectF(-18, -11, 36, 22), 11, 11)
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(self.INK_))
            if n == "start":
                p.drawPolygon([QPointF(-5, -5), QPointF(6, 0), QPointF(-5, 5)])
            else:
                p.drawRoundedRect(QRectF(-7.5, -3, 15, 6), 2, 2)

    def text(self, p, text, size):
        f = self.font()
        f.setPixelSize(size)
        f.setWeight(QFont.Bold)
        p.setFont(f)
        p.setPen(QColor(self.INK_))
        p.drawText(QRectF(-18, -18, 36, 36), Qt.AlignCenter, text)


class KeyCap(Pill):
    """Клавиша, которую можно поменять; пустая — плюсик."""

    def sizeHint(self):
        return QSize(max(self.minimumWidth(), self.fontMetrics().horizontalAdvance(self.text()) + 26), self.height())

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        r = QRectF(self.rect()).adjusted(1.5, 1.5, -1.5, -1.5)
        empty = self.text() == "+"
        p.setPen(QPen(QColor(WHITE if self.hasFocus() and self.focus_ring else OFF), 2.6) if empty or self.hasFocus() and self.focus_ring else Qt.NoPen)
        p.setBrush(mix(CARD, FIELD, self._t) if empty else mix(FIELD, OFF, self._t))
        p.drawRoundedRect(r, 12, 12)
        p.setFont(self.font())
        if empty:
            c = r.center()
            p.setPen(QPen(QColor(MUTED), 2.6, Qt.SolidLine, Qt.RoundCap))
            p.drawLine(c - QPointF(5, 0), c + QPointF(5, 0))
            p.drawLine(c - QPointF(0, 5), c + QPointF(0, 5))
        else:
            p.setPen(QColor(TEXT))
            p.drawText(self.rect(), Qt.AlignCenter, self.text())


class Bar(QWidget):
    """Где сейчас ось: у педалей от края, у руля от середины."""

    def __init__(self, middle=False):
        super().__init__()
        self.middle, self.value = middle, None
        self.setFixedSize(150, 10)

    def show_value(self, v):
        if v != self.value:
            self.value = v
            self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(FIELD))
        p.drawRoundedRect(self.rect(), 5, 5)
        if self.value is not None:
            w, x = self.width(), self.value * self.width()
            p.setBrush(QColor(WHITE))
            p.drawRoundedRect(QRectF(min(x, w / 2) - 5, 0, abs(x - w / 2) + 10, 10) if self.middle else QRectF(0, 0, max(10 if x > 1 else 0, x), 10), 5, 5)


class WheelSheet(Sheet):
    """Руль и педали: что где лежит, живые полоски, назначение и проба отдачи."""
    line = Signal(str)

    def __init__(self, parent, command):
        self.cfg, self.devices, self.catch, self.key = parent.cfg, wheel.Devices(), None, None
        self.caps, self.bars = {}, {}
        form = QWidget()
        box = QVBoxLayout(form)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(12)
        self.note = label(tr("Подключи руль"), None, True)
        self.note.setMinimumHeight(48)
        box.addWidget(self.note)
        grid = QGridLayout()
        grid.setHorizontalSpacing(12)
        grid.setVerticalSpacing(6)
        for i, (name, text) in enumerate(wheel.AXES):
            self.bars[name] = Bar(name == "steer")
            for c, w in enumerate((label(text), self.bars[name], self._cap(name, text))):
                grid.addWidget(w, i, c, 1, 1 if c < 2 else 2, Qt.AlignVCenter | (Qt.AlignRight if c == 2 else Qt.AlignLeft))
        half = len(wheel.BUTTONS) // 2
        for i, (name, text) in enumerate(wheel.BUTTONS):
            cell = QHBoxLayout()
            cell.addWidget(label(text), 1)
            cell.addWidget(self._cap(name, text))
            grid.addLayout(cell, 5 + i % half, 0 if i < half else 2, 1, 2)
        grid.setRowMinimumHeight(4, 12)
        grid.setColumnStretch(1, 1)
        grid.setColumnStretch(3, 1)
        table = QWidget()
        grid.setContentsMargins(0, 0, 14, 0)
        table.setLayout(grid)
        self.scroll = SmoothScroll(table, CARD)
        self.scroll.setFixedHeight(min(table.sizeHint().height(), max(200, parent.height() - 350)))      # маленькое окно: список листается
        box.addWidget(self.scroll)
        self.invert = Switch(tr("Отдача в другую сторону"), self.cfg["wheel_invert"])
        self.invert.toggled.connect(lambda on: self.parent().set_cfg("wheel_invert", on))
        self.b_push = Pill(tr("Толкнуть руль"), self.push, height=42)
        for text, w in ((tr("Проба отдачи: руль должен слегка повернуться влево"), self.b_push), (tr("Отдача в другую сторону"), self.invert)):
            row = QHBoxLayout()
            row.addWidget(label(text, "hint", True), 1)
            row.addWidget(w)
            box.addLayout(row)
        super().__init__(parent, tr("Руль"), "", tr("Готово"), None, tr("Вернуть как было"), form)
        self.findChild(QFrame, "card").setFixedWidth(780)
        for b in self.findChildren(Pill):
            if b.text() == tr("Вернуть как было"):
                b.clicked.disconnect()
                b.clicked.connect(self.reset)
        self.line.connect(self.read)
        self.tick = QTimer(self, interval=30)
        self.tick.timeout.connect(self.step)
        self.tick.start()
        self.proc = subprocess.Popen(**command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, encoding="utf-8", errors="replace")
        threading.Thread(target=self._reader, args=(self.proc,), daemon=True).start()
        self.show_map()

    def _cap(self, name, text):
        cap = self.caps[name] = KeyCap("+", lambda: self.wait_for(name, text), height=36)
        cap.setMinimumWidth(130)
        cap.setAccessibleName(text)
        return cap

    def _reader(self, proc):
        try:
            for line in proc.stdout:
                self.line.emit(line)
        except (RuntimeError, ValueError):          # окно закрыли
            pass

    def read(self, line):
        pushed = self.devices.feed(line)
        if pushed:
            self.note.setText(tr("Руль не принял толчок: ") + pushed[1] if pushed[1] else tr("Толчок отправлен. Если руль пошёл вправо, включи «Отдача в другую сторону»."))
        # Главный — руль; если система не знает руля среди подключённого, показывать нечего: игра его тоже не возьмёт.
        if self.devices.wheel() != self.key and self.key not in self.devices.all or not self.key:
            self.key, self.catch = self.devices.wheel(), None
            self.show_map()

    def map(self):
        d = self.devices.all.get(self.key)
        return {**d["map"], **self.cfg["wheel_maps"].get(self.key, {})} if d else {}

    def show_map(self):
        d, m = self.devices.all.get(self.key), self.map()
        for name, cap in self.caps.items():
            cap.setText(wheel.title(m.get(name)))
            cap.updateGeometry()
            cap.setEnabled(bool(d))
        self.b_push.setEnabled(bool(d))
        lost = [t for n, t in wheel.AXES[1:3] if n not in m]
        self.note.setText(tr("Подключи руль") if not d else d["name"] + (". " + tr("Покажи педали: нажми «+» рядом с ними") if lost else ""))

    def wait_for(self, name, text):
        self.show_map()
        self.catch = wheel.Catch(name, self.key, self.devices, time.monotonic())
        self.caps[name].setText("…")
        self.note.setText(tr("Поверни руль до упора влево, потом до упора вправо") if name == "steer" else
                          tr("{}: нажми педаль до упора и отпусти").format(text) if name in self.bars else tr("{}: нажми кнопку на руле").format(text))

    def step(self):
        m = self.map()
        for name, bar in self.bars.items():
            bar.show_value(self.devices.value(self.key, m.get(name)))
        found = self.catch and self.key and self.catch.step(self.devices, time.monotonic())
        if found:
            maps = {k: dict(v) for k, v in self.cfg["wheel_maps"].items()}
            maps.setdefault(self.key, {})[self.catch.control] = found
            self.catch = None
            self.parent().set_cfg("wheel_maps", maps)
            self.show_map()

    def push(self):
        try:
            self.proc.stdin.write(f"push {self.key} {max(15, min(40, self.cfg['wheel_force']))} {int(self.cfg['wheel_invert'])}\n")
            self.proc.stdin.flush()
        except (OSError, ValueError):
            self.note.setText(tr("Руль не отвечает"))

    def reset(self):
        self.catch = None
        self.parent().set_cfg("wheel_maps", {k: v for k, v in self.cfg["wheel_maps"].items() if k != self.key})
        self.show_map()

    def close_(self):
        self.tick.stop()
        try:
            self.proc.stdin.close()                 # он сам выходит, когда его больше не слушают
            self.proc.wait(1)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()
        super().close_()


class ActionRow(QWidget):
    """Действие и его клавиши. Под курсором подсвечивается на нарисованной клавиатуре."""
    over = Signal(str)

    def __init__(self, name, text, note, caps):
        super().__init__()
        self.name, self.lit = name, False
        box = QHBoxLayout(self)
        box.setContentsMargins(16, 5, 14, 5)
        box.setSpacing(6)
        if name:
            box.addWidget(PadIcon(name), 0, Qt.AlignVCenter)
            box.addSpacing(6)
        texts = QVBoxLayout()
        texts.setSpacing(0)
        head = label(text)
        head.setStyleSheet("font-size: 16px;")
        texts.addWidget(head)
        hint = label(note, "hint")
        hint.setStyleSheet("font-size: 12px;")
        texts.addWidget(hint)
        box.addLayout(texts, 1)
        for c in caps:
            box.addWidget(c, 0, Qt.AlignVCenter)
        self.setMinimumHeight(54)

    def light(self, on):
        if on != self.lit:
            self.lit = on
            self.update()

    def enterEvent(self, e): self.over.emit(self.name); super().enterEvent(e)
    def leaveEvent(self, e): self.over.emit(""); super().leaveEvent(e)

    def paintEvent(self, _):
        if self.lit:
            p = QPainter(self)
            p.setRenderHint(QPainter.Antialiasing)
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(FIELD))
            p.drawRoundedRect(QRectF(self.rect()).adjusted(7, 1, -7, -1), 15, 15)


class Columns(QWidget):
    """Карточки в две колонки, в узком окне в одну."""

    def __init__(self, left, right):
        super().__init__()
        self.box = QHBoxLayout(self)
        self.box.setContentsMargins(0, 0, 0, 0)
        self.box.setSpacing(14)
        for part in (left, right):
            col = QVBoxLayout()
            col.setSpacing(10)
            for w in part:
                col.addWidget(w)
            col.addStretch()
            self.box.addLayout(col, 1)

    def resizeEvent(self, e):
        super().resizeEvent(e)
        self.box.setDirection(QHBoxLayout.LeftToRight if self.width() > 700 else QHBoxLayout.TopToBottom)


class Drag(QWidget):
    """Поле, по которому водят мышью или стрелками: x и y от 0 до 1."""
    moved = Signal(float, float)

    def __init__(self, name, height, pad):
        super().__init__()
        self.pad, self.x_, self.y_ = pad, 0.0, 0.0
        self.setFixedHeight(height)
        self.setAccessibleName(name)
        self.setFocusPolicy(Qt.TabFocus)
        self.setCursor(Qt.PointingHandCursor)

    def area(self): return QRectF(self.rect()).adjusted(self.pad, self.pad, -self.pad, -self.pad)

    def place(self, x, y=0.0):
        self.x_, self.y_ = min(1.0, max(0.0, x)), min(1.0, max(0.0, y))
        self.update()

    def _go(self, x, y):
        self.place(x, y)
        self.moved.emit(self.x_, self.y_)

    def _mouse(self, e):
        r = self.area()
        self._go((e.position().x() - r.x()) / r.width(), (e.position().y() - r.y()) / max(1.0, r.height()))

    def mousePressEvent(self, e):
        if e.button() == Qt.LeftButton:
            self._mouse(e)

    def mouseMoveEvent(self, e):
        if e.buttons() & Qt.LeftButton:
            self._mouse(e)

    def keyPressEvent(self, e):
        step = {Qt.Key_Left: (-1, 0), Qt.Key_Right: (1, 0), Qt.Key_Up: (0, -1), Qt.Key_Down: (0, 1)}.get(e.key())
        if not step:
            return super().keyPressEvent(e)
        self._go(self.x_ + step[0] * 0.02, self.y_ + step[1] * 0.02)

    def knob(self, p, at, color):
        p.setBrush(QColor(color))
        p.setPen(QPen(QColor(0, 0, 0, 90), 5))
        p.drawEllipse(at, 9, 9)
        p.setPen(QPen(QColor(WHITE), 3 if self.hasFocus() else 2.5))
        p.drawEllipse(at, 9, 9)


class Shade(Drag):
    """Насыщенность вправо, темнота вниз."""

    def __init__(self):
        super().__init__(tr("Насыщенность и яркость"), 180, 1)
        self.hue = 0.0

    def paintEvent(self, _):
        r, ratio = self.area(), self.devicePixelRatioF()
        both = QPixmap(self.size() * ratio)          # вместе, а потом под скругление: иначе по краю светлая кайма
        both.setDevicePixelRatio(ratio)
        p = QPainter(both)
        for ends, a, b in (((r.topLeft(), r.topRight()), QColor(WHITE), QColor.fromHsvF(self.hue, 1, 1)),
                           ((r.topLeft(), r.bottomLeft()), QColor(0, 0, 0, 0), QColor(0, 0, 0))):
            g = QLinearGradient(*ends)
            g.setColorAt(0, a)
            g.setColorAt(1, b)
            p.fillRect(self.rect(), g)
        p.end()
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        path = QPainterPath()
        path.addRoundedRect(r, 16, 16)
        p.setPen(Qt.NoPen)
        p.setBrush(QBrush(both))
        p.drawPath(path)
        at = QPointF(min(r.right() - 11, max(r.x() + 11, r.x() + self.x_ * r.width())),
                     min(r.bottom() - 11, max(r.y() + 11, r.y() + self.y_ * r.height())))
        self.knob(p, at, QColor.fromHsvF(self.hue, self.x_, 1 - self.y_))


class Hue(Drag):
    def __init__(self):
        super().__init__(tr("Оттенок"), 24, 5)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        r = self.area()
        g = QLinearGradient(r.topLeft(), r.topRight())
        for i in range(7):
            g.setColorAt(i / 6, QColor.fromHsvF(i % 6 / 6, 1, 1))
        p.setPen(Qt.NoPen)
        p.setBrush(g)
        p.drawRoundedRect(r, r.height() / 2, r.height() / 2)
        x = min(r.right() - 6, max(r.x() + 6, r.x() + self.x_ * r.width()))
        self.knob(p, QPointF(x, r.center().y()), QColor.fromHsvF(self.x_ % 1.0, 1, 1))


class Dot(QAbstractButton):
    """Кружок цвета; выбранный обведён."""

    def __init__(self, color, name):
        super().__init__()
        self.color, self.on = color, False
        self.setAccessibleName(name)
        self.setFixedSize(32, 32)
        self.setFocusPolicy(Qt.TabFocus)
        self.setCursor(Qt.PointingHandCursor)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor("#" + self.color))
        p.drawEllipse(QRectF(5, 5, 22, 22))
        if self.on or self.hasFocus():
            p.setBrush(Qt.NoBrush)
            p.setPen(QPen(QColor(WHITE if self.on else MUTED), 2))
            p.drawEllipse(QRectF(1.5, 1.5, 29, 29))


class HudSample(QWidget):
    """Счётчик теми же точками, что в игре, на тёмном и на светлом."""

    def __init__(self):
        super().__init__()
        self.color = HUD_COLORS[0]
        self.setFixedHeight(64)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        r = QRectF(self.rect())
        g = QLinearGradient(r.topLeft(), r.topRight())
        g.setColorAt(0, QColor("#1b1d20"))
        g.setColorAt(1, QColor("#c9d3dc"))
        p.setPen(Qt.NoPen)
        p.setBrush(g)
        p.drawRoundedRect(r, 16, 16)
        p.setRenderHint(QPainter.Antialiasing, False)
        ink = QColor("#" + self.color)
        edge = QColor(WHITE if max(ink.red(), ink.green(), ink.blue()) < 96 else "#000000")
        text, size = "FPS 60", 3
        for left in (round(r.width() / 4), round(r.width() * 3 / 4)):
            x0, y0 = left - (len(text) * 7 - 2) * size // 2, round(r.height() - 7 * size) // 2
            dots = [(x0 + (i * 7 + x) * size, y0 + y * size) for i, ch in enumerate(text)
                    for y, row in enumerate(HUD_GLYPHS.get(ch, ())) for x in range(5) if row & (16 >> x)]
            for x, y in dots:
                p.fillRect(x - 1, y - 1, size + 2, size + 2, edge)
            for x, y in dots:
                p.fillRect(x, y, size, size, ink)


class NickPlate(QWidget):
    """Плашка игрока, как на странице «Мой MotorStorm» в игре: значок и ник."""

    def __init__(self, nick, color, picture=None):
        super().__init__()
        self.nick, self.color, self.picture = nick, color, picture
        self.setFixedHeight(104)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHints(QPainter.Antialiasing | QPainter.SmoothPixmapTransform)
        r = QRectF(self.rect())
        shape = QPainterPath()
        shape.addRoundedRect(r, 16, 16)
        p.fillPath(shape, QColor(CARD))
        icon = QRectF(24, r.height() / 2 - 32, 64, 64)
        if self.picture and not self.picture.isNull():
            brush = QBrush(self.picture)     # кистью, а не обрезкой: у обрезки края зубчатые
            t = QTransform.fromTranslate(icon.x(), icon.y())
            t.scale(icon.width() / self.picture.width(), icon.height() / self.picture.height())
            brush.setTransform(t)
            p.setPen(Qt.NoPen)
            p.setBrush(brush)
            p.drawRoundedRect(icon, 18, 18)
        else:
            p.setPen(QPen(QColor(OFF), 2))
            p.drawRoundedRect(icon.adjusted(2, 2, -2, -2), 17, 17)
        font = self.font()
        font.setPixelSize(38)
        font.setWeight(QFont.Black)
        font.setStretch(80)
        p.setFont(font)
        p.setPen(QColor("#" + self.color))
        room = r.adjusted(110, 0, -24, 0)
        p.drawText(room, Qt.AlignVCenter | Qt.AlignLeft, p.fontMetrics().elidedText(self.nick or "User", Qt.ElideRight, int(room.width())))


class ColorSheet(Sheet):
    """Выбор цвета: готовые кружки, поле с оттенком и код. sample показывает, что получится."""

    def __init__(self, parent, color, on_color, title=tr("Цвет счётчика"), sample=None):
        box = QWidget()
        col = QVBoxLayout(box)
        col.setContentsMargins(0, 4, 0, 0)
        col.setSpacing(12)
        self.sample, self.shade, self.hue = sample or HudSample(), Shade(), Hue()
        self.dots = [Dot(c, tr("Цвет {}").format(c)) for c in HUD_COLORS]
        row = QHBoxLayout()
        row.setSpacing(0)
        for d in self.dots:
            d.clicked.connect(lambda _=False, c=d.color: self.show_color(c))
            row.addWidget(d, 1, Qt.AlignCenter)
        self.code = QLineEdit()
        self.code.setAccessibleName(tr("Код цвета"))
        self.code.setMaxLength(9)
        self.code.setFixedWidth(130)
        self.code.setAlignment(Qt.AlignCenter)
        last = QHBoxLayout()
        last.addWidget(label(tr("Код цвета")), 1)
        last.addWidget(self.code)
        col.addWidget(self.sample)
        col.addLayout(row)
        col.addWidget(self.shade)
        col.addWidget(self.hue)
        col.addLayout(last)
        super().__init__(parent, title, "", tr("Готово"), lambda: on_color(self.color), tr("Отмена"), box)
        self.shade.moved.connect(lambda *_: self._picked())
        self.hue.moved.connect(lambda *_: self._picked())
        self.code.textEdited.connect(lambda t: clean_color(t) and self.show_color(clean_color(t), typed=True))
        self.code.returnPressed.connect(self._yes)
        self.show_color(color)

    def _picked(self):
        self.shade.hue = self.hue.x_ % 1.0
        c = QColor.fromHsvF(self.shade.hue, self.shade.x_, 1 - self.shade.y_)
        self._set(c.name()[1:].upper())

    def show_color(self, color, typed=False):
        h, s, v, _ = QColor("#" + color).getHsvF()
        if h >= 0:                     # у серого оттенка нет: ползунок остаётся где был
            self.hue.place(h)
            self.shade.hue = h
        self.shade.place(s, 1 - v)
        self._set(color, typed)

    def _set(self, color, typed=False):
        self.color = self.sample.color = color
        if not typed:
            self.code.setText("#" + color)
        for d in self.dots:
            d.on = d.color == color
            d.update()
        self.sample.update()
        self.shade.update()


class Badge(QWidget):
    """Картинка сервера кружком, без картинки — первая буква на его цвете."""

    def __init__(self, server, size=56):
        super().__init__()
        self.setFixedSize(size, size)
        self.letter, self.color = server["name"][:1].upper(), "#" + server["color"]
        self.picture = QImage(server_art(server["id"]))

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHints(QPainter.Antialiasing | QPainter.SmoothPixmapTransform)
        if self.picture.isNull():
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(self.color))
            p.drawEllipse(self.rect())
            f = self.font()
            f.setPixelSize(self.height() // 2 - 2)
            f.setWeight(QFont.Bold)
            p.setFont(f)
            p.setPen(QColor(INK))
            p.drawText(self.rect(), Qt.AlignCenter, self.letter)
            return
        path = QPainterPath()
        path.addEllipse(QRectF(self.rect()))
        p.setClipPath(path)
        p.drawImage(QRectF(self.rect()), self.picture)


class ServerSheet(Sheet):
    """Свой сервер: название, адрес DNS, ссылка и картинка."""

    def __init__(self, parent, server, on_save, on_drop=None):
        self.on_save, self.picture = on_save, None
        form = QWidget()
        box = QVBoxLayout(form)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(6)
        self.fields = {}
        for key, text, hint, most in (("name", tr("Название"), tr("Мой сервер"), 40), ("dns", tr("Адрес DNS"), "1.2.3.4", 21), ("link", tr("Ссылка на Discord, можно пропустить"), "discord.gg/…", 200)):
            f = self.fields[key] = QLineEdit(server.get(key, ""))
            f.setPlaceholderText(hint)
            f.setMaxLength(most)
            f.setAccessibleName(text)
            f.returnPressed.connect(self._yes)
            box.addWidget(label(text, "hint"))
            box.addWidget(f)
            box.addSpacing(6)
        line = QHBoxLayout()
        self.b_art = Pill(tr("Выбрать картинку"), self.ask_art, height=42)
        line.addWidget(self.b_art)
        line.addStretch()
        if on_drop:
            line.addWidget(Pill(tr("Удалить"), lambda: (self.close_(), on_drop()), height=42))
        box.addLayout(line)
        self.trouble = label("", "hint", True)
        box.addWidget(self.trouble)
        super().__init__(parent, tr("Изменить сервер") if server else tr("Свой сервер"), "", tr("Сохранить"), None, tr("Отмена"), form)
        self.fields["name"].setFocus()

    def ask_art(self):
        path, _ = QFileDialog.getOpenFileName(self, tr("Картинка сервера"), "", tr("Картинки (*.png *.jpg *.jpeg *.webp *.bmp *.gif)"))
        if path:
            self.set_art(path)

    def set_art(self, path):
        self.picture = square(path)
        self.b_art.setText(tr("Картинка выбрана") if self.picture else tr("Выбрать картинку"))
        self.b_art.updateGeometry()
        self.trouble.setText("" if self.picture else tr("Эту картинку открыть не удалось. Подойдёт обычный PNG или JPG."))

    def _yes(self):
        text = {k: f.text().strip() for k, f in self.fields.items()}
        dns, link = clean_dns(text["dns"]), clean_link(text["link"])
        wrong = ("name", tr("Нужно название")) if not text["name"] else ("dns", tr("Адрес DNS выглядит так: 67.222.156.250")) if not dns else (
            "link", tr("Ссылка должна начинаться с https:// или discord.gg/")) if text["link"] and not link else None
        if wrong:
            self.trouble.setText(wrong[1])
            return self.fields[wrong[0]].setFocus()
        self.close_()
        self.on_save({"name": text["name"], "dns": dns, "link": link}, self.picture)


class RpcnSheet(Sheet):
    """Вход в RPCN или новый аккаунт. Проверка идёт в стороне: сервер может отвечать долго."""
    done = Signal(object, str)

    def __init__(self, parent, account, new, on_save):
        self.account, self.new, self.on_save, self.busy = account or {}, new, on_save, False
        form = QWidget()
        box = QVBoxLayout(form)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(6)
        self.fields = {}
        known = bool(self.account) and not new
        rows = [("npid", tr("Имя"), tr("от 3 до 16 латинских букв и цифр"), 16), ("password", tr("Пароль"), tr("прежний") if known else "", 200)]
        rows += [("again", tr("Пароль ещё раз"), "", 200), ("mail", tr("Почта"), tr("на неё придёт код"), 200)] if new else [("token", tr("Код из письма"), tr("16 букв и цифр"), 16)]
        for key, text, hint, most in rows + [("host", tr("Сервер RPCN"), rpcn.HOST, 200)]:
            f = self.fields[key] = QLineEdit(self.account.get(key, "") if key in ("npid", "token") and not new else self.account.get(key, rpcn.HOST) if key == "host" else "")
            if key in ("password", "again"):
                f.setEchoMode(QLineEdit.Password)
            f.setPlaceholderText(hint)
            f.setMaxLength(most)
            f.setAccessibleName(text)
            f.returnPressed.connect(self._yes)
            box.addWidget(label(text, "hint"))
            box.addWidget(f)
            box.addSpacing(4)
        self.trouble = label("", "hint", True)
        box.addWidget(self.trouble)
        super().__init__(parent, tr("Новый аккаунт RPCN") if new else tr("Вход в RPCN"), tr("Не бери пароль, который стоит у тебя где-то ещё.") if new else "",
                         tr("Создать") if new else tr("Войти"), None, tr("Отмена"), form)
        self.done.connect(self._done)
        self.fields["npid"].setFocus()

    def _yes(self):
        if self.busy:
            return
        t = {k: f.text() if k in ("password", "again") else f.text().strip() for k, f in self.fields.items()}
        old = self.account.get("password") if not self.new else None
        wrong = ("npid", tr("Имя: от 3 до 16 латинских букв, цифр, «-» или «_», первой идёт буква")) if not rpcn.good_name(t["npid"]) else (
            "password", tr("Нужен пароль")) if not t["password"] and not old else (
            "again", tr("Пароли не совпали")) if self.new and t["again"] != t["password"] else (
            "mail", tr("Почта выглядит так: name@example.com")) if self.new and not rpcn.good_mail(t["mail"]) else (
            "token", tr("Код из письма: 16 больших латинских букв и цифр")) if t.get("token") and not rpcn.good_token(t["token"].upper()) else (
            "host", tr("Адрес сервера выглядит так: ") + rpcn.HOST) if not rpcn.split_host(t["host"] or rpcn.HOST) else None
        if wrong:
            self.trouble.setText(wrong[1])
            return self.fields[wrong[0]].setFocus()
        self.busy = True
        self.trouble.setText(tr("Спрашиваю сервер…"))
        new, password, mail = self.new, t["password"], t.get("mail")
        account = {"host": t["host"] or rpcn.HOST, "npid": t["npid"], "token": t.get("token", "").upper(), "password": old}

        def work():
            trouble = ""
            try:
                if password:
                    account["password"] = rpcn.derive(password)
                rpcn.create(account, mail) if new else rpcn.check(account)
            except (rpcn.RpcnError, OSError, ValueError) as e:
                trouble = str(e) or type(e).__name__
            try:
                self.done.emit(account, trouble)
            except RuntimeError:                # окно закрыли
                pass
        self.thread_ = threading.Thread(target=work, daemon=True)
        self.thread_.start()

    def _done(self, account, trouble):
        self.busy = False
        if trouble:
            return self.trouble.setText(trouble)
        self.close_()
        self.on_save(account, self.new)


class ColorButton(Pill):
    """Кружок с текущим цветом и его кодом."""

    def show_color(self, color):
        self.color = color
        self.setText("       #" + color)
        self.updateGeometry()
        self.update()

    def paintEvent(self, e):
        super().paintEvent(e)
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        c = QColor("#" + self.color)
        c.setAlphaF(1.0 if self.isEnabled() else 0.35)
        p.setBrush(c)
        p.drawEllipse(QRectF(14, self.height() / 2 - 9, 18, 18))


# ---------------------------------------------------------------------- окно
# ---------------------------------------------------------------------- страница Dev
def number(v, digits=0):
    return "–" if v is None else decimal(f"{v:.{digits}f}")


class Tile(QFrame):
    """Показатель: цветная метка, число и линия за последнюю минуту."""

    def __init__(self, name, color, top):
        super().__init__()
        self.setObjectName("card")
        self.color, self.top, self.values = color, top, []
        self.setFixedHeight(150)
        self.setMinimumWidth(150)
        box = QVBoxLayout(self)
        box.setContentsMargins(20, 14, 16, 14)
        box.setSpacing(0)
        box.addWidget(label(name, "hint"))
        self.value = label("–", "big")
        box.addWidget(self.value)
        box.addStretch()
        self.setAccessibleName(name)

    def show_values(self, text, values):
        self.value.setText(text)
        self.values = values[-60:]
        self.update()

    def paintEvent(self, e):
        super().paintEvent(e)
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(self.color))
        p.drawEllipse(QRectF(self.width() - 34, 54, 12, 12))
        area = QRectF(20, 100, self.width() - 40, 32)
        p.setBrush(QColor(LINE))
        p.drawRoundedRect(QRectF(area.left(), area.bottom(), area.width(), 1), .5, .5)
        if len(self.values) < 2:
            return
        top = max(self.top, max(self.values))
        step = area.width() / 59
        line = QPainterPath()
        for i, v in enumerate(self.values):
            at = QPointF(area.right() - step * (len(self.values) - 1 - i), area.bottom() - 1 - area.height() * v / top)
            line.lineTo(at) if i else line.moveTo(at)
        p.setBrush(Qt.NoBrush)
        p.setPen(QPen(QColor(self.color), 2, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin))
        p.drawPath(line)


class Steps(QWidget):
    """Серия заездов: пройденные — белые, текущий — цветной, остальные ждут."""

    def __init__(self):
        super().__init__()
        self.states = []
        self.setFixedHeight(8)

    def show_states(self, states):
        self.states = states
        self.setVisible(bool(states))
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        n = len(self.states)
        for i, state in enumerate(self.states):
            w = (self.width() - 6 * (n - 1)) / n
            p.setBrush(QColor({"done": WHITE, "live": BLUE}.get(state, OFF)))
            p.drawRoundedRect(QRectF(i * (w + 6), 0, w, 8), 4, 4)


class FpsChart(QWidget):
    """fps игры по секундам от газа: выбранный заезд, второй для сравнения и остальные заезды серии фоном."""
    LEFT, RIGHT, TOP, BOTTOM = 48, 20, 14, 34

    def __init__(self):
        super().__init__()
        self.main = self.other = None
        self.back, self.at = [], None
        self.setMinimumHeight(330)
        self.setMouseTracking(True)
        self.setFocusPolicy(Qt.StrongFocus)
        self.setAccessibleName(tr("График fps по секундам"))

    def show_runs(self, main, other, back):
        self.main, self.other, self.back = main, other, back
        self.update()

    def area(self):
        return QRectF(self.rect()).adjusted(self.LEFT, self.TOP, -self.RIGHT, -self.BOTTOM)

    def scale(self):
        shown = [r["fps"] for r in [self.main, self.other] + self.back if r]
        return max(20, max((len(f) - 1 for f in shown), default=0)), max(60, max((max(f, default=0) for f in shown), default=0))

    def _seek(self, at):
        last, _ = self.scale()
        at = None if at is None else max(0, min(last, at))
        if at != self.at:
            self.at = at
            self.update()

    def mouseMoveEvent(self, e):
        a = self.area()
        self._seek(round((e.position().x() - a.left()) / a.width() * self.scale()[0]) if a.width() > 0 else None)

    def leaveEvent(self, e):
        self._seek(None)
        super().leaveEvent(e)

    def keyPressEvent(self, e):
        if e.key() in (Qt.Key_Left, Qt.Key_Right):
            self._seek(0 if self.at is None else self.at + (1 if e.key() == Qt.Key_Right else -1))
        elif e.key() == Qt.Key_Escape and self.at is not None:
            self._seek(None)
        else:
            super().keyPressEvent(e)

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        a, (last, top) = self.area(), self.scale()
        small = QApplication.font("QLabel")
        small.setPixelSize(14)
        p.setFont(small)
        X = lambda s: a.left() + a.width() * s / last
        Y = lambda v: a.bottom() - a.height() * v / top

        lo, hi = runs.FALL
        band = QRectF(X(lo), a.top(), X(hi) - X(lo), a.height())
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(FIELD))
        p.drawRoundedRect(band, 10, 10)
        p.setPen(QColor(MUTED))
        p.drawText(band.adjusted(0, 0, 0, -8), Qt.AlignHCenter | Qt.AlignBottom, tr("Обвал"))
        for v in range(0, int(top) + 1, 20):
            p.setPen(QPen(QColor(MUTED if v == 60 else LINE), 1, Qt.DashLine if v == 60 else Qt.SolidLine))
            p.drawLine(QPointF(a.left(), Y(v)), QPointF(a.right(), Y(v)))
            p.setPen(QColor(MUTED))
            p.drawText(QRectF(0, Y(v) - 9, self.LEFT - 10, 18), Qt.AlignRight | Qt.AlignVCenter, str(v))
        for s in range(0, last + 1, 5):
            p.drawText(QRectF(X(s) - 30, a.bottom() + 8, 60, 18), Qt.AlignCenter, tr("{} с").format(s) if s else tr("газ"))

        def draw(run, color, width):
            line = QPainterPath()
            for s, v in enumerate(run["fps"]):
                line.lineTo(X(s), Y(v)) if s else line.moveTo(X(s), Y(v))
            p.setBrush(Qt.NoBrush)
            p.setPen(QPen(QColor(color), width, Qt.SolidLine, Qt.RoundCap, Qt.RoundJoin))
            p.drawPath(line)

        def dot(s, v, color):
            p.setPen(QPen(QColor(CARD), 2))
            p.setBrush(QColor(color))
            p.drawEllipse(QPointF(X(s), Y(v)), 5, 5)

        for r in self.back:
            draw(r, "#4a4a4a", 1)
        named = [(r, c) for r, c in ((self.other, PINK), (self.main, BLUE)) if r and r["fps"]]
        for r, c in named:
            draw(r, c, 2)
            if r["live"]:
                dot(len(r["fps"]) - 1, r["fps"][-1], c)
        if not named:
            p.setPen(QColor(MUTED))
            p.drawText(a, Qt.AlignCenter, tr("График начнётся, когда машина поедет"))
        if self.at is None or not named:
            return
        p.setPen(QPen(QColor(MUTED), 1))
        p.drawLine(QPointF(X(self.at), a.top()), QPointF(X(self.at), a.bottom()))
        rows = [(r["label"], r["fps"][self.at], c) for r, c in reversed(named) if self.at < len(r["fps"])]
        for _, v, c in rows:
            dot(self.at, v, c)
        fm = p.fontMetrics()
        rows = [(fm.elidedText(n, Qt.ElideRight, 210), v, c) for n, v, c in rows]
        w = max([fm.horizontalAdvance(n) for n, _, _ in rows] + [50]) + 78
        box = QRectF(0, a.top() + 8, w, 30 + 20 * len(rows))
        box.moveLeft(X(self.at) + 12 if X(self.at) + 12 + w < a.right() else X(self.at) - 12 - w)
        p.setPen(QPen(QColor(OFF), 1))
        p.setBrush(QColor(FIELD))
        p.drawRoundedRect(box, 12, 12)
        p.setPen(QColor(MUTED))
        p.drawText(QRectF(box.left() + 12, box.top() + 6, w - 24, 18), Qt.AlignLeft | Qt.AlignVCenter, tr("{}-я секунда").format(self.at))
        for i, (name, v, c) in enumerate(rows):
            y = box.top() + 26 + 20 * i
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(c))
            p.drawEllipse(QRectF(box.left() + 12, y + 5, 8, 8))
            p.setPen(QColor(TEXT))
            p.drawText(QRectF(box.left() + 28, y, w - 40, 18), Qt.AlignLeft | Qt.AlignVCenter, name)
            p.drawText(QRectF(box.left() + 28, y, w - 40, 18), Qt.AlignRight | Qt.AlignVCenter, str(v))


class Legend(QWidget):
    """Подписи линий графика: цветная точка и имя заезда."""

    def __init__(self):
        super().__init__()
        self.items = []
        self.setFixedHeight(24)

    def show_items(self, items):
        self.items = items
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        small = QApplication.font("QLabel")
        small.setPixelSize(14)
        p.setFont(small)
        fm, x, room = p.fontMetrics(), 0, self.width() / max(1, len(self.items)) - 34
        for color, name in self.items:
            name = fm.elidedText(name, Qt.ElideRight, int(room))
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(color))
            p.drawEllipse(QRectF(x, 7, 9, 9))
            p.setPen(QColor(TEXT))
            p.drawText(QPointF(x + 16, 17), name)
            x += 16 + fm.horizontalAdvance(name) + 20


class RunRow(QAbstractButton):
    """Строка итогов: имя, fps на езде и при обвале с полосками. Щелчок ставит заезд на график для сравнения."""

    def __init__(self, on_pick):
        super().__init__()
        self.run, self.mark = None, None
        self.setFixedHeight(54)
        self.setCursor(Qt.PointingHandCursor)
        self.setFocusPolicy(Qt.StrongFocus)
        self.clicked.connect(lambda: on_pick(self.run["name"]))

    def show_run(self, run, mark):
        state = run, mark
        if state != (self.run, self.mark):
            self.run, self.mark = state
            self.setAccessibleName(tr("{}: езда {}, обвал {}, статтеры {}").format(run['label'], number(run['drive'], 1), number(run['fall'], 1), number(run['stutters'])))
            self.update()

    @staticmethod
    def columns(width):
        """Левые края: имя, езда, обвал, статтеры."""
        w = max(110, min(190, (width - 290) / 2))
        return 44, width - 2 * w - 74, width - w - 74, width - 74, w - 24

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        r, h = self.run, self.height()
        p.setFont(QApplication.font("QLabel"))
        if self.underMouse() or self.hasFocus():
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(FIELD))
            p.drawRoundedRect(QRectF(self.rect()).adjusted(8, 2, -8, -2), 14, 14)
        x0, x1, x2, x3, w = self.columns(self.width())
        if self.mark:
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(self.mark))
            p.drawEllipse(QRectF(22, h / 2 - 5, 10, 10))
        p.setPen(QColor(TEXT if r["drive"] is not None or r["live"] else MUTED))
        p.drawText(QRectF(x0, 0, x1 - x0 - 12, h), Qt.AlignVCenter,
                   p.fontMetrics().elidedText(r["label"], Qt.ElideRight, int(x1 - x0 - 12)))
        for x, v, color in ((x1, r["drive"], AQUA), (x2, r["fall"], ORANGE)):
            p.setPen(QColor(TEXT if v is not None else MUTED))
            p.drawText(QRectF(x, 0, 40, h), Qt.AlignVCenter, number(v, 1))
            bar = QRectF(x + 44, h / 2 - 3, w - 44, 6)
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(LINE))
            p.drawRoundedRect(bar, 3, 3)
            if v:
                p.setBrush(QColor(color))
                p.drawRoundedRect(QRectF(bar.left(), bar.top(), max(6, bar.width() * min(1, v / 60)), 6), 3, 3)
        p.setPen(QColor(TEXT if r["stutters"] is not None else MUTED))
        p.drawText(QRectF(x3, 0, 50, h), Qt.AlignVCenter | Qt.AlignRight, number(r["stutters"]))


class RunHead(QWidget):
    def __init__(self):
        super().__init__()
        self.setFixedHeight(40)

    def paintEvent(self, _):
        p = QPainter(self)
        small = QApplication.font("QLabel")
        small.setPixelSize(14)
        p.setFont(small)
        p.setPen(QColor(MUTED))
        x0, x1, x2, x3, _ = RunRow.columns(self.width())
        for x, text in ((x0, tr("Заезд")), (x1, tr("Езда, fps")), (x2, tr("Обвал, fps"))):
            p.drawText(QRectF(x, 0, 200, self.height()), Qt.AlignVCenter, text)
        p.drawText(QRectF(x3 - 40, 0, 90, self.height()), Qt.AlignVCenter | Qt.AlignRight, tr("Статтеры"))


class Launcher(QWidget):
    PAGES = (tr("Игра"), tr("Профиль"), tr("Настройки"), tr("Моды"), tr("Установка"), tr("Серверы"), tr("Сейвы"), tr("Журнал")) + (("Dev",) if os.path.exists(os.path.join(ROOT, "tools", "dev", "lab.sh")) else ())   # test drives: only beside their scripts
    gpus_found = Signal(list)
    mods_read = Signal(object)
    prepared = Signal(object)
    hd_step = Signal(int)
    job_step = Signal(str, float)
    job_end = Signal(str)

    def __init__(self):
        super().__init__()
        self.setWindowTitle(f"MotorStorm Apocalypse · Beta {host.VERSION}")
        self.resize(1200, 820)
        self.setMinimumSize(960, 680)
        self.cfg = load_cfg()
        self.cfg["keys"] = clean_keys(self.cfg)
        self.cfg["mods"] = clean_mods(self.cfg["mods"])
        self.cfg["servers"] = clean_servers(self.cfg["servers"])
        if self.cfg["server"] not in [s["id"] for s in self.cfg["servers"]]:
            self.cfg["server"] = MWO["id"]
        if self.cfg["fps_limit"] not in dict(FPS_LIMITS):
            self.cfg["fps_limit"] = "60"
        if self.cfg["resolution"] not in dict(RESOLUTIONS):
            self.cfg["resolution"] = DEFAULTS["resolution"]
        for key, known in (("aspect", ASPECTS), ("smooth", SMOOTH), ("far", FAR)):
            if self.cfg[key] not in [v for v, _ in known]:
                self.cfg[key] = DEFAULTS[key]
        if self.cfg["wheel_force"] not in wheel.FORCES:
            self.cfg["wheel_force"] = DEFAULTS["wheel_force"]
        self.cfg["wheel_maps"] = wheel.clean(self.cfg["wheel_maps"])
        if self.cfg["game_lang"] not in dict(GAME_LANGS):
            self.cfg["game_lang"] = SYSTEM
        if self.cfg["scheme"] not in dict(SCHEMES):
            self.cfg["scheme"] = DEFAULTS["scheme"]
        for key in ("fps_color", "nick_color"):
            self.cfg[key] = clean_color(self.cfg[key]) or DEFAULTS[key]
        if not re.fullmatch(NICK, str(self.cfg["nick"])):
            self.cfg["nick"] = ""
        self.proc = self.kind = self.sheet = None
        self.stopped = self.quit_after = self.preparing = False
        self.job = None                     # установка: (что ставится, просьба остановиться)
        self.go_on = False                  # после этого шага сразу следующий
        self.again = False                  # закрыться и сразу открыться (сменили язык)
        self.hd_percent = None              # сколько картинок меню уже увеличено
        self.game_rc = None
        self.message = ""
        self.q = queue.Queue()
        self.timer = QTimer(self, interval=50)
        self.timer.timeout.connect(self._drain)
        self._build_ui()
        self.refresh_status()
        self.b_main.setFocus()
        self.gpus_found.connect(self._set_gpus)
        self.mods_read.connect(self.fill_mods)
        self.prepared.connect(self._prepared)
        self.hd_step.connect(self._hd_step)
        self.job_step.connect(self._job_step)
        self.job_end.connect(self._job_end)
        threading.Thread(target=self._find_gpus, daemon=True).start()

    def _build_ui(self):
        outer = QVBoxLayout(self)
        outer.setContentsMargins(0, 0, 0, 0)
        self.body = QWidget()
        outer.addWidget(self.body)
        shell = QHBoxLayout(self.body)
        shell.setContentsMargins(20, 24, 24, 24)
        shell.setSpacing(24)
        side = QWidget()
        side.setFixedWidth(252)
        left = QVBoxLayout(side)
        left.setContentsMargins(0, 0, 0, 0)
        left.setSpacing(0)
        self.nav = Segmented(self.PAGES, side=True)
        left.addWidget(self.nav)
        left.addStretch()
        # Играть можно с любой страницы.
        self.title = label("", "title", True)
        self.sub = label("", "hint", True)
        self.progress = Progress()
        self.progress.hide()
        self.b_main = Pill(tr("Играть"), self.do_main, primary=True, height=68)
        for w, gap in ((self.title, 6), (self.sub, 18), (self.progress, 16)):
            w.setContentsMargins(8, 0, 4, 0)
            left.addWidget(w)
            left.addSpacing(gap)
        left.addWidget(self.b_main)
        shell.addWidget(side)
        self.pages = QStackedWidget()
        self.switches = {}
        for page in (self._home(), self._profile(), self._settings(), self._mods(), self._install(), self._servers(), self._saves(), self._log(), *([self._dev()] if "Dev" in self.PAGES else [])):
            self.pages.addWidget(page)
        shell.addWidget(self.pages, 1)
        self.nav.changed.connect(self._show_page)

    def _show_page(self, i):
        if self.PAGES[i] == tr("Сейвы"):
            self.fill_saves()
        if self.PAGES[i] == tr("Моды"):
            self.read_mods()
        if self.PAGES[i] == tr("Установка"):
            self.fill_install()
            self.fill_dlc()
        if self.PAGES[i] == tr("Серверы"):
            self.fill_servers()
        if self.PAGES[i] == "Dev":
            if self.dev_names is None:  # первое чтение журналов долгое: после перехода, а не вместо него
                self.dev_title.setText(tr("Читаю заезды"))
                QTimer.singleShot(280, self, lambda: self.dev_timer.isActive() and self.fill_dev())
            else:
                self.fill_dev()
            self.dev_timer.start()
        elif "Dev" in self.PAGES:
            self.dev_timer.stop()       # закрытая страница ничего не читает
        flip(self.pages, i)

    def _home(self):
        return Art(ART)

    def _profile(self):
        page = QWidget()
        box = QVBoxLayout(page)
        box.setContentsMargins(0, 0, 14, 0)
        box.setSpacing(10)
        self.plate = NickPlate(self.cfg["nick"], self.cfg["nick_color"], QPixmap(AVATAR))
        self.nick = QLineEdit(self.cfg["nick"])
        self.nick.setPlaceholderText("User")
        self.nick.setMaxLength(16)
        self.nick.setFixedWidth(250)
        self.nick.setAccessibleName(tr("Ник"))
        self.nick.setValidator(QRegularExpressionValidator(QRegularExpression("([A-Za-z][A-Za-z0-9_-]*)?"), self))
        self.nick.textChanged.connect(self.set_nick)
        self.b_nick_color = ColorButton("", self.ask_nick_color, height=42)
        self.b_nick_color.setAccessibleName(tr("Цвет ника"))
        self.b_nick_color.show_color(self.cfg["nick_color"])
        self.b_avatar = Pill(tr("Выбрать"), self.ask_avatar, height=42)
        self.b_avatar.setAccessibleName(tr("Выбрать аватарку"))
        self.b_no_avatar = Pill(tr("Убрать"), self.drop_avatar, height=42)
        self.b_no_avatar.setAccessibleName(tr("Убрать аватарку"))
        self.b_no_avatar.setVisible(os.path.exists(AVATAR))
        box.addWidget(label(tr("Так ты выглядишь в игре"), "head"))
        box.addWidget(self.plate)
        box.addSpacing(12)
        box.addWidget(card([
            Row(tr("Ник"), self.nick, tr("От 3 до 16 знаков: латинские буквы, цифры, - и _. Начинается с буквы")),
            Row(tr("Цвет ника"), self.b_nick_color),
            Row(tr("Аватарка"), controls=[self.b_no_avatar, self.b_avatar], hint=tr("Становится ещё одним значком игрока"))]))
        box.addSpacing(12)
        box.addWidget(label(tr("Как включить аватарку"), "head"))
        box.addWidget(card([Row(tr("В игре: Мой MotorStorm → Значок игрока"), hint=tr("Твоя картинка в первом ряду. Выбрать её нужно один раз")),
                            Row(tr("Пока профиль видно только тебе"), hint=tr("Показать его другим получится только с онлайном, а его в порте ещё нет"))]))
        box.addStretch()
        return SmoothScroll(page)

    def set_nick(self, text):
        ok = not text or re.fullmatch(NICK, text)
        self.plate.nick = text
        self.plate.update()
        self.set_cfg("nick", text if ok else "")

    def ask_nick_color(self):
        if self.sheet:
            self.sheet.close_()
        sample = NickPlate(self.nick.text(), self.cfg["nick_color"], self.plate.picture)
        self.sheet = ColorSheet(self, self.cfg["nick_color"], self.set_nick_color, tr("Цвет ника"), sample)

    def set_nick_color(self, color):
        self.b_nick_color.show_color(color)
        self.plate.color = color
        self.plate.update()
        self.set_cfg("nick_color", color)

    def ask_avatar(self):
        path, _ = QFileDialog.getOpenFileName(self, tr("Аватарка"), "", tr("Картинки (*.png *.jpg *.jpeg *.webp *.bmp *.gif)"))
        if path:
            self.set_avatar(path)

    def set_avatar(self, path):
        """Середина картинки квадратом 128×128: такого размера большие значки в игре."""
        image = square(path)
        try:
            os.makedirs(os.path.dirname(AVATAR), exist_ok=True)
            if not image or not image.save(AVATAR + ".tmp", "PNG"):
                raise OSError
            os.replace(AVATAR + ".tmp", AVATAR)
        except OSError:
            self.tell(tr("Не получилось"), tr("Эту картинку открыть не удалось. Подойдёт обычный PNG или JPG."))
            return
        self._show_avatar()

    def drop_avatar(self):
        try:
            os.remove(AVATAR)
        except OSError:
            pass
        self._show_avatar()

    def _show_avatar(self):
        self.plate.picture = QPixmap(AVATAR)
        self.plate.update()
        self.b_no_avatar.setVisible(os.path.exists(AVATAR))

    @staticmethod
    def _built(path, stamp):
        """Собран ли файл именно из этого."""
        try:
            with open(path + ".json", encoding="utf-8") as f:
                return json.load(f) == stamp and os.path.exists(path)
        except (OSError, ValueError):
            return False

    @staticmethod
    def _remember(path, stamp):
        with open(path + ".json", "w", encoding="utf-8") as f:
            json.dump(stamp, f)

    def chosen_mods(self):
        """Включённые моды для сборщика: главный последним."""
        return [(os.path.join(mods.FOLDER, m["name"]), m["variant"]) for m in reversed(self.cfg["mods"])
                if m["on"] and os.path.exists(os.path.join(mods.FOLDER, m["name"]))]

    def mods_stamp(self):
        return [[p, v, *mods.stamp(p)] for p, v in self.chosen_mods()] + [mods.stamp(p) for p in (mods.BASE, mods.__file__) if os.path.exists(p)]

    def mods_file(self):
        """Включённые моды одним файлом или None. Собирается заново, только если что-то поменялось."""
        if not self.chosen_mods():
            return None
        stamp = self.mods_stamp()
        if not self._built(MODS_BUILD, stamp):
            os.makedirs(os.path.dirname(MODS_BUILD), exist_ok=True)
            mods.build(MODS_BUILD, self.chosen_mods())
            self._remember(MODS_BUILD, stamp)
        return MODS_BUILD

    def hd_stamp(self):
        return [mods.stamp(p) for p in (mods.BASE, mods.DISC, hd_ui.__file__, hd_ui.SOURCE) if os.path.exists(p)] + [hd_ui.net_ready()]

    def hd_missing(self):
        return self.cfg["sharp_ui"] and not self._built(HD_BUILD, self.hd_stamp())

    def profile_env(self, base=None):
        """Профиль для игры. Ложится поверх модов (base) и обновления 01.06, собирается заново, только если что-то поменялось."""
        env = []
        if self.cfg["nick"]:
            # Ник меняет и номер приставки, а к номеру бывают привязаны сейвы: оставляем прежний.
            env += [f"PS3_NP_ONLINE_ID={self.cfg['nick']}", "PS3_OPEN_PSID=" + "0" * 32]
        color = self.cfg["nick_color"] if self.cfg["nick_color"] != NO_COLOR else None
        picture = QImage(AVATAR)
        if not color and picture.isNull() and not self.cfg["far"]:
            return env + ([f"PS3_FILE_SWAP={update_file()}={base}"] if base else [])
        stamp = [color, self.cfg["far"]]
        for path in (AVATAR, mods.BASE, mods.__file__, profile_mod.__file__) + ((base,) if base else ()):
            stamp.append([os.stat(path).st_mtime_ns, os.stat(path).st_size] if os.path.exists(path) else None)
        if not self._built(PROFILE_MOD, stamp):
            what = {"colour": color, **({"far": self.cfg["far"]} if self.cfg["far"] else {}), **({"base": base} if base else {})}
            if not picture.isNull():
                for name, size in (("small", 32), ("large", 128)):
                    p = picture.scaled(size, size, Qt.IgnoreAspectRatio, Qt.SmoothTransformation).convertToFormat(QImage.Format_RGBA8888)
                    what[name] = bytes(p.constBits())
            os.makedirs(os.path.dirname(PROFILE_MOD), exist_ok=True)
            profile_mod.build(PROFILE_MOD, **what)
            self._remember(PROFILE_MOD, stamp)
        return env + [f"PS3_FILE_SWAP={update_file()}={PROFILE_MOD}"]

    def _switches(self, section):
        rows = []
        for key, sec, text, hint, *_ in TOGGLES:
            if sec == section:
                s = Switch(text, bool(self.cfg[key]))
                s.toggled.connect(lambda on, key=key: self.set_cfg(key, on))
                self.switches[key] = s
                rows.append(Row(text, s, hint))
        return rows

    def _settings(self):
        page = QWidget()
        outer = QVBoxLayout(page)
        outer.setContentsMargins(0, 0, 0, 0)
        outer.setSpacing(18)
        self.tabs = Segmented((tr("Картинка и запуск"), tr("Управление"), tr("Дополнительно")))
        outer.addWidget(self.tabs, 0, Qt.AlignLeft)
        stack = QStackedWidget()
        outer.addWidget(stack, 1)
        self.tabs.changed.connect(lambda i: flip(stack, i))
        boxes = []
        for _ in range(3):
            tab = QWidget()
            box = QVBoxLayout(tab)
            box.setContentsMargins(0, 0, 14, 0)
            box.setSpacing(10)
            boxes.append(box)
            stack.addWidget(SmoothScroll(tab))
        box = boxes[0]

        def section(name, *cards):
            if name:
                box.addWidget(label(name, "head"))
            for c in cards:
                box.addWidget(c)
            box.addSpacing(14)

        self.fps = Segmented([t for _, t in FPS_LIMITS], [v for v, _ in FPS_LIMITS].index(self.cfg["fps_limit"]), inner=True)
        self.fps.changed.connect(lambda i: self.set_cfg("fps_limit", FPS_LIMITS[i][0]))
        self.gpu = Dropdown(tr("Видеокарта"), self.cfg["gpu"], gpu_name)
        self.gpu.changed.connect(lambda v: self.set_cfg("gpu", v))
        self.res = Segmented([t for _, t in RESOLUTIONS], [v for v, _ in RESOLUTIONS].index(self.cfg["resolution"]), inner=True)
        self.res.changed.connect(lambda i: self.set_cfg("resolution", RESOLUTIONS[i][0]))
        def choice(key, known):
            s = Segmented([t for _, t in known], [v for v, _ in known].index(self.cfg[key]), inner=True)
            s.changed.connect(lambda i: self.set_cfg(key, known[i][0]))
            return s
        self.aspect, self.smooth, self.far = choice("aspect", ASPECTS), choice("smooth", SMOOTH), choice("far", FAR)
        self.b_color = ColorButton("", self.ask_color, height=42)
        self.b_color.setAccessibleName(tr("Цвет счётчика fps"))
        self.b_color.show_color(self.cfg["fps_color"])
        self.b_color.setEnabled(self.cfg["fps_hud"])
        langs = tongue.languages()
        self.lang = Segmented([t for _, t in langs], [c for c, _ in langs].index(tongue.CODE), inner=True)
        self.lang.changed.connect(lambda i: self.set_lang(langs[i][0]))
        self.game_lang = Dropdown(tr("Язык игры"), self.cfg["game_lang"], lambda v: dict(GAME_LANGS)[v])
        self.game_lang.options = [v for v, _ in GAME_LANGS]
        self.game_lang.changed.connect(lambda v: self.set_cfg("game_lang", v))
        section(tr("Язык"), card([Row(tr("Язык лаунчера"), self.lang, tr("Лаунчер откроется заново")),
                                  Row(tr("Язык игры"), self.game_lang, tr("Меню и субтитры. Виден после нового запуска игры"))]))
        section(tr("Запуск"), card(self._switches("start")))
        section(tr("Экран"), card([Row(tr("Разрешение"), self.res),
                                    Row(tr("Формат экрана"), self.aspect, tr("На широком экране в гонке видно больше по бокам, меню остаётся посередине")),
                                    Row(tr("Кадров в секунду"), self.fps)] + self._switches("screen")
                              + [Row(tr("Цвет счётчика"), self.b_color), Row(tr("Видеокарта"), self.gpu)]))
        self.switches["bench"].setEnabled(self.cfg["fps_hud"])
        self.switches["fps_hud"].toggled.connect(self.b_color.setEnabled)
        self.switches["fps_hud"].toggled.connect(self.switches["bench"].setEnabled)
        section(tr("Меню игры"), card(self._switches("menu")))
        section(tr("Эффекты"), card([
            Row(tr("Сглаживание"), self.smooth, tr("SMAA чище на тонких линиях. FSR 3.1 собирает картинку из соседних кадров: меньше мерцания, но больше работы видеокарте")),
            Row(tr("Дальность прорисовки"), self.far, tr("Дальние предметы и тени подробнее. Игра идёт медленнее"))] + self._switches("effects")))
        box.addStretch()

        self.keys_box, self.keys, self.key_rows = boxes[1], {}, {}
        self.key_map = KeyMap()
        self.key_map.picked.connect(self.ask_action)
        self.key_map.over.connect(self.light_key)
        self.scheme = Dropdown(tr("Схема управления"), self.cfg["scheme"], lambda v: dict(SCHEMES)[v])
        self.scheme.options = [v for v, _ in SCHEMES]
        self.scheme.changed.connect(self.set_scheme)
        self.b_keys = Pill(tr("Вернуть как было"), self.reset_keys, height=42)
        self.b_keys.setAccessibleName(tr("Вернуть клавиши по умолчанию"))
        self.key_list = None
        s = self.switches["wheel"] = Switch(tr("Играть рулём"), self.cfg["wheel"])
        s.toggled.connect(lambda on: self.set_cfg("wheel", on))
        self.wheel_force = Segmented([f"{n}%" if n else tr("Нет") for n in wheel.FORCES], wheel.FORCES.index(self.cfg["wheel_force"]), inner=True)
        self.wheel_force.changed.connect(lambda i: self.set_cfg("wheel_force", wheel.FORCES[i]))
        self.b_wheel = Pill(tr("Настроить"), self.ask_wheel, height=42)
        self.b_wheel.setAccessibleName(tr("Настроить руль"))
        boxes[1].addWidget(label(tr("Руль"), "head"))
        boxes[1].addWidget(card([
            Row(tr("Играть рулём"), s, tr("Любой руль, который видит система: Logitech, Thrustmaster, Fanatec, Moza. Для игры он Logitech G27")),
            Row(tr("Педали и кнопки"), self.b_wheel, tr("Кроме Logitech, педали нужно показать один раз")),
            Row(tr("Сила отдачи"), self.wheel_force, tr("Начни с малого: мощный руль может ударить по рукам"))]))
        boxes[1].addSpacing(14)
        boxes[1].addWidget(label(tr("Клавиатура"), "head"))
        boxes[1].addWidget(self.key_map)
        boxes[1].addSpacing(4)
        boxes[1].addWidget(label(tr("Щёлкни по клавише на картинке или в списке, чтобы поменять её"), "head"))
        boxes[1].addSpacing(4)
        boxes[1].addStretch()
        self.fill_keys()

        more = boxes[2]
        self.seconds = QLineEdit(str(self.cfg["seconds"]))
        self.seconds.setValidator(QIntValidator(0, 36000, self))
        self.seconds.setFixedWidth(110)
        self.seconds.setAlignment(Qt.AlignCenter)
        self.seconds.setAccessibleName(tr("Закрыть игру через, секунд"))
        self.seconds.textChanged.connect(lambda t: self.set_cfg("seconds", int(t or 0)))
        self.extra = QLineEdit(self.cfg["extra"])
        self.extra.setPlaceholderText(tr("VAR=значение"))
        self.extra.setMinimumWidth(300)
        self.extra.setAccessibleName(tr("Переменные запуска"))
        self.extra.textChanged.connect(lambda t: self.set_cfg("extra", t))
        more.addWidget(card(self._switches("debug") + [
            Row(tr("Закрыть игру через, секунд"), self.seconds, tr("0 — не закрывать")),
            Row(tr("Переменные запуска"), self.extra)]))
        self.marks = []
        files = []
        for name, _, _ in CHECKS:
            mark = label("", "hint")
            self.marks.append(mark)
            files.append(Row(name, mark))
        more.addWidget(card(files))
        self.b_setup = Pill(tr("Подготовить заново"), self.do_setup)
        self.b_build = Pill(tr("Пересобрать"), self.do_build)
        buttons = QHBoxLayout()
        buttons.setSpacing(8)
        for b in (self.b_setup, self.b_build, Pill(tr("Инструкция"), lambda: self.open_path("README-LINUX.md"))):
            buttons.addWidget(b)
        buttons.addStretch()
        more.addLayout(buttons)
        more.addStretch()
        return page

    def fill_keys(self):
        """Список действий под выбранную схему игры."""
        if self.key_list:
            self.key_list.hide()
            self.key_list.deleteLater()
        self.keys, self.key_rows, cards = {}, {}, []
        pad = {n: t for n, t, _ in ACTIONS}
        self.key_plan = key_plan(self.cfg["scheme"])
        self.key_text = {}
        for head, color, rows in self.key_plan:
            made = []
            for name, text in rows:
                caps = []
                for i in (0, 1):
                    cap = KeyCap("", lambda name=name, i=i: self.ask_key(name, i), height=36)
                    cap.setMinimumWidth(48)
                    cap.setAccessibleName(tr("{}, клавиша {}").format(text, i + 1))
                    caps.append(cap)
                self.keys[name], self.key_text[name] = caps, text
                note = pad[name] + (", " + IN_MENU[name] if name in IN_MENU else "")
                row = self.key_rows[name] = ActionRow(name, text, note, caps)
                row.over.connect(self.light_key)
                made.append(row)
            part = QWidget()
            box = QVBoxLayout(part)
            box.setContentsMargins(0, 0, 0, 0)
            box.setSpacing(8)
            title = QHBoxLayout()
            title.setContentsMargins(22, 0, 0, 0)
            title.setSpacing(9)
            dot = QLabel()
            dot.setFixedSize(12, 12)
            dot.setStyleSheet(f"background: #{color}; border-radius: 6px;")
            title.addWidget(dot)
            name_ = label(head, "head")
            name_.setStyleSheet("padding: 0;")
            title.addWidget(name_)
            title.addStretch()
            box.addLayout(title)
            frame = QFrame()
            frame.setObjectName("card")
            inner = QVBoxLayout(frame)
            inner.setContentsMargins(0, 8, 0, 8)
            inner.setSpacing(0)
            for row in made:
                inner.addWidget(row)
            box.addWidget(frame)
            box.addSpacing(6)
            cards.append(part)
        more = []
        for text, key in ((tr("Полный экран"), "F11"), (tr("Вид счётчика"), "F9"), (tr("Тест скорости"), "F10")):
            cap = KeyCap(key, height=36)
            cap.setMinimumWidth(48)
            cap.setEnabled(False)
            more.append(ActionRow("", text, tr("не меняется"), [cap]))
        fixed = QFrame()
        fixed.setObjectName("card")
        inner = QVBoxLayout(fixed)
        inner.setContentsMargins(0, 8, 0, 8)
        inner.setSpacing(0)
        for row in more:
            inner.addWidget(row)
        self.key_list = QWidget()
        box = QVBoxLayout(self.key_list)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(14)
        box.addWidget(card([Row(tr("Схема управления"), self.scheme, tr("Та же, что выбрана в настройках самой игры: от неё зависит, что делают кнопки")),
                            Row(tr("Клавиши по умолчанию"), self.b_keys)]))
        box.addWidget(Columns([cards[0], cards[3]], [cards[1], cards[2], fixed]))
        self.keys_box.insertWidget(self.keys_box.count() - 1, self.key_list)
        self._show_keys()

    def ask_wheel(self):
        if self.sheet:
            self.sheet.close_()
        if not os.path.exists(EXE):
            return self.tell(tr("Руль"), tr("Сначала собери игру: руль проверяет она."))
        self.sheet = WheelSheet(self, wheel.watch(EXE))

    def set_scheme(self, value):
        self.set_cfg("scheme", value)
        old = self.key_list                 # выпадающий список живёт внутри: сначала вынимаем его
        for w in (self.scheme, self.b_keys):
            w.setParent(self)
        self.fill_keys()
        self.scheme.show(), self.b_keys.show()
        self.scheme.setFocus()

    def light_key(self, name):
        self.key_map.light(name)
        for n, row in self.key_rows.items():
            row.light(n == name)

    def _show_keys(self):
        owner = {}
        for _, color, rows in self.key_plan:
            for name, text in rows:
                for cap, code in zip(self.keys[name], self.cfg["keys"][name]):
                    cap.setText(key_name(code) if code else "+")
                    cap.updateGeometry()
                    if code:
                        owner[code] = (name, color, text)
        self.key_map.show_keys(owner)
        self.b_keys.setEnabled(self.cfg["keys"] != clean_keys({}))

    def ask_action(self, code):
        """Щелчок по нарисованной клавише: какое действие на неё поставить."""
        own = self.key_map.owner_of(code)
        menu = QMenu(self)
        menu.setWindowFlags(Qt.Popup | Qt.FramelessWindowHint | Qt.NoDropShadowWindowHint)
        menu.setAttribute(Qt.WA_TranslucentBackground)
        menu.setAttribute(Qt.WA_DeleteOnClose)
        for head, _, rows in self.key_plan:
            part = menu.addMenu(head)
            part.setWindowFlags(Qt.Popup | Qt.FramelessWindowHint | Qt.NoDropShadowWindowHint)
            part.setAttribute(Qt.WA_TranslucentBackground)
            for name, text in rows:
                act = part.addAction(text, lambda name=name: self.put_key(name, code))
                act.setCheckable(True)
                act.setChecked(bool(own) and own[0] == name)
        if own:
            menu.addAction(tr("Убрать"), lambda: self.free_key(code))
        self.action_menu = menu
        menu.popup(self.key_map.mapToGlobal(next(r for c, r in self.key_map.shapes()[0] if c == code).bottomLeft().toPoint()))

    def put_key(self, name, code):
        """На свободное место действия, а если оба заняты — вместо второй клавиши."""
        pair = self.cfg["keys"][name]
        if code not in pair:
            self.free_key(code, True)
            self.set_key(name, pair.index("") if "" in pair else 1, code)

    def free_key(self, code, alone=False):
        """Снять всё с клавиши; alone — кроме того, что на ней вместе с Shift."""
        for pair in self.cfg["keys"].values():
            for j in (0, 1):
                if pair[j] == code or not alone and code[0] == "k" and pair[j] == "s" + code[1:]:
                    pair[j] = ""
        self._show_keys()
        self.save_cfg()

    def ask_key(self, name, i):
        if self.sheet:
            self.sheet.close_()
        self.sheet = KeySheet(self, self.key_text[name], self.cfg["keys"][name][i], lambda code: self.set_key(name, i, code))

    def set_key(self, name, i, code):
        """Занятая клавиша меняется местами с прежней: двух действий на одной не бывает."""
        keys = self.cfg["keys"]
        old = keys[name][i]
        for pair in keys.values():
            for j in (0, 1):
                if code and pair[j] == code:
                    pair[j] = old
        keys[name][i] = code
        self._show_keys()
        self.save_cfg()

    def reset_keys(self):
        self.cfg["keys"] = clean_keys({})
        self._show_keys()
        self.save_cfg()

    def ask_color(self):
        if self.sheet:
            self.sheet.close_()
        self.sheet = ColorSheet(self, self.cfg["fps_color"], self.set_color)

    def set_color(self, color):
        self.b_color.show_color(color)
        self.set_cfg("fps_color", color)

    @staticmethod
    def _clear(box):
        while box.count():
            w = box.takeAt(0).widget()
            if w:
                w.hide()
                w.deleteLater()

    def _mods(self):
        page = QWidget()
        self.mods_box = QVBoxLayout(page)
        self.mods_box.setContentsMargins(0, 0, 14, 0)
        self.mods_box.setSpacing(10)
        self.mod_notes, self.mod_rows, self.mods_busy = None, {}, False
        self.mods_scroll = SmoothScroll(page)
        self.mods_scroll.setObjectName("mods")
        return self.mods_scroll

    def read_mods(self):
        """Архивы читаются в стороне: первый раз это несколько секунд."""
        if self.mod_notes is None:
            self._clear(self.mods_box)
            self.mods_box.addWidget(card([Row(tr("Читаю моды"), hint=tr("В первый раз это займёт несколько секунд"))]))
            self.mods_box.addStretch()
        if self.mods_busy:
            return
        self.mods_busy = True

        def job():
            try:
                found = mods.listing()
            except (OSError, ValueError) as e:
                found = str(e)
            try:
                self.mods_read.emit(found)
            except RuntimeError:            # окно уже закрыли
                pass
        threading.Thread(target=job, daemon=True).start()

    def fill_mods(self, found):
        self.mods_busy = False
        if isinstance(found, str):
            self.mod_notes = {}
            return self.tell(tr("Не получилось прочитать моды"), found)
        if found == self.mod_notes and self.mod_rows:
            return                          # ничего не поменялось: строки остаются на месте
        self.mod_notes = found
        known = {m["name"] for m in self.cfg["mods"]}
        new = [{"name": n, "on": False, "variant": "", "color": None} for n in found if n not in known]
        self.cfg["mods"] = [m for m in self.cfg["mods"] if m["name"] in found or m["on"]] + new
        for m in self.cfg["mods"]:
            m["color"] = m["color"] or pastel([x["color"] for x in self.cfg["mods"] if x["color"]])
            variants = found.get(m["name"], {}).get("variants", {})
            if variants and m["variant"] not in variants:
                m["variant"] = next(iter(variants))
        self.save_cfg()
        self.show_mods()

    def show_mods(self):
        box, bar, self.mod_rows = self.mods_box, self.mods_scroll.verticalScrollBar(), {}
        at = bar.value()
        self._clear(box)
        self.b_add_mod = Pill(tr("Добавить"), self.ask_mods, height=42)
        folder = Pill(tr("Папка"), lambda: self.open_path(mods.FOLDER), height=42)
        folder.setAccessibleName(tr("Открыть папку модов"))
        box.addWidget(card([Row(tr("Добавить мод"), controls=[folder, self.b_add_mod], hint=tr("Архив zip, 7z или rar, готовый ms3patchv0106.psarc или отдельный файл игры, например vehicledefs.xml"))]))
        box.addSpacing(12)
        rows = []
        for m in self.cfg["mods"]:
            note = self.mod_notes.get(m["name"], {})
            name = short(os.path.splitext(m["name"])[0], 40)
            on = Switch(name, m["on"], "#" + m["color"])
            on.toggled.connect(lambda v, m=m: self.set_mod(m, "on", v))
            controls = []
            if len(note.get("variants", {})) > 1:
                pick = Dropdown(tr("{}: вариант").format(name), m["variant"], lambda v: short(v.rsplit("/", 1)[-1] or tr("Основной"), 18))
                pick.options = list(note["variants"])
                pick.changed.connect(lambda v, m=m: self.set_mod(m, "variant", v))
                controls.append(pick)
            on.setEnabled(bool(note.get("variants")) or m["on"])
            row = ModRow(m["name"], m["color"], on, controls)
            head = row.findChild(QLabel)    # в узком окне длинное имя переносится
            head.setWordWrap(True)
            head.setText(re.sub(r"(?<=[_+-])", "\u200b", name))
            row.findChild(QLabel, "hint").setTextFormat(Qt.RichText)
            rows.append(row)
            self.mod_rows[m["name"]] = (row, on, controls)
        box.addWidget(label(tr("Перетаскивай мышкой: чем выше мод, тем он главнее") if len(rows) > 1 else tr("Моды"), "head"))
        self.mod_list = ModList(rows, self.order_mods)
        box.addWidget(self.mod_list if rows else card([Row(tr("Пока пусто"), hint=tr("Добавь архив с модом, он появится здесь"))]))
        if rows:
            box.addSpacing(6)
            box.addWidget(label(tr("Файлы игры не меняются: выключи мод, и всё станет как было. Изменения видны после нового запуска игры."), "hint", True))
        box.addStretch()
        self.explain_mods()
        self.mods_scroll.widget().layout().activate()
        QTimer.singleShot(0, bar, lambda: bar.setValue(at))

    def explain_mods(self):
        """Под каждым модом: что он меняет и кто его перекрывает."""
        above = {}                          # файл игры -> кто его уже занял
        colors = {m["name"]: m["color"] for m in self.cfg["mods"]}
        for m in self.cfg["mods"]:
            note = self.mod_notes.get(m["name"])
            files = (note or {}).get("variants", {}).get(m["variant"], [])
            if not note:
                text = tr("Файла больше нет в папке модов")
            elif not files:
                text = html.escape(tongue.tr_line(note["error"]) or tr("Внутри нет файлов для этой игры"))
            else:
                text = tr("Меняет ") + plural(len(files), tr("файл"), tr("файла"), tr("файлов"))
                lose = [f for f in files if f in above and not f.lower().endswith(mods.TEXTS)]     # тексты сборщик объединяет
                over = {above[f] for f in lose}
                if m["on"] and over:
                    lost = len(lose)
                    who = ", ".join(f'<span style="color:#{colors[n]}">{html.escape(short(os.path.splitext(n)[0], 26))}</span>' for n in sorted(over))
                    text = (tr("Полностью перекрыт: {}").format(who) if lost == len(files) else tr("{}, из них {} берётся из другого мода: {}").format(text, lost, who))
                if note["odd"]:
                    text += tr(". Непонятно, куда положить: {}").format(plural(len(note['odd']), tr('файл'), tr('файла'), tr('файлов')))
                if m["on"]:
                    above.update({f: m["name"] for f in files if f not in above})
            self.mod_rows[m["name"]][0].findChild(QLabel, "hint").setText(text)
        self.mod_list.arrange(True)

    def set_mod(self, m, key, value):
        m[key] = value
        self.save_cfg()
        self.explain_mods()

    def order_mods(self, names):
        self.cfg["mods"].sort(key=lambda m: names.index(m["name"]))
        self.save_cfg()
        self.explain_mods()

    def ask_mods(self):
        paths, _ = QFileDialog.getOpenFileNames(self, tr("Моды"), "", tr("Моды (") + " ".join("*" + e for e in mods.KINDS + mods.LOOSE) + ")")
        added = []
        try:
            for p in paths:
                added.append(mods.add(p))
        except (OSError, ValueError) as e:
            self.tell(tr("Не получилось добавить мод"), str(e))
        if added:
            colors = {m["name"]: m["color"] for m in self.cfg["mods"]}
            # раз добавили, значит хотят играть с ним
            self.cfg["mods"] = [{"name": n, "on": True, "variant": "", "color": colors.get(n)} for n in added] + [m for m in self.cfg["mods"] if m["name"] not in added]
            self.save_cfg()
            self.mod_notes = None
            self.read_mods()

    # ------------------------------------------------------------------ установка
    def _install(self):
        page = QWidget()
        outer = QVBoxLayout(page)
        outer.setContentsMargins(0, 0, 0, 0)
        outer.setSpacing(18)
        self.setup_tabs = Segmented((tr("Игра"), "DLC"))
        outer.addWidget(self.setup_tabs, 0, Qt.AlignLeft)
        stack = QStackedWidget()
        outer.addWidget(stack, 1)
        self.setup_tabs.changed.connect(lambda i: flip(stack, i))
        game = QWidget()
        box = QVBoxLayout(game)
        box.setContentsMargins(0, 0, 14, 0)
        box.setSpacing(10)
        self.want = Dropdown(tr("Версия обновления"), game_setup.NEEDED, game_setup.nice)
        self.want.options = [u[0] for u in reversed(game_setup.UPDATES)]
        self.want.changed.connect(lambda _: self.fill_install())
        self.b_disc = Pill(tr("Выбрать папку"), self.ask_disc, height=42)
        self.b_update = Pill(tr("Скачать"), lambda: self.start_job("update"), height=42)
        self.b_pup = Pill(tr("Прошивка"), self.ask_pup, height=42)
        self.b_rpcs3 = Pill("RPCS3", self.ask_rpcs3, height=42)
        self.b_tools = Pill(tr("Скопировать команду"), self.copy_tools, height=42)
        self.b_make = Pill(tr("Собрать"), self.make_all, height=42)
        self.steps = {
            "disc": StepRow(tr("Игра с диска"), [self.b_disc]),
            "update": StepRow(tr("Обновление"), [self.want, self.b_update]),
            "firmware": StepRow(tr("Прошивка PS3"), [self.b_rpcs3, self.b_pup]),
            "tools": StepRow(tr("Программы для сборки"), [self.b_tools]),
            "make": StepRow(tr("Порт"), [self.b_make])}
        self.steps_head = label("", "head")
        box.addWidget(self.steps_head)
        box.addWidget(card(list(self.steps.values())))
        box.addSpacing(12)
        self.sources = QWidget()
        inner = QVBoxLayout(self.sources)
        inner.setContentsMargins(0, 0, 0, 0)
        inner.setSpacing(10)
        inner.addWidget(label(tr("Где взять"), "head"))
        rows = []
        for text, hint, link in ((tr("Прошивка PS3"), tr("Файл PS3UPDAT.PUP на сайте PlayStation"), "https://www.playstation.com/en-us/support/hardware/ps3/system-software/"),
                                 ("RPCS3", tr("Нужен один раз, чтобы расшифровать файлы"), "https://rpcs3.net/download")):
            b = Pill(tr("Открыть сайт"), lambda link=link: self.open_link(link), height=42)
            b.setAccessibleName(tr("Открыть сайт: {}").format(text))
            rows.append(Row(text, b, hint))
        inner.addWidget(card(rows))
        box.addWidget(self.sources)
        self.b_network = Pill(tr("Скачать"), lambda: self.start_job("network"), height=42)
        self.b_network.setAccessibleName(tr("Скачать нейросеть для меню"))
        self.steps["network"] = StepRow(tr("Нейросеть для меню"), [self.b_network])
        box.addSpacing(12)
        extra, more = label(tr("По желанию"), "head"), card([self.steps["network"]])
        for w in (extra, more):
            w.setVisible(not host.WINDOWS)      # Real-ESRGAN берётся в сборке для Linux
            box.addWidget(w)
        box.addStretch()
        stack.addWidget(SmoothScroll(game))
        stack.addWidget(self._dlc())
        return page

    def fill_install(self):
        """Что уже есть, чего не хватает. Идущий шаг пишет о себе сам."""
        busy = self.job[0] if self.job else ""
        disc, have, want = game_setup.disc_state(), game_setup.version(), self.want.value
        load = game_setup.to_load(want)
        size = game_setup.gb(sum(u[1] for u in load))
        secret, lacks = game_setup.firmware_state(), game_setup.missing_tools()
        built = os.path.exists(EXE)
        picked = [("RPCS3", self.cfg["rpcs3"]), (tr("прошивка"), self.cfg["pup"])]
        need = [n for n, p in picked if not os.path.exists(p)]
        done = {"disc": bool(disc), "update": have >= game_setup.NEEDED, "firmware": not secret, "tools": not lacks, "make": built and not secret}
        text = {
            "disc": tr("Лежит на месте") if disc else tr("Выбери папку с диска: внутри неё есть PS3_GAME"),
            "update": (tr("Установлено {}").format(game_setup.nice(have)) if have else tr("Не установлено")) + (tr(", скачать {} с сервера Sony").format(size) if load else ""),
            "firmware": tr("Готова") if not secret else tr("Выбери программу RPCS3 и файл PS3UPDAT.PUP") if len(need) == 2 else tr("Осталось выбрать: {}").format(need[0]) if need else tr("Всё выбрано, можно расшифровать"),
            "tools": tr("Всё есть") if not lacks else tr("Не хватает: ") + ", ".join(lacks),
            "make": tr("Готов к игре") if done["make"] else tr("Собирается из твоей копии игры, 15–25 минут")}
        if want < game_setup.NEEDED and have < game_setup.NEEDED:
            text["update"] += tr(". Для порта нужна 1.06")
        drawn = hd_ui.net_ready()
        text["network"] = tr("Перерисует рисунки меню при следующем запуске игры") if drawn and self.hd_missing() else tr("Рисунки меню перерисованы") if drawn and self.cfg["sharp_ui"] else \
            tr("Стоит, но «Чёткое меню» выключено") if drawn else tr("Real-ESRGAN делает рисунки меню чётче. {} с GitHub").format(game_setup.gb(hd_ui.NET_SIZE))
        for name, row in self.steps.items():
            if name != busy:
                row.show_state(drawn if name == "network" else done[name], text[name])
        self.b_network.setText(tr("Скачать"))
        self.b_network.setVisible(not drawn)
        self.b_network.setEnabled(not busy and not self.proc)
        self.b_disc.setText(tr("Сменить") if disc else tr("Выбрать папку"))
        self.b_update.setText(tr("Скачать") if load or not have else tr("Есть"))
        self.b_update.setAccessibleName(tr("Скачать обновление"))
        for b, name, path in ((self.b_rpcs3, "RPCS3", self.cfg["rpcs3"]), (self.b_pup, tr("Прошивка"), self.cfg["pup"])):
            b.setText(name + (" ✓" if os.path.exists(path) else ""))
            b.setVisible(bool(secret))
        ready = bool(secret) and not need
        if ready:
            self.b_pup.setText(tr("Расшифровать"))
        self.b_tools.setVisible(bool(lacks) and not host.WINDOWS)
        self.b_make.setText(tr("Собрать заново") if built else tr("Собрать"))
        first = next((n for n, ok in done.items() if not ok), "")
        for name, b in (("disc", self.b_disc), ("update", self.b_update), ("firmware", self.b_pup), ("tools", self.b_tools), ("make", self.b_make)):
            b.set_primary(name == first)
            b.setEnabled(not busy and not self.proc)
            b.updateGeometry()
        self.b_rpcs3.setEnabled(not busy and not self.proc)
        self.b_rpcs3.updateGeometry()
        self.want.setEnabled(not busy and not self.proc)
        if busy:
            stop = {"disc": self.b_disc, "update": self.b_update, "firmware": self.b_pup, "network": self.b_network}[busy]
            stop.setText(tr("Остановить"))
            stop.setEnabled(not self.job[1].is_set())
            stop.updateGeometry()
        if not load and have:
            self.b_update.setEnabled(False)
        if not done["update"] or not done["disc"] or secret or lacks:
            self.b_make.setEnabled(False)
        self.steps_head.setText(tr("Всё готово") if all(done.values()) else tr("Готово {} из {}").format(sum(done.values()), len(done)))
        self.sources.setVisible(bool(secret))

    def _own_next(self):
        """Главная кнопка, пока чего-то не хватает: показать страницу, а с неё делать шаг за шагом."""
        page = self.PAGES.index(tr("Установка"))
        if self.nav.index() != page:
            self.setup_tabs.select(0)
            self.nav.select(page)
            return
        self.setup_tabs.select(0)
        self.go_on = True
        self.next_install()

    def next_install(self):
        """Следующий шаг установки по порядку. Останавливается там, где нужен выбор игрока."""
        if self.job or self.proc or not self.go_on:
            return
        if not game_setup.disc_state():
            self.ask_disc()
        elif game_setup.to_load():
            self.start_job("update", game_setup.NEEDED)
        elif game_setup.firmware_state():
            if not os.path.exists(self.cfg["rpcs3"]) or not os.path.exists(self.cfg["pup"]):
                self.go_on = False
                return self.tell(tr("Нужна прошивка PS3"), tr("Скачай PS3UPDAT.PUP с сайта PlayStation и программу RPCS3, потом выбери оба файла в строке «Прошивка PS3». Дальше всё сделается само."))
            self.start_job("firmware")
        elif game_setup.missing_tools():
            self.go_on = False
            self.tell(tr("Не хватает программ"), tr("Папка toolchain неполная. Распакуй архив порта заново, целиком.") if host.WINDOWS else tr("Скопируй команду в строке «Программы для сборки» и выполни её в терминале."))
        else:
            self.make_all()

    def make_all(self):
        """Подготовка и сразу за ней сборка."""
        self.go_on = True
        step = next_step()[0]
        self.do_setup() if step == "setup" else self.do_build()

    def copy_tools(self):
        QApplication.clipboard().setText(host.install_command(host.missing_tools()))
        self.b_tools.setText(tr("Скопировано"))
        self.b_tools.updateGeometry()

    def ask_disc(self):
        if self.job:
            return self.stop_job()
        if self._game_open():
            return
        self.go_on = self.go_on or not game_setup.disc_state()
        path = QFileDialog.getExistingDirectory(self, tr("Папка с игрой"), os.path.dirname(ROOT))
        if not path:
            self.go_on = False
            return
        if game_setup.disc_state():
            self.go_on = False
            self.tell(tr("Заменить игру?"), tr("Копия диска внутри порта заменится этой. Сама папка, обновления, моды и сейвы не изменятся."), tr("Заменить"), lambda: self.start_job("disc", path), tr("Отмена"))
        else:
            self.start_job("disc", path)

    def ask_pup(self):
        if self.job:
            return self.stop_job()
        if os.path.exists(self.cfg["rpcs3"]) and os.path.exists(self.cfg["pup"]):
            return self.start_job("firmware")
        path, _ = QFileDialog.getOpenFileName(self, tr("Прошивка PS3"), "", tr("Прошивка PS3 (*.PUP *.pup)"))
        if path:
            self._picked("pup", path)

    def ask_rpcs3(self):
        path, _ = QFileDialog.getOpenFileName(self, tr("Программа RPCS3"), "", *(["RPCS3 (rpcs3.exe)"] if host.WINDOWS else []))
        if path:
            self._picked("rpcs3", path)

    def _picked(self, key, path):
        self.set_cfg(key, path)
        self.fill_install()
        if os.path.exists(self.cfg["rpcs3"]) and os.path.exists(self.cfg["pup"]):
            self.go_on = True
            self.next_install()

    def start_job(self, kind, what=None):
        if self.job:
            return self.stop_job()
        if self.proc or self._game_open():
            return
        halt = threading.Event()
        self.job = (kind, halt)
        what = what or self.want.value

        def say(text, part=None):
            try:
                self.job_step.emit(text, -1.0 if part is None else part)
            except RuntimeError:            # окно закрыли
                halt.set()

        def work():
            trouble = ""
            try:
                if kind == "disc":
                    game_setup.copy_disc(what, say, halt.is_set)
                elif kind == "update":
                    game_setup.update(what, say, halt.is_set)
                elif kind == "network":
                    game_setup.network(say, halt.is_set)
                else:
                    game_setup.firmware(self.cfg["pup"], self.cfg["rpcs3"], say, halt.is_set)
            except game_setup.Stopped:
                trouble = "stop"
            except Exception as e:          # чужие файлы могут подвести где угодно
                trouble = str(e) or type(e).__name__
            try:
                self.job_end.emit(trouble)
            except RuntimeError:
                pass
        self.fill_install()
        self.steps[kind].show_state(False, tr("Начинаю"), 0.0)
        self.refresh_status()
        self.job_thread = threading.Thread(target=work, daemon=True)
        self.job_thread.start()

    def stop_job(self):
        self.go_on = False
        self.job[1].set()
        self.fill_install()

    def _job_step(self, text, part):
        if self.job:
            self.steps[self.job[0]].show_state(False, text, max(0.0, part))
            if self.sub.text() != text:
                self.sub.setText(text)

    def _job_end(self, trouble):
        kind, self.job = self.job[0], None
        self.refresh_status()
        self.fill_install()
        if trouble:
            self.go_on = False
            if trouble != "stop":
                self.tell({"disc": tr("Не получилось скопировать игру"), "update": tr("Не получилось обновить"), "firmware": tr("Не получилось с прошивкой"), "network": tr("Не получилось скачать нейросеть")}[kind], trouble[:1].upper() + trouble[1:] + ".")
        elif self.go_on:
            self.next_install()

    def _dlc(self):
        page = QWidget()
        self.dlc_box = QVBoxLayout(page)
        self.dlc_box.setContentsMargins(0, 0, 14, 0)
        self.dlc_box.setSpacing(10)
        self.dlc_rows = {}
        return SmoothScroll(page)

    def fill_dlc(self):
        box, self.dlc_rows = self.dlc_box, {}
        self._clear(box)
        self.b_dlc = Pill(tr("Выбрать файл"), self.ask_dlc, primary=True, height=42)
        rows = [Row(tr("Установить DLC"), self.b_dlc, tr("Пакет .pkg или лицензия .rap"))]
        for name, entry in dlc.state().items():
            b = Pill(tr("Убрать"), lambda name=name: self.ask_drop_dlc(name), height=42)
            b.setAccessibleName(tr("Убрать: {}").format(name))
            self.dlc_rows[name] = b
            rows.append(Row(short(re.sub(r"^\[\w+\]-?", "", name) or name), b, plural(len(entry["files"]), tr("файл"), tr("файла"), tr("файлов"))))
        box.addWidget(card(rows))
        box.addSpacing(12)
        packs = dlc.packs()
        for kind, head, _ in dlc.KINDS:
            mine = [(name, dlc.picture(kind, i), on and lic in (0, 3), tr("Не установлено") if not on else tr("Установлено") if lic in (0, 3) else tr("Нужна лицензия, порт её пока не поддерживает"))
                    for k, i, name, on, lic in packs if k == kind]
            box.addWidget(label(tr("{}: {} из {}").format(head, sum(m[2] for m in mine), len(mine)), "head"))
            box.addWidget(Packs(head, mine))
            box.addSpacing(4)
        box.addStretch()

    def _game_open(self):
        if self.proc or saves.running():
            self.tell(tr("Сначала закрой игру"), tr("Она читает DLC при запуске, пока она открыта, менять их нельзя."))
            return True
        return False

    def ask_dlc(self):
        if self._game_open():
            return
        path, _ = QFileDialog.getOpenFileName(self, "DLC", "", "DLC (*.pkg *.PKG *.rap *.RAP)")
        if path:
            self.add_dlc(path)

    def add_dlc(self, path):
        try:
            name, new = dlc.install(path)
        except (dlc.DlcError, OSError) as e:
            return self.tell(tr("Не получилось установить"), str(e)[:1].upper() + str(e)[1:] + tr(". В игре ничего не поменялось."))
        self.fill_dlc()
        if path.lower().endswith(".rap"):
            self.tell(tr("Лицензия сохранена"), tr("Но открыть ею закрытый набор порт пока не умеет. Бесплатным наборам лицензия не нужна."))
        else:
            self.tell(tr("DLC установлено") if new else tr("Уже установлено"), tr("Новых файлов: {}. Наборы появятся в игре после запуска.").format(new) if new else tr("Все файлы этого пакета уже на месте."))

    def ask_drop_dlc(self, name):
        if not self._game_open():
            self.tell(tr("Убрать это DLC?"), tr("Файлы пакета удалятся из игры. Сам пакет останется, его можно поставить снова."), tr("Убрать"), lambda: self.drop_dlc(name), tr("Отмена"))

    def drop_dlc(self, name):
        try:
            dlc.remove(name)
        except (dlc.DlcError, OSError) as e:
            self.tell(tr("Не получилось убрать"), str(e)[:1].upper() + str(e)[1:])
        self.fill_dlc()

    def _servers(self):
        page = QWidget()
        self.servers_box = QVBoxLayout(page)
        self.servers_box.setContentsMargins(0, 0, 14, 0)
        self.servers_box.setSpacing(10)
        self.server_rows = {}
        return SmoothScroll(page)

    def fill_servers(self):
        box, self.server_rows, rows = self.servers_box, {}, []
        self._clear(box)
        self.b_online = Switch(tr("Сеть в игре"), self.cfg["online"])
        self.b_online.toggled.connect(lambda v: self.set_cfg("online", v))
        self.account = rpcn.load()
        self.b_rpcn = Pill(tr("Изменить") if self.account else tr("Войти"), self.ask_rpcn, primary=not self.account, height=42)
        self.b_rpcn.setAccessibleName(self.b_rpcn.text() + tr(": аккаунт RPCN"))
        controls = [self.b_rpcn]
        if self.account:
            controls.insert(0, Pill(tr("Выйти"), self.ask_leave_rpcn, height=42))
        else:
            controls.insert(0, Pill(tr("Создать"), lambda: self.ask_rpcn(True), height=42))
            if rpcn.rpcs3_file():
                controls.insert(0, Pill(tr("Взять из RPCS3"), self.take_rpcn, height=42))
        self.rpcn_controls = controls
        box.addWidget(card([Row(tr("Сеть в игре"), self.b_online, tr("Игра видит сеть и получает адрес выбранного сервера")),
                            Row(tr("Аккаунт RPCN"), controls=controls, hint=tr("{} на {}").format(self.account['npid'], self.account['host']) if self.account else tr("Без него игра к серверу не обращается"))][:1 if host.WINDOWS else 2]))
        box.addSpacing(12)
        for s in [MWO] + self.cfg["servers"]:
            mine, chosen = s is not MWO, s["id"] == self.cfg["server"]
            controls = []
            if s["link"]:
                b = Pill("Discord" if re.match(r"https://(www\.)?discord\.(gg|com)/", s["link"]) else tr("Сайт"), lambda s=s: self.open_link(s["link"]), height=42)
                b.setAccessibleName(f"{b.text()}: {s['name']}")
                controls.append(b)
            if mine:
                b = Pill(tr("Изменить"), lambda s=s: self.ask_server(s), height=42)
                b.setAccessibleName(tr("Изменить: {}").format(s['name']))
                controls.append(b)
            pick = Pill(tr("Выбран") if chosen else tr("Выбрать"), lambda s=s: self.pick_server(s["id"]), primary=not chosen, height=42)
            pick.setAccessibleName(f"{pick.text()}: {s['name']}")
            pick.setEnabled(not chosen)
            row = Row(s["name"], controls=controls + [pick], hint="DNS " + s["dns"])
            row.findChild(QLabel).setWordWrap(True)
            row.layout().insertWidget(0, Badge(s))
            row.layout().insertSpacing(1, 8)
            rows.append(row)
            self.server_rows[s["id"]] = (row, pick, controls)
        box.addWidget(label(tr("Серверы"), "head"))
        box.addWidget(card(rows))
        self.b_add_server = Pill(tr("Добавить свой сервер"), self.ask_server)
        box.addSpacing(6)
        box.addWidget(self.b_add_server, 0, Qt.AlignLeft)
        box.addSpacing(12)
        box.addWidget(label(tr("Вход в RPCN пока работает только в версии для Linux.") if host.WINDOWS else tr("RPCN — сеть игроков эмулятора RPCS3, аккаунт у них общий. С аккаунтом в игре будет его имя, а не ник из профиля. Гонки по сети в порте ещё не проверены."), "hint", True))
        box.addStretch()

    def ask_rpcn(self, new=False):
        if self.sheet:
            self.sheet.close_()
        self.sheet = RpcnSheet(self, self.account, new is True, self.keep_rpcn)

    def keep_rpcn(self, account, new=False):
        try:
            rpcn.save(account)
        except OSError as e:
            return self.tell(tr("Аккаунт не сохранился"), str(e))
        self.fill_servers()
        if new:
            self.tell(tr("Аккаунт создан"), tr("На почту придёт письмо с кодом. Впиши код, и можно играть."), tr("Вписать код"), self.ask_rpcn, tr("Позже"))
        else:
            self.b_rpcn.setFocus()

    def take_rpcn(self):
        try:
            self.keep_rpcn(rpcn.from_rpcs3())
        except rpcn.RpcnError as e:
            self.tell(str(e), tr("Войди здесь или настрой вход в RPCS3."))

    def ask_leave_rpcn(self):
        self.tell(tr("Выйти из RPCN?"), tr("Аккаунт останется на сервере. Чтобы войти снова, понадобятся пароль и код из письма."), tr("Выйти"), self.leave_rpcn, tr("Отмена"))

    def leave_rpcn(self):
        rpcn.forget()
        self.fill_servers()

    def pick_server(self, name):
        self.set_cfg("server", name)
        self.fill_servers()
        self.server_rows[name][0].findChild(Pill).setFocus()

    def ask_server(self, server=None):
        if self.sheet:
            self.sheet.close_()
        self.sheet = ServerSheet(self, server or {}, lambda values, art: self.keep_server(server, values, art),
                                 (lambda: self.drop_server(server)) if server else None)

    def keep_server(self, server, values, art):
        if server:
            server.update(values)
        else:
            used = [MWO["color"]] + [s["color"] for s in self.cfg["servers"]]
            server = {"id": os.urandom(4).hex(), **values, "color": pastel(used)}
            self.cfg["servers"].append(server)
            self.cfg["server"] = server["id"]       # раз добавили, значит хотят на нём играть
        if art:
            try:
                os.makedirs(SERVER_ART, exist_ok=True)
                if not art.save(server_art(server["id"]), "PNG"):
                    raise OSError
            except OSError:
                self.tell(tr("Картинка не сохранилась"), tr("Сервер добавлен без неё."))
        self.save_cfg()
        self.fill_servers()

    def drop_server(self, server):
        self.cfg["servers"].remove(server)
        if self.cfg["server"] == server["id"]:
            self.cfg["server"] = MWO["id"]
        try:
            os.remove(server_art(server["id"]))
        except OSError:
            pass
        self.save_cfg()
        self.fill_servers()

    def open_link(self, link):
        try:
            host.show(link)
        except OSError as e:
            self.tell(tr("Не удалось открыть"), str(e))

    def _saves(self):
        page = QWidget()
        self.saves_box = QVBoxLayout(page)
        self.saves_box.setContentsMargins(0, 0, 14, 0)
        self.saves_box.setSpacing(10)
        self.save_rows = {}
        return SmoothScroll(page)

    def fill_saves(self):
        """Страница собирается заново при каждом показе: в папку могли положить новый сейв."""
        box, self.save_rows = self.saves_box, {}
        self._clear(box)
        found = {"now": [], "backup": [], "file": []}
        for kind, name, when, path in saves.listing():
            if kind == "now":
                button = Pill(tr("Сделать копию"), self.copy_save)
            else:
                button = Pill(tr("Поставить"), lambda name=name, path=path: self.ask_save(name, path))
            button.setAccessibleName(f"{button.text()}: {name}")
            self.save_rows[name] = button
            if kind == "backup":        # папка копии называется по времени: «2026-12-23 18-20-05 перед заменой»
                name = tr(name[20:]).capitalize() or tr("Копия")
            found[kind].append(Row(name if len(name) < 52 else name[:50] + "…", button, when))
        empty = {"now": tr("Появится после первого сохранения в игре"), "backup": tr("Пока пусто"),
                 "file": tr("Положи архив с сейвом в папку saves рядом с портом")}
        for kind, head in (("now", tr("Сейчас в игре")), ("file", tr("Готовые сейвы")), ("backup", tr("Копии"))):
            box.addWidget(label(head, "head"))
            box.addWidget(card(found[kind] or [Row(empty[kind])]))
            box.addSpacing(12)
        os.makedirs(saves.BACKUPS, exist_ok=True)
        box.addWidget(Pill(tr("Папка копий"), lambda: self.open_path(saves.BACKUPS)), 0, Qt.AlignLeft)
        box.addStretch()

    def copy_save(self):
        self._save_job(lambda: saves.backup(tr("вручную")), tr("Копия готова"), tr("Она в списке «Копии»."))

    def ask_save(self, name, path):
        if self.proc or saves.running():
            self.tell(tr("Сначала закрой игру"), tr("Пока она запущена, сейв менять нельзя: игра запишет поверх свой."))
            return
        self.tell(tr("Поставить этот сейв?"), tr("Прежний сейв сохранится в «Копиях», его можно вернуть."), tr("Поставить"),
                  lambda: self._save_job(lambda: saves.use(path), tr("Сейв поставлен"), tr("Прежний лежит в «Копиях».")), tr("Отмена"))

    def _save_job(self, job, title, text):
        try:
            job()
        except (saves.SaveError, OSError) as e:
            title, text = tr("Не получилось"), str(e)[:1].upper() + str(e)[1:] + tr(". Текущий сейв не тронут.")
        self.fill_saves()
        self.tell(title, text)

    def _log(self):
        page = QFrame()
        page.setObjectName("card")
        box = QVBoxLayout(page)
        box.setContentsMargins(20, 16, 12, 16)
        box.setSpacing(10)
        top = QHBoxLayout()
        top.setContentsMargins(0, 0, 8, 0)
        top.addWidget(label(tr("Вывод игры и сборки")), 1)
        top.addWidget(Pill(tr("Папка журналов"), lambda: self.open_path("logs")))
        box.addLayout(top)
        self.log = QPlainTextEdit(readOnly=True)
        self.log.setLineWrapMode(QPlainTextEdit.NoWrap)
        self.log.setMaximumBlockCount(20000)  # полный журнал лежит в logs/
        self.log.setUndoRedoEnabled(False)
        self.log.setPlaceholderText(tr("Пока пусто"))
        mono = QFont(["JetBrains Mono", "Adwaita Mono", "Cascadia Mono", "Consolas", "DejaVu Sans Mono", "monospace"])
        mono.setStyleHint(QFont.Monospace)
        mono.setPixelSize(14)
        self.log.setFont(mono)
        box.addWidget(self.log, 1)
        return page

    def _dev(self):
        page = QWidget()
        box = QVBoxLayout(page)
        box.setContentsMargins(0, 0, 10, 0)
        box.setSpacing(12)
        self.dev_pick, self.dev_rows, self.dev_names = None, {}, None
        self.dev_timer = QTimer(self, interval=1000)
        self.dev_timer.timeout.connect(lambda: self.isMinimized() or self.fill_dev())

        now = QFrame()
        now.setObjectName("card")
        top = QVBoxLayout(now)
        top.setContentsMargins(20, 16, 20, 18)
        top.setSpacing(3)
        self.dev_title, self.dev_sub, self.dev_steps = label("", "name", True), label("", "hint", True), Steps()
        top.addWidget(self.dev_title)
        top.addWidget(self.dev_sub)
        top.addSpacing(9)
        top.addWidget(self.dev_steps)
        box.addWidget(now)

        tiles = QHBoxLayout()
        tiles.setSpacing(12)
        self.dev_tiles = {"fps": Tile(tr("fps игры"), BLUE, 60), "cores": Tile(tr("Процессор, ядер"), ORANGE, 10),
                          "gpu": Tile(tr("Видеокарта, %"), AQUA, 100), "worst": Tile(tr("Худший кадр, мс"), YELLOW, 50)}
        for t in self.dev_tiles.values():
            tiles.addWidget(t, 1)
        box.addLayout(tiles)

        frame = QFrame()
        frame.setObjectName("card")
        inner = QVBoxLayout(frame)
        inner.setContentsMargins(20, 16, 12, 12)
        inner.setSpacing(8)
        inner.addWidget(label(tr("fps по секундам от газа")))
        self.dev_legend, self.dev_chart = Legend(), FpsChart()
        inner.addWidget(self.dev_legend)
        inner.addWidget(self.dev_chart)
        box.addWidget(frame)

        self.dev_lists = {}
        for key, head in (("runs", tr("Эта серия")), ("older", tr("Прежние заезды"))):
            title, frame = label(head, "head"), QFrame()
            frame.setObjectName("card")
            rows = QVBoxLayout(frame)
            rows.setContentsMargins(0, 4, 0, 8)
            rows.setSpacing(0)
            rows.addWidget(RunHead())
            box.addSpacing(4)
            box.addWidget(title)
            box.addWidget(frame)
            self.dev_lists[key] = title, frame, rows
        box.addWidget(label(tr("Езда — 2–8 секунды от газа, обвал — 9–13. Щелчок по заезду ставит его на график для сравнения."), "hint", True))
        box.addStretch()
        return SmoothScroll(page)

    def pick_run(self, name):
        self.dev_pick = None if self.dev_pick == name else name
        self.fill_dev()

    def fill_dev(self):
        """Раз в секунду, пока страница открыта: только чтение журналов заездов."""
        a = runs.listing()
        every, live = a["runs"] + a["older"], a["live"]
        by_name = {r["name"]: r for r in every}
        driven = [r for r in a["runs"] if r["fps"]] or [r for r in a["older"] if r["fps"]]
        main = live or (max(driven, key=lambda r: r["when"]) if driven else None)
        other = by_name.get(self.dev_pick)
        if other is None or other is main:      # само: предыдущий заезд серии
            before = [r for r in a["runs"] if r["fps"] and r is not main]
            other = max(before, key=lambda r: r["when"]) if before and self.dev_pick is None else None

        states = ["live" if r["live"] else "done" if r["when"] else "wait" for r in a["runs"]]
        left, building = states.count("wait"), None if live else runs.build()
        title = a["plan"]["title"] or tr("Заездов пока нет")
        if live:
            place = tr(" · {} из {}").format(a['runs'].index(live) + 1, len(states)) if live in a["runs"] else ""
            sub = f"{live['label']}{place} · {live['stage']}"
        elif building:
            sub = tr("Идёт сборка порта: {} из {}").format(building[0], building[1])
        elif left:
            sub = tr("Перерыв, впереди заездов: {}").format(left)
        else:
            sub = tr("Серия закончена") if states else tr("Здесь появятся графики, когда пойдут тестовые прогоны")
        self.dev_title.setText(title)
        self.dev_sub.setText(sub)
        self.dev_steps.show_states(states)

        bench = main["bench"][-60:] if main else []
        for key, digits in (("fps", 0), ("cores", 1), ("gpu", 0), ("worst", 0)):
            values = [b[key] for b in bench]
            self.dev_tiles[key].show_values(number(values[-1] if values else None, digits), values)

        self.dev_chart.show_runs(main, other, [r for r in a["runs"] if r["fps"] and r is not main and r is not other])
        self.dev_legend.show_items([(c, r["label"] + (tr(" · сейчас") if r["live"] else "")) for r, c in ((main, BLUE), (other, PINK)) if r]
                                   + ([("#4a4a4a", tr("Остальные в серии"))] if len([r for r in a["runs"] if r["fps"]]) > 2 else []))

        names = [r["name"] for r in a["runs"]], [r["name"] for r in a["older"]]
        if names != self.dev_names:
            self.dev_names = names
            for w in self.dev_rows.values():
                w.hide()
                w.deleteLater()
            self.dev_rows = {}
            for (title, frame, rows), found in zip(self.dev_lists.values(), names):
                title.setVisible(bool(found))
                frame.setVisible(bool(found))
                for n in found:
                    self.dev_rows[n] = RunRow(self.pick_run)
                    rows.addWidget(self.dev_rows[n])
        for n, w in self.dev_rows.items():
            w.show_run(by_name[n], BLUE if by_name[n] is main else PINK if by_name[n] is other else None)

    # ------------------------------------------------------------------ состояние
    def refresh_status(self):
        for mark, (_, path, _) in zip(self.marks, CHECKS):
            mark.setText(tr("Есть") if os.path.exists(os.path.join(ROOT, path.format(title=edition.now().title))) else tr("Нет"))
        self.step, names = next_step()
        busy = self.proc is not None
        self.b_setup.setEnabled(not busy)
        self.b_build.setEnabled(not busy)
        if self.preparing:
            title, sub, button = (tr("Собираю моды"), tr("Один раз после изменений"), tr("Играть")) if self.hd_percent is None else \
                (tr("Перерисовываю меню"), tr("Один раз, готово {} %").format(self.hd_percent), tr("Играть"))
        elif self.job:
            title, sub, button = {"disc": tr("Копирую игру"), "update": tr("Обновляю игру"), "firmware": tr("Готовлю прошивку"), "network": tr("Скачиваю нейросеть")}[self.job[0]], self.sub.text(), tr("Подожди")
        elif busy:
            title = {"play": tr("Игра запущена"), "setup": tr("Идёт подготовка"), "build": tr("Идёт сборка")}[self.kind]
            sub, button = "", tr("Остановить")
        else:
            title, sub, button = {
                "own": (tr("Нужно установить игру"), tr("Не хватает: ") + ", ".join(names).lower(), tr("Установить")),
                "setup": (tr("Нужна подготовка"), tr("Не хватает: ") + ", ".join(names), tr("Подготовить")),
                "build": (tr("Осталось собрать порт"), tr("Первая сборка занимает 10–15 минут"), tr("Собрать")),
                "play": (tr("Готово к запуску"), self.summary(), tr("Играть")),
            }[self.step]
            if self.message:
                title, sub = self.message, tr("Подробности на странице «Журнал»")
        self.title.setText(title)
        self.sub.setText(sub)
        self.b_main.setText(button)
        self.b_main.set_primary(not busy)
        self.b_main.setEnabled(not self.preparing and not self.job)
        self.progress.setVisible(busy and self.kind == "build")

    def summary(self):
        limit = self.cfg["fps_limit"]
        what = [dict(RESOLUTIONS)[self.cfg["resolution"]], tr("Без лимита fps") if limit == NO_LIMIT else f"{limit} fps" if self.cfg["between"] and limit != "30" else tr("До {} fps").format(limit),
                             tr("Полный экран") if self.cfg["fullscreen"] else tr("В окне"),
                             tr("Видеокарта авто") if self.cfg["gpu"] == AUTO else gpu_name(self.cfg["gpu"])]
        return "  ·  ".join(what[:2]) + "\n" + "  ·  ".join(what[2:])

    def set_cfg(self, key, value):
        self.cfg[key] = value
        self.save_cfg()
        if not self.proc:
            self.refresh_status()

    def set_lang(self, code):
        """Тексты берутся один раз при запуске, поэтому лаунчер открывается заново. Игру и установку это не прерывает."""
        self.set_cfg("lang", code)
        if code == tongue.CODE:
            return
        if self.proc or self.job or self.preparing:
            self.tell(tr("Язык сменится позже"), tr("Сейчас лаунчер занят. Новый язык появится, когда откроешь его в следующий раз."))
            return
        self.again = True
        QTimer.singleShot(280, self, self.close)       # плашка успеет доехать

    def save_cfg(self):
        try:
            with open(CFG + ".tmp", "w", encoding="utf-8") as f:
                json.dump(self.cfg, f, ensure_ascii=False, indent=1)
            os.replace(CFG + ".tmp", CFG)
        except OSError:
            pass

    def _find_gpus(self):
        found = list_gpus()
        try:
            self.gpus_found.emit(found)
        except RuntimeError:  # окно уже закрыли
            pass

    def _set_gpus(self, found):
        self.gpu.options = [AUTO] + found
        if found and self.gpu.value not in self.gpu.options:
            # Номер мог смениться, а карта та же.
            same = [g for g in found if g.split(":", 1)[-1] == self.gpu.value.split(":", 1)[-1]]
            self.gpu.set_value(same[0] if same else AUTO)
            self.set_cfg("gpu", self.gpu.value)

    # ------------------------------------------------------------------ действия
    def tell(self, title, text, yes=tr("Понятно"), on_yes=None, no=None):
        if self.sheet:
            self.sheet.close_()
        self.sheet = Sheet(self, title, text, yes, on_yes, no)

    def screen_hz(self):
        return min(240, max(60, round(self.screen().refreshRate()))) if self.screen() else 60

    def run_env(self):
        env = []
        for key, _, _, _, var, on, off in TOGGLES:
            val = on if self.cfg[key] else off
            if var and val is not None:
                env.append(f"{var}={val}")
        env.append(f"PS3RECOMP_RES_HEIGHT={self.cfg['resolution']}")
        if self.cfg["aspect"] != "16:9":
            env.append("PS3RECOMP_ASPECT=" + self.cfg["aspect"])
        if self.cfg["smooth"] != "edges":
            env += ["PS3RECOMP_AA=" + self.cfg["smooth"]] + (["MSA_MLAA=0"] if self.cfg["smooth"] == "off" else [])
        env += wheel.environment(self.cfg)
        if self.cfg["game_lang"] != SYSTEM:
            env.append("PS3_LANG=" + self.cfg["game_lang"])
        if self.cfg["sharp_ui"]:            # буквы рисуются сразу в размере кадра, но не больше чем вдвое
            env.append(f"MSA_HD_TEXT={min(200, int(self.cfg['resolution']) * 100 // 720)}")
        if self.cfg["online"]:
            server = next((s for s in self.cfg["servers"] if s["id"] == self.cfg["server"]), MWO)
            env += ["PS3_NET_ONLINE=1", "PS3_NET_DNS=" + server["dns"]]
            if not host.WINDOWS and rpcn.load():
                env.append("PS3_RPCN=" + rpcn.ACCOUNT)
            if not self.cfg["nick"]:                # имя в сети тоже меняет номер приставки, см. profile_env
                env.append("PS3_OPEN_PSID=" + "0" * 32)
        if self.cfg["fps_hud"] and self.cfg["bench"]:
            env.append("PS3RECOMP_VK_FPS_HUD=2")
        if self.cfg["fps_hud"] and self.cfg["fps_color"] != DEFAULTS["fps_color"]:
            env.append(f"PS3RECOMP_VK_FPS_COLOR={self.cfg['fps_color']}")
        if self.cfg["keys"] != clean_keys({}):
            env.append("PAD_KEYS=" + "/".join(f"{n}=" + ",".join(filter(None, v)) for n, v in self.cfg["keys"].items()))
        fps = self.cfg["fps_limit"]
        if self.cfg["between"] and fps != "30":
            # The window gets this many; the game itself computes up to 60.
            env.append(f"PS3RECOMP_FRAME_GEN={self.screen_hz() if fps == NO_LIMIT else fps}")
            if self.cfg["ahead"]:
                env.append("PS3RECOMP_FRAME_GEN_AHEAD=1")
            env.append("PS3_FPS_LIMIT=60")
        else:
            env.append(f"PS3_FPS_LIMIT={0 if fps == NO_LIMIT else fps}")
        if self.cfg["gpu"] != AUTO:
            # by name: the game's device order is not vulkaninfo's (PRIME offload reorders it)
            env.append(f"PS3RECOMP_VK_DEVICE={self.cfg['gpu'].split(':', 1)[-1].strip()}")
        try:
            extra = shlex.split(self.cfg["extra"])
        except ValueError:
            self.tell(tr("Переменные запуска"), tr("В строке не закрыта кавычка."))
            return None
        bad = [e for e in extra if not re.match(r"[A-Za-z_]\w*=", e)]
        if bad:
            self.tell(tr("Переменные запуска"), tr("Нужен вид VAR=значение, а здесь: ") + " ".join(bad))
            return None
        return env + extra

    def do_main(self):
        if self.proc:
            self.do_stop()
        else:
            {"own": self._own_next, "setup": self.do_setup,
             "build": self.do_build, "play": self.do_run}[self.step]()

    def do_setup(self):
        self.start([*PORT, "setup"], "setup")

    def do_build(self):
        self.start([*PORT, "build"], "build")

    def do_run(self):
        env = self.run_env()
        if env is None or self.preparing:
            return
        try:
            stale = self.chosen_mods() and not self._built(MODS_BUILD, self.mods_stamp())
        except OSError:                     # мод пропал прямо сейчас: сборка скажет, какой
            stale = True
        if not stale and not self.hd_missing():
            return self.launch(env, MODS_BUILD if self.chosen_mods() else None)
        self.preparing = True
        self.refresh_status()

        def job():
            if self.hd_missing():           # не вышло: меню просто останется прежним
                try:
                    hd_ui.build(HD_BUILD, say=self.hd_step.emit)
                    self._remember(HD_BUILD, self.hd_stamp())
                except Exception as e:
                    print(tr("Картинки меню не увеличены: {}").format(e), file=sys.stderr)
            try:
                made = self.mods_file(), ""
            except Exception as e:          # чужой архив может сломаться где угодно
                made = None, str(e) or type(e).__name__
            try:
                self.prepared.emit((env, *made))
            except RuntimeError:            # окно уже закрыли
                pass
        threading.Thread(target=job, daemon=True).start()

    def _hd_step(self, percent):
        self.hd_percent = percent if percent < 100 else None
        self.refresh_status()

    def _prepared(self, made):
        env, base, trouble = made
        self.hd_percent = None
        self.preparing = False
        self.refresh_status()
        if trouble:
            self.tell(tr("Моды не собрались"), short(trouble, 200), tr("Играть без модов"), lambda: self.launch(env), tr("Отмена"))
        else:
            self.launch(env, base)

    def launch(self, env, base=None):
        trouble = ""
        if self.cfg["sharp_ui"] and self._built(HD_BUILD, self.hd_stamp()):
            env = [f"PS3RECOMP_HD_TEXTURES={HD_BUILD}"] + env
        if base and self.neon(base):
            env = ["MSA_NEON=1"] + env
        try:
            env = self.profile_env(base) + env
        except (OSError, ValueError, StopIteration) as e:       # без профиля играть можно, а без игры нет
            trouble = tr("Профиль не применён: {}\n").format(e)
            if base:
                env = [f"PS3_FILE_SWAP={update_file()}={base}"] + env
        self.start([*PORT, "run", str(self.cfg["seconds"]), *env], "play", {"RUN_TEE": "1"})
        if trouble:
            self.append(trouble)

    @staticmethod
    def neon(base):
        """Есть ли среди модов цвет неона: порт должен знать о нём и до захода в гараж."""
        try:
            a = mods.Psarc(base)
            return b"neon_hue" in a.read(next(n for n in a.names if n.lower() == "/ui/fe/customise_menu.xml"))
        except (OSError, ValueError, StopIteration, KeyError):
            return False

    def do_stop(self):
        if self.proc and self.proc.poll() is None:
            self.stopped = True
            self.b_main.setEnabled(False)
            self.sub.setText(tr("Останавливаю"))
            host.stop(self.proc)
            QTimer.singleShot(4000, lambda p=self.proc: p.poll() is None and host.stop(p, hard=True))

    def start(self, cmd, kind, extra_env=None):
        if self.proc:
            return
        self.log.clear()
        self.append(f"$ {' '.join(shlex.quote(c) for c in cmd)}\n")
        env = host.environment(**(extra_env or {}))
        try:
            self.proc = host.start(cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        except OSError as e:
            self.append(tr("Не удалось запустить: {}\n").format(e))
            self.message = tr("Не удалось запустить")
            self.refresh_status()
            return
        self.kind, self.stopped, self.message, self.game_rc = kind, False, "", None
        self.progress.value = 0.0
        self.nav.select(0)
        self.refresh_status()
        self.timer.start()
        threading.Thread(target=self._reader, args=(self.proc,), daemon=True).start()

    def _reader(self, p):
        for raw in iter(p.stdout.readline, b""):
            self.q.put(raw.decode("utf-8", "replace"))
        p.stdout.close()
        self.q.put(p.wait())

    def _drain(self):
        lines, rc = [], None
        try:
            for _ in range(2000):
                item = self.q.get_nowait()
                if isinstance(item, int):
                    rc = item
                    break
                lines.append(item)
        except queue.Empty:
            pass
        if lines:
            text = "".join(lines)
            self.append(text)
            self.watch(text)
        if rc is not None:
            self.finished(rc)

    def watch(self, text):
        """Из вывода на главный экран идут ход сборки и текущий fps."""
        if self.stopped:
            return
        if self.kind == "build":
            steps = re.findall(r"^\[(\d+)/(\d+)\]", text, re.M)
            if steps:
                n, total = map(int, steps[-1])
                animate(self.progress, "value", n / max(1, total), 300)
                self.sub.setText(tr("{} из {}").format(n, total))
        elif self.kind == "play":
            fps = re.findall(r"^\[shown\] ([\d.]+)", text, re.M) or (
                [] if self.cfg["between"] and self.cfg["fps_limit"] != "30" else re.findall(r"^\[fps\] ([\d.]+)", text, re.M))
            if fps:
                self.sub.setText(f"{round(float(fps[-1]))} fps")
            end = re.findall(r"port-[\d-]+\.log exit=(\d+)", text, re.M)
            if end:
                self.game_rc = int(end[-1])

    def append(self, text):
        bar = self.log.verticalScrollBar()
        at_end, pos = bar.value() >= bar.maximum() - 2, bar.value()
        cursor = self.log.textCursor()
        cursor.movePosition(cursor.MoveOperation.End)
        cursor.insertText(text)
        bar.setValue(bar.maximum() if at_end else pos)

    def finished(self, rc):
        # port.py run сам всегда кончается нулём; код игры он пишет в последней строке.
        # 124 — сработал таймер «закрыть игру через».
        code = self.game_rc if self.kind == "play" and self.game_rc is not None else rc
        failed = code not in (0, 124) and not self.stopped
        self.append(tr("\n== завершено, код {}\n").format(code))
        titles = {"play": tr("Игра закрылась с ошибкой"), "setup": tr("Подготовка не удалась"), "build": tr("Сборка не удалась")}
        self.message, what = titles[self.kind] if failed else "", self.kind
        self.proc = self.kind = None
        self.timer.stop()
        self.refresh_status()
        if self.quit_after:
            return self.close()
        if failed or self.stopped:
            self.go_on = False
        elif self.go_on and what == "setup" and self.step == "build":
            return self.do_build()
        self.go_on = False
        if self.PAGES[self.nav.index()] == tr("Установка"):
            self.fill_install()

    def open_path(self, rel):
        p = os.path.join(ROOT, rel)
        if rel == "logs":
            os.makedirs(p, exist_ok=True)
        try:
            host.show(p)
        except OSError as e:
            self.tell(tr("Не удалось открыть"), str(e))

    def _quit(self):
        self.quit_after = True
        if self.proc:
            self.do_stop()
        else:
            self.close()

    def resizeEvent(self, e):
        super().resizeEvent(e)
        if self.sheet:
            self.sheet.setGeometry(self.rect())

    def closeEvent(self, e):
        if self.proc and self.proc.poll() is None:
            e.ignore()
            if not self.quit_after:
                what = {"play": tr("Игра ещё запущена"), "setup": tr("Подготовка не закончена"), "build": tr("Сборка не закончена")}
                self.tell(what[self.kind], tr("Остановить и закрыть лаунчер?"), tr("Закрыть"), self._quit, tr("Отмена"))
            return
        if self.job:                        # недокачанное останется и продолжится
            self.job[1].set()
            self.job_thread.join(5)
        self.save_cfg()
        e.accept()


def make_app(argv):
    app = QApplication(argv)
    app.setApplicationName("MotorStorm Apocalypse")
    app.setDesktopFileName("MotorStorm-Recomp")
    app.setStyle("Fusion")
    app.setWindowIcon(QIcon(ICON))
    font = app.font()
    font.setFamilies(["Adwaita Sans", "Inter", "Segoe UI Variable Text", "Segoe UI", "Noto Sans", font.family()])
    font.setPixelSize(17)
    app.setFont(font)
    app.setFont(font, "QLabel")         # иначе тема системы даёт подписям свой размер
    pal = QPalette()
    for role, color in ((QPalette.Window, BG), (QPalette.Base, CARD), (QPalette.WindowText, TEXT), (QPalette.Text, TEXT),
                        (QPalette.PlaceholderText, MUTED), (QPalette.Highlight, WHITE), (QPalette.HighlightedText, INK)):
        pal.setColor(role, QColor(color))
    app.setPalette(pal)
    app.setStyleSheet(QSS)
    Tidy(app)
    return app


if __name__ == "__main__":
    app = make_app(sys.argv)
    window = Launcher()
    if "--settings" in sys.argv:            # открылся заново после смены языка
        window.nav.select(window.PAGES.index(tr("Настройки")))
    window.show()
    code = app.exec()
    if window.again:
        again = [sys.executable, os.path.abspath(__file__), "--settings"]
        if not host.WINDOWS:
            os.execv(sys.executable, again)
        subprocess.Popen(again)
    sys.exit(code)
