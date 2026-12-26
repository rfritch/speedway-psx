#!/usr/bin/env python3
"""Builds the PlayStation 1 disc image: python build.py [path/to/daytona.zip]

Needs PSn00bSDK 0.24 (environment variable PSN00BSDK: its folder) and mkpsxiso 2.30 (MKPSXISO: the program).
"""

import os
import subprocess
import sys
from pathlib import Path

ROOT     = Path(__file__).resolve().parent
SRC      = ROOT / "src"
BUILD    = ROOT / "build"
# GAME_TEST=name builds a separate test disc in build/test_name and leaves the real one alone
TEST     = os.environ.get("GAME_TEST", "")
WORK     = BUILD / f"test_{TEST}" if TEST else BUILD
DISC     = BUILD / "disc"
OUTPUT   = WORK if TEST else ROOT / "output"

SDK      = Path(os.environ.get("PSN00BSDK", "PSn00bSDK"))
EXE      = ".exe" if os.name == "nt" else ""
SDK_BIN  = SDK / "bin"
SDK_INC  = SDK / "include" / "libpsn00b"
SDK_LIB  = SDK / "lib" / "libpsn00b" / "release"
SDK_LD   = SDK / "lib" / "libpsn00b" / "ldscripts" / "exe.ld"
MKPSXISO = Path(os.environ.get("MKPSXISO", "mkpsxiso"))

GCC      = SDK_BIN / f"mipsel-none-elf-gcc{EXE}"
ELF2X    = SDK_BIN / f"elf2x{EXE}"
SIZE     = SDK_BIN / f"mipsel-none-elf-size{EXE}"

CFLAGS = [
    "-O2", "-g", "-Wall", "-Wextra", "-fno-strict-aliasing",
    "-DPSN00BSDK=1", "-DNDEBUG=1",
    "-Wa,--strip-local-absolute",
    "-ffreestanding", "-fno-builtin", "-nostdlib",
    "-fdata-sections", "-ffunction-sections",
    "-fsigned-char", "-fno-strict-overflow",
    "-msoft-float", "-march=r3000", "-mtune=r3000", "-mabi=32",
    "-mno-mt", "-mno-llsc",
    "-G8", "-fno-pic", "-mno-abicalls", "-mgpopt", "-mno-extern-sdata",
    f"-I{SDK_INC}",
    f"-I{SRC}",
    *os.environ.get("GAME_CFLAGS", "").split(),      # test builds, e.g. -DPRINT_FPS
]

# PSn00bSDK library order matters (matches internal_setup.cmake)
LIBS = [
    "psxgpu_exe_gprel",
    "psxgte_exe_gprel",
    "psxspu_exe_gprel",
    "psxcd_exe_gprel",
    "psxpress_exe_gprel",
    "psxsio_exe_gprel",
    "psxetc_exe_gprel",
    "psxapi_exe_gprel",
    "smd_exe_gprel",
    "lzp_exe_gprel",
    "c_exe_gprel",
]


def run(cmd, **kw):
    print(" ", " ".join(str(c) for c in cmd))
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    DISC.mkdir(parents=True, exist_ok=True)
    OUTPUT.mkdir(parents=True, exist_ok=True)

    if not GCC.exists():
        sys.exit(f"PSn00bSDK not found: {GCC}. Set the environment variable PSN00BSDK to its folder.")
    if len(sys.argv) > 1 or not all((DISC / n).exists() for n in ("COURSE0.BIN", "TEX.BIN", "SFX.BIN", "MUSIC.WAV")):
        run([sys.executable, str(ROOT / "tools" / "bake_psx_assets.py"), *sys.argv[1:2]])

    obj_dir = WORK / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    sources = sorted(SRC.glob("*.c"))
    objs = []
    print("1. Compiling MIPS R3000A C sources...")
    for src in sources:
        obj = obj_dir / (src.stem + ".o")
        run([GCC, *CFLAGS, "-c", src, "-o", obj])
        objs.append(obj)

    elf = WORK / "speedway_psx.elf"
    exe = (WORK if TEST else DISC) / "SPEEDWAY.EXE"
    print("2. Linking PSn00bSDK ELF...")
    lib_args = [f"-L{SDK_LIB}"] + [f"-l{l}" for l in LIBS] + ["-lgcc"]
    run([
        GCC, "-nostdlib", "-Wl,-gc-sections", "-G8", "-static",
        f"-T{SDK_LD}",
        *objs,
        "-Wl,--start-group", *lib_args, "-Wl,--end-group",
        "-o", elf,
    ])
    run([SIZE, elf])

    print("3. Converting ELF -> PS-X EXE...")
    run([ELF2X, "-q", elf, exe])

    # Write SYSTEM.CNF
    (DISC / "SYSTEM.CNF").write_text(
        "BOOT = cdrom:\\SPEEDWAY.EXE;1\r\n"
        "TCB = 4\r\n"
        "EVENT = 10\r\n"
        "STACK = 801FFF00\r\n",
        encoding="ascii",
    )

    # Track 1 = data, track 2 = CD audio
    music = DISC / "MUSIC.WAV"
    iso_xml = WORK / "speedway_psx.xml"
    iso_bin = OUTPUT / "speedway_psx.bin"
    iso_cue = OUTPUT / "speedway_psx.cue"
    files = [("SYSTEM.CNF", DISC / "SYSTEM.CNF"), ("SPEEDWAY.EXE", exe)] + [(n, DISC / n) for n in ("COURSE0.BIN", "TEX.BIN", "SFX.BIN")]
    iso_xml.write_text(
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        f'<iso_project image_name="{iso_bin.as_posix()}" cue_sheet="{iso_cue.as_posix()}">\n'
        '  <track type="data">\n'
        '    <identifiers system="PLAYSTATION" application="PLAYSTATION" volume="SPEEDWAY_PSX" publisher="HOMEBREW"/>\n'
        '    <directory_tree>\n'
        + "".join(f'      <file name="{n}" type="data" source="{f.as_posix()}"/>\n' for n, f in files) +
        '    </directory_tree>\n'
        '  </track>\n'
        + (f'  <track type="audio" source="{music.as_posix()}">\n    <pregap duration="00:02:00"/>\n  </track>\n' if music.exists() else "") +
        '</iso_project>\n', encoding="utf-8")

    print("4. Mastering PlayStation 1 CD-ROM (.bin/.cue) with mkpsxiso...")
    run([MKPSXISO, "-y", iso_xml], cwd=str(WORK))
    print(f"\nSUCCESS! Bootable PS1 disc image ready:\n  {iso_cue}\n  {iso_bin} ({iso_bin.stat().st_size // 1024:,} KB)")


if __name__ == "__main__":
    main()
