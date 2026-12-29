#!/usr/bin/env python3
"""The launcher's pictures for the README: make_shots.py DIR. English, with settings and mods of its own: nothing of the person who runs it."""
import os, sys, tempfile, time, zipfile
os.environ.update(QT_QPA_PLATFORM="offscreen", QT_SCALE_FACTOR="1.5", MSA_LAUNCHER_LANG="en")
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
import launcher as L

out, tmp = sys.argv[1], tempfile.mkdtemp()
L.CFG = os.path.join(tmp, "launcher.json")
L.AVATAR, L.PROFILE_MOD, L.MODS_BUILD = (os.path.join(tmp, n) for n in ("avatar.png", "p.psarc", "m.psarc"))
L.list_gpus = lambda: ["NVIDIA GeForce RTX 4060 Laptop GPU"]
L.next_step = lambda *_: ("play", [])
L.mods.FOLDER = os.path.join(tmp, "mods")
L.mods.NOTES = os.path.join(tmp, "mods.json")
os.mkdir(L.mods.FOLDER)
for name, files in (("Tuned handling.zip", ["vehicles/vehicledefs.xml"]), ("Neon wheels.zip", ["ui/be/hud_definition.xml"]), ("Orange boost flames.zip", ["vehicles/monster41.rpk"]),
                    ("Night festival.zip", ["liveryeditor/swapgroups/sc50.cfg", "vehicles/monster41.rpk"])):
    with zipfile.ZipFile(os.path.join(L.mods.FOLDER, name), "w") as z:
        for f in files: z.writestr(f, name)
app = L.make_app([])
L.Launcher.PAGES = tuple(p for p in L.Launcher.PAGES if p != "Dev")
w = L.Launcher()
w.resize(1200, 820)
w.show()


def wait(s):
    end = time.time() + s
    while time.time() < end: app.processEvents(); time.sleep(0.005)


for page, name, down in (("Settings", "settings", 0), ("Mods", "mods", 0), ("Install", "setup", 0), ("Servers", "servers", 0), ("Settings", "controls", 1)):
    i = w.PAGES.index(page) if page in w.PAGES else None
    if i is None: sys.exit(f"no page {page}: {w.PAGES}")
    w.nav.select(i); wait(2.0 if page == "Mods" else 0.8)
    if page == "Mods":
        for n in ("Tuned handling.zip", "Neon wheels.zip", "Night festival.zip"): w.mod_rows[n][1].click()
        wait(0.6)
    if down: next(t for t in w.pages.currentWidget().findChildren(L.Segmented) if t.isVisible()).select(1); wait(0.8)
    w.grab().save(os.path.join(out, f"launcher-{name}.png"))
