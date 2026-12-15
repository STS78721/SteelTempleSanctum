"""Builds SteelTemple Sanctum for Linux x86_64 and packs a self-contained AppImage.

Usage (on Linux x86_64 with g++/clang++, cmake, ninja, pkg-config, libcurl4-openssl-dev):
    python3 tools/build_linux.py [--sdl /path/to/sdl3-prefix] [--out dist] [--skip-appimage]

Emits into <out>/:
  - SteelTemple-Sanctum-<ver>-x86_64.AppImage
  - SteelTemple-Sanctum-<ver>-x86_64.AppImage.sha256
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IMGUI = ROOT / "third_party/imgui"
SOURCES = sorted((ROOT / "src").glob("*.cpp")) + [
    IMGUI / "imgui.cpp",
    IMGUI / "imgui_draw.cpp",
    IMGUI / "imgui_tables.cpp",
    IMGUI / "imgui_widgets.cpp",
    IMGUI / "backends/imgui_impl_sdl3.cpp",
    IMGUI / "backends/imgui_impl_sdlrenderer3.cpp",
]
SKIP_ASSETS = {".rc", ".manifest", ".ico"}

APPIMAGETOOL_URL = (
    "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"
)


def sanctum_version() -> str:
    m = re.search(r'#define SANCTUM_VERSION "([^"]+)"', (ROOT / "src/selfupdate.h").read_text(encoding="utf-8"))
    if not m:
        sys.exit("Could not read SANCTUM_VERSION from src/selfupdate.h")
    return m.group(1)


def find_sdl(prefix: str | None) -> tuple[list[str], list[str], Path | None]:
    if prefix:
        p = Path(prefix).resolve()
        inc = p / "include"
        lib = p / "lib"
        if not lib.is_dir() and (p / "lib64").is_dir():
            lib = p / "lib64"
        so = next(iter(sorted(lib.glob("libSDL3.so.0*"))), None) or next(iter(sorted(lib.glob("libSDL3.so*"))), None)
        return [f"-I{inc}"], [f"-L{lib}", "-lSDL3", "-Wl,-rpath,$ORIGIN/lib"], so
    cflags = subprocess.check_output(["pkg-config", "--cflags", "sdl3"], text=True).split()
    libs = subprocess.check_output(["pkg-config", "--libs", "sdl3"], text=True).split()
    libdir = subprocess.check_output(["pkg-config", "--variable=libdir", "sdl3"], text=True).strip()
    so = next(iter(sorted(Path(libdir).glob("libSDL3.so.0*"))), None)
    return cflags, libs + ["-Wl,-rpath,$ORIGIN/lib"], so


def ensure_appimagetool(cache_dir: Path) -> Path:
    tool = shutil.which("appimagetool")
    if tool:
        return Path(tool)
    cache_dir.mkdir(parents=True, exist_ok=True)
    dst = cache_dir / "appimagetool-x86_64.AppImage"
    if not dst.is_file():
        print(f"Downloading appimagetool -> {dst}")
        urllib.request.urlretrieve(APPIMAGETOOL_URL, dst)
        dst.chmod(0o755)
    return dst


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sdl", default=os.environ.get("SANCTUM_SDL"), help="SDL3 install prefix (or pkg-config sdl3)")
    ap.add_argument("--cxx", default=os.environ.get("CXX", "g++"), help="C++20 compiler")
    ap.add_argument("--out", default=str(ROOT / "dist"), help="Output directory")
    ap.add_argument("--build-dir", default=str(ROOT / "build/linux"), help="Intermediate build directory")
    ap.add_argument("--skip-appimage", action="store_true", help="Build binary + AppDir without running appimagetool")
    args = ap.parse_args()

    ver = sanctum_version()
    bdir = Path(args.build_dir).resolve()
    obj_dir = bdir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    sdl_cflags, sdl_libs, sdl_so = find_sdl(args.sdl)
    curl_cflags = subprocess.check_output(["pkg-config", "--cflags", "libcurl"], text=True).split()
    curl_libs = subprocess.check_output(["pkg-config", "--libs", "libcurl"], text=True).split()

    flags = [
        "-std=c++20",
        "-O2",
        "-march=x86-64-v2",
        *sdl_cflags,
        *curl_cflags,
        f"-I{IMGUI}",
        f"-I{IMGUI / 'backends'}",
        f"-I{ROOT / 'third_party/stb'}",
        "-Wall",
        "-Wno-unused-function",
    ]
    headers = max(p.stat().st_mtime for p in (ROOT / "src").glob("*.h"))

    def compile_one(src: Path) -> Path:
        obj = obj_dir / (src.stem + ".o")
        newest = max(src.stat().st_mtime, headers if src.parent.name == "src" else 0)
        if obj.exists() and obj.stat().st_mtime >= newest:
            return obj
        r = subprocess.run([args.cxx, *flags, "-c", str(src), "-o", str(obj)], capture_output=True, text=True)
        if r.returncode:
            sys.exit(f"{src.name}:\n{r.stderr}")
        if r.stderr.strip():
            print(r.stderr, file=sys.stderr)
        print(f"  {src.name}")
        return obj

    with ThreadPoolExecutor() as pool:
        objs = list(pool.map(compile_one, SOURCES))

    exe = bdir / "SteelTemple-Sanctum"
    link = [args.cxx, *[str(o) for o in objs], "-o", str(exe), *sdl_libs, *curl_libs, "-lpthread", "-ldl", "-lm"]
    subprocess.run(link, check=True)
    subprocess.run(["strip", "--strip-unneeded", str(exe)], check=False)
    print(f"Built {exe} ({exe.stat().st_size / 2**20:.2f} MiB)")

    # Print DT_NEEDED & max glibc version audit
    needed = subprocess.check_output(["readelf", "-d", str(exe)], text=True)
    print("DT_NEEDED:")
    for line in needed.splitlines():
        if "(NEEDED)" in line:
            print(" ", line.strip())

    # Assemble AppDir
    appdir = bdir / "AppDir"
    if appdir.exists():
        shutil.rmtree(appdir)
    bin_dir = appdir / "usr/bin"
    lib_dir = bin_dir / "lib"
    bin_dir.mkdir(parents=True)
    lib_dir.mkdir(parents=True)

    shutil.copy2(exe, bin_dir / "SteelTemple-Sanctum")
    (bin_dir / "SteelTemple-Sanctum").chmod(0o755)

    # Bundle libSDL3.so.0 so SteamOS / any distro gets exact SDL3 3.4 without installing system packages
    if sdl_so and sdl_so.exists():
        real_so = sdl_so.resolve()
        shutil.copy2(real_so, lib_dir / "libSDL3.so.0")
        (lib_dir / "libSDL3.so.0").chmod(0o755)
        print(f"Bundled {real_so} -> usr/bin/lib/libSDL3.so.0")

    # Copy assets (strict allowlist, no .rc/.manifest/.ico)
    assets_dst = bin_dir / "assets"
    for f in sorted((ROOT / "assets").rglob("*")):
        if f.is_file() and f.suffix.lower() not in SKIP_ASSETS:
            rel = f.relative_to(ROOT / "assets")
            dst = assets_dst / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(f, dst)

    # Copy licenses
    lic_dst = bin_dir / "licenses"
    lic_dst.mkdir(parents=True, exist_ok=True)
    for lic in sorted((ROOT / "third_party").rglob("LICENSE*")):
        shutil.copy2(lic, lic_dst / f"{lic.parent.name}-{lic.name}")
    if (ROOT / "LICENSE").is_file():
        shutil.copy2(ROOT / "LICENSE", bin_dir / "LICENSE")

    # Icon + .desktop + AppRun
    shutil.copy2(ROOT / "assets/icon.png", appdir / "steeltemple-sanctum.png")
    shutil.copy2(ROOT / "assets/icon.png", appdir / ".DirIcon")
    desktop = (
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=SteelTemple Sanctum\n"
        "Comment=One home for every SteelTemple PC port\n"
        "Exec=SteelTemple-Sanctum\n"
        "Icon=steeltemple-sanctum\n"
        "Categories=Game;\n"
        "Terminal=false\n"
    )
    (appdir / "steeltemple-sanctum.desktop").write_text(desktop, encoding="utf-8")

    apprun = (
        "#!/bin/sh\n"
        'HERE="$(dirname "$(readlink -f "$0")")"\n'
        'export LD_LIBRARY_PATH="$HERE/usr/bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
        'exec "$HERE/usr/bin/SteelTemple-Sanctum" "$@"\n'
    )
    apprun_path = appdir / "AppRun"
    apprun_path.write_text(apprun, encoding="utf-8")
    apprun_path.chmod(apprun_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    if args.skip_appimage:
        print(f"AppDir staged at {appdir} (--skip-appimage)")
        return

    tool = ensure_appimagetool(bdir / "tools")
    appimage = out_dir / f"SteelTemple-Sanctum-{ver}-x86_64.AppImage"
    env = os.environ.copy()
    env["ARCH"] = "x86_64"
    env["APPIMAGE_EXTRACT_AND_RUN"] = "1"
    subprocess.run([str(tool), "--no-appstream", str(appdir), str(appimage)], env=env, check=True)
    appimage.chmod(0o755)
    digest = hashlib.sha256(appimage.read_bytes()).hexdigest()
    sha_file = out_dir / f"{appimage.name}.sha256"
    sha_file.write_text(f"{digest}  {appimage.name}\n", encoding="utf-8")
    print(f"{appimage}  {appimage.stat().st_size / 1e6:.2f} MB  sha256 {digest}")


if __name__ == "__main__":
    main()
