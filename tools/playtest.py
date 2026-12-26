#!/usr/bin/env python3
"""Drive the built disc in PCSX-Redux (no window) and report speed, laps, hits and pictures.

  python tools/playtest.py                                  # a whole race with the bot
  python tools/playtest.py --stop 1500 --shots 400,900 --cam 1
"""
import argparse
import os
import csv
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
PSX = Path(os.environ.get("PSX_TOOLS", ROOT.parent / "tools" / "psx"))      # folder with the emulator and the SDK
EMU = PSX / "pcsx-redux/drop/binaries/vsprojects/x64/ReleaseCLI/pcsx-redux.exe"
BIOS = PSX / "bios/bios/openbios/src/mips/openbios/openbios-fastboot.bin"
NM = PSX / "psn00bsdk/PSn00bSDK-0.24-win32/bin/mipsel-none-elf-nm.exe"


def symbols(elf):
    syms = {}
    for ln in subprocess.run([str(NM), elf], capture_output=True, text=True, check=True).stdout.splitlines():
        p = ln.split()
        if len(p) == 3:
            syms[p[2]] = int(p[0], 16) & 0x1FFFFF
    return syms


def sheet(files, out, cols=3):
    ims = [Image.open(f) for f in files]
    if not ims:
        return
    w, h = ims[0].size
    s = Image.new("RGB", (w * cols, h * ((len(ims) + cols - 1) // cols)))
    for i, im in enumerate(ims):
        s.paste(im, (i % cols * w, i // cols * h))
    s.save(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cue", default=str(ROOT / "output/speedway_psx.cue"))
    ap.add_argument("--elf", default=str(ROOT / "build/speedway_psx.elf"))
    ap.add_argument("--out", default=str(ROOT / "build/playtest"))
    ap.add_argument("--test", default="", help="name of a test build (GAME_TEST=name python build.py)")
    ap.add_argument("--start", type=int, default=120)
    ap.add_argument("--stop", type=int, default=12000)
    ap.add_argument("--shots", default="")
    ap.add_argument("--film", default="", help="from,to,every")
    ap.add_argument("--cam", type=int, default=0, help="presses of the view button")
    ap.add_argument("--bot", default="drive", choices=["drive", "demo", "nosteer", "left", "slide", "crash", "none"])
    ap.add_argument("--lane", type=int, default=0)
    ap.add_argument("--nodes", type=int, default=128)
    ap.add_argument("--poke", action="append", default=[], help="vsync,word,value into g_game")
    ap.add_argument("--peek", default="", help="names of 32-bit variables to print with every picture")
    ap.add_argument("--cols", type=int, default=3)
    ap.add_argument("--press", action="append", default=[], help="vsync,button (START SQ TRI ...)")
    a = ap.parse_args()
    if a.test:
        a.cue, a.elf = (str(ROOT / f"build/test_{a.test}" / n) for n in ("speedway_psx.cue", "speedway_psx.elf"))
    out = Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    for f in out.glob("*"):
        if f.suffix in (".raw", ".png", ".csv"):
            f.unlink()
    syms = symbols(a.elf)
    film = f"{{{a.film}}}" if a.film else "nil"
    press = ",".join("{%s,'%s'}" % tuple(p.split(",")) for p in a.press)
    pokes = ",".join("{" + p + "}" for p in a.poke)
    cfg = out / "run.lua"
    cfg.write_text(
        f'CFG={{out="{out.as_posix()}",g_game={syms["g_game"]},pkt={syms["s_pkt_ptr"]},start={a.start},stop={a.stop},'
        f'shots={{{a.shots}}},film={film},cam={a.cam},bot="{a.bot}",lane={a.lane},nodes={a.nodes},pokes={{{pokes}}},press={{{press}}},'
        + "peek={" + ",".join("{'%s',%d}" % (n, syms[n]) for n in a.peek.split(",") if n) + "}}\n"
        + (ROOT / "tools/playtest.lua").read_text())
    r = subprocess.run([str(EMU), "-cli", "-no-ui", "-portable", str(out), "-stdout", "-lua_stdout", "-fastboot",
                        "-bios", str(BIOS), "-iso", a.cue, "-dofile", str(cfg), "-run"],
                       cwd=out, capture_output=True, text=True, errors="replace", timeout=900)
    (out / "emu.txt").write_text(r.stdout + r.stderr, encoding="utf-8")
    for f in out.glob("*.raw"):
        w, h = map(int, f.stem.split("_")[-1].split("x"))
        d = np.frombuffer(f.read_bytes(), "<u2")
        if d.size < w * h:
            continue
        d = d[:w * h].reshape(h, w)
        rgb = np.stack([((d >> s) & 31) << 3 for s in (0, 5, 10)], -1).astype(np.uint8)
        Image.fromarray(rgb).save(out / (f.stem.rsplit("_", 1)[0] + ".png"))
        f.unlink()
    print("".join(ln + "\n" for ln in (r.stdout + r.stderr).splitlines() if ln.startswith("PEEK")), end="")
    sheet(sorted(out.glob("[tf]0*.png")), out / "sheet.png", a.cols)
    log = out / "log.csv"
    rows = [{k: int(v) for k, v in x.items()} for x in csv.DictReader(open(log))] if log.exists() else []
    if not rows:
        print("NO LOG", r.returncode, (r.stdout + r.stderr)[-1500:])
        return 1
    race = [x for x in rows if x["mode"] == 2]
    if race:
        d, last = [], 0     # vsyncs that each finished picture stayed up
        for p, q in zip(race, race[1:]):
            if q["frame"] != p["frame"]:
                d.append(q["vs"] - last)
                last = q["vs"]
        d = np.array(d[1:])
        print(f"race: {len(race)} vsyncs, {60 * len(d) / max(1, d.sum()):.1f} FPS, pictures by vsyncs shown: "
              + ", ".join(f"{k}:{(d == k).sum()}" for k in np.unique(d)))
        nd = np.array([x["node"] for x in race]) * 16 // a.nodes
        fr = np.array([x["frame"] for x in race])
        slow = sorted((round(60 * len(np.unique(fr[nd == n])) / (nd == n).sum(), 1), n) for n in range(16) if (nd == n).any())
        print("  slowest sixteenths of the lap (FPS, part):", slow[:5])
        lap0 = 0
        for p, q in zip(race, race[1:]):
            if q["lap"] != p["lap"]:
                print(f"  lap {p['lap']}: {(q['race'] - lap0) / 60:.2f}s  time left {q['timer'] / 60:.1f}  rank {q['rank']}")
                lap0 = q["race"]
        mph = np.array([x["speed"] for x in race]) * 268 / 25600
        lat = np.array([x["lat"] for x in race]) / 4096
        print(f"  mph mean {mph.mean():.0f} max {mph.max():.0f}, side offset {lat.min():.1f}..{lat.max():.1f} m, "
              f"knocks {race[-1]['damage']}, tail out up to {max(abs(x['slip']) for x in race) / 16:.0f} deg, "
              f"rolls {sum(1 for p, q in zip(race, race[1:]) if q['crash'] == 1 and p['crash'] == 0)}, "
              f"drawing list up to {max(x['pkt'] for x in rows) - min(x['pkt'] for x in rows)} apart, rank {race[-1]['rank']}, best rank {min(x['rank'] for x in race)}")
    print("last mode", rows[-1]["mode"], "at vsync", rows[-1]["vs"], "race ticks", rows[-1]["race"], "->", out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
