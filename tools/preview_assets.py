#!/usr/bin/env python3
"""Pictures of the packed files (build/disc), drawn on the PC with a depth buffer: what the PS1 should show at best.

  python tools/preview_assets.py 0 28 60 92      -> build/preview_course.png, preview_cars.png, preview_sheets.png
"""
import math
import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image

import psx_vram as pv
from psx_world import camera_axes

ROOT = Path(__file__).resolve().parent.parent
B = ROOT / "build"


def load():
    d = (B / "disc/COURSE0.BIN").read_bytes()
    _, nn, nv, npoly, ncar, chk, sky = struct.unpack_from("<4s6I", d)
    o = struct.unpack_from("<10I", d, 28)
    c = dict(nodes=np.frombuffer(d, "<i2", nn * 20, o[0]).reshape(-1, 20), verts=np.frombuffer(d, "<i2", nv * 4, o[1]).reshape(-1, 4),
             polys=np.frombuffer(d, np.uint8, npoly * 28, o[2]).reshape(-1, 28), off=np.frombuffer(d, "<u4", nn + 1, o[3]))
    c["ids"] = np.frombuffer(d, "<u2", c["off"][-1], o[4])
    desc = np.frombuffer(d, "<u4", ncar * 4, o[5]).reshape(-1, 4)
    cv = np.frombuffer(d, "<i2", (o[7] - o[6]) // 2, o[6]).reshape(-1, 4)
    cp = np.frombuffer(d, np.uint8, (o[8] - o[7]) // 28 * 28, o[7]).reshape(-1, 28)
    c["cars"] = [(cv[v:v + a], cp[p:p + b]) for a, b, v, p in desc]
    c["sprites"] = np.frombuffer(d, np.uint8, (o[9] - o[8]) // 8 * 8, o[8]).reshape(-1, 8)
    return c


def unpack(polys):
    w = polys.copy().view("<u2").reshape(-1, 14)
    ids, tp, cl = w[:, :4].astype(int), w[:, 4].astype(int), w[:, 5].astype(int)
    u, v, rgb = polys[:, 12:16].astype(int), polys[:, 16:20].astype(int), polys[:, 20:23].astype(int)
    win = polys[:, 24:28].copy().view("<u4")[:, 0].astype(int)
    tri = ids[:, 3] == ids[:, 2]
    o = np.where(tri[:, None], [0, 1, 2, 2], [0, 1, 3, 2])
    pick = lambda a: np.take_along_axis(a, o, 1)
    return pick(ids), np.where(tri, 3, 4), np.stack([pick(u), pick(v)], -1), np.stack([(win >> 24) & 1, tp, cl, win & 0xFFFFF], 1), rgb


def main():
    c, vram = load(), np.load(B / "preview.npz")
    vr = vram["vram"]
    F, n, uv, tex, col = unpack(c["polys"])
    order = np.argsort(tex[:, 0] * 0 + (c["polys"][:, 23] == 4) * 2 + (c["polys"][:, 23] == 3), kind="stable")
    shots = []
    for a in [int(x) for x in sys.argv[1:]] or [0, 12, 28, 44, 60, 76, 92, 106, 120]:
        N = c["nodes"][a].astype(float)
        flip = np.array([1, -1, 1])
        R, D, Fw = camera_axes(N[3:6] * flip / 4096, N[6:9] * flip / 4096, N[9:12] * flip / 4096)
        pos = N[:3] / 16 + N[9:12] / 4096 * 2.3
        cam = (c["verts"][:, :3] / 16.0 - pos) @ np.stack([R, D, Fw]).T
        sel = c["ids"][c["off"][a]:c["off"][a + 1]]
        sel = sel[np.argsort(np.argsort(order)[sel])]
        img, _ = pv.draw(cam, F[sel], n[sel], uv[sel], tex[sel], col[sel], vr, 640, 480, 440, 320, 196, (90, 150, 230))
        shots.append(img)
    k = 3
    rows = [np.concatenate(shots[i:i + k] + [np.zeros_like(shots[0])] * (k - len(shots[i:i + k])), 1) for i in range(0, len(shots), k)]
    Image.fromarray(np.concatenate(rows)).save(B / "preview_course.png")

    cars = []
    for v, p in c["cars"]:
        f, m, t, x, q = unpack(p)
        for ang in (0.0, 0.6, 2.6):
            P = v[:, :3] / 128.0
            s, k2 = math.sin(ang), math.cos(ang)
            cam = np.stack([P[:, 0] * k2 + P[:, 2] * s, P[:, 1] + 1.9, -P[:, 0] * s + P[:, 2] * k2 + 6.2], 1)
            pitch = 0.2
            cam = np.stack([cam[:, 0], cam[:, 1] * math.cos(pitch) - cam[:, 2] * math.sin(pitch), cam[:, 1] * math.sin(pitch) + cam[:, 2] * math.cos(pitch)], 1)
            cars.append(pv.draw(cam, f, m, t, x, q, vr, 320, 240, 330, 160, 110, (110, 112, 116))[0])
    rows = [np.concatenate(cars[i:i + 6], 1) for i in range(0, len(cars), 6)]
    Image.fromarray(np.concatenate(rows)).save(B / "preview_cars.png")

    # dashboard sheet in every palette-neutral grey, sky, distant cars
    hud = Image.fromarray((vram["hud"] * 17).astype(np.uint8)).convert("RGB").resize((768, 768), 0)
    pal = vram["sky_clut"].astype(int)
    rgb = np.stack([(pal >> s & 31) * 8 for s in (0, 5, 10)], -1).astype(np.uint8)
    sky = Image.fromarray(rgb[vram["sky"]]).resize((1024, 256), 0)
    far = np.zeros((9 * 16, 7 * 32, 3), np.uint8) + 100
    for i, s in enumerate(c["sprites"]):
        tp, cl = int(s[0]) | int(s[1]) << 8, int(s[2]) | int(s[3]) << 8
        w, h = (int(s[6]) or 256), (int(s[7]) or 256)
        y, x = np.mgrid[0:h, 0:w]
        x, y = x + int(s[4]), y + int(s[5])
        t = (vr[(tp >> 4 & 1) * 256 + y, (tp & 15) * 64 + (x >> 2)] >> ((x & 3) * 4)) & 15
        px = vr[cl >> 6, (cl & 63) * 16 + t].astype(int)
        q = np.stack([(px >> k & 31) * 8 for k in (0, 5, 10)], -1).astype(np.uint8)
        if i < 4:
            Image.fromarray(q).resize((w * 3, h * 3), 0).save(B / f"preview_fx{i}.png")
        else:
            r, k = divmod(i - 4, 7)
            far[r * 16:r * 16 + 16, k * 32:k * 32 + 32] = np.where((px != 0)[..., None], q, 100)
    out = Image.new("RGB", (1800, 1030))
    out.paste(hud, (0, 0)); out.paste(sky, (776, 0))
    out.paste(Image.fromarray(far).resize((224 * 4, 144 * 4), 0), (776, 264))
    x = 0
    for i in range(4):
        im = Image.open(B / f"preview_fx{i}.png"); out.paste(im, (x, 780)); x += im.size[0] + 8
        (B / f"preview_fx{i}.png").unlink()
    out.save(B / "preview_sheets.png")


if __name__ == "__main__":
    main()
