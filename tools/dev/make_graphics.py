#!/usr/bin/env python3
"""docs/hero.svg, docs/fps.svg and the cards of the credits for the README, in the launcher's colours. The numbers are measured ones: see the README's table."""
import os, sys
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BG, CARD, FIELD, LINE, MUTED, TEXT = "#060606", "#171717", "#292929", "#2c2c2c", "#b6b6b6", "#ffffff"
GREEN, BLUE, PINK, SAND, MINT = "#A8DDB5", "#8FB4F0", "#EC9FCB", "#F3DFA2", "#D4FFD4"
FONT = "font-family=\"'Google Sans','Segoe UI',Inter,'Helvetica Neue',Arial,sans-serif\""
# track, character, average fps in seconds 9-19 and 20-30 after the start, slowest single second
RUNS = [("haight_v1", 60.6, 60.6, 60), ("yerbabuena_v1", 60.5, 60.6, 60), ("haight_v3", 60.6, 60.5, 60), ("dogpatch_v2", 60.5, 60.6, 60), ("mainline_v3", 60.5, 60.4, 60),
        ("mainline_v1", 60.2, 60.3, 59), ("transbay_v1", 60.6, 60.6, 59), ("dogpatch_v1", 60.6, 60.6, 59), ("dogpatch_v4", 60.6, 60.4, 59), ("market_v1", 60.5, 60.4, 59),
        ("pier_v2", 60.6, 60.5, 59), ("yerbabuena_v2", 60.0, 60.6, 58), ("union_v4", 60.3, 60.5, 58), ("transbay_v2", 60.2, 60.6, 56), ("union_v2", 59.5, 60.6, 54),
        ("yerbabuena_v4", 60.5, 59.5, 53), ("transbay_v4", 60.2, 55.9, 52), ("interstate_v3", 56.4, 59.0, 52), ("vertigo_v2", 59.4, 60.5, 51), ("haight_v2", 59.5, 57.7, 50)]


def text(x, y, s, size, color=TEXT, weight=400, anchor="start"):
    return f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" fill="{color}" text-anchor="{anchor}">{s}</text>'


def svg(w, h, body, title):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" {FONT} role="img" aria-label="{title}"><title>{title}</title>'
            f'<rect width="{w}" height="{h}" rx="28" fill="{BG}"/>' + "".join(body) + "</svg>\n")


def hero():
    b = [f'<rect x="40" y="40" width="84" height="34" rx="17" fill="{MINT}"/>', text(82, 63, "Beta", 17, BG, 600, "middle"),
         text(38, 142, "MotorStorm Apocalypse", 54, TEXT, 600), text(40, 184, "The PlayStation 3 game as a native program for Windows and Linux", 22, MUTED)]
    tiles = [("60 fps", "on most tracks, 16 cars, 1080p", GREEN), ("144 fps", "on screen with in-between frames", BLUE), ("up to 4K", "internal resolution", PINK), ("Windows + Linux", "one launcher, Vulkan", SAND)]
    w, gap = 268, 16
    for i, (big, small, color) in enumerate(tiles):
        x = 40 + i * (w + gap)
        b += [f'<rect x="{x}" y="224" width="{w}" height="116" rx="24" fill="{CARD}"/>', f'<rect x="{x + 22}" y="248" width="34" height="8" rx="4" fill="{color}"/>',
              text(x + 22, 293, big, 28, TEXT, 600), text(x + 22, 320, small, 15, MUTED)]
    return svg(1200, 380, b, "MotorStorm Apocalypse for PC, Beta: 60 fps on most tracks, 144 on screen, up to 4K, Windows and Linux")


def fps():
    x0, x1, lo, hi, top, step = 230, 1130, 46, 61, 150, 30
    def at(v): return round(x0 + (v - lo) / (hi - lo) * (x1 - x0), 1)
    end = top + step * (len(RUNS) - 1)
    b = [text(40, 58, "Frames per second, 16 cars, 1080p, capped at 60", 24, TEXT, 600),
         f'<circle cx="48" cy="92" r="7" fill="{GREEN}"/>', text(64, 98, "average over 20 seconds of racing", 16, MUTED),
         f'<circle cx="368" cy="92" r="7" fill="{PINK}"/>', text(384, 98, "slowest single second", 16, MUTED)]
    for v in range(46, 61, 2):
        b += [f'<line x1="{at(v)}" y1="{top - 18}" x2="{at(v)}" y2="{end + 16}" stroke="{LINE}" stroke-width="{2 if v == 60 else 1}"/>', text(at(v), end + 40, v, 15, MUTED, 400, "middle")]
    for i, (name, a, c, low) in enumerate(RUNS):
        y, mean = top + i * step, (a + c) / 2
        b += [text(40, y + 5, name, 16, TEXT), f'<line x1="{at(low)}" y1="{y}" x2="{at(mean)}" y2="{y}" stroke="#4a4a4a" stroke-width="4" stroke-linecap="round"/>',
              f'<circle cx="{at(mean)}" cy="{y}" r="7" fill="{GREEN}" stroke="{BG}" stroke-width="2"/>', f'<circle cx="{at(low)}" cy="{y}" r="7" fill="{PINK}" stroke="{BG}" stroke-width="2"/>',
              text(at(low) - 16, y + 5, low, 14, MUTED, 400, "end")]
    return svg(1200, end + 66, b, "Average fps and slowest second on 20 festival tracks with 16 cars")


def person(name, role, color, lines):
    """One card of the credits; two stand side by side, so the letters are large."""
    b = [f'<circle cx="92" cy="96" r="48" fill="{color}"/>', text(92, 113, name[0].upper(), 48, BG, 700, "middle"),
         text(164, 90, name, 42, TEXT, 600), f'<rect x="164" y="108" width="{28 + round(len(role) * 10.4)}" height="38" rx="19" fill="{FIELD}"/>', text(178, 134, role, 22, color, 500),
         f'<rect x="28" y="176" width="544" height="{len(lines) * 42 + 32}" rx="24" fill="{CARD}"/>']
    for i, line in enumerate(lines):
        y = 224 + i * 42
        b += [f'<rect x="52" y="{y - 12}" width="18" height="8" rx="4" fill="{color}"/>', text(84, y, line, 23)]
    return svg(600, 176 + len(lines) * 42 + 60, b, f"{name}: {role}. " + ". ".join(lines))


PEOPLE = {"onisense": ("onisense", "author of the port", MINT, ["Created the port, up to a first menu", "Took it from 30 to 60 fps in races", "Vulkan, Windows and Linux", "The launcher and its design"]),
          "killeboi": ("Killeboi", "made it playable", PINK, ["Took it from a broken menu to races", "Menus at 60 fps", "Races at 30 fps, with a proper picture", "Fixes for videos, fonts and files"])}


def table():
    rows = ["| Track | Seconds 9-19 | Seconds 20-30 | Slowest second |", "|---|---:|---:|---:|"]
    return "\n".join(rows + [f"| {n} | {a:.1f} | {c:.1f} | {low} |" for n, a, c, low in RUNS])


if __name__ == "__main__":
    if sys.argv[1:] == ["table"]: print(table())
    else:
        for name, made in (("hero", hero()), ("fps", fps()), *(("credits-" + k, person(*v)) for k, v in PEOPLE.items())):
            with open(os.path.join(ROOT, "docs", name + ".svg"), "w", encoding="utf-8") as f: f.write(made)
