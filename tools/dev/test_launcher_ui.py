#!/usr/bin/env python3
"""Launcher tests. Offscreen: no window appears, the game is never launched, launcher.json is not touched."""
import ast
import hashlib
import json
import os
import re
from pathlib import Path
import struct
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
import zipfile

os.environ["QT_QPA_PLATFORM"] = "offscreen"
os.environ["MSA_LAUNCHER_LANG"] = "ru"             # the tests press buttons by their Russian names
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import launcher
from PySide6.QtCore import QEvent, QPoint, QPointF, Qt
from PySide6.QtGui import QMouseEvent, QWheelEvent
from PySide6.QtTest import QTest

APP = launcher.make_app([])


def script(code): return [sys.executable, "-c", "import sys, time; " + code]


def alive(pid):
    if launcher.host.WINDOWS:
        import ctypes
        k = ctypes.windll.kernel32
        k.OpenProcess.restype = ctypes.c_void_p
        h, code = k.OpenProcess(0x1000, False, pid), ctypes.c_ulong()
        ok = h and k.GetExitCodeProcess(ctypes.c_void_p(h), ctypes.byref(code)) and code.value == 259
        if h: k.CloseHandle(ctypes.c_void_p(h))
        return bool(ok)
    try:
        with open(f"/proc/{pid}/stat") as f: return f.read().rsplit(")", 1)[1].split()[0] not in "ZX"
    except OSError: return False


class LauncherTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.cfg = Path(folder.name, "launcher.json")
        for name, value in (("CFG", str(self.cfg)), ("list_gpus", lambda: ["0: Test GPU"]),
                            ("next_step", lambda: ("play", [])), ("AVATAR", str(Path(folder.name, "me", "avatar.png"))),
                            ("PROFILE_MOD", str(Path(folder.name, "me", "ms3patchv0106.psarc")))):
            p = patch.object(launcher, name, value)
            p.start()
            self.addCleanup(p.stop)
        self.top = Path(folder.name)
        game = self.top / "game"
        (game / "USRDIR").mkdir(parents=True)
        (game / "PARAM.SFO").write_bytes(b"the game's own")
        (game / "USRDIR" / "ms3patchv0106.psarc").write_bytes(b"update")
        (self.top / "me").mkdir()
        self.redrawn = []                   # the real thing keeps every core busy for minutes
        def redraw(out, say=lambda n: None):
            self.redrawn.append(out); say(50); Path(out).write_bytes(b"pictures"); say(100)
        p = patch.object(launcher.hd_ui, "build", redraw); p.start(); self.addCleanup(p.stop)
        for module, name, value in ((launcher, "MODS_BUILD", self.top / "me" / "mods.psarc"), (launcher, "HD_BUILD", self.top / "me" / "hd_ui.bin"), (launcher.mods, "FOLDER", self.top / "mods"),
                                    (launcher.mods, "NOTES", self.top / "cache" / "mods.json"), (launcher.dlc, "GAME", game),
                                    (launcher, "SERVER_ART", self.top / "servers"), (launcher.rpcn, "ACCOUNT", self.top / "rpcn" / "account"),
                                    (launcher.rpcn, "HOST", "127.0.0.1:1"),      # no test may reach the real one
                                    (launcher.dlc, "STATE", self.top / "dlc.json"), (launcher.dlc, "EXDATA", self.top / "exdata")):
            p = patch.object(module, name, str(value))
            p.start()
            self.addCleanup(p.stop)
        p = patch.object(launcher.rpcn, "rpcs3_file", lambda: None); p.start(); self.addCleanup(p.stop)

    def window(self, redrawn=True, **saved):
        self.cfg.write_text(json.dumps(saved))
        w = launcher.Launcher()
        if redrawn:                         # the menu pictures are there already
            Path(launcher.HD_BUILD).write_bytes(b"pictures")
            w._remember(launcher.HD_BUILD, w.hd_stamp())
        self.addCleanup(w.deleteLater)
        w.show()
        QTest.qWait(150)
        return w

    def wait_end(self, w, ms=8000):
        for _ in range(ms // 50):
            if not w.proc:
                return
            QTest.qWait(50)
        self.fail("process did not end")

    def test_old_config_is_kept(self):
        w = self.window(fps_limit="120", extra="EXAMPLE=1", custom="retained", gpu="3: Test GPU")
        self.assertEqual(w.cfg["fps_limit"], "120")
        self.assertEqual(w.cfg["custom"], "retained")
        self.assertEqual(w.cfg["resolution"], "1080")
        self.assertEqual(w.cfg["gpu"], "0: Test GPU")          # the same card under a new number
        env = w.run_env()
        for item in ("EXAMPLE=1", "PS3RECOMP_FRAME_GEN=120", "PS3_FPS_LIMIT=60", "PS3RECOMP_VK_DEVICE=Test GPU", "PS3RECOMP_RES_HEIGHT=1080"):
            self.assertIn(item, env)

    def test_languages(self):
        w = self.window()
        self.assertFalse([e for e in w.run_env() if e.startswith("PS3_LANG")])       # the system's own
        w.game_lang._pick("de")
        self.assertIn("PS3_LANG=de", w.run_env())
        self.assertEqual(json.loads(self.cfg.read_text())["game_lang"], "de")
        self.assertFalse([e for e in self.window(game_lang="xx").run_env() if e.startswith("PS3_LANG")])
        # Busy: nothing is interrupted, the choice waits.
        w.preparing = True
        w.lang.select(1)
        self.assertEqual((w.again, w.isVisible(), json.loads(self.cfg.read_text())["lang"]), (False, True, "en"))
        w.sheet.close_()
        w.preparing = False
        w.lang.select(0)
        self.assertTrue(w.isVisible())
        w.lang.select(1)
        QTest.qWait(500)
        self.assertEqual((w.again, w.isVisible(), json.loads(self.cfg.read_text())["lang"]), (True, False, "en"))

    def test_every_text_is_translated(self):
        """Each Russian text of the code goes through tr() and each language file has it, with the same places for values."""
        root = Path(launcher.ROOT)
        cyrillic = re.compile("[А-Яа-яЁё]")
        plain = {launcher.NO_LIMIT, launcher.AUTO, "Русский"}                             # values of launcher.json and a name
        noted = {"Внутри нет файлов для этой игры", "В игре несколько файлов с таким именем, нужен архив с папками",
                 "В игре нет файла с таким именем", "Не найдено: ", "Файл не читается"}  # kept in cache/mods.json, translated when shown
        used = set(noted)
        for f in [root / "launcher.py"] + [root / "tools" / (n + ".py") for n in "mods dlc game_setup profile_mod rpcn runs saves hd_ui wheel".split()]:
            tree = ast.parse(f.read_text())
            fine = {id(n.body[0].value) for n in ast.walk(tree) if isinstance(n, (ast.Module, ast.FunctionDef, ast.ClassDef)) and n.body and isinstance(n.body[0], ast.Expr)}
            for n in ast.walk(tree):
                if isinstance(n, ast.Call) and getattr(n.func, "id", "") == "tr" and isinstance(n.args[0], ast.Constant):
                    fine.add(id(n.args[0])); used.add(n.args[0].value)
            for n in ast.walk(tree):
                if isinstance(n, ast.Constant) and isinstance(n.value, str) and cyrillic.search(n.value) and id(n) not in fine:
                    self.assertIn(n.value, plain | noted, f"{f.name}:{n.lineno}")
        for code, _ in launcher.tongue.languages()[1:]:
            table = json.loads((root / "tools" / "lang" / (code + ".json")).read_text())
            self.assertEqual(used - set(table), set())
            self.assertEqual(set(table) - used, {""})
            for k, v in table.items():
                self.assertEqual(sorted(re.findall(r"{[^}]*}|%[sd]", k)), sorted(re.findall(r"{[^}]*}|%[sd]", v)), k)
                self.assertTrue(v and not cyrillic.search(v), k)

    def test_bad_values_fall_back(self):
        w = self.window(fps_limit="77", resolution="5")
        self.assertIn("PS3_FPS_LIMIT=60", w.run_env())
        self.assertIn("PS3RECOMP_RES_HEIGHT=1080", w.run_env())

    def test_controls_change_the_environment_and_are_saved(self):
        w = self.window()
        for i, (height, _) in enumerate(launcher.RESOLUTIONS):
            w.res.select(i)
            self.assertIn(f"PS3RECOMP_RES_HEIGHT={height}", w.run_env())
        # Drawn in between: the window's rate and the game's own are two things.
        for i, (fps, _) in enumerate(launcher.FPS_LIMITS):
            w.fps.select(i)
            env = w.run_env()
            gen = [e for e in env if e.startswith("PS3RECOMP_FRAME_GEN=")]
            self.assertEqual(gen, {"30": [], launcher.NO_LIMIT: [f"PS3RECOMP_FRAME_GEN={w.screen_hz()}"]}.get(fps, [f"PS3RECOMP_FRAME_GEN={fps}"]))
            self.assertIn("PS3_FPS_LIMIT=30" if fps == "30" else "PS3_FPS_LIMIT=60", env)
            self.assertEqual("PS3RECOMP_FRAME_GEN_AHEAD=1" in env, fps != "30")
        w.switches["between"].click()
        self.assertIn("PS3_FPS_LIMIT=0", w.run_env())
        self.assertFalse([e for e in w.run_env() if "FRAME_GEN" in e])
        self.assertIn("PS3RECOMP_VK_FPS_HUD=2", w.run_env())
        w.switches["bench"].click()
        self.assertFalse([e for e in w.run_env() if "FPS_HUD" in e])
        w.switches["bench"].click()
        w.nav.select(w.PAGES.index("Настройки"))
        QTest.qWait(300)
        QTest.mouseClick(w.switches["fps_hud"], Qt.LeftButton)
        QTest.mouseClick(w.switches["ssao"].parentWidget(), Qt.LeftButton)      # the row, not the switch
        w.smooth.select(0)
        self.assertFalse(w.switches["bench"].isEnabled())
        self.assertNotIn("PS3RECOMP_VK_FPS_HUD=2", w.run_env())
        for item in ("PS3RECOMP_VK_FPS_HUD=0", "MSA_SSAO=0", "MSA_MLAA=0"):
            self.assertIn(item, w.run_env())
        saved = json.loads(self.cfg.read_text())
        self.assertEqual((saved["resolution"], saved["fps_hud"], saved["ssao"]), ("2160", False, False))

    def test_picture_choices(self):
        w = self.window(edges=False)                       # the switch there was before
        self.assertEqual(w.cfg["smooth"], "off")
        self.assertEqual({"PS3RECOMP_AA=off", "MSA_MLAA=0"} - set(w.run_env()), set())
        for i, (v, _) in enumerate(launcher.SMOOTH):
            w.smooth.select(i)
            self.assertEqual([e for e in w.run_env() if e.startswith("PS3RECOMP_AA=")], [] if v == "edges" else ["PS3RECOMP_AA=" + v])
        for i, (v, _) in enumerate(launcher.ASPECTS):
            w.aspect.select(i)
            self.assertEqual([e for e in w.run_env() if "ASPECT" in e], [] if v == "16:9" else ["PS3RECOMP_ASPECT=" + v])
        saved = json.loads(self.cfg.read_text())
        self.assertEqual((saved["smooth"], saved["aspect"], "edges" in saved), ("fsr", "auto", False))
        w = self.window(smooth="x", aspect=5, far="much", wheel_force=99, wheel_maps={"046D:C29B": {"steer": "bad", "cross": "b3"}, "x": {}})
        self.assertEqual([w.cfg[k] for k in ("smooth", "aspect", "far", "wheel_force", "wheel_maps")], ["edges", "16:9", 0, 30, {"046D:C29B": {"cross": "b3"}}])

    def test_draw_distance(self):
        built = []
        w = self.window()
        with patch.object(launcher.profile_mod, "build", lambda out, **what: (built.append(what), Path(out).write_bytes(b"x"))):
            self.assertEqual(w.profile_env(), [])
            w.far.select(2)
            self.assertTrue(w.profile_env()[-1].endswith("=" + launcher.PROFILE_MOD))
            w.profile_env()
            w.far.select(1)
            w.profile_env()
        self.assertEqual([b["far"] for b in built], [2, 1])
        text = """<?xml version="1.0" ?><ViewportQuality>
<GlobalConfig numViewports="1" videoOutputType="2D"><ViewportScaling variableScaling="true" /><Particles LodScaleMin="0.4" LodScaleMax="1.0" EmissionRateMin="0.5" EmissionRateMax="1.0" /><Shadows shadowFadeDistModifier="0.8" /></GlobalConfig>
<GlobalConfig numViewports="1" videoOutputType="3D"><Shadows shadowFadeDistModifier="0.8" /></GlobalConfig>
<ViewportConfig numViewports="4" videoOutputType="2D"><GroupSettings lodBias="1" minimumLod="2" cullThreshold="0.02" shadowCullThreshold="0.01" projectedTriangleLengthThreshold="10.0" projectedTriangleLengthThresholdZPass="8.0"/></ViewportConfig></ViewportQuality>"""
        out = launcher.profile_mod.distance(text, 2)
        for item in ('variableScaling="false"', 'shadowFadeDistModifier="2.40"', 'lodBias="-2.00" minimumLod="-1" cullThreshold="0.00200" shadowCullThreshold="0.00100" projectedTriangleLengthThreshold="2.5" projectedTriangleLengthThresholdZPass="8.0"',
                     'videoOutputType="3D"><Shadows shadowFadeDistModifier="0.8"'):
            self.assertIn(item, out)
        self.assertRaises(ValueError, launcher.profile_mod.distance, "<other/>", 1)

    def test_wheel(self):
        w = self.window()
        self.assertFalse([e for e in w.run_env() if "WHEEL" in e])
        w.switches["wheel"].click()
        w.wheel_force.select(3)
        self.assertEqual([e for e in w.run_env() if "WHEEL" in e], ["MSA_WHEEL=auto", "MSA_WHEEL_FFB=50"])
        # A made-up watcher: says what the test writes into a file and repeats what it is told.
        said, told = self.top / "said", self.top / "told"
        said.write_text("dev\t0EB7:0020\t1\t4\t20\t1\tsteer=a0:-32768:32767;cross=b0\tTest wheel\nst\t0EB7:0020\t0,0,0,0\t\t0\n")
        code = ("import threading\n"
                f"def back():\n for l in sys.stdin: open({str(told)!r}, 'a').write(l); print('push\\t0EB7:0020\\t', flush=True)\n import os; os._exit(0)\n"
                f"threading.Thread(target=back).start()\nf = open({str(said)!r})\n"
                "while True:\n l = f.readline()\n print(l, end='', flush=True) if l else time.sleep(.01)")
        with patch.object(launcher.wheel, "watch", lambda exe: {"args": script("exec(%r)" % ("import sys, time\n" + code))}), patch.object(launcher, "EXE", __file__):
            w.ask_wheel()
        s = w.sheet
        def say(*lines):
            with open(said, "a") as f:
                for l in lines: f.write("st\t0EB7:0020\t" + l + "\n")
        def until(what):
            for _ in range(200):
                if what(): return
                QTest.qWait(25)
            self.fail(s.note.text())
        until(lambda: s.key == "0EB7:0020")
        self.assertEqual((s.caps["steer"].text(), s.caps["cross"].text(), s.caps["throttle"].text()), ("Ось 1", "Кнопка 1", "+"))
        self.assertIn("Покажи педали", s.note.text())
        s.caps["throttle"].click()                         # reads 0 until it is touched, rests at the top
        for v in (31000, 10000, -32000): say(f"0,{v},0,0\t\t0"); QTest.qWait(60)
        QTest.qWait(700)
        self.assertEqual(s.caps["throttle"].text(), "…")   # still pressed: not known yet
        say("0,32767,0,0\t\t0")
        until(lambda: s.caps["throttle"].text() == "Ось 2")
        s.caps["square"].click(); say("0,32767,0,0\t7\t0")
        until(lambda: s.caps["square"].text() == "Кнопка 8")
        s.caps["up"].click(); say("0,32767,0,0\t\t1")
        until(lambda: s.caps["up"].text() == "Стрелка вверх")
        s.caps["steer"].click()
        for v in (20000, 32767, 0, -32768): say(f"{v},32767,0,0\t\t0"); QTest.qWait(60)      # left is the higher end here
        until(lambda: s.caps["steer"].text() == "Ось 1")
        s.b_push.click()
        until(lambda: told.exists() and "Толчок отправлен" in s.note.text())
        self.assertEqual(told.read_text(), "push 0EB7:0020 40 0\n")
        s.invert.click()
        proc = s.proc
        s.close_()
        self.assertIsNotNone(proc.poll())
        self.assertIn("MSA_WHEEL_FFB_INVERT=1", w.run_env())
        self.assertIn("MSA_WHEEL_MAP_0EB7_0020=steer=a0:32767:-32768;throttle=a1:32767:-32000;square=b7;up=h0:1", w.run_env())
        self.assertEqual(json.loads(self.cfg.read_text())["wheel_maps"]["0EB7:0020"]["square"], "b7")

    def test_keys_can_be_bound_anew(self):
        w = self.window()
        self.assertFalse([e for e in w.run_env() if e.startswith("PAD_KEYS")])
        w.nav.select(w.PAGES.index("Настройки"))
        QTest.qWait(300)
        def bind(name, i, act):
            w.keys[name][i].click()
            self.assertIsNotNone(w.sheet)
            act(w.sheet)
            self.assertIsNone(w.sheet)
        bind("square", 0, lambda s: QTest.keyClick(s, Qt.Key_Tab))                  # Tab was Select's: they trade
        self.assertEqual((w.cfg["keys"]["square"][0], w.cfg["keys"]["select"][0]), ("k43", "k9"))
        self.assertEqual((w.keys["square"][0].text(), w.keys["select"][0].text()), ("Tab", "F"))
        bind("l1", 1, lambda s: QTest.mouseClick(s, Qt.MiddleButton, pos=s.rect().topLeft()))
        self.assertEqual(w.cfg["keys"]["l1"], ["k20", "m2"])
        bind("r1", 1, lambda s: QTest.keyClick(s, Qt.Key_Shift))                    # Shift alone
        self.assertEqual(w.cfg["keys"]["r1"][1], "k225")
        def with_shift(s):
            QTest.keyPress(s, Qt.Key_Shift); QTest.keyClick(s, Qt.Key_G, Qt.ShiftModifier)
        bind("up", 1, with_shift)
        self.assertEqual(w.cfg["keys"]["up"][1], "s10")
        bind("circle", 0, lambda s: QTest.keyClick(s, Qt.Key_Escape))               # Esc binds, it does not cancel
        self.assertEqual(w.cfg["keys"]["circle"][0], "k41")
        w.keys["down"][0].click()
        for key in (Qt.Key_F9, Qt.Key_F10, Qt.Key_F11):
            QTest.keyClick(w.sheet, key)
        self.assertIsNotNone(w.sheet)                                               # taken by full screen
        next(b for b in w.sheet.findChildren(launcher.Pill) if b.text() == "Отмена").click()
        self.assertEqual(w.cfg["keys"]["down"][0], "k81")
        w.keys["down"][0].click()
        next(b for b in w.sheet.findChildren(launcher.Pill) if b.text() == "Убрать").click()
        env = next(e for e in w.run_env() if e.startswith("PAD_KEYS="))
        for item in ("square=k43", "l1=k20,m2", "r1=k8,k225", "up=k82,s10", "down=/", "gas=m1,s26"):
            self.assertIn(item, env)
        self.assertEqual(json.loads(self.cfg.read_text())["keys"]["l1"], ["k20", "m2"])
        w.b_keys.click()
        self.assertFalse([e for e in w.run_env() if e.startswith("PAD_KEYS")])

    def test_keyboard_picture_and_schemes(self):
        """What a button does in a race depends on the scheme chosen in the game; every button is on the page in each of them."""
        w = self.window(keys={"cross": ["k6", ""]})
        self.assertEqual(w.cfg["keys"]["r3"], ["", ""], "a new action takes no key that is in use")
        w = self.window()
        w.nav.select(w.PAGES.index("Настройки"))
        w.tabs.select(1)
        QTest.qWait(500)
        for scheme, _ in launcher.SCHEMES:
            w.scheme._pick(scheme)
            QTest.qWait(30)
            self.assertEqual(sorted(w.keys), sorted(n for n, _, _ in launcher.ACTIONS), scheme)
            self.assertTrue(w.scheme.isVisibleTo(w) and w.b_keys.isVisibleTo(w))
            w.grab()
        self.assertEqual(w.key_text["l1"], "Обзор влево")
        w.scheme._pick("New")
        self.assertEqual((w.key_text["l1"], w.key_text["square"], w.cfg["scheme"]), ("Ручник", "Удар влево", "New"))
        pad = w.key_map
        at = {c: r.center().toPoint() for c, r in pad.shapes()[0]}
        self.assertEqual([pad.code_at(QPointF(at[c])) for c in ("k44", "m1", "k82")], ["k44", "m1", "k82"])
        self.assertEqual(pad.owner_of("k44")[0], "cross")
        there = QPointF(at["k44"])
        APP.sendEvent(pad, QMouseEvent(QEvent.MouseMove, there, pad.mapToGlobal(there), Qt.NoButton, Qt.NoButton, Qt.NoModifier))
        self.assertTrue(w.key_rows["cross"].lit)
        with patch.object(launcher.QMenu, "popup"):             # nothing is shown, the entries are pressed by hand
            def menu(code):
                QTest.mouseClick(pad, Qt.LeftButton, pos=at[code])
                return {a.text(): a for part in w.action_menu.actions() for a in ([part] if not part.menu() else part.menu().actions())}
            menu("k10")["Ускорение"].trigger()                  # a free key: second place
            self.assertEqual(w.cfg["keys"]["cross"], ["k44", "k10"])
            menu("k26")["Ускорение"].trigger()                  # both places taken: the second one goes
            self.assertEqual((w.cfg["keys"]["cross"], w.cfg["keys"]["lean_forward"], w.cfg["keys"]["gas"]), (["k44", "k26"], ["", ""], ["m1", "s26"]))
            menu("k26")["Убрать"].trigger()                     # the key and the key with Shift
            self.assertEqual((w.cfg["keys"]["cross"], w.cfg["keys"]["gas"]), (["k44", ""], ["m1", ""]))
            w.action_menu = None
            QTest.mouseClick(pad, Qt.LeftButton, pos=at["k66"])     # F9 is the launcher's own
            self.assertIsNone(w.action_menu)

    def test_installing_the_game(self):
        """From an empty folder to a build with one button; the steps that need the player's files stop and say so."""
        g, done, stop = launcher.game_setup, {"disc": False, "version": "", "secret": ["EBOOT.elf"]}, []
        def copy(path, say, halt):
            say("Копирую игру: 1 ГБ из 2 ГБ", 0.5)
            if path == "bad":
                raise g.SetupError("здесь нет игры")
            done["disc"] = True
        def update(want, say, halt):
            say("Скачиваю 1.01", 0.1)
            while stop and not halt():
                time.sleep(0.01)
            if halt():
                raise g.Stopped
            done["version"] = want
        def firmware(pup, rpcs3, say, halt):
            done["secret"] = []
        def step():
            return ("own", ["Файлы диска"]) if done["secret"] else ("setup", ["x"]) if "setup" not in started else ("build", ["y"])
        started = []
        def wait(w):
            end = time.time() + 5
            while (w.job or w.proc) and time.time() < end:
                APP.processEvents(); time.sleep(0.005)
            APP.processEvents()
        for name, value in (("disc_state", lambda: "game" if done["disc"] else None), ("version", lambda: done["version"]), ("firmware_state", lambda: done["secret"]),
                            ("missing_tools", lambda: []), ("copy_disc", copy), ("update", update), ("firmware", firmware)):
            p = patch.object(g, name, value); p.start(); self.addCleanup(p.stop)
        for name, value in (("next_step", step), ("EXE", str(self.top / "nothing"))):
            p = patch.object(launcher, name, value); p.start(); self.addCleanup(p.stop)
        p = patch.object(launcher.saves, "running", lambda: False); p.start(); self.addCleanup(p.stop)
        w = self.window()
        self.assertEqual((w.b_main.text(), w.title.text()), ("Установить", "Нужно установить игру"))
        w.b_main.click()                                        # the first press opens the page
        self.assertEqual(w.PAGES[w.nav.index()], "Установка")
        self.assertEqual(w.steps_head.text(), "Готово 1 из 5")
        self.assertFalse(w.b_make.isEnabled())
        folder = lambda path: patch.object(launcher.QFileDialog, "getExistingDirectory", return_value=path)
        with folder("bad"):
            w.b_main.click()
        wait(w)
        self.assertEqual(w.sheet.findChild(launcher.QLabel, "title").text(), "Не получилось скопировать игру")
        w.sheet.close_()
        stop.append(1)
        with folder("good"):
            w.b_main.click()
        end = time.time() + 5
        while not (w.job and w.job[0] == "update") and time.time() < end:
            APP.processEvents(); time.sleep(0.005)
        self.assertEqual((w.b_update.text(), w.b_main.isEnabled(), w.b_disc.isEnabled()), ("Остановить", False, False))
        w.b_update.click()                                      # stopped: nothing else starts by itself
        wait(w)
        self.assertEqual((done["version"], w.sheet, w.b_update.text()), ("", None, "Скачать"))
        stop.clear()
        w.want._pick("01.03")
        self.assertIn("Для порта нужна 1.06", w.steps["update"].hint.text())
        w.b_update.click()
        wait(w)
        self.assertEqual(done["version"], "01.03")
        w.want._pick("01.06")
        w.b_main.click()                                        # the rest, up to what only the player has
        wait(w)
        self.assertEqual((done["version"], w.sheet.findChild(launcher.QLabel, "title").text()), ("01.06", "Нужна прошивка PS3"))
        w.sheet.close_()
        def start(cmd, kind, extra=None):
            started.append(kind)
            w.proc, w.kind, w.stopped, w.game_rc = True, kind, False, None
            launcher.QTimer.singleShot(20, w, lambda: w.finished(0))
        for name in ("rpcs3", "pup"):
            (self.top / name).write_bytes(b"x")
        with patch.object(w, "start", start), patch.object(launcher.QFileDialog, "getOpenFileName", side_effect=[(str(self.top / "rpcs3"), ""), (str(self.top / "pup"), "")]):
            w.b_rpcs3.click()
            w.b_pup.click()
            wait(w)
            end = time.time() + 5
            while started != ["setup", "build"] and time.time() < end:
                APP.processEvents(); time.sleep(0.005)
            wait(w)
        self.assertEqual(started, ["setup", "build"])
        self.assertFalse(w.go_on)

    def test_network_for_the_menu(self):
        """Downloaded only at a click; the pictures count as made anew only after it."""
        g, got = launcher.game_setup, []
        def network(say, halt):
            say("Скачиваю: 1 МБ из 47 МБ", 0.02); got.append(1)
        with patch.object(launcher.hd_ui, "net_ready", lambda: bool(got)), patch.object(g, "network", network), patch.object(launcher.saves, "running", lambda: False):
            w = self.window()
            w.fill_install()
            self.assertIn("47 МБ с GitHub", w.steps["network"].hint.text())
            self.assertFalse(got or w.hd_missing())
            w.b_network.click()
            self.until(lambda: not w.job)
            self.assertTrue(got and w.hd_missing() and w.b_network.isHidden())
            self.assertIn("при следующем запуске", w.steps["network"].hint.text())

    def test_counter_color(self):
        w = self.window(fps_color="#f80")                       # short codes are fine, nonsense is not
        self.assertIn("PS3RECOMP_VK_FPS_COLOR=FF8800", w.run_env())
        w.b_color.click()
        s = w.sheet
        self.assertEqual((s.color, s.code.text()), ("FF8800", "#FF8800"))
        QTest.mouseClick(s.shade, Qt.LeftButton, pos=s.shade.rect().center())
        picked = s.color
        self.assertNotEqual(picked, "FF8800")
        QTest.mouseClick(s.hue, Qt.LeftButton, pos=launcher.QPointF(s.hue.width() / 2, 12).toPoint())
        self.assertNotEqual(s.color, picked)
        s.code.selectAll()
        QTest.keyClicks(s.code, "12ab")                          # half typed: the last good one ("12a") stays
        self.assertEqual(s.color, "1122AA")
        QTest.keyClicks(s.code, "cd")
        self.assertEqual((s.color, s.sample.color), ("12ABCD", "12ABCD"))
        s.close_()                                               # not confirmed
        self.assertEqual(w.cfg["fps_color"], "FF8800")
        w.b_color.click()
        w.sheet.dots[5].click()
        w.sheet._yes()
        self.assertEqual(json.loads(self.cfg.read_text())["fps_color"], launcher.HUD_COLORS[5])
        self.assertIn("PS3RECOMP_VK_FPS_COLOR=" + launcher.HUD_COLORS[5], w.run_env())
        w.switches["fps_hud"].click()
        self.assertFalse(w.b_color.isEnabled())
        self.assertFalse([e for e in w.run_env() if "FPS_COLOR" in e])
        w = self.window(fps_color="green-ish")
        self.assertEqual(w.cfg["fps_color"], "00FF00")
        self.assertFalse([e for e in w.run_env() if "FPS_COLOR" in e])   # the game's own default

    def test_profile(self):
        w = self.window(nick="1bad", nick_color="nope")
        self.assertEqual((w.cfg["nick"], w.cfg["nick_color"]), ("", "FFFFFF"))
        self.assertEqual(w.profile_env(), [])                   # nothing set: the game stays as it is
        w.nav.select(w.PAGES.index("Профиль"))
        QTest.qWait(300)
        QTest.keyClicks(w.nick, "9On")                          # may not start with a digit
        self.assertEqual((w.nick.text(), w.cfg["nick"]), ("On", ""))
        QTest.keyClicks(w.nick, "ix 7_x")                       # a space does not get in, nor does Cyrillic
        w.nick.insert("ж")
        self.assertEqual((w.nick.text(), w.cfg["nick"], w.plate.nick), ("Onix7_x", "Onix7_x", "Onix7_x"))
        self.assertEqual(w.profile_env(), ["PS3_NP_ONLINE_ID=Onix7_x", "PS3_OPEN_PSID=" + "0" * 32])

        built = []
        with patch.object(launcher.profile_mod, "build", side_effect=lambda out, **k: (built.append(k), Path(out).write_bytes(b"mod"))):
            w.b_nick_color.click()
            w.sheet.dots[5].click()
            self.assertEqual(w.sheet.sample.color, launcher.HUD_COLORS[5])
            w.sheet._yes()
            self.assertEqual(json.loads(self.cfg.read_text())["nick_color"], launcher.HUD_COLORS[5])
            swap = "PS3_FILE_SWAP=/dev_hdd0/game/BCUS98242/USRDIR/ms3patchv0106.psarc=" + launcher.PROFILE_MOD
            self.assertEqual(w.profile_env()[-1], swap)
            self.assertEqual(built, [{"colour": launcher.HUD_COLORS[5]}])
            w.profile_env()
            self.assertEqual(len(built), 1, "built once until something changes")

            wide = launcher.QImage(300, 100, launcher.QImage.Format_RGB32)
            wide.fill(launcher.QColor("red"))
            source = str(Path(self.cfg.parent, "wide.jpg"))
            wide.save(source)
            self.assertTrue(w.b_no_avatar.isHidden())
            with patch.object(launcher.QFileDialog, "getOpenFileName", return_value=(source, "")):
                w.b_avatar.click()
            self.assertFalse(w.b_no_avatar.isHidden())
            self.assertEqual((w.plate.picture.width(), w.plate.picture.height()), (128, 128))
            w.profile_env()
            self.assertEqual((len(built[1]["small"]), len(built[1]["large"])), (32 * 32 * 4, 128 * 128 * 4))
            w.set_avatar(str(self.cfg))                         # not a picture: the old one stays
            self.assertIsNotNone(w.sheet)
            w.sheet.close_()
            self.assertTrue(Path(launcher.AVATAR).exists())
            w.b_no_avatar.click()
            self.assertFalse(Path(launcher.AVATAR).exists())
        with patch.object(launcher.profile_mod, "build", side_effect=ValueError("нет файла")), patch.object(w, "start") as start:
            w.do_run()                                          # the game starts all the same
            self.assertFalse([e for e in start.call_args.args[0] if "FILE_SWAP" in e])
            self.assertIn("Профиль не применён", w.log.toPlainText())
        w.grab()

    def test_sharp_menu(self):
        """The menu pictures are redrawn before the first start, once; without them the game starts as it was."""
        w = self.window(redrawn=False, resolution="1080")
        with patch.object(w, "start") as start:
            w.do_run()
            self.assertFalse(w.b_main.isEnabled())
            self.until(lambda: start.called)
            args = start.call_args.args[0]
            self.assertIn(f"PS3RECOMP_HD_TEXTURES={launcher.HD_BUILD}", args)
            self.assertIn("MSA_HD_TEXT=150", args)
            w.do_run()
            self.assertEqual((start.call_count, len(self.redrawn)), (2, 1))
            w.switches["sharp_ui"].click()
            w.do_run()
            self.assertFalse([e for e in start.call_args.args[0] if "_HD_" in e])
            w.switches["sharp_ui"].click()
            os.remove(launcher.HD_BUILD)
            with patch.object(launcher.hd_ui, "build", side_effect=RuntimeError("no compiler")), patch("sys.stderr"):
                w.do_run()
                self.until(lambda: start.call_count == 4)
            self.assertFalse([e for e in start.call_args.args[0] if "HD_TEXTURES" in e])
            self.assertTrue(w.b_main.isEnabled())

    def until(self, ready, ms=20000):
        for _ in range(ms // 20):
            if ready():
                return
            APP.processEvents()
            time.sleep(0.02)                # not qWait: it would keep the launcher's own threads from running
        self.fail("did not happen")

    def test_mods(self):
        """Three small mods over the real update: order, variants, what lies on top, building."""
        folder, car, cfg = self.top / "mods", "vehicles/monster41.rpk", "liveryeditor/swapgroups/sc50.cfg"
        folder.mkdir()
        def archive(name, files):
            with zipfile.ZipFile(folder / name, "w") as z:
                for n, data in files.items():
                    z.writestr(n, data)
        archive("one.zip", {car: b"one", cfg: b"one", "readme.txt": b"hello"})
        archive("two.zip", {"Red/" + car: b"red", "Blue/" + car: b"blue"})
        archive("odd.zip", {"holiday.dat": b"photo"})
        (folder / "broken.7z").write_bytes(b"not an archive")
        w = self.window(mods=[{"name": "two.zip", "on": False, "variant": "Red"}, {"name": "../../etc", "on": True}, 5, {"name": "gone.zip", "on": True}])
        self.assertEqual([m["name"] for m in w.cfg["mods"]], ["two.zip", "gone.zip"], "nothing outside the folder")
        w.nav.select(w.PAGES.index("Моды"))
        self.until(lambda: w.mod_rows)
        def hint(name): return re.sub("<[^>]+>", "", w.mod_rows[name][0].findChild(launcher.QLabel, "hint").text())
        self.assertEqual([m["name"] for m in w.cfg["mods"]], ["two.zip", "gone.zip", "broken.7z", "odd.zip", "one.zip"])
        self.assertEqual((hint("gone.zip"), hint("broken.7z"), hint("odd.zip")),
                         ("Файла больше нет в папке модов", "Файл не читается", "Внутри нет файлов для этой игры"))
        self.assertFalse(w.mod_rows["broken.7z"][1].isEnabled())
        self.assertEqual((hint("one.zip"), hint("two.zip")), ("Меняет 2 файла", "Меняет 1 файл"))
        w.mod_rows["one.zip"][1].click()
        w.mod_rows["two.zip"][1].click()
        self.assertEqual(hint("one.zip"), "Меняет 2 файла, из них 1 берётся из другого мода: two")
        self.assertEqual([(Path(p).name, v) for p, v in w.chosen_mods()], [("one.zip", ""), ("two.zip", "Red")], "the upper one goes in last")

        def built():
            a = launcher.mods.Psarc(launcher.MODS_BUILD)
            return a.read("/" + car), a.read("/" + cfg)
        with patch.object(w, "start") as start:
            w.do_run()
            self.assertEqual((w.title.text(), w.b_main.isEnabled()), ("Собираю моды", False))
            w.do_run()                                          # a second press changes nothing
            self.until(lambda: start.called)
            swap = f"PS3_FILE_SWAP={launcher.update_file()}={launcher.MODS_BUILD}"
            self.assertIn(swap, start.call_args.args[0])
            self.assertEqual(built(), (b"red", b"one"))
            self.assertEqual((w.title.text(), w.b_main.isEnabled()), ("Готово к запуску", True))
            with patch.object(launcher.mods, "build", side_effect=AssertionError("built once until something changes")):
                w.do_run()
            self.assertEqual(start.call_count, 2)

            row = w.mod_rows["one.zip"][0]                      # one.zip from the bottom to the top
            self.drag(row, -row.y() - 40)
            self.assertEqual(w.cfg["mods"][0]["name"], "one.zip")
            self.assertEqual(hint("two.zip"), "Полностью перекрыт: one")
            w.do_run()
            self.until(lambda: start.call_count == 3)
            self.assertEqual(built(), (b"one", b"one"))
            w.mod_rows["one.zip"][1].click()
            pick = w.mod_rows["two.zip"][2][0]
            self.assertEqual(sorted(pick.options), ["Blue", "Red"])
            pick._pick("Blue")
            w.set_nick_color("FF8A00")                          # the profile lies on top of the mods
            w.do_run()
            self.until(lambda: start.call_count == 4)
            self.assertIn(f"PS3_FILE_SWAP={launcher.update_file()}={launcher.PROFILE_MOD}", start.call_args.args[0])
            top = launcher.mods.Psarc(launcher.PROFILE_MOD)
            self.assertEqual(top.read("/" + car), b"blue")
            self.assertIn(b"0xff8a00ff", top.read(next(n for n in top.names if n.lower() == "/ui/fecss.xml")))

            (folder / "two.zip").write_bytes(b"spoiled")        # asks instead of starting without the mod
            w.do_run()
            self.until(lambda: w.sheet)
            self.assertEqual(start.call_count, 4)
            w.sheet._yes()
            self.assertEqual(start.call_count, 5)
            w.cfg["mods"], w.cfg["nick_color"] = [], "FFFFFF"
            w.do_run()
            self.assertFalse([e for e in start.call_args.args[0] if "FILE_SWAP" in e], "no mods, the game as it was")

    def test_a_single_file_is_a_mod(self):
        """vehicledefs.xml as it is, also as the browser's second copy; a name the game does not know, and one it has twice, say so."""
        folder, name = self.top / "mods", "/scripts/physics/vehicledefs.xml"
        folder.mkdir()
        old = launcher.profile_mod.newest(name, launcher.mods.Psarc(launcher.mods.BASE))[1]
        new = old.replace(b'extraG="0"', b'extraG="-1.7"', 1)
        index = launcher.mods.game_index()
        twice = next(n for n, hit in sorted(index[1].items()) if len(hit) > 1 and n.endswith(launcher.mods.LOOSE))
        for n in ("vehicledefs (1).xml", "holiday.xml", twice):
            (folder / n).write_bytes(new)
        (folder / "notes.txt").write_bytes(b"x")
        found = launcher.mods.listing(str(folder))
        self.assertEqual(sorted(found), sorted(["vehicledefs (1).xml", "holiday.xml", twice]))
        self.assertEqual(found["vehicledefs (1).xml"]["variants"], {"": [name]})
        self.assertEqual((found["holiday.xml"]["error"], found[twice]["error"]),
                         ("В игре нет файла с таким именем", "В игре несколько файлов с таким именем, нужен архив с папками"))
        out = self.top / "out.psarc"
        self.assertEqual(launcher.mods.build(str(out), [(str(folder / "vehicledefs (1).xml"), "")]), 1)
        self.assertEqual(launcher.mods.Psarc(str(out)).read(name), new)

    def test_mods_share_a_text_file(self):
        """Two mods change the same menu: both changes stay, whichever is on top; the neon's tells the port of itself."""
        import make_neon_mod
        folder, menu = self.top / "mods", "ui/fe/customise_menu.xml"
        folder.mkdir()
        old = launcher.profile_mod.newest("/" + menu, launcher.mods.Psarc(launcher.mods.BASE))[1]
        with zipfile.ZipFile(folder / "dev.zip", "w") as z:
            z.writestr(menu, old.replace(b' value="Dev" ignoreinbuild="Master"', b' value="Dev"'))
        make_neon_mod.main(str(folder / "neon.zip"))
        for order in (["dev.zip", "neon.zip"], ["neon.zip", "dev.zip"]):
            w = self.window(mods=[{"name": n, "on": True, "variant": ""} for n in order])
            w.nav.select(w.PAGES.index("Моды"))
            self.until(lambda: w.mod_rows)
            for n in order:
                self.assertEqual(w.mod_rows[n][0].findChild(launcher.QLabel, "hint").text(), "Меняет 1 файл")
            with patch.object(w, "start") as start:
                w.do_run()
                self.until(lambda: start.called)
                self.assertIn("MSA_NEON=1", start.call_args.args[0])
                made = launcher.mods.Psarc(launcher.MODS_BUILD).read("/" + menu)
                self.assertTrue(b"neon_hue" in made and b' value="Dev"' in made and b' value="Dev" ignore' not in made)
                w.cfg["mods"] = [m for m in w.cfg["mods"] if m["name"] == "dev.zip"]
                w.do_run()
                self.until(lambda: start.call_count == 2)
                self.assertNotIn("MSA_NEON=1", start.call_args.args[0])

    def drag(self, row, by, steps=8):
        """Pressed on an empty spot, carried in window coordinates (the row itself moves), released."""
        w, spot = row.window(), QPoint(100, row.height() // 2)
        start = row.mapTo(w, spot)
        QTest.mousePress(row, Qt.LeftButton, Qt.NoModifier, spot)
        for i in range(1, steps + 1):
            at = w.mapToGlobal(start + QPoint(0, by * i // steps))
            APP.sendEvent(row, QMouseEvent(QEvent.MouseMove, QPointF(row.mapFromGlobal(at)), QPointF(at), Qt.NoButton, Qt.LeftButton, Qt.NoModifier))
        self.carried = [r.name for r in row.parent().rows]
        QTest.mouseRelease(row, Qt.LeftButton, Qt.NoModifier, row.mapFromGlobal(w.mapToGlobal(start + QPoint(0, by))))

    def test_dragging_mods(self):
        """The order follows the mouse and the arrow keys, rows never overlap, colours stay with their mod."""
        folder = self.top / "mods"
        folder.mkdir()
        names = [f"m{i}.zip" for i in range(12)]
        for n in names:
            with zipfile.ZipFile(folder / n, "w") as z:
                z.writestr("vehicles/monster41.rpk", n)
        w = self.window(mods=[{"name": n, "on": n == "m0.zip", "color": "nonsense" if n == "m1.zip" else None} for n in names])
        w.nav.select(w.PAGES.index("Моды"))
        self.until(lambda: w.mod_rows)
        QTest.qWait(300)
        def order(): return [m["name"] for m in w.cfg["mods"]]
        def settled():
            QTest.qWait(320)
            rows, y = w.mod_list.rows, 0
            self.assertEqual([r.name for r in rows], order())
            for r in rows:
                self.assertEqual((r.x(), r.y(), r.width()), (0, y, w.mod_list.width()))
                y += r.height() + w.mod_list.GAP
            self.assertEqual(w.mod_list.height(), y - w.mod_list.GAP)
        settled()
        colors = {m["name"]: m["color"] for m in w.cfg["mods"]}
        self.assertEqual(len(set(colors.values())), 12)
        for c in colors.values():
            c = launcher.QColor("#" + c)
            self.assertGreater(c.lightnessF(), 0.7, "pastel")
        for n in names[:2]:                                     # the name and the switch wear the mod's colour, dimmer when off
            row, on, _ = w.mod_rows[n]
            name = row.findChild(launcher.QLabel).palette().windowText().color()
            self.assertEqual((name.name()[1:].upper() == colors[n], on.color), (on.isChecked(), "#" + colors[n]))
        first, tall = w.mod_rows["m0.zip"][0], w.mod_rows["m0.zip"][0].height() + w.mod_list.GAP
        self.drag(first, 2 * tall)
        self.assertEqual(self.carried[:4], ["m1.zip", "m2.zip", "m0.zip", "m3.zip"], "room is made while it is carried")
        settled()
        self.assertEqual(order()[:4], ["m1.zip", "m2.zip", "m0.zip", "m3.zip"])
        self.assertTrue(w.mod_rows["m0.zip"][1].isChecked(), "dragging does not switch it")
        self.drag(first, 3)                                     # a click with a shaky hand
        self.assertEqual(order()[2], "m0.zip")
        first.setFocus()
        for key in (Qt.Key_Up, Qt.Key_Up, Qt.Key_Up):
            QTest.keyClick(first, key)
        settled()
        self.assertEqual((order()[0], first.hasFocus()), ("m0.zip", True))
        saved = json.loads(self.cfg.read_text())["mods"]
        self.assertEqual(({m["name"]: m["color"] for m in saved}, saved[0]["name"]), (colors, "m0.zip"))

        w.resize(960, 640)                                      # held at the edge, the page scrolls by itself
        QTest.qWait(200)
        view, bar = w.mods_scroll.viewport(), w.mods_scroll.verticalScrollBar()
        bar.setValue(0)
        spot = QPoint(100, 30)
        QTest.mousePress(first, Qt.LeftButton, Qt.NoModifier, spot)
        at = view.mapToGlobal(QPoint(100, view.height() - 5))
        def move(): APP.sendEvent(first, QMouseEvent(QEvent.MouseMove, QPointF(first.mapFromGlobal(at)), QPointF(at), Qt.NoButton, Qt.LeftButton, Qt.NoModifier))
        move()
        self.until(lambda: bar.value() == bar.maximum())
        QTest.qWait(50)
        QTest.mouseRelease(first, Qt.LeftButton, Qt.NoModifier, first.mapFromGlobal(at))
        settled()
        self.assertGreater(order().index("m0.zip"), 8)
        self.assertFalse(w.mod_list.held)

    @unittest.skipIf(launcher.host.WINDOWS, "RPCN works in the Linux version only")
    def test_rpcn_account(self):
        """Signing in, a new account and signing out, against a pretend server on this computer."""
        sys.path.insert(0, str(Path(launcher.ROOT, "repo", "tools")))
        from test_np_rpcn import Pretend
        # what RPCS3 makes of a password; the library and this must agree
        self.assertEqual(launcher.rpcn.derive("a"), launcher.rpcn.hashlib.pbkdf2_hmac("sha3_256", b"a", b"No matter where you go, everybody's connected.", 200000).hex().upper())
        server = Pretend(str(self.top))
        host = f"127.0.0.1:{server.port}"
        w = self.window(online=True, server="mwo")
        w.nav.select(w.PAGES.index("Серверы"))
        self.assertFalse([e for e in w.run_env() if e.startswith("PS3_RPCN")])

        def answer():
            for _ in range(400):
                if not w.sheet or not getattr(w.sheet, "busy", False):
                    return
                QTest.qWait(20)
            self.fail("no answer")
        w.b_rpcn.click()
        f = w.sheet.fields
        self.assertEqual(f["password"].echoMode(), launcher.QLineEdit.Password)
        for key, value, said in (("npid", "1x", "Имя"), ("npid", "Tester_1", "Нужен пароль"), ("password", "not a real one", None), ("token", "abc", "Код"),
                                 ("token", "abcdefgh12345678", None), ("host", "a b", "Адрес")):
            f[key].setText(value)
            if said:
                w.sheet._yes()
                self.assertTrue(w.sheet.trouble.text().startswith(said), w.sheet.trouble.text())
        f["host"].setText(host)
        server.how = "refused"
        w.sheet._yes(); answer()
        self.assertEqual((w.sheet.trouble.text(), launcher.rpcn.load()), ("Пароль не подходит", None))
        server.how = "ok"
        w.sheet._yes(); answer()
        self.assertIsNone(w.sheet)
        derived = launcher.rpcn.derive("not a real one")
        self.assertEqual(server.logins[-1], ("Tester_1", derived, "ABCDEFGH12345678"))
        path = Path(launcher.rpcn.ACCOUNT)
        self.assertEqual((path.stat().st_mode & 0o777, path.parent.stat().st_mode & 0o777), (0o600, 0o700))
        self.assertNotIn("not a real one", path.read_text() + self.cfg.read_text())
        self.assertNotIn(derived, self.cfg.read_text() + " ".join(w.run_env()))
        self.assertTrue({f"PS3_RPCN={path}", "PS3_OPEN_PSID=" + "0" * 32} <= set(w.run_env()))
        w.b_online.click()
        self.assertFalse([e for e in w.run_env() if e.startswith("PS3_RPCN")], "offline stays offline")

        w.b_rpcn.click()                    # a change keeps the password unless a new one is typed
        self.assertEqual(w.sheet.fields["password"].text(), "")
        w.sheet._yes(); answer()
        self.assertEqual(server.logins[-1][1], derived)
        w.rpcn_controls[0].click()
        self.assertTrue(path.exists())
        w.sheet._yes()
        self.assertFalse(path.exists())

        w.ask_rpcn(True)
        for key, value in (("npid", "Newcomer"), ("password", "one"), ("again", "two"), ("mail", "someone@example.com"), ("host", host)):
            w.sheet.fields[key].setText(value)
        w.sheet._yes()
        self.assertEqual(w.sheet.trouble.text(), "Пароли не совпали")
        w.sheet.fields["again"].setText("one")
        server.how = "taken"
        w.sheet._yes(); answer()
        self.assertEqual(w.sheet.trouble.text(), "Это имя уже занято")
        server.how = "ok"
        w.sheet._yes(); answer()
        self.assertEqual(server.created[-1], ("Newcomer", launcher.rpcn.derive("one"), "Newcomer", launcher.rpcn.PICTURE, "someone@example.com"))
        self.until(lambda: w.sheet)
        w.sheet._yes()                      # «Вписать код»
        self.assertEqual((w.sheet.fields["npid"].text(), w.sheet.fields["host"].text()), ("Newcomer", host))

        yml = self.top / "rpcn.yml"
        yml.write_text(f'Version: 2\nHost: {host}\nNPID: Old_Hand\nPassword: {"AB" * 32}\nToken: ABCDEFGH12345678\n')
        with patch.object(launcher.rpcn, "rpcs3_file", lambda: str(yml)):
            w.sheet.close_()
            w.leave_rpcn()
            self.assertEqual(w.rpcn_controls[0].text(), "Взять из RPCS3")
            w.rpcn_controls[0].click()
        self.assertEqual(launcher.rpcn.load(), {"host": host, "npid": "Old_Hand", "password": "AB" * 32, "token": "ABCDEFGH12345678"})

    def test_servers(self):
        """The community server is there from the start; one's own can be added, changed and removed. No link is opened here."""
        with patch.object(launcher.host, "show") as opened:
            w = self.window(servers=[{"id": "../../x", "name": "bad", "dns": "1.2.3.4"}, {"id": "0123abcd", "name": "no address", "dns": "x"}, 7], server="gone")
            self.assertEqual((w.cfg["servers"], w.cfg["server"], w.cfg["online"]), ([], "mwo", False))
            self.assertFalse([e for e in w.run_env() if e.startswith("PS3_NET")], "the network stays off until asked for")
            w.nav.select(w.PAGES.index("Серверы"))
            row, pick, controls = w.server_rows["mwo"]
            self.assertFalse(row.findChild(launcher.Badge).picture.isNull())
            self.assertEqual((pick.text(), pick.isEnabled()), ("Выбран", False))
            controls[0].click()
            self.assertEqual(opened.call_args.args[0], "https://discord.gg/motorstorm-world-online-1050059057274306610")
            w.b_online.click()
            self.assertTrue({"PS3_NET_ONLINE=1", "PS3_NET_DNS=67.222.156.250"} <= set(w.run_env()))

            w.b_add_server.click()
            f = w.sheet.fields
            for key, value, said in (("name", "Друзья <b>", "Адрес DNS"), ("dns", "10.0.0.300", "Адрес DNS"), ("dns", "10.0.0.3:5353", None), ("link", "file:///etc/passwd", "Ссылка")):
                f[key].setText(value)
                if said:
                    w.sheet._yes()
                    self.assertTrue(w.sheet.trouble.text().startswith(said), w.sheet.trouble.text())
            f["link"].setText("discord.gg/friends")
            art = launcher.QImage(300, 200, launcher.QImage.Format_RGB32)
            art.fill(launcher.QColor("#336699"))
            art.save(str(self.top / "art.png"))
            w.sheet.set_art(str(self.top / "nothing.png"))
            self.assertIn("открыть не удалось", w.sheet.trouble.text())
            w.sheet.set_art(str(self.top / "art.png"))
            w.sheet._yes()
            mine, = w.cfg["servers"]
            self.assertEqual((mine["name"], mine["dns"], mine["link"], w.cfg["server"]), ("Друзья <b>", "10.0.0.3:5353", "https://discord.gg/friends", mine["id"]))
            self.assertIn("PS3_NET_DNS=10.0.0.3:5353", w.run_env())
            self.assertEqual(launcher.QImage(launcher.server_art(mine["id"])).size(), launcher.QSize(128, 128))
            w.server_rows["mwo"][1].click()
            self.assertIn("PS3_NET_DNS=67.222.156.250", w.run_env())
            w.server_rows[mine["id"]][1].click()
            w.server_rows[mine["id"]][2][1].click()             # change it
            w.sheet.fields["name"].setText("Наш сервер")
            w.sheet._yes()
            again = launcher.Launcher()
            self.addCleanup(again.deleteLater)
            self.assertEqual((again.cfg["servers"][0]["name"], again.cfg["server"]), ("Наш сервер", mine["id"]))
            w.server_rows[mine["id"]][2][1].click()
            next(b for b in w.sheet.findChildren(launcher.Pill) if b.text() == "Удалить").click()
            self.assertEqual((w.cfg["servers"], w.cfg["server"], w.sheet), ([], "mwo", None))
            self.assertFalse(os.path.exists(launcher.server_art(mine["id"])))
            self.assertEqual(opened.call_count, 1)

    def test_adding_mods(self):
        new = self.top / "Мой мод.zip"
        with zipfile.ZipFile(new, "w") as z:
            z.writestr("vehicles/monster41.rpk", b"x")
        w = self.window()
        w.nav.select(w.PAGES.index("Моды"))
        self.until(lambda: not w.mods_busy)
        with patch.object(launcher.QFileDialog, "getOpenFileNames", return_value=([str(new)], "")):
            w.b_add_mod.click()
            self.until(lambda: "Мой мод.zip" in w.mod_rows)
            self.assertTrue((self.top / "mods" / "Мой мод.zip").exists())
            self.assertTrue(w.mod_rows["Мой мод.zip"][1].isChecked())
            w.b_add_mod.click()                                 # the same file twice is one mod
            self.until(lambda: not w.mods_busy)
            self.assertEqual(len(w.cfg["mods"]), 1)

    @staticmethod
    def package(path, files, content="UP9000-BCUS98242_00-MSADLCTEST000001"):
        """A package as the console's tools make them, of the unsigned kind."""
        names, table, body = b"", b"", b""
        base = 32 * len(files)
        for n in files:
            names += n.encode().ljust((len(n.encode()) + 15) // 16 * 16, b"\0")
        at = 0
        for n, data in files.items():
            size = len(n.encode())
            table += struct.pack(">IIQQII", base + at, size, base + len(names) + len(body), len(data), 3, 0)
            at += (size + 15) // 16 * 16
            body += data.ljust((len(data) + 15) // 16 * 16, b"\0")
        plain, digest = table + names + body, bytes(range(16))
        a, b = digest[:8], digest[8:]
        key = b"".join(hashlib.sha1(a + a + b + b + bytes(24) + struct.pack(">Q", i)).digest()[:16] for i in range(len(plain) // 16))
        head = b"\x7fPKG" + struct.pack(">HHIIIIQQQ", 0, 1, 0, 0, 0, len(files), 0x80 + len(plain), 0x80, len(plain)) + content.encode().ljust(48, b"\0") + digest + bytes(16)
        Path(path).write_bytes(head + bytes(x ^ y for x, y in zip(plain, key)))

    def test_dlc(self):
        def ticket(kind): return (b"NPD\0" + struct.pack(">III", 3, kind, 1)).ljust(320, b"\0")
        good, game = self.top / "cars.pkg", self.top / "game"
        self.package(good, {"PARAM.SFO": b"the package's", "USRDIR/VEHICLEPACK01.edat": ticket(3), "USRDIR/VEHICLEPACK02.edat": ticket(2)})
        w = self.window()
        def pick(path):
            if w.sheet:
                w.sheet.close_()
            with patch.object(launcher.QFileDialog, "getOpenFileName", return_value=(str(path), "")), patch.object(launcher.saves, "running", lambda: False):
                w.b_dlc.click()
            return w.sheet.findChild(launcher.QLabel, "title").text()
        def shown(name):
            QTest.qWait(30)
            return next(row for part in w.findChildren(launcher.Packs) if part.isVisibleTo(w) for row in part.items if row[0] == name)[2:]
        w.nav.select(w.PAGES.index("Установка"))
        w.setup_tabs.select(1)
        self.assertEqual(shown("Italia Torquemada"), (False, "Не установлено"))
        before = sorted(str(p) for p in game.rglob("*"))
        for name, files, content in (("eu", {"USRDIR/VEHICLEPACK01.edat": b"x"}, "EP9000-BCES00484_00-MSADLCTEST000001"),
                                     ("out", {"USRDIR/../../../evil": b"x"}, None), ("root", {"/etc/evil": b"x"}, None),
                                     ("update", {"USRDIR/ms3patchv0106.psarc": b"other"}, None), ("case", {"USRDIR/MS3PATCHV0106.PSARC": b"other"}, None),
                                     ("program", {"USRDIR/EBOOT.BIN": b"x"}, None), ("empty", {"PARAM.SFO": b"x"}, None)):
            self.package(self.top / f"{name}.pkg", files, *([content] if content else []))
            self.assertEqual(pick(self.top / f"{name}.pkg"), "Не получилось установить", name)
        (self.top / "cut.pkg").write_bytes(good.read_bytes()[:-40])
        (self.top / "junk.pkg").write_bytes(b"junk")
        for name in ("cut", "junk"):
            self.assertEqual(pick(self.top / f"{name}.pkg"), "Не получилось установить", name)
        self.assertEqual(sorted(str(p) for p in game.rglob("*")), before, "a refused package leaves nothing")

        self.assertEqual(pick(good), "DLC установлено")
        self.assertEqual((game / "USRDIR" / "VEHICLEPACK01.edat").read_bytes(), ticket(3))
        self.assertEqual((game / "PARAM.SFO").read_bytes(), b"the game's own")
        self.assertEqual(shown("Italia Torquemada"), (True, "Установлено"))
        self.assertEqual(shown("Italia Tauromachia")[0], False, "a closed pack is not called ready")
        self.assertEqual(pick(good), "Уже установлено")
        w.grab()

        rap = self.top / "UP9000-BCUS98242_00-MSADLCVEHPK00002.rap"
        rap.write_bytes(bytes(16))
        self.assertEqual(pick(rap), "Лицензия сохранена")
        self.assertEqual((self.top / "exdata" / rap.name).read_bytes(), bytes(16))
        rap.write_bytes(bytes(15))
        self.assertEqual(pick(rap), "Не получилось установить")

        w.sheet.close_()
        (game / "USRDIR" / "VEHICLEPACK01.edat.dec").write_bytes(b"opened")
        with patch.object(launcher.saves, "running", lambda: True):
            w.dlc_rows["cars"].click()
            self.assertIsNone(w.sheet.on_yes)
            w.sheet.close_()
        with patch.object(launcher.saves, "running", lambda: False):
            w.dlc_rows["cars"].click()
            w.sheet._yes()
        self.assertEqual(sorted(str(p) for p in game.rglob("*")), before)
        self.assertEqual((w.dlc_rows, shown("Italia Torquemada")[0]), ({}, False))

    def test_editions(self):
        """Another edition's disc: updates, folders and saves follow it, and what belongs to the first comes back with the first."""
        g, ed, l = launcher.game_setup, launcher.edition, launcher
        def sfo(title):
            texts = {"TITLE": "MOTORSTORM", "TITLE_ID": title}
            keys, data, rows = b"", b"", b""
            for k, v in sorted(texts.items()):
                raw = v.encode() + b"\0"
                rows += struct.pack("<HHIII", len(keys), 0x204, len(raw), len(raw), len(data)); keys += k.encode() + b"\0"; data += raw
            return b"\0PSF" + struct.pack("<IIII", 0x101, 20 + len(rows), 20 + len(rows) + len(keys), len(texts)) + rows + keys + data
        def disc(title, body):
            d = self.top / "dumps" / title / "PS3_GAME"
            (d / "USRDIR").mkdir(parents=True)
            (d / "PARAM.SFO").write_bytes(sfo(title)); (d / "USRDIR" / "ms3.psarc").write_bytes(b"PSAR" + body)
            return str(d.parent)
        def program(title):
            (root / "elf").mkdir(exist_ok=True)
            with open(root / "elf" / "EBOOT.elf", "wb") as f:
                f.write(b"\x7fELF"); f.seek(ed.STAMP); f.write(ed.EDITIONS[title].stamp)
        root = self.top / "port"
        old = (ed.ROOT, g.ROOT, g.DISC, g.ELF, l.dlc.ROOT, l.saves.SAVES)
        own = self.addCleanup
        for module, name, value in ((ed, "ROOT", root), (g, "ROOT", root), (g, "DISC", root / "vfs/disc/PS3_GAME"), (g, "ELF", root / "elf"), (l.dlc, "ROOT", root), (l.mods, "ROOT", root),
                                    (l.saves, "SAVES", root / "savedata")):
            p = patch.object(module, name, str(value)); p.start(); own(p.stop)
        own(lambda: (patch.stopall(), ed.changed()))
        g.copy_disc(disc("BCUS98242", b"us"))
        program("BCUS98242")
        (root / "vfs/dev_hdd1").mkdir(exist_ok=True); (root / "vfs/dev_hdd1/unpacked").write_text("us")
        self.assertEqual((ed.now().title, l.update_file()), ("BCUS98242", "/dev_hdd0/game/BCUS98242/USRDIR/ms3patchv0106.psarc"))
        g.copy_disc(disc("BCES00484", b"eu"))
        self.assertEqual((ed.now().title, l.dlc.TITLE, Path(l.dlc.GAME).name, Path(l.saves.SAVE).name), ("BCES00484",) * 4)
        self.assertIn("/BCES00484/USRDIR/", l.mods.BASE)
        self.assertEqual(l.update_file(), "/dev_hdd0/game/BCES00484/USRDIR/ms3patchv0106.psarc")
        self.assertEqual([u[1] for u in g.to_load()], [n for _, n, _ in ed.EDITIONS["BCES00484"].updates])
        self.assertTrue(g.address("01.01").endswith("EP9000-BCES00484_00-MS3APOCALYPSE000-A0101-V0101-PE.pkg"))
        self.assertFalse((root / "elf/EBOOT.elf").exists(), "the American program does not run the European game")
        self.assertFalse((root / "vfs/dev_hdd1/unpacked").exists())
        program("BCES00484")
        g.copy_disc(disc("BCES01104", b"second"))
        self.assertEqual((l.dlc.TITLE, Path(l.saves.SAVE).name, l.dlc.PACKS), ("BCES01104", "BCES00484", {"BCES01104", "BCES00484"}))
        g.copy_disc(str(self.top / "dumps/BCUS98242"))
        self.assertEqual((ed.program(str(root / "elf/EBOOT.elf")), (root / "vfs/dev_hdd1/unpacked").read_text()), ("BCUS98242", "us"))
        with self.assertRaisesRegex(g.SetupError, "BCES00484"):
            g.copy_disc(disc("BLES00001", b"other"))
        self.assertEqual(ed.now().title, "BCUS98242")

    def test_saves_are_copied_and_replaced(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        top = Path(folder.name)
        def save(d, tail):
            d.mkdir(parents=True)
            (d / "AUTOSAVE.DAT").write_bytes(launcher.saves.MAGIC + tail)
            (d / "PARAM.SFO").write_bytes(b"sfo")
        save(top / "now" / "BCUS98242", b"mine")
        save(top / "folder" / "Чужой сейв" / "BCUS98242", b"full")
        (top / "folder" / "broken.zip").write_bytes(b"not a zip")
        for name, value in (("SAVE", str(top / "now" / "BCUS98242")), ("BACKUPS", str(top / "copies")), ("FOLDER", str(top / "folder")), ("running", lambda: False)):
            p = patch.object(launcher.saves, name, value)
            p.start()
            self.addCleanup(p.stop)
        now = top / "now" / "BCUS98242" / "AUTOSAVE.DAT"
        w = self.window()
        w.nav.select(w.PAGES.index("Сейвы"))
        self.assertEqual(set(w.save_rows), {"Текущий сейв", "Чужой сейв", "broken"})

        w.save_rows["broken"].click()
        w.sheet._yes()
        self.assertTrue(now.read_bytes().endswith(b"mine"))
        w.sheet.close_()
        w.save_rows["Чужой сейв"].click()
        self.assertTrue(now.read_bytes().endswith(b"mine"), "asks first")
        w.sheet._yes()
        self.assertTrue(now.read_bytes().endswith(b"full"))
        w.sheet.close_()
        copies = [d for d in (top / "copies").iterdir() if (d / "AUTOSAVE.DAT").read_bytes().endswith(b"mine")]
        self.assertTrue(copies, "the replaced save is kept")
        w.save_rows[copies[0].name].click()
        w.sheet._yes()
        self.assertTrue(now.read_bytes().endswith(b"mine"))
        w.sheet.close_()

        with patch.object(launcher.saves, "running", lambda: True):
            w.save_rows["Чужой сейв"].click()
            self.assertIsNone(w.sheet.on_yes)
        self.assertTrue(now.read_bytes().endswith(b"mine"))

    def test_old_mouse_swap_becomes_keys(self):
        w = self.window(mouse_swap=True)
        self.assertEqual((w.keys["gas"][0].text(), w.keys["brake"][0].text()), ("ПКМ", "ЛКМ"))
        self.assertTrue([e for e in w.run_env() if "gas=m3,s26/brake=m1,s22" in e])
        w = self.window(keys={"gas": ["junk", 5], "brake": "x", "l1": ["k999"]})
        self.assertEqual(w.cfg["keys"]["gas"], ["", ""])
        self.assertEqual(w.cfg["keys"]["brake"], ["m3", "s22"])

    def test_bad_variables_are_reported(self):
        w = self.window()
        for text in ("NOVALUE", "A='1"):
            w.extra.setText(text)
            w.do_main()
            self.assertIsNone(w.proc)
            self.assertIsNotNone(w.sheet)
            QTest.keyClick(w.sheet, Qt.Key_Escape)
            self.assertIsNone(w.sheet)
            self.assertTrue(w.body.isEnabled())

    def test_main_button_follows_what_is_missing(self):
        w = self.window()
        for step, script in (("setup", "setup"), ("build", "build"), ("play", "run")):
            with patch.object(launcher, "next_step", return_value=(step, ["x"])), patch.object(w, "start") as start:
                w.refresh_status()
                w.b_main.click()
                self.assertEqual(start.call_args.args[0][3:5], ["tools/port.py", script])
        with tempfile.TemporaryDirectory() as empty:
            real = NEXT_STEP
            self.assertEqual(real(empty)[0], "own")

    def test_build_progress_and_failure(self):
        w = self.window()
        w.start(script("print('[5/10] CC x', flush=True); time.sleep(0.9); sys.exit(3)"), "build")
        self.until(lambda: w.sub.text() == "5 из 10")
        self.assertEqual((w.title.text(), w.sub.text(), w.b_main.text()), ("Идёт сборка", "5 из 10", "Остановить"))
        self.assertFalse(w.progress.isHidden())
        self.wait_end(w)
        self.assertEqual(w.title.text(), "Сборка не удалась")
        self.assertEqual(w.b_main.text(), "Играть")

    def test_shown_fps_wins_over_the_games_own(self):
        w = self.window()
        w.start(script("print('[fps] 38.1 (1 frames)\\n[shown] 119.8 fps', flush=True); time.sleep(0.8); print('/x/logs/port-1.log exit=0 lines=5')"), "play")
        self.until(lambda: w.sub.text() == "120 fps")
        self.wait_end(w)

    def test_game_fps_and_exit_codes(self):
        w = self.window(between=False)
        for code, title in ((0, "Готово к запуску"), (124, "Готово к запуску"), (139, "Игра закрылась с ошибкой")):
            w.start(script(f"print('[fps] 59.6 (1 frames)', flush=True); time.sleep(0.8); print('/x/logs/port-1.log exit={code} lines=5')"), "play")
            self.until(lambda: w.sub.text() == "60 fps")
            self.wait_end(w)
            self.assertEqual(w.title.text(), title)

    def test_stop_kills_the_whole_group_quietly(self):
        w = self.window()
        note = self.top / "child"
        w.start(script(f"import subprocess; p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); open({str(note)!r}, 'w').write(str(p.pid)); time.sleep(60)"), "play")
        self.until(lambda: note.exists() and note.read_text())
        child = int(note.read_text())
        w.b_main.click()
        self.wait_end(w)
        self.assertEqual(w.title.text(), "Готово к запуску")
        self.until(lambda: not alive(child))

    def test_stop_escalates(self):
        w = self.window()
        w.start([sys.executable, "-c", "import signal,time; signal.signal(15, signal.SIG_IGN); time.sleep(60)"], "play")
        QTest.qWait(400)
        w.do_stop()
        self.wait_end(w)

    def test_closing_asks_while_running(self):
        w = self.window()
        w.start(script("time.sleep(60)"), "play")
        self.assertFalse(w.close())
        self.assertIsNotNone(w.sheet)
        w.sheet._yes()
        self.wait_end(w)
        QTest.qWait(50)
        self.assertFalse(w.isVisible())

    def drive(self, name, fps, live=False):
        return {"name": name, "label": name, "when": 1.0 if fps else 0, "live": live, "stage": "Едет" if live else None, "fps": fps,
                "cores": [], "bench": [dict.fromkeys(("fps", "cores", "gpu", "worst"), 5.0)] * 3 if fps else [],
                "drive": 30.0 if fps else None, "fall": None, "stutters": 0 if fps else None}

    @unittest.skipUnless("Dev" in launcher.Launcher.PAGES, "no test drives here")
    def test_dev_page(self):
        found = {"plan": {"title": "Серия", "runs": [], "labels": {}}, "live": None,
                 "runs": [self.drive("a", [30] * 20), self.drive("b", [40] * 5, live=True), self.drive("c", [])], "older": [self.drive("z", [20] * 9)]}
        found["live"] = found["runs"][1]
        with patch.object(launcher.runs, "listing", side_effect=lambda: found) as asked:
            w = self.window()
            self.assertFalse(asked.called)                      # a closed page reads nothing
            w.nav.select(w.PAGES.index("Dev"))
            QTest.qWait(500)
            self.assertIn("b · 2 из 3 · Едет", w.dev_sub.text())
            self.assertEqual(w.dev_steps.states, ["done", "live", "wait"])
            self.assertEqual((w.dev_chart.main["name"], w.dev_chart.other["name"]), ("b", "a"))
            self.assertEqual(w.dev_tiles["fps"].value.text(), "5")
            w.dev_rows["z"].click()
            self.assertEqual(w.dev_chart.other["name"], "z")
            w.dev_rows["z"].click()
            self.assertEqual(w.dev_chart.other["name"], "a")
            w.dev_chart.setFocus()
            QTest.keyClick(w.dev_chart, Qt.Key_Right)
            self.assertEqual(w.dev_chart.at, 0)
            w.grab()
            w.nav.select(0)
            QTest.qWait(50)
            n = asked.call_count
            QTest.qWait(1300)
            self.assertEqual(asked.call_count, n)

    @unittest.skipUnless("Dev" in launcher.Launcher.PAGES, "no test drives here")
    def test_dev_page_without_drives(self):
        with patch.object(launcher.runs, "listing", return_value={"plan": {"title": "", "runs": [], "labels": {}}, "runs": [], "older": [], "live": None}):
            w = self.window()
            w.nav.select(w.PAGES.index("Dev"))
            QTest.qWait(500)
            w.grab()
            self.assertEqual(w.dev_title.text(), "Заездов пока нет")


    def test_menu_cursor(self):
        w = self.window()
        self.assertFalse([v for v in w.run_env() if v.startswith("MSA_CURSOR")])
        w.switches["cursor"].click()
        self.assertIn("MSA_CURSOR=0", w.run_env())
        self.assertFalse(json.loads(self.cfg.read_text())["cursor"])

    def test_skip_intro(self):
        w = self.window()
        self.assertFalse([e for e in w.run_env() if "SKIP_INTRO" in e])
        w.switches["skip_intro"].click()
        self.assertIn("MSA_SKIP_INTRO=1", w.run_env())
        self.assertTrue(json.loads(self.cfg.read_text())["skip_intro"])

    def test_wheel_settles_where_it_should(self):
        w = self.window()
        w.nav.select(w.PAGES.index("Настройки"))
        w.tabs.select(1)
        QTest.qWait(400)
        area = next(a for a in w.findChildren(launcher.SmoothScroll) if a.isVisible())
        bar, seen = area.verticalScrollBar(), []
        bar.valueChanged.connect(seen.append)
        def turn(notches):
            area.wheelEvent(QWheelEvent(QPointF(9, 9), QPointF(9, 9), QPoint(), QPoint(0, -120 * notches),
                                        Qt.NoButton, Qt.NoModifier, Qt.NoScrollPhase, False))
        turn(1)
        turn(1)                                                 # both count, though the first is still on its way
        QTest.qWait(900)
        self.assertEqual(bar.value(), 288)
        self.assertGreater(len(seen), 10)                       # it travels, it does not jump
        self.assertEqual(seen, sorted(seen))
        turn(-50)
        bar.setValue(200)                                       # the handle is taken by hand: the wheel lets go
        QTest.qWait(300)
        self.assertEqual(bar.value(), 200)
        self.assertFalse(launcher.clock().timer.isActive())     # nothing moves, nothing ticks

    def test_new_motion_replaces_the_old(self):
        w = self.window()
        s, ends = w.switches["ssao"], []
        a = launcher.animate(s, "pos_", 1.0, 200, start=0.0)
        a.finished.connect(lambda: ends.append("old"))
        launcher.animate(s, "pos_", 0.0, 60).finished.connect(lambda: ends.append("new"))
        QTest.qWait(400)
        self.assertEqual((s.pos_, ends), (0.0, ["new"]))

    def test_quick_page_changes(self):
        w = self.window()
        for i in (2, 1, 3, 0, 4, 2):
            w.nav.select(i)
            QTest.qWait(30)
        QTest.qWait(500)
        self.assertEqual(w.pages.currentIndex(), 2)
        self.assertFalse(w.pages.findChildren(launcher.Flip))


NEXT_STEP = launcher.next_step

if __name__ == "__main__":
    unittest.main(verbosity=1)
