#!/usr/bin/env python3
"""Language of the launcher. The texts in the code are Russian; tools/lang/<code>.json turns them into another language.

A new language is one more file there: {"": "its own name", "русский текст": "translation", ...}. A text that is missing stays Russian.
The language is chosen once, at the start: "lang" of launcher.json, else the system's (Russian for a Russian system, English for the rest)."""
import json, locale, os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FOLDER = os.path.join(ROOT, "tools", "lang")
OWN = "ru"


def _read(path):
    try:
        with open(path, encoding="utf-8") as f: d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError): return {}


def languages():
    """[(code, its own name)]"""
    files = sorted(f[:-5] for f in os.listdir(FOLDER) if f.endswith(".json")) if os.path.isdir(FOLDER) else []
    return [(OWN, "Русский")] + [(c, str(_read(os.path.join(FOLDER, c + ".json")).get("") or c)) for c in files]


def system():
    for name in ("LC_ALL", "LC_MESSAGES", "LANG"):
        if os.environ.get(name): return os.environ[name][:2].lower()
    if os.name == "nt":
        import ctypes
        return (locale.windows_locale.get(ctypes.windll.kernel32.GetUserDefaultUILanguage()) or "en")[:2].lower()
    return (locale.getlocale()[0] or "")[:2].lower()


def pick(wanted=None):
    known = [c for c, _ in languages()]
    wanted = wanted or os.environ.get("MSA_LAUNCHER_LANG") or _read(os.path.join(ROOT, "launcher.json")).get("lang")
    return next((c for c in (wanted, system(), "en") if c in known), OWN)


CODE = pick()
TABLE = _read(os.path.join(FOLDER, CODE + ".json")) if CODE != OWN else {}


def tr(text):
    return TABLE.get(text) or text


def tr_line(text):
    """The same for «text: name», where only the text is known in advance."""
    head, colon, tail = text.partition(": ")
    return TABLE.get(text) or (tr(head + colon) + tail if colon else text)


def plural(n, one, few, many):
    if CODE != OWN: return f"{n} {one if n == 1 else many}"
    return f"{n} {one if n % 10 == 1 and n % 100 != 11 else few if n % 10 in (2, 3, 4) and n % 100 not in (12, 13, 14) else many}"


def decimal(text):
    """1.5 -> 1,5 where people write it so."""
    return text.replace(".", ",") if CODE == OWN else text
