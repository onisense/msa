#!/usr/bin/env python3
"""Puts the packages together: only files named here go in, and nothing of the game may be among them.

  make_release.py source DIR          the repository as it is published
  make_release.py linux DIR           DIR/<name>/ and DIR/<name>.tar.gz
  make_release.py windows DIR PARTS   the same and .zip, with the compiler, Python and Qt from PARTS (llvm/ cmake/ ninja/ libs/ python/ side/)
"""
import glob, os, re, shutil, subprocess, sys, tarfile, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import host
NAME = "MotorStorm-Apocalypse-PC-Beta-" + host.VERSION
TOP = ["LICENSE", "THIRD_PARTY.md", "README.md", "launcher.py", "servers/motorstorm-world-online.png"]
TOOLS = ["tools/*.py", "tools/hd_ui.c", "tools/lang/*.json", "tools/spu_seeds/*"]
PORT = ["port/*.cpp", "port/*.h", "port/*.inc", "port/CMakeLists.txt"]
REPO = ["CMakeLists.txt", "LICENSE", "README.md", "CONTRIBUTORS.md", "CITATION.cff", "requirements.txt", "cmake", "config", "include", "libs", "runtime", "templates", "third_party", "tools"]
SOURCE = ["CONTRIBUTING.md", "docs/*", "packaging/*", "tools/dev/make_*.py", "tools/dev/test_launcher_ui.py"]
SKIP = {"__pycache__", ".git", ".github", "tests", "metal", "__MACOSX"}


def put(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def globs(patterns, to):
    for p in patterns:
        found = [f for f in glob.glob(os.path.join(ROOT, p)) if os.path.isfile(f)]
        if not found: sys.exit("nothing matches " + p)
        for f in found: put(f, os.path.join(to, os.path.relpath(f, ROOT)))


def tree(src, dst, keep=lambda rel: True):
    for d, sub, files in os.walk(src):
        sub[:] = sorted(s for s in sub if s not in SKIP)
        for f in files:
            rel = os.path.relpath(os.path.join(d, f), src)
            if not f.endswith((".pyc", ".orig", ".rej")) and keep(rel.replace(os.sep, "/")): put(os.path.join(d, f), os.path.join(dst, rel))


def common(to):
    globs(TOP + TOOLS + PORT, to)
    for n in REPO:
        src = os.path.join(ROOT, "repo", n)
        tree(src, os.path.join(to, "repo", n)) if os.path.isdir(src) else put(src, os.path.join(to, "repo", n))
    put(os.path.join(ROOT, "packaging", "start.sh"), os.path.join(to, "start.sh"))


def profile(to):
    """Counters of a training run (function names and numbers, no code): the compiler lays the program out by them. Without the folders of this computer."""
    src, dst = os.path.join(ROOT, "build", "pgo", "port.profdata"), os.path.join(to, "port", "port.profdata")
    if not os.path.exists(src): return print("no profile: this package builds a slower game")
    text = subprocess.run(["llvm-profdata", "merge", "-text", src, "-o", "-"], capture_output=True, check=True).stdout
    with open(dst + ".txt", "wb") as f: f.write(re.sub(rb"(?m)^/[^;\n]*/([^/;\n]+;)", rb"\1", text))
    subprocess.run(["llvm-profdata", "merge", dst + ".txt", "-o", dst], check=True)
    os.remove(dst + ".txt")


# ---------------------------------------------------------------- what Windows does not have
LLVM_BIN = re.compile(r"(clang-23|clang|clang\+\+|ld\.lld|lld|llvm-(ar|ranlib|nm|objcopy|strip|rc|windres|cvtres|profdata|objdump|readobj|dlltool)|windres|x86_64-w64-mingw32-(clang|clang\+\+|gcc|g\+\+|windres|ar|ranlib)|widl)\.exe"
                      r"|x86_64-(w64-mingw32|pc-windows-gnu).*\.cfg|mingw32-common\.cfg|(libLLVM.*|libclang-cpp|libc\+\+|libunwind|libwinpthread.*|libomp|zlib.*|libzstd.*)\.dll", re.I)


def llvm(rel):
    top = rel.split("/")[0]
    if top == "bin": return bool(LLVM_BIN.fullmatch(rel[4:])) or rel.endswith(".cfg") and "x86_64" in rel
    if top == "lib": return rel.startswith("lib/clang/") and not re.search(r"aarch64|arm|i386|i686|lib/linux|san|fuzzer|/lib/darwin", rel)
    return top in ("include", "x86_64-w64-mingw32", "LICENSE.TXT") and not rel.endswith((".idl", ".tlb"))


QT = re.compile(r"PySide6/(__init__\.py|_config\.py|_git_pyside_version\.py|pyside6\.abi3\.dll|Qt(Core|Gui|Widgets)\.pyd|Qt6(Core|Gui|Widgets)\.dll|(msvcp|vcruntime|concrt)[^/]*\.dll"
                r"|plugins/(platforms/qwindows|styles/[^/]+|imageformats/(qjpeg|qwebp|qico|qgif))\.dll|support/.*\.py)"
                r"|shiboken6/([^/]+\.(py|pyd|dll))|[^/]+\.dist-info/(METADATA|licenses/.*)")


def windows(to, parts):
    kit = os.path.join(to, "toolchain")
    tree(os.path.join(parts, "llvm"), os.path.join(kit, "llvm"), llvm)
    tree(os.path.join(parts, "cmake"), os.path.join(kit, "cmake"), lambda r: r == "bin/cmake.exe" or r.startswith("share/cmake") and "/Help/" not in r or r.startswith("doc/") and "LICENSE" in r)
    tree(os.path.join(parts, "ninja"), os.path.join(kit, "ninja"))
    tree(os.path.join(parts, "libs"), os.path.join(kit, "libs"))
    tree(os.path.join(parts, "licenses"), os.path.join(kit, "licenses"))
    py = os.path.join(to, "python")
    tree(os.path.join(parts, "python"), py, lambda r: not r.endswith("._pth"))      # with that file Python would not look beside a script
    tree(os.path.join(parts, "side"), os.path.join(py, "Lib", "site-packages"), lambda r: bool(QT.fullmatch(r)))
    os.remove(os.path.join(to, "start.sh"))
    cross = os.environ.get("CROSS", "")             # llvm-mingw for this computer: .../bin/x86_64-w64-mingw32-
    work = os.path.join(ROOT, "packaging")
    res = os.path.join(to, "start.res.o")
    subprocess.run([cross + "windres", "start.rc", "-O", "coff", "-o", res], cwd=work, check=True)
    subprocess.run([cross + "clang", "-O2", "-s", "-municode", "-mwindows", "-o", os.path.join(to, "MotorStorm Launcher.exe"), "start.c", res], cwd=work, check=True)
    os.remove(res)


# ---------------------------------------------------------------- the check
GAME = (".psarc", ".elf", ".self", ".sprx", ".prx", ".pup", ".pkg", ".rap", ".rpk", ".dds", ".sfo", ".pfd", ".profraw", ".log", ".spirv")
MADE = re.compile(r"(^|/)(ppu_recomp_\d+\.cpp|spu_recomp\.[ch]|\w+_register\.c|spu_workloads\.c|recompiled\w*|spu_programs|launcher\.json|profile|firmware|vfs|saves|logs|elf)(/|$)")


def check(to, private=()):
    """Every file looked at: names of game files and of generated code, their first bytes, and words that belong to the person who made this."""
    bad, n = [], 0
    words = [w.encode() for w in private if w]
    for d, _, files in os.walk(to):
        for f in files:
            p = os.path.join(d, f); rel = os.path.relpath(p, to).replace(os.sep, "/"); n += 1
            own = not rel.startswith(("toolchain/", "python/"))
            if own and (f.lower().endswith(GAME) or MADE.search(rel) and not rel.startswith("repo/")): bad.append(rel + ": belongs to the game or was made from it")
            with open(p, "rb") as o: data = o.read()
            if data[:4] in (b"\x7fELF", b"SCE\0", b"PSAR", b"\0PSF") : bad.append(rel + ": a console program or archive")
            bad += [f"{rel}: contains '{w.decode()}'" for w in words if w.lower() in data.lower()]
    return n, bad


def pack(top, name, kind):
    base = os.path.join(top, name)
    if kind == "zip":
        with zipfile.ZipFile(base + ".zip", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for d, _, files in os.walk(base):
                for f in sorted(files): z.write(os.path.join(d, f), os.path.relpath(os.path.join(d, f), top))
        return base + ".zip"
    def plain(t): t.uid = t.gid = 0; t.uname = t.gname = ""; return t
    with tarfile.open(base + ".tar.gz", "w:gz", compresslevel=9) as t: t.add(base, name, filter=plain)
    return base + ".tar.gz"


def main(a):
    if len(a) < 2 or a[0] not in ("source", "linux", "windows") or (a[0] == "windows") != (len(a) == 3): sys.exit(__doc__)
    kind, top = a[0], os.path.abspath(a[1])
    name = "source" if kind == "source" else f"{NAME}-{kind}"
    to = os.path.join(top, name)
    if os.path.exists(to): sys.exit(to + " is there already")
    common(to)
    if kind == "source":
        globs(SOURCE, to)
        put(os.path.join(ROOT, "packaging", "gitignore"), os.path.join(to, ".gitignore"))
    else: profile(to)
    if kind == "windows": windows(to, os.path.abspath(a[2]))
    n, bad = check(to, [os.path.expanduser("~"), *os.environ.get("PRIVATE", "").split(",")])
    if bad: sys.exit("NOT READY:\n" + "\n".join(bad[:60]))
    print(f"{n} files checked, {sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(to) for f in fs) / 1e6:.0f} MB")
    if kind != "source":
        out = pack(top, name, "zip" if kind == "windows" else "tar")
        print(out, f"{os.path.getsize(out) / 1e6:.0f} MB")


if __name__ == "__main__": main(sys.argv[1:])
