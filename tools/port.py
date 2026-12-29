#!/usr/bin/env python3
"""From your copy of the game to a running port, the same way on Linux and on Windows.

  port.py setup [STEP...]        repo inputs vfs ppu prx spu; a step is skipped when its result is there (FORCE=1 redoes it)
  port.py build [configure]      build/port/MotorStormRecomp
  port.py run [SECONDS] [VAR=value ...]     0 = no time limit; the output goes to logs/port-<time>.log

What you bring: the disc dump, the 01.06 update and the PS3 firmware. The launcher collects them (tools/game_setup.py);
without it put elf/EBOOT.elf and firmware/{libsre,libfont,libfontFT,libfreetype}.prx here, decrypted with RPCS3.
Settings from the environment or tools/local.env (NAME=value lines): PY, BUILD_DIR, EXE, VFS, LOGS, JOBS, CC, CXX, RPCS3_DIR, RPCS3_BIN,
DISC, UPD, FLASH, PORT_PPU_AVX2, PORT_SPU_AVX2, PORT_PGO."""
import glob, hashlib, json, os, re, shutil, struct, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import edition, host
from host import ROOT, WINDOWS

_local = os.path.join(ROOT, "tools", "local.env")
if os.path.exists(_local):
    for _line in open(_local, encoding="utf-8"):
        _m = re.match(r"\s*(?:export\s+)?(\w+)=[\"']?(.*?)[\"']?\s*$", _line)
        if _m: os.environ.setdefault(_m[1], os.path.expandvars(_m[2]))

COMMIT = "4e8f3ca"                               # ps3recomp under patches/ALL-repo-changes.patch
MODULES = (("libsre", 0x30000000), ("libfont", 0x30100000), ("libfontFT", 0x30200000), ("libfreetype", 0x30300000))
VFS = os.environ.get("VFS") or os.path.join(ROOT, "vfs")
LOGS = os.environ.get("LOGS") or os.path.join(ROOT, "logs")
BUILD = os.environ.get("BUILD_DIR") or os.path.join(ROOT, "build", "port")
EXE = os.environ.get("EXE") or os.path.join(BUILD, "MotorStormRecomp" + host.EXT)
FORCE = os.environ.get("FORCE") == "1"
PY = [host.python(), "-X", "utf8"]
STEPS = ("repo", "inputs", "vfs", "ppu", "prx", "spu")


def at(*parts): return os.path.join(ROOT, *parts)
def say(text): print(f"\n== {text}", flush=True)
def need(path): return FORCE or not os.path.exists(at(path))
def call(*cmd): subprocess.run([str(c) for c in cmd], cwd=ROOT, env=host.environment(), check=True, **host.QUIET)
def tool(name, *args): call(*PY, at(*name.split("/")), *args)


def is_elf(path):
    try:
        with open(path, "rb") as f: return f.read(4) == b"\x7fELF"
    except OSError: return False


def fresh(path):
    """An empty folder beside its final place: a run that is broken off never looks finished."""
    part = at(path + ".part")
    shutil.rmtree(part, ignore_errors=True)
    os.makedirs(part)
    return part


def settle(path):
    shutil.rmtree(at(path), ignore_errors=True)
    os.replace(at(path + ".part"), at(path))


# ---------------------------------------------------------------- setup
def step_repo():
    say("ps3recomp")
    if os.path.exists(at("repo", "CMakeLists.txt")): return print("repo/ is there")
    call("git", "clone", "https://github.com/sp00nznet/ps3recomp", "repo")
    call("git", "-C", "repo", "checkout", "-q", COMMIT)
    call("git", "-C", "repo", "apply", at("patches", "ALL-repo-changes.patch"))


def step_inputs():
    say("decrypted inputs")
    for d in ("elf", "firmware"): os.makedirs(at(d), exist_ok=True)
    want = [("dev_hdd0/game/" + edition.now().title + "/USRDIR/EBOOT", ".elf", ".BIN", at("elf", "EBOOT"))] + \
           [("dev_flash/sys/external/" + m, ".prx", ".sprx", at("firmware", m)) for m, _ in MODULES]
    emulator = os.environ.get("RPCS3_BIN") or shutil.which("rpcs3")
    for d in host.rpcs3_homes():
        for inside, clear, locked, to in want:
            if is_elf(to + clear): continue
            src = os.path.join(d, *inside.split("/"))
            plain = next((src + e for e in (clear, ".elf") if is_elf(src + e)), None)
            if plain: shutil.copyfile(plain, to + clear)
            elif emulator and os.path.exists(src + locked):
                shutil.copyfile(src + locked, to + locked)
                subprocess.run([emulator, "--headless", "--decrypt", to + locked], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **host.QUIET)
    missing = [os.path.relpath(to + clear, ROOT) for _, clear, _, to in want if not is_elf(to + clear)]
    if missing: sys.exit("missing or not decrypted: " + ", ".join(missing))
    print("EBOOT.elf sha256", hashlib.sha256(open(at("elf", "EBOOT.elf"), "rb").read()).hexdigest())


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if not host.clone(src, dst): shutil.copyfile(src, dst)


def copy_tree(src, dst):
    for d, _, files in os.walk(src):
        for f in files: copy(os.path.join(d, f), os.path.join(dst, os.path.relpath(d, src), f))


def step_vfs():
    """vfs/ holds copies, the originals are only read: the game changes the times of its files."""
    say("the game's file system (vfs/)")
    for d in (os.path.join(VFS, "disc"), os.path.join(VFS, "dev_hdd0", "home", "00000001"), os.path.join(VFS, "dev_hdd1")):
        os.makedirs(d, exist_ok=True)
    disc = os.path.join(VFS, "disc", "PS3_GAME")
    if not os.path.exists(os.path.join(disc, "PARAM.SFO")):
        import game_setup
        src = os.environ.get("DISC") or game_setup.look_nearby()
        if not src: sys.exit("no disc dump: set DISC=<folder with PS3_GAME>")
        game_setup.copy_disc(src)
    title = edition.now().title
    game = os.path.join(VFS, "dev_hdd0", "game", title)
    os.makedirs(os.path.join(game, "USRDIR"), exist_ok=True)
    homes = host.rpcs3_homes()
    def first(*inside): return next((p for p in (os.path.join(h, *inside) for h in homes) if os.path.isdir(p)), None)
    update = os.environ.get("UPD") or first("dev_hdd0", "game", title)
    names = [f"ms3patchv010{n}.psarc" for n in range(1, 7)]
    if update:
        for f in ["PARAM.SFO"] + [os.path.join("USRDIR", n) for n in names]:
            src, dst = os.path.join(update, f), os.path.join(game, f)
            if os.path.isfile(src) and not os.path.exists(dst): copy(src, dst)
    if not os.path.exists(os.path.join(game, "USRDIR", names[-1])): sys.exit("the 01.06 update is not installed")
    flash = os.environ.get("FLASH") or first("dev_flash")
    if not os.path.isdir(os.path.join(VFS, "dev_flash", "sys")):
        if not flash: sys.exit("no PS3 firmware (dev_flash)")
        copy_tree(flash, os.path.join(VFS, "dev_flash"))
    print("disc, update and firmware are in place")


def step_ppu():
    say("game code: about 51 000 functions, a few minutes")
    os.makedirs(at("analysis", "loader"), exist_ok=True)
    if need("recompiled/ppu_recomp.h"):
        out = fresh("recompiled")
        tool("repo/tools/ppu_loader.py", "elf/EBOOT.elf", "-o", "analysis/loader/")
        tool("repo/tools/find_functions.py", "elf/EBOOT.elf", "--seed-json", "analysis/loader/EBOOT.functions.json", "-o", "analysis/functions.json")
        tool("repo/tools/ppu_lifter.py", "elf/EBOOT.elf", "--functions", "analysis/functions.json", "--hle-stubs", "analysis/loader/EBOOT.imports.json",
             "--code-end", "0xF52D28", "--chunks", "64", "--output", out)
        tool("tools/patch_gamelog.py", out)          # PS3_GAME_LOG / PS3_FUNC_TRACE hooks
        tool("tools/patch_spinhint.py", out)         # Cell db8cyc spin hints -> PAUSE
        tool("tools/patch_fps.py", out)              # RPCS3 patches: 60 fps, no dynamic resolution (switchable)
        tool("repo/tools/ppu_flags.py", out)         # condition bits and carry in locals
        tool("repo/tools/ppu_regs.py", out)          # volatile registers in locals
        settle("recompiled")
    print("ready")


def lift_module(name, base):
    """One firmware module, moved to its address and lifted (symbols <name>_*)."""
    out, lift = at("firmware", name + "_out"), fresh("recompiled_prx/" + name)
    prx = at("firmware", name + ".prx")
    os.makedirs(out, exist_ok=True)
    tool("repo/tools/lift_prx.py", prx, "--base", hex(base), "--output", out + "/")
    def load(what): return json.load(open(os.path.join(out, f"{name}_{what}.json"), encoding="utf-8"))
    stubs = [{"library": lib, "nid": nid.lower(), "stub": stub.lower()} for lib, d in load("imports").items() for nid, stub in d.items()]
    json.dump(stubs, open(os.path.join(out, name + "_hle_stubs.json"), "w"), indent=1)
    d = open(prx, "rb").read()                       # the code ends where the first executable segment does
    phoff, phnum = struct.unpack_from(">Q", d, 32)[0], struct.unpack_from(">H", d, 56)[0]
    end = next(base + struct.unpack_from(">Q", d, o + 16)[0] + struct.unpack_from(">Q", d, o + 32)[0]
               for o in range(phoff, phoff + phnum * 56, 56) if struct.unpack_from(">I", d, o)[0] == 1 and struct.unpack_from(">I", d, o + 4)[0] & 1)
    p = os.path.join(out, name)
    tool("repo/tools/ppu_lifter.py", p + "_image.bin", "--raw", "--base", hex(base), "--toc", load("exports")["toc"], "--code-end", hex(end),
         "--functions", p + "_functions.json", "--hle-stubs", p + "_hle_stubs.json", "--symbol-prefix", name + "_",
         "--header-name", name + "_recomp.h", "--source-name", name + "_recomp.cpp", "--output", lift)
    tool("repo/tools/prx_exports.py", prx, "--symbol", name, "--out", os.path.join(lift, name + "_exports.c"))
    settle("recompiled_prx/" + name)


def step_prx():
    say("firmware modules")
    for name, base in MODULES:
        if need(f"recompiled_prx/{name}/{name}_exports.c"): lift_module(name, base)
        print(name, "ready")


def step_spu():
    say("SPU programs: images, job modules, sound, physics")
    os.makedirs(at("port", "spu"), exist_ok=True)
    if need("spu_programs/images/edgezlib_inflate.elf"): tool("tools/extract_spu_images.py")
    if need("port/spu/spu_workloads.c"):
        tool("repo/tools/build_spu_workloads.py", "--images", "spu_programs/images", "--lifted", "port/spu", "--out", "port/spu/spu_workloads.c",
             "--register-fn", "port_spu_register_all", "--constructor", "--allow-partial", "--lifter", "tools/spu_lifter_ret.py")
    if need("port/spu/jobmods_register.c"):
        tool("repo/tools/lift_jobmods.py", "--engine-elf", "elf/EBOOT.elf", "--out", "port/spu_jobs", "--symbol-prefix", "msjob",
             "--register", "port/spu_jobs/jobmods_register.c", "--seeds", "tools/spu_seeds/jobmod_seeds.json")
        bare = re.compile(r'#include "(?:\.\./)+runtime/spu/')      # the lifter's relative includes -> bare names
        for f in glob.glob(at("port", "spu_jobs", "*", "spu_recomp.[ch]")) + [at("port", "spu_jobs", "jobmods_register.c")]:
            name = os.path.basename(os.path.dirname(f))
            to = at("port", "spu") if name == "spu_jobs" else at("port", "spu", name if name.startswith("jobmod_") else "jobmod_" + name)
            os.makedirs(to, exist_ok=True)
            text = open(f, encoding="utf-8").read()
            with open(os.path.join(to, os.path.basename(f)), "w", encoding="utf-8") as o: o.write(bare.sub('#include "', text))
    if need("port/spu/pm_register.c"): tool("tools/lift_spurs_pms.py")
    for made, name in (("dsp_register.c", "lift_dsp_plugins"), ("picjobs_register.c", "lift_pic_jobmods"), ("havok_register.c", "lift_havok_tasks"),
                       ("lsovl_register.c", "lift_ls_overlays")):
        if need("port/spu/" + made): tool(f"tools/{name}.py")
    tool("tools/patch_mp3_ring.py")                  # a way out of Multistream's endless mixing loop
    print(len(glob.glob(at("port", "spu", "*", ""))), "SPU programs ready")


def setup(steps):
    for s in steps or STEPS:
        if s not in STEPS: sys.exit(f"no step {s}: " + " ".join(STEPS))
    for s in steps or STEPS: globals()["step_" + s]()
    say("ready to build")


# ---------------------------------------------------------------- build
def jobs():
    """One lifted file takes 3-4 GB to compile."""
    return int(os.environ.get("JOBS") or max(1, min(os.cpu_count() or 1, int((host.memory_gb() + 0.5) // 5))))


def profile_fits(cc):
    """The compiler profile speeds the game up. Older compilers cannot read it, they build without."""
    path = next((p for p in (at("build", "pgo", "port.profdata"), at("port", "port.profdata")) if os.path.exists(p)), None)
    if not path: return None
    out = subprocess.run([cc, "--version"], capture_output=True, text=True, env=host.environment(), **host.QUIET).stdout
    m = re.search(r"clang version (\d+)", out)
    return path if m and int(m[1]) >= 23 else None


def configure():
    cc, cxx = os.environ.get("CC") or host.which("clang"), os.environ.get("CXX") or host.which("clang++")
    if not cc or not cxx: sys.exit("no clang")
    old, cache = {}, os.path.join(BUILD, "CMakeCache.txt")
    if os.path.exists(cache): old = dict(re.findall(r"^(PORT_\w+):\w+=(.*)$", open(cache, encoding="utf-8", errors="replace").read(), re.M))
    args = {"CMAKE_BUILD_TYPE": "Release", "CMAKE_C_COMPILER": cc, "CMAKE_CXX_COMPILER": cxx, "CMAKE_EXE_LINKER_FLAGS": "-fuse-ld=lld",
            "Python3_EXECUTABLE": host.python(), "PS3RECOMP_DIR": at("repo"), "RECOMP_DIR": at("recompiled"), "LLE_DIR": at("recompiled_prx"),
            "PS3RECOMP_RSX_VULKAN": "ON", "PS3RECOMP_NEED_GLSLANG": "ON", "PS3RECOMP_FFMPEG_RUNTIME": "ON", "PORT_AVX2": "OFF", "PORT_ENABLE_SPU": "ON", "PORT_SPU_INPUTS": "",
            "SPU_DIR": at("port", "spu")}
    for k in ("PORT_SPU_AVX2", "PORT_PPU_AVX2"): args[k] = os.environ.get(k) or old.get(k) or "ON"
    profile = profile_fits(cc)
    args["PORT_PGO"] = os.environ.get("PORT_PGO") or ("use" if profile else "off")
    if profile: args["PORT_PGO_PROFILE"] = profile
    if WINDOWS or os.environ.get("PORT_KIT"):
        kit = os.environ.get("PORT_KIT") or os.path.join(host.KIT, "libs")
        args |= {"CMAKE_PREFIX_PATH": kit, "PS3RECOMP_FFMPEG_INCLUDE_DIR": os.path.join(kit, "include"), "PS3RECOMP_VULKAN_INCLUDE_DIR": os.path.join(kit, "include")}
    if os.environ.get("PORT_CROSS"): args |= {"CMAKE_SYSTEM_NAME": "Windows", "CMAKE_SYSTEM_PROCESSOR": "x86_64"}
    call(host.which("cmake") or "cmake", "-S", at("port"), "-B", BUILD, "-G", "Ninja", *[f"-D{k}={v.replace(os.sep, '/')}" for k, v in args.items()])


def build(only=None):
    if not os.path.exists(at("recompiled", "ppu_recomp.h")): sys.exit("no game code yet: port.py setup")
    if only != "build": configure()
    if only == "configure": return
    n, log = jobs(), os.path.join(os.path.dirname(BUILD), "port_build.log")
    print(f"building with {n} jobs; log: {log}", flush=True)
    p = subprocess.Popen([host.which("cmake") or "cmake", "--build", BUILD, "-j", str(n)], cwd=ROOT, env=host.environment(), stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", **host.QUIET)
    with open(log, "w", encoding="utf-8") as f:
        for line in p.stdout:
            f.write(line)
            if re.match(r"\[\d+/\d+\]", line) or "error:" in line or "FAILED" in line: print(line, end="", flush=True)
    if p.wait(): sys.exit("BUILD FAILED, see " + log)
    kit = os.path.join(host.KIT, "libs", "bin")
    if WINDOWS and os.path.isdir(kit):
        for f in glob.glob(os.path.join(kit, "*.dll")): shutil.copy2(f, BUILD)
    print(EXE, os.path.getsize(EXE) // 1000000, "MB")


# ---------------------------------------------------------------- run
def game_env():
    v = VFS
    e = {"PS3_TITLE": "MotorStorm Apocalypse (recomp)", "PS3_VFS_ROOT": os.path.join(v, "disc"), "PS3_HDD0_ROOT": os.path.join(v, "dev_hdd0"),
         "PS3_HDD1_ROOT": os.path.join(v, "dev_hdd1"), "PS3_DEV_FLASH": os.path.join(v, "dev_flash")}
    soft = {
        "PS3_LLE_DIR": at("firmware"),
        "PS3_HLE_UNRESOLVED": "fail",
        "PS3_VERBOSE": "0",                          # per-event trace lines cost frame time: 1 for debugging
        "SPU_MFC_LOOKUP_CACHE": "1",                 # without it a shared lock per channel access: 20 % of every SPU thread
        "SPU_INTERP_UNLIFTED": "1",                  # Multistream relocates some plugins at run time: no lift can match them
        "SPU_TASKSET_FORCE_HLE": "0137A880",         # Multistream's taskset: its real policy module stops inside the MP3 task
        "PS3_CAMERA": "0",                           # no PlayStation Eye: the game would open a virtual one for ever
        "D3D12_VSYNC": "0",
        "GCM_RT_BLIT_COMPOSITE": "1",                # the scene straight from the video card
        "SPU_LR_WAIT_US": "1000",                    # idle SPURS service waits for a lost reservation instead of polling
        "SPU_FLOAT_RZ": "1",
        "PS3RECOMP_VK_WINDOW": "1",
        "PS3RECOMP_VK_GUEST_PROGRAMS": "1",
        "VK_DRAW_BATCH": "1",
        "VK_BATCH_EARLY_OPS": "256",
        "PS3RECOMP_SPIRV_CACHE": at("cache", "spirv"),   # translated shaders of earlier runs
        "__NV_PRIME_RENDER_OFFLOAD": "1",            # hybrid laptops: the window on the fast card too
        "__VK_LAYER_NV_optimus": "NVIDIA_only",
    }
    return {**{k: x for k, x in soft.items() if not os.environ.get(k)}, **e}


def run(seconds="120", *extra):
    stamp = time.strftime("%Y%m%d-%H%M%S")
    os.makedirs(LOGS, exist_ok=True)
    log = os.path.join(LOGS, f"port-{stamp}.log")
    env = {**host.environment(), **game_env()}
    env.setdefault("PS3RECOMP_BENCH_LOG", os.path.join(LOGS, f"bench-{stamp}.csv"))    # a line a second: fps, threads, stutters. Empty = none
    env.update(kv.split("=", 1) for kv in extra)
    os.makedirs(env["PS3RECOMP_SPIRV_CACHE"], exist_ok=True)
    tee = os.environ.get("RUN_TEE") == "1"           # the launcher reads the output too
    print("log:", log, flush=True)
    with open(log, "ab", buffering=0) as f:
        f.write(f"== Beta {host.VERSION}, {sys.platform}, {time.ctime()} secs={seconds} extra={' '.join(extra)}\n".encode())
        p = subprocess.Popen([EXE, at("elf", "EBOOT.elf")], cwd=VFS, env=env, stdout=subprocess.PIPE if tee else f, stderr=subprocess.STDOUT, **host.QUIET)
        late = []
        def end():
            late.append(1)
            p.terminate()
            try: p.wait(5)
            except subprocess.TimeoutExpired: p.kill()
        clock = threading.Timer(float(seconds), end) if float(seconds) else None
        if clock: clock.daemon = True; clock.start()
        if tee:
            for line in iter(p.stdout.readline, b""):
                f.write(line)
                sys.stdout.buffer.write(line)
                sys.stdout.buffer.flush()
        rc = p.wait()
        if clock: clock.cancel()
        rc = 124 if late else 128 - rc if rc < 0 else rc
        f.write(f"== exit {rc}\n".encode())
    print(f"{log} exit={rc} lines={sum(1 for _ in open(log, 'rb'))}", flush=True)


if __name__ == "__main__":
    a = sys.argv[1:]
    try:
        if a[:1] == ["setup"]: setup(a[1:])
        elif a[:1] == ["build"] and len(a) < 3: build(*a[1:])
        elif a[:1] == ["run"]: run(*a[1:])
        else: sys.exit(__doc__)
    except subprocess.CalledProcessError as e: sys.exit(f"failed ({e.returncode}): " + " ".join(map(str, e.cmd[:6])))
