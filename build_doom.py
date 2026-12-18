#!/usr/bin/env python3
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
SDK = ROOT / "build" / "sdk"
DG_DIR = HERE / "doomgeneric" / "doomgeneric"
OUT_DIR = ROOT / "build" / "doom"

EXCLUDE_C = {
    "doomgeneric_allegro.c",
    "doomgeneric_emscripten.c",
    "doomgeneric_linuxvt.c",
    "doomgeneric_sdl.c",
    "doomgeneric_soso.c",
    "doomgeneric_sosox.c",
    "doomgeneric_win.c",
    "doomgeneric_xlib.c",
    "i_allegromusic.c",
    "i_allegrosound.c",
    "i_sdlmusic.c",
    "i_sdlsound.c",
}


def find_tool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    if platform.system() == "Windows":
        p = Path(r"C:\Program Files\LLVM\bin") / f"{name}.exe"
        if p.exists():
            return str(p)
    return name


def main() -> int:
    if not DG_DIR.exists():
        print(f"Error: {DG_DIR} not found. Did you clone doomgeneric into ports/doomgeneric?")
        return 1
    if not (SDK / "lib" / "libc.a").exists():
        print("Error: build/sdk/lib/libc.a missing. Run 'python3 build.py' first.")
        return 1

    clang = os.environ.get("CLANG", find_tool("clang"))
    clangxx = os.environ.get("CLANGXX", find_tool("clang++"))
    lld = os.environ.get("LLD", find_tool("ld.lld"))

    OUT_DIR.mkdir(parents=True, exist_ok=True)

    common_flags = [
        "--target=x86_64-unknown-none-elf",
        "-ffreestanding",
        "-mstackrealign",
        "-mno-red-zone",
        "-fPIE",
        "-O2",
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
        "-Wno-missing-field-initializers",
        "-D__computios__",
        "-DNORMALUNIX",
        "-DNO_DIALOGS",
        "-DFEATURE_SOUND",
        f"-I{SDK / 'include'}",
        f"-I{DG_DIR}",
    ]

    objs: list[Path] = []

    for c_src in sorted(DG_DIR.glob("*.c")):
        if c_src.name in EXCLUDE_C:
            continue
        obj = OUT_DIR / f"{c_src.stem}.o"
        if not obj.exists() or c_src.stat().st_mtime > obj.stat().st_mtime:
            print(f"[CC]  {c_src.name}")
            subprocess.run(
                [clang, *common_flags, "-std=gnu11", "-c", str(c_src), "-o", str(obj)],
                check=True,
            )
        objs.append(obj)

    for cpp_src in sorted(DG_DIR.glob("*.cpp")):
        cpp_obj = OUT_DIR / f"{cpp_src.stem}.o"
        if not cpp_obj.exists() or cpp_src.stat().st_mtime > cpp_obj.stat().st_mtime:
            print(f"[CXX] {cpp_src.name}")
            subprocess.run(
                [
                    clangxx,
                    *common_flags,
                    "-std=gnu++17",
                    "-fno-exceptions",
                    "-fno-rtti",
                    "-c",
                    str(cpp_src),
                    "-o",
                    str(cpp_obj),
                ],
                check=True,
            )
        objs.append(cpp_obj)

    elf = ROOT / "build" / "doom.elf"
    print(f"[LD]  {elf}")
    subprocess.run(
        [
            lld,
            "-T",
            str(SDK / "lib" / "user.ld"),
            "--wrap=fopen",
            "--wrap=fread",
            "--wrap=fseek",
            "--wrap=ftell",
            "--wrap=fclose",
            str(SDK / "lib" / "crt0.o"),
            *[str(o) for o in objs],
            str(SDK / "lib" / "libc.a"),
            "-o",
            str(elf),
        ],
        check=True,
    )

    print(f"\nBuilt {elf} ({elf.stat().st_size // 1024} KiB)!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())