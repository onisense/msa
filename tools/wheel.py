"""The steering wheel for the launcher: reading `MotorStormRecomp --wheel-watch` and working out which axis or button the player moved.
A map is {control: source}; the sources are those of port/wheel.cpp (a<axis>:<rest>:<end>, b<button>, h<hat>:<direction>)."""
import re

import host
from tongue import tr

AXES = [("steer", tr("Руль")), ("throttle", tr("Газ")), ("brake", tr("Тормоз")), ("clutch", tr("Сцепление"))]
BUTTONS = [("cross", tr("Крестик")), ("circle", tr("Кружок")), ("square", tr("Квадрат")), ("triangle", tr("Треугольник")),
           ("l1", "L1"), ("r1", "R1"), ("l2", "L2"), ("r2", "R2"), ("l3", "L3"), ("r3", "R3"), ("select", "Select"), ("start", "Start"),
           ("up", tr("Крестовина вверх")), ("down", tr("Крестовина вниз")), ("left", tr("Крестовина влево")), ("right", tr("Крестовина вправо"))]
CONTROLS = [c for c, _ in AXES + BUTTONS]
KEY = r"[0-9A-F]{4}:[0-9A-F]{4}"
SOURCE = re.compile(r"(?:(%s)/)?(?:a(\d+):(-?\d+):(-?\d+)|b(\d+)|h(\d+):([1248]))" % KEY)
FORCES = [0, 15, 30, 50, 75, 100]
WAYS = {1: tr("вверх"), 2: tr("вправо"), 4: tr("вниз"), 8: tr("влево")}


def clean(maps):
    """What launcher.json holds -> {VID:PID: {control: source}}, without anything the game would not understand."""
    if not isinstance(maps, dict): return {}
    out = {k: {c: s for c, s in m.items() if c in CONTROLS and SOURCE.fullmatch(str(s))} for k, m in maps.items() if re.fullmatch(KEY, k) and isinstance(m, dict)}
    return {k: m for k, m in out.items() if m}


def read(text): return dict(p.split("=", 1) for p in text.split(";") if "=" in p)
def write(m): return ";".join(f"{c}={m[c]}" for c in CONTROLS if c in m)


def environment(cfg):
    if not cfg["wheel"]: return []
    return (["MSA_WHEEL=auto", f"MSA_WHEEL_FFB={cfg['wheel_force']}"] + (["MSA_WHEEL_FFB_INVERT=1"] if cfg["wheel_invert"] else [])
            + [f"MSA_WHEEL_MAP_{k.replace(':', '_')}={write(m)}" for k, m in sorted(cfg["wheel_maps"].items())])


def title(source):
    m = SOURCE.fullmatch(source or "")
    if not m: return "+"
    if m[2]: return tr("Ось {}").format(int(m[2]) + 1)
    if m[5]: return tr("Кнопка {}").format(int(m[5]) + 1)
    return tr("Стрелка {}").format(WAYS[int(m[7])])


class Devices:
    """What is plugged in and where it stands now: {VID:PID: dict(name, wheel, map, axes, buttons, hats)}."""

    def __init__(self): self.all = {}

    def feed(self, line):
        """A line of the watcher. The answer to a push comes back as (VID:PID, what went wrong)."""
        p = line.rstrip("\r\n").split("\t")
        if p[0] == "dev" and len(p) >= 8:
            self.all[p[1]] = dict(name=p[7], wheel=p[2] == "1", map=read(p[6]), axes=[], buttons=set(), hats=[])
        elif p[0] == "gone" and len(p) > 1: self.all.pop(p[1], None)
        elif p[0] == "st" and len(p) >= 5 and p[1] in self.all:
            self.all[p[1]].update(axes=[int(v) for v in p[2].split(",") if v], buttons={int(v) for v in p[3].split(",") if v}, hats=[int(v) for v in p[4].split(",") if v])
        elif p[0] == "push" and len(p) > 2: return p[1], p[2]

    def wheel(self): return next((k for k, d in self.all.items() if d["wheel"]), None)

    def value(self, main, source):
        """0..1 of a source now, None when its device is not there."""
        m = SOURCE.fullmatch(source or "")
        d = self.all.get(m[1] or main) if m else None
        if not d: return None
        if m[5]: return float(int(m[5]) in d["buttons"])
        if m[6]: return float(int(m[6]) < len(d["hats"]) and bool(d["hats"][int(m[6])] & int(m[7])))
        n, rest, end = int(m[2]), int(m[3]), int(m[4])
        return min(1.0, max(0.0, (d["axes"][n] - rest) / ((end - rest) or 1))) if n < len(d["axes"]) else None


class Catch:
    """Waits for the player to show a control. step(devices, now) -> its source once it is clear, else None.
    A pedal: pressed all the way and let go. The wheel: all the way left, then right. A button: the first one pressed."""
    FAR, STILL = 20000, 0.5

    def __init__(self, control, main, devices, now):
        self.control, self.main = control, main
        self.start = {k: (list(d["axes"]), set(d["buttons"]), list(d["hats"])) for k, d in devices.all.items()}
        self.seen, self.last, self.since = {}, {}, now

    def step(self, devices, now):
        axes = self.control in dict(AXES)
        for k, d in devices.all.items():
            where = "" if k == self.main else k + "/"
            first = self.start.setdefault(k, (list(d["axes"]), set(d["buttons"]), list(d["hats"])))
            if not axes:
                new = d["buttons"] - first[1]
                first[1].intersection_update(d["buttons"])          # let go: may be pressed for this
                if new: return f"{where}b{min(new)}"
                for h, v in enumerate(d["hats"]):
                    if v in WAYS and (h >= len(first[2]) or v != first[2][h]): return f"{where}h{h}:{v}"
                continue
            for a, v in enumerate(d["axes"]):
                base = first[0][a] if a < len(first[0]) else v
                s = self.seen.get((where, a))
                if not s:
                    # An axis nobody touched yet can read 0 instead of where its pedal stands: then its first word is the start.
                    if self.control != "steer" and abs(base) < 2000 and abs(v - base) < 500: continue
                    if self.control != "steer" and abs(base) < 2000: base = v
                    s = self.seen[where, a] = [base, base, base, 0]   # lowest, highest, the start, which way it went first
                s[0], s[1] = min(s[0], v), max(s[1], v)
                if not s[3] and abs(v - s[2]) > 8000: s[3] = 1 if v > s[2] else -1
                if self.last.get((where, a)) is None or abs(self.last[where, a] - v) > 500: self.last[where, a] = v; self.since = now
        if not axes or now - self.since < self.STILL: return None
        (where, a), s = max(self.seen.items(), key=lambda i: i[1][1] - i[1][0], default=((None, 0), [0, 0, 0, 0]))
        if s[1] - s[0] < self.FAR or where is None: return None
        at, lo, hi = self.last[where, a], s[0], s[1]
        if self.control == "steer":
            # Two ends: the first is left. It counts once the wheel has been past the middle on both sides.
            left, right = (hi, lo) if s[3] > 0 else (lo, hi)
            return f"{where}a{a}:{left}:{right}" if abs(at - left) > 0.6 * (hi - lo) else None
        rest, end = (lo, hi) if s[3] > 0 else (hi, lo)
        return f"{where}a{a}:{rest}:{end}" if abs(at - rest) < 0.15 * (hi - lo) else None


def watch(exe): return dict(args=[exe, "--wheel-watch"], **host.QUIET)
