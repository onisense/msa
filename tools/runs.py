#!/usr/bin/env python3
"""Тестовые заезды из logs/lab: читает журналы, ничего не меняет и не запускает.

У заезда NAME лежат в logs/lab/NAME:
  marks      «gas <время> row <кадр>», потом раз в секунду «<секунда> <кадров всего> <тики процессора>»
  when       этапы до старта: title, list, loaded, grid
  times.csv  каждый кадр: номер, показ, микросекунд
  bench.csv  раз в секунду: fps, нагрузка процессора, SPU и видеокарты
logs/lab/plan.json — что сейчас гоняется: {"title": …, "runs": [NAME, …], "labels": {NAME: подпись}}

Без лаунчера: python3 tools/runs.py
"""
import json
import os
import re
import time
from tongue import tr

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LAB = os.path.join(ROOT, "logs", "lab")
BUILD = os.path.join(ROOT, "logs", "build.log")
DRIVE, FALL = (2, 8), (9, 13)      # секунды от газа, которые повторяются от заезда к заезду
FRESH = 6                          # секунд без записи — заезд кончился
STAGES = {None: tr("Запускается"), "title": tr("Проходит меню"), "list": tr("Выбирает трассу"), "loaded": tr("Трасса загрузилась"),
          "grid": tr("Ждёт на старте")}
TICK = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100
_cache = {}


def _lines(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return []
    return text[:text.rfind("\n") + 1].splitlines()     # недописанная последняя строка подождёт


def _cached(path, read):
    """Разбор файла заново только когда он изменился."""
    try:
        st = os.stat(path)
    except OSError:
        return read([])
    key = st.st_mtime_ns, st.st_size
    if _cache.get(path, (None,))[0] != key:
        _cache[path] = key, read(_lines(path))
    return _cache[path][1]


def _marks(lines):
    """(кадр в момент газа, fps по секундам, занято ядер по секундам)."""
    first, rows = None, []
    for l in lines:
        m = re.match(r"gas \S+ row (\d+)", l)
        if m:
            first = int(m[1])
        elif re.match(r"\d+ \d+ \d+$", l):
            rows.append([int(x) for x in l.split()])
    if first is None:
        return None, [], []
    done = [first] + [r[1] for r in rows]
    fps = [b - a for a, b in zip(done, done[1:])]
    cores = [(b[2] - a[2]) / TICK for a, b in zip(rows, rows[1:])]
    return first, fps, cores


def _bench(lines):
    rows = []
    for l in lines:
        try:
            v = [float(x) for x in l.split(",")]
        except ValueError:
            continue
        if len(v) >= 11:
            rows.append(dict(zip(("at", "screen", "fps", "worst", "cores", "main", "render", "spu", "gpu", "watts", "mhz"), v)))
    return rows


def _times(lines):
    out = []
    for l in lines:
        p = l.split(",")
        if len(p) == 3 and p[2].isdigit():
            out.append(int(p[2]) / 1000)
    return out


def stutters(ms, first=0):
    """То же правило, что у панели в игре: кадр от 33,3 мс и в 1,8 раза дольше обычного для соседей."""
    n = 0
    for i in range(first, len(ms)):
        if ms[i] >= 33.3:
            near = sorted(ms[max(first, i - 31):i])
            n += len(near) >= 5 and ms[i] >= 1.8 * near[len(near) // 2]
    return n


def mean(fps, span):
    """Средний fps за секунды span; None, пока они не проехали целиком."""
    part = fps[span[0]:span[1] + 1]
    return sum(part) / len(part) if len(part) == span[1] - span[0] + 1 else None


def plan(lab=LAB):
    try:
        with open(os.path.join(lab, "plan.json"), encoding="utf-8") as f:
            p = json.load(f)
        return {"title": str(p.get("title", "")), "runs": [str(x) for x in p.get("runs", [])],
                "labels": {str(k): str(v) for k, v in p.get("labels", {}).items()}}
    except (OSError, ValueError, AttributeError, TypeError):
        return {"title": "", "runs": [], "labels": {}}


def load(name, lab=LAB, now=None):
    d = os.path.join(lab, name)
    touched = 0
    for f in ("bench.csv", "times.csv", "marks", "port.log"):
        try:
            touched = max(touched, os.stat(os.path.join(d, f)).st_mtime)
        except OSError:
            pass
    first, fps, cores = _cached(os.path.join(d, "marks"), _marks)
    ms = _cached(os.path.join(d, "times.csv"), _times)
    when = _cached(os.path.join(d, "when"), lambda ls: [l.split()[0] for l in ls if l.split()])
    live = touched > 0 and (now or time.time()) - touched < FRESH
    stage = None
    if live:
        stage = tr("Едет, {}-я секунда").format(len(fps)) if first is not None else STAGES.get(when[-1] if when else None, tr("Проходит меню"))
        if first is not None and FALL[0] <= len(fps) <= FALL[1]:
            stage = tr("Обвал, {}-я секунда").format(len(fps))
    key = "stutters", d
    if first is not None and _cache.get(key, (None,))[0] != len(ms):
        _cache[key] = len(ms), stutters(ms, first)
    return {"name": name, "when": touched, "live": live, "stage": stage, "fps": fps, "cores": cores,
            "bench": _cached(os.path.join(d, "bench.csv"), _bench), "drive": mean(fps, DRIVE), "fall": mean(fps, FALL),
            "stutters": _cache[key][1] if first is not None else None}


def build(log=BUILD, now=None):
    """(готово, всего), пока идёт сборка порта, иначе None."""
    try:
        if (now or time.time()) - os.stat(log).st_mtime > 90:
            return None
    except OSError:
        return None
    for l in reversed(_cached(log, lambda ls: ls[-60:])):
        m = re.match(r"\[(\d+)/(\d+)\]", l)
        if m:
            return (int(m[1]), int(m[2])) if m[1] != m[2] and "Linking CXX executable" not in l else None
    return None


def listing(lab=LAB, now=None, older=12):
    """{'plan', 'runs' по плану, 'older' — прежние заезды, 'live' — тот, что едет сейчас}."""
    p = plan(lab)
    runs = [load(n, lab, now) for n in p["runs"]]
    try:
        rest = [e for e in os.scandir(lab) if e.is_dir() and e.name not in p["runs"]]
        rest = sorted(rest, key=lambda e: -e.stat().st_mtime)[:4 * older]
    except OSError:
        rest = []
    old = [r for r in (load(e.name, lab, now) for e in rest) if r["live"] or r["drive"] is not None]
    old.sort(key=lambda r: -r["when"])
    live = [r for r in runs + old if r["live"]]
    for r in runs + old:
        r["label"] = p["labels"].get(r["name"], r["name"])
    return {"plan": p, "runs": runs, "older": old[:older], "live": max(live, key=lambda r: r["when"]) if live else None}


if __name__ == "__main__":
    a = listing()
    print(a["plan"]["title"] or tr("Плана нет"), tr("| сборка"), build() or tr("не идёт"))
    for r in a["runs"] + a["older"]:
        show = lambda v: "  -" if v is None else f"{v:.1f}"
        print(tr("{:44s} езда {}  обвал {}  статтеры {}  {}").format(r['label'][:44], show(r['drive']), show(r['fall']), r['stutters'], r['stage'] or ''))
