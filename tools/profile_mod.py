#!/usr/bin/env python3
"""The launcher's own mod: the player's picture as one more multiplayer icon, the nick's colour, the draw distance.
It goes on top of every other mod. The game's own files are only read.

The game knows an icon by the name of its picture (player_icon_small_<n>.dds) and tells other players that
name. It ships 1..321; ours is the next one. The rewards table counts icons from 0, the pictures and the
ranks that unlock them from 1. Rank 1 unlocks ours."""
import os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mods
from tongue import tr

ICON = 322
ART = "/ui/art/ui_art_fe.rpk"
REWARDS = "/data/trophiesandrewards/gui_rewards_info.xml"
RANKS = "/data/trophiesandrewards/ranking_unlocks.xml"
NAME = "player_icon_%s_%d.dds"
FOLDER = "assets/ui/art/fe/playerlist/player_icon_%s/"
QUALITY = "/scripts/viewportquality.xml"
MENUS = ("/ui/fe/carrier_menus.xml", "/ui/fe/organiser.xml", "/ui/fe/playerlistoptions.xml")


# ---------------------------------------------------------------- pictures
def dxt5(rgba, size):
    """RGBA bytes of a square picture -> DXT5 blocks."""
    out = bytearray()
    for by in range(0, size, 4):
        for bx in range(0, size, 4):
            px = [tuple(rgba[o:o + 4]) for y in range(by, by + 4) for o in range((y * size + bx) * 4, (y * size + bx + 4) * 4, 4)]
            hi, lo = max(p[3] for p in px), min(p[3] for p in px)
            bits = 0
            if hi != lo:
                ramp = [hi, lo] + [((7 - i) * hi + i * lo) // 7 for i in range(1, 7)]
                for i, p in enumerate(px): bits |= min(range(8), key=lambda k: abs(ramp[k] - p[3])) << 3 * i
            out += bytes((hi, lo)) + bits.to_bytes(6, "little") + colours([p[:3] for p in px])
    return bytes(out)


def colours(px):
    """The two end colours lie along the widest channel spread; four colours, no transparency trick."""
    mid = [sum(p[c] for p in px) / 16 for c in range(3)]
    cov = [[sum((p[a] - mid[a]) * (p[b] - mid[b]) for p in px) for b in range(3)] for a in range(3)]
    axis = [1.0, 1.0, 1.0]
    for _ in range(6):
        axis = [sum(cov[a][b] * axis[b] for b in range(3)) for a in range(3)]
        top = max(map(abs, axis)) or 1.0
        axis = [v / top for v in axis]
    along = sorted(px, key=lambda p: sum(p[c] * axis[c] for c in range(3)))
    def pack(p): return round(p[0] * 31 / 255) << 11 | round(p[1] * 63 / 255) << 5 | round(p[2] * 31 / 255)
    a, b = pack(along[-1]), pack(along[0])
    if a < b: a, b = b, a
    if a == b: return struct.pack("<HHI", a, b, 0)
    def full(v): return ((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31)
    p, q = full(a), full(b)
    ramp = [p, q, tuple((2 * x + y) // 3 for x, y in zip(p, q)), tuple((x + 2 * y) // 3 for x, y in zip(p, q))]
    bits = 0
    for i, c in enumerate(px): bits |= min(range(4), key=lambda k: sum((x - y) ** 2 for x, y in zip(ramp[k], c))) << 2 * i
    return struct.pack("<HHI", a, b, bits)


# ---------------------------------------------------------------- the menu art file
class Rpk:
    """A "Resource PacK": names, one entry per picture (key, size, place, what it needs, its names), then
    the pictures. The last entry needs all the others."""
    HEAD = 0x26

    def __init__(self, data):
        self.d = data
        top, start = struct.unpack_from(">II", data, 0x1e)
        if data[:8] != b"EVOSBIG " or start != self.HEAD or data[start:start + 8] != b"EVOSBIG ":
            raise ValueError(tr("незнакомый файл картинок меню"))
        self.head = data[start:start + 0x34]
        count, _, _, n1, n2 = struct.unpack_from(">5I", self.head, 0x18)
        p = start + 0x34
        self.short, self.long = bytearray(data[p:p + n1]), bytearray(data[p + n1:p + n1 + n2])
        p += n1 + n2
        self.items = []
        for _ in range(count):
            key, size, off = struct.unpack_from(">QII", data, p); p += 16
            lists = []
            for form, w in (("Q", 8), ("I", 4), ("I", 4)):
                n, = struct.unpack_from(">H", data, p); p += 2
                lists.append(list(struct.unpack_from(">%d%s" % (n, form), data, p))); p += n * w
            self.items.append([key, data[off:off + size], *lists])
        self.tail = data[p:start + top]
        if self.tail != b"\x99" * 4: raise ValueError(tr("файл картинок меню разобран не до конца"))
        self.end = data[max(struct.unpack_from(">I", data, 0x1e)[0] + start, off + size):]

    def name(self, at): return self.short[at:self.short.index(0, at)].decode("latin1")

    def find(self, name):
        return next(i for i in self.items if any(self.name(n) == name for n in i[3]))

    def add(self, like, name, folder, pixels):
        """One more picture with the header of an existing one of the same size."""
        old = self.find(like)[1]
        if len(old) - 43 != len(pixels): raise ValueError(tr("картинка не того размера"))
        key = max(i[0] for i in self.items if i[0] >> 48 == 5) + 1
        a, b = len(self.short), len(self.long)
        self.short += name.encode() + b"\0"
        self.long += (folder + name).encode() + b"\0"
        self.items.insert(-1, [key, old[:8] + key.to_bytes(8, "big") + old[16:43] + pixels, [], [a], [b]])
        self.items[-1][2].append(key)

    def bytes(self):
        names = bytes(self.short + self.long)
        table = lambda place: b"".join(
            struct.pack(">QII", key, len(data), at) + b"".join(struct.pack(">H%d%s" % (len(l), f), len(l), *l) for f, l in zip("QII", lists))
            for (key, data, *lists), at in zip(self.items, place))
        top = 0x34 + len(names) + len(table([0] * len(self.items))) + 4
        # The pictures lie in the reverse order of the table.
        place, at = [0] * len(self.items), self.HEAD + top
        order = list(range(len(self.items) - 2, -1, -1)) + [len(self.items) - 1]
        for i in order:
            place[i] = at; at += len(self.items[i][1])
        counts = struct.pack(">5I", len(self.items), sum(len(i[3]) for i in self.items), sum(len(i[2]) for i in self.items),
                             len(self.short), len(self.long))
        head = self.head[:0x18] + counts + self.head[0x2c:]
        return b"".join([self.d[:0x1e], struct.pack(">II", top, self.HEAD), head, names, table(place), self.tail]
                        + [self.items[i][1] for i in order] + [self.end])


# ---------------------------------------------------------------- the mod
def newest(name, first):
    """A file as the game sees it: from the given archive, else from the newest update that has it."""
    for p in [first] + [mods.UPD % i for i in range(6, 0, -1)] + [mods.DISC]:
        a = first if isinstance(p, mods.Psarc) else mods.Psarc(p)
        hit = next((n for n in a.names if n.lower() == name), None)
        if hit: return hit, a.read(hit)
    raise ValueError(tr("в игре нет ") + name)


# How far things keep their detail (lod), how small they may get on the screen before they vanish (cull, a factor), how far the shadows
# reach, how short a triangle's edge may be. The last step is that of nynjardin's port, https://github.com/nynjardin/motorstorm-apocalypse-recomp
# (port/psarc_quality_max.json, MIT, see THIRD_PARTY.md).
FAR = {1: dict(lod=-1.5, cull=0.35, shadow=1.8, edge=5.0), 2: dict(lod=-3.0, cull=0.1, shadow=3.0, edge=2.5)}


def distance(text, far):
    """viewportquality.xml for a greater draw distance; the 3D television modes stay."""
    f, done = FAR[far], 0

    def put(tag, **values):
        for key, new in values.items():
            tag, n = re.subn(r'(\b%s=")([^"]*)"' % key, lambda m: '%s%s"' % (m[1], new(m[2]) if callable(new) else new), tag, count=1)
            if n != 1: raise ValueError(tr("незнакомый файл дальности прорисовки"))
        return tag

    def one(kind, **values):
        nonlocal block
        block, n = re.subn(r"<%s [^>]*>" % kind, lambda m: put(m[0], **values), block)
        if not n: raise ValueError(tr("незнакомый файл дальности прорисовки"))

    parts = re.split(r'(?=<(?:GlobalConfig|ViewportConfig) )', text)
    for i, block in enumerate(parts):
        head = re.match(r'<(\w+) numViewports="\d" videoOutputType="(2D|DualView)">', block)
        if not head: continue
        if head[1] == "GlobalConfig":
            one("ViewportScaling", variableScaling="false")
            one("Particles", LodScaleMin="1.0", LodScaleMax="1.0", EmissionRateMin="1.0", EmissionRateMax="1.0")
            one("Shadows", shadowFadeDistModifier=lambda v: "%.2f" % (float(v) * f["shadow"]))
        else:
            cull = lambda v: "%.5f" % (float(v) * f["cull"])
            one("GroupSettings", lodBias=lambda v: "%.2f" % (float(v) + f["lod"]), minimumLod="-1", cullThreshold=cull, shadowCullThreshold=cull,
                projectedTriangleLengthThreshold="%.1f" % f["edge"])
        parts[i] = block; done += 1
    if not done: raise ValueError(tr("незнакомый файл дальности прорисовки"))
    return "".join(parts)


def changes(base, small=None, large=None, colour=None, far=0):
    """{name in the game: bytes}. small and large are 32x32 and 128x128 RGBA, colour is RRGGBB, far is 0, 1 or 2."""
    out = {}
    if far:
        name, data = newest(QUALITY, base)
        out[name] = distance(data.decode("latin1"), far).encode("latin1")
    if small and large:
        name, data = newest(ART, base)
        art = Rpk(data)
        for kind, rgba, size in (("small", small, 32), ("large", large, 128)):
            art.add(NAME % (kind, 160), NAME % (kind, ICON), FOLDER % kind, dxt5(rgba, size))
        out[name] = art.bytes()
        name, data = newest(REWARDS, base)
        block = ("\t<Reward>\r\n\t\t<Type>PlayerIcon</Type>\r\n\t\t<FirstIconNumber>%d</FirstIconNumber>\r\n\t\t<LastIconNumber>%d</LastIconNumber>\r\n"
                 "\t\t<RewardBaseName>Icon</RewardBaseName>\r\n\t\t<IconBaseName>player_icon_small_</IconBaseName>\r\n"
                 "\t\t<LargeIconBaseName>player_icon_large_</LargeIconBaseName>\r\n\t</Reward>\r\n\r\n" % (ICON - 1, ICON - 1)).encode()
        at = data.rindex(b"</GUIRewards>")
        out[name] = data[:at] + block + data[at:]
        name, data = newest(RANKS, base)
        data, n = re.subn(rb"<PSNIconUnlockSelection>", b"<PSNIconUnlockSelection>%d, " % ICON, data, count=1)
        if n != 1: raise ValueError(tr("незнакомая таблица рангов"))
        out[name] = data
    if colour:
        for menu in MENUS:
            name, data = newest(menu, base)
            data, n = re.subn(rb'css_style="OrganiserTitleText"(?=[^>]*Organiser/UserName)', b'css_style="LauncherNick"', data)
            if n: out[name] = data
        name, data = newest("/ui/fecss.xml", base)
        style = re.search(rb'<Style name="OrganiserTitleText"[^>]*/>', data)
        if not style: raise ValueError(tr("не найден стиль ника"))
        mine = style[0].replace(b"OrganiserTitleText", b"LauncherNick").replace(b'colour="0xffffffff"', b'colour="0x%sff"' % colour.lower().encode())
        out[name] = data[:style.end()] + b"\r\n\t" + mine + data[style.end():]
    return out


def build(out, base=None, **what):
    base = mods.Psarc(base or mods.BASE)
    mods.pack(out, base, changes(base, **what))
