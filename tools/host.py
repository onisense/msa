"""What differs between Linux and Windows, in one place."""
import ctypes, os, shutil, signal, subprocess, sys, zipfile

WINDOWS = sys.platform == "win32"
VERSION = "0.1.0"                                # a Beta
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KIT = os.path.join(ROOT, "toolchain")          # the Windows package brings its own compiler and libraries
EXT = ".exe" if WINDOWS else ""
EXE = os.path.join(ROOT, "build", "port", "MotorStormRecomp" + EXT)
QUIET = {"creationflags": 0x08000000} if WINDOWS else {}        # CREATE_NO_WINDOW: no black console boxes


def python():
    """The interpreter for helper programs: with a window-less launcher this is python.exe beside pythonw.exe."""
    p = sys.executable
    if WINDOWS and os.path.basename(p).lower() == "pythonw.exe": p = os.path.join(os.path.dirname(p), "python.exe")
    return p


def kit_path():
    return [d for d in (os.path.join(KIT, "llvm", "bin"), os.path.join(KIT, "cmake", "bin"), os.path.join(KIT, "ninja")) if os.path.isdir(d)]


def environment(**more):
    env = dict(os.environ, PYTHONUTF8="1", PYTHONUNBUFFERED="1", PYTHONNOUSERSITE="1", **more)
    if kit_path(): env["PATH"] = os.pathsep.join(kit_path() + [env.get("PATH", "")])
    return env


def which(name): return shutil.which(name, path=environment()["PATH"])


def memory_gb():
    if WINDOWS:
        class Status(ctypes.Structure):
            _fields_ = [("size", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in ("total", "free", "a", "b", "c", "d", "e")]
        s = Status(size=ctypes.sizeof(Status))
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(s))
        return s.total / 2 ** 30
    return os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / 2 ** 30


def clone(src, dst):
    """An instant copy that takes no space, where the file system can do it (btrfs, xfs)."""
    if WINDOWS: return False
    import errno, fcntl
    try:
        with open(src, "rb") as a, open(dst, "wb") as b: fcntl.ioctl(b, 0x40049409, a.fileno())
        return True
    except OSError as e:
        if e.errno not in (errno.EOPNOTSUPP, errno.EXDEV, errno.EINVAL, errno.ENOTTY, errno.ENOSYS): raise
        return False


def start(cmd, **kw):
    """A program with everything it starts in one group, so that stop() ends all of it."""
    return subprocess.Popen(cmd, **({**QUIET, **kw} if WINDOWS else {**kw, "start_new_session": True}))


def stop(p, hard=False):
    """Ends a program from start() and its children."""
    if WINDOWS:
        if p.poll() is None: subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **QUIET)
        return
    try: os.killpg(p.pid, signal.SIGKILL if hard else signal.SIGTERM)
    except ProcessLookupError: pass


def game_running():
    if WINDOWS:
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq MotorStormRecomp.exe", "/NH"], capture_output=True, **QUIET).stdout
        return b"motorstormrecomp" in out.lower()
    return subprocess.run(["pgrep", "-x", "MotorStormRecom"], capture_output=True).returncode == 0


def show(target):
    """A folder or a link in the program the player uses for it."""
    if WINDOWS: os.startfile(target)
    else: subprocess.Popen(["xdg-open", target], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def archiver():
    """bsdtar opens zip, 7z and rar. Windows 10 and later have it under the name tar."""
    if WINDOWS:
        p = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "tar.exe")
        return p if os.path.exists(p) else None
    return shutil.which("bsdtar")


def unpack(src, into):
    """An archive into a folder. bsdtar refuses absolute paths and '..'; without it Python opens zip files, and drops them too."""
    src, tar = os.path.abspath(src), archiver()
    if tar:
        done = subprocess.run([tar, "-xf", src, "-C", into] + ([] if WINDOWS else ["--no-same-owner", "--no-same-permissions"]),
                              stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **QUIET)
        if not done.returncode: return
        if not zipfile.is_zipfile(src): raise subprocess.CalledProcessError(done.returncode, tar)
    if not zipfile.is_zipfile(src): raise OSError("bsdtar (libarchive) is needed to open this archive")
    with zipfile.ZipFile(src) as z: z.extractall(into)


def aes(mode, key, data, iv=bytes(16), decrypt=False):
    """AES-128 without padding: "ecb", "cbc" or "ctr". Linux asks the openssl program, Windows its own bcrypt.dll. ValueError: it did not work."""
    if not WINDOWS:
        way = ["-d"] if decrypt else []
        try: out = subprocess.run(["openssl", "enc", *way, "-aes-128-" + mode, "-K", key.hex(), *([] if mode == "ecb" else ["-iv", iv.hex()]), "-nopad"], input=data, capture_output=True).stdout
        except OSError: out = b""
        if len(out) != len(data): raise ValueError("openssl")
        return out
    if mode == "ctr":
        n, first = (len(data) + 15) // 16, int.from_bytes(iv, "big")
        pad = aes("ecb", key, b"".join(((first + i) % (1 << 128)).to_bytes(16, "big") for i in range(n)))[:len(data)]
        return (int.from_bytes(data, "big") ^ int.from_bytes(pad, "big")).to_bytes(len(data), "big")
    if not data: return b""
    lib, p, made, k, got = ctypes.WinDLL("bcrypt"), ctypes.c_void_p, ctypes.c_void_p(), ctypes.c_void_p(), ctypes.c_ulong()
    chain = ctypes.create_unicode_buffer("ChainingMode" + mode.upper())
    out, start = ctypes.create_string_buffer(len(data)), ctypes.create_string_buffer(iv, 16)
    bad = lib.BCryptOpenAlgorithmProvider(ctypes.byref(made), ctypes.c_wchar_p("AES"), None, 0)
    try:
        bad = bad or lib.BCryptSetProperty(made, ctypes.c_wchar_p("ChainingMode"), chain, ctypes.sizeof(chain), 0)
        bad = bad or lib.BCryptGenerateSymmetricKey(made, ctypes.byref(k), None, 0, key, len(key), 0)
        bad = bad or (lib.BCryptDecrypt if decrypt else lib.BCryptEncrypt)(k, data, len(data), None, None if mode == "ecb" else start, 0 if mode == "ecb" else 16,
                                                                           out, len(data), ctypes.byref(got), 0)
    finally:
        if k: lib.BCryptDestroyKey(k)
        if made: lib.BCryptCloseAlgorithmProvider(made, 0)
    if bad or got.value != len(data): raise ValueError("bcrypt")
    return out.raw


def gently(cmd):
    """Popen arguments for long work that must not slow the player's computer down."""
    return {"args": cmd, "creationflags": 0x08004000} if WINDOWS else {"args": ["nice", "-n", "15", *cmd]}


def gpus():
    """Names of the Vulkan devices. Asked in a program of its own: a driver that falls over must not take the launcher along."""
    try: out = subprocess.run([python(), "-X", "utf8", os.path.abspath(__file__), "gpus"], capture_output=True, timeout=15, **QUIET).stdout
    except (OSError, subprocess.TimeoutExpired): return []
    return [n for n in out.decode("utf-8", "replace").splitlines() if n.strip()]


def _gpus():
    p, u32 = ctypes.c_void_p, ctypes.c_uint32
    vk = ctypes.WinDLL("vulkan-1.dll") if WINDOWS else ctypes.CDLL("libvulkan.so.1")
    class Create(ctypes.Structure): _fields_ = [("type", u32), ("next", p), ("flags", u32), ("app", p), ("layers", u32), ("l", p), ("extensions", u32), ("e", p)]
    made, n = p(), u32()
    if vk.vkCreateInstance(ctypes.byref(Create(type=1)), None, ctypes.byref(made)): return
    vk.vkEnumeratePhysicalDevices(made, ctypes.byref(n), None)
    devices = (p * n.value)()
    vk.vkEnumeratePhysicalDevices(made, ctypes.byref(n), devices)
    for d in devices:
        about = ctypes.create_string_buffer(4096)               # VkPhysicalDeviceProperties: five numbers, then the name
        vk.vkGetPhysicalDeviceProperties(p(d), about)
        print(about.raw[20:276].split(b"\0")[0].decode("utf-8", "replace"))


# ---------------------------------------------------------------- what the build needs
# program: its package for pacman, apt, dnf, zypper
PACKAGES = {"clang": ("clang",) * 4, "ld.lld": ("lld",) * 4, "cmake": ("cmake",) * 4, "ninja": ("ninja", "ninja-build", "ninja-build", "ninja"),
            "git": ("git",) * 4, "openssl": ("openssl",) * 4, "bsdtar": ("libarchive", "libarchive-tools", "bsdtar", "bsdtar")}
HEADERS = {"vulkan/vulkan.h": ("vulkan-headers", "libvulkan-dev", "vulkan-headers", "vulkan-devel"),
           "SDL2/SDL.h": ("sdl2-compat", "libsdl2-dev", "SDL2-devel", "SDL2-devel"),
           "glslang/Public/ShaderLang.h": ("glslang", "glslang-dev glslang-tools spirv-tools", "glslang-devel spirv-tools-devel", "glslang-devel spirv-tools-devel"),
           "libavcodec/avcodec.h": ("ffmpeg", "libavcodec-dev", "libavcodec-free-devel", "ffmpeg-devel")}
MANAGERS = (("pacman", "sudo pacman -S --needed"), ("apt-get", "sudo apt install"), ("dnf", "sudo dnf install"), ("zypper", "sudo zypper install"))


def missing_tools(which=None):
    """What the build needs and the system lacks: packages on Linux, parts of toolchain/ on Windows."""
    if WINDOWS:
        parts = ("llvm/bin/clang.exe", "cmake/bin/cmake.exe", "ninja/ninja.exe", "libs/include/SDL2/SDL.h", "libs/include/vulkan/vulkan.h")
        return ["toolchain"] if any(not os.path.exists(os.path.join(KIT, *f.split("/"))) for f in parts) else []
    which = which or shutil.which
    kind = next((i for i, (m, _) in enumerate(MANAGERS) if shutil.which(m)), 0)
    out = [p[kind] for name, p in PACKAGES.items() if not which(name)]
    roots = ["/usr/include", "/usr/local/include"] + ["/usr/include/" + d for d in ("x86_64-linux-gnu", "ffmpeg")]
    out += [p[kind] for name, p in HEADERS.items() if not any(os.path.exists(os.path.join(r, name)) for r in roots)]
    return list(dict.fromkeys(out))


def install_command(packages):
    return next((c for m, c in MANAGERS if shutil.which(m)), MANAGERS[0][1]) + " " + " ".join(packages)


def rpcs3_homes():
    """Where RPCS3 keeps dev_flash and dev_hdd0, the port's own copy first."""
    own = os.path.join(ROOT, "cache", "rpcs3-home", *(["app"] if WINDOWS else []))
    return [d for d in (os.environ.get("RPCS3_DIR"), os.path.join(own, "config", "rpcs3"), own,
                        None if WINDOWS else os.path.expanduser("~/.config/rpcs3"),
                        None if WINDOWS else os.path.expanduser("~/.var/app/net.rpcs3.RPCS3/config/rpcs3")) if d and os.path.isdir(d)]


if __name__ == "__main__" and sys.argv[1:] == ["gpus"]: _gpus()
