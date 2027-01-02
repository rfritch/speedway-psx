#!/usr/bin/env python3
"""Reads your own daytona.zip (arcade game, Sega Model 2) and writes the data files of the PS1 game to build/disc:

  COURSE0.BIN  course and car polygons, lists of what can be seen from each of 128 places, track limits
  TEX.BIN      4-bit textures, palettes, sky, display lettering
  SFX.BIN      voices, effects and engine loops as PS1 ADPCM
  MUSIC.WAV    the song, played by the arcade's own sound program in tools/m2_sound.c

  python tools/bake_psx_assets.py path/to/daytona.zip [--no-sound]
"""

import hashlib
import math
import re
import json
import os
import shutil
import struct
import subprocess
import sys
import time
import wave
import zipfile
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
BUILD = ROOT / "build"
DISC = BUILD / "disc"
ROM_ZIP = Path(next((a for a in sys.argv[1:] if a.lower().endswith(".zip")), os.environ.get("DAYTONA_ROM_ZIP", ROOT / "daytona.zip")))
SKYBOX_IMG = TOOLS / "sky.jpg"

NUM_NODES = 128
WORLD_SCALE = 16.0   # 1m = 16 PSX GTE units (max Course 0 coord ~7000 < 32767)
CAR_SCALE = 128.0    # 1m = 128 PSX local GTE units (sub-cm precision on 3D cars!)

# PS1 VRAM layout constants (1024 x 512 16-bit halfwords)
#   FB0: (0,0)..(319,239), FB1: (0,240)..(319,479)
#   CLUT4 bank: x=0..319, y=480..510 (20 cols x 31 rows = 620 16-color CLUTs)
#   CLUT8 sky:  x=0..255, y=511 (1 256-color CLUT)
#   World 4-bit pages: x=320,384,448,512,576,640,704,768 at y=0 (8 pages = 128 64x64 slots)
#   Car   4-bit pages: x=832,896,960 at y=0 (3 pages = 48 64x64 slots)
#   Sky   8-bit strip: x=320..575, y=256..383 (512x128 8-bit pixels = 256x128 halfwords)
#   HUD   4-bit page:  x=640, y=256 (256x256 4-bit pixels = 64x256 halfwords)

WORLD_PAGES_X = [320, 384, 448, 512, 576, 640, 704, 768]
CAR_PAGES_X   = [832, 896, 960]
SKY_VRAM_X, SKY_VRAM_Y = 320, 256
HUD_VRAM_X, HUD_VRAM_Y = 640, 256
SKY_CLUT_X, SKY_CLUT_Y = 0, 511

ROAD_TILES = ((1, 0, 256), (1, 0, 512), (1, 0, 768), (0, 128, 768), (0, 192, 768), (0, 224, 768))
GRASS_TILE = (1, 384, 384)
TOWER_TILES = ((0, 768, 512), (0, 768, 896), (0, 768, 640), (0, 896, 512), (0, 896, 640))
TOWER_SIGN = (0, 768, 768)
IVY_TILE = (1, 768, 128)
CROWD_BASE = (0, 0, 640)
CROWD_OVER = ((0, 0, 512, 621, 604), (0, 128, 512, 567, 637), (0, 128, 640, 639, 638))
BIG_PERIOD = {(1, 384, 384): 183, (1, 896, 128): 196, (1, 832, 384): 213}


# ============================================================================
# 1. Sega Model 2 ROM Loading & Polygon Decoding
# ============================================================================
def load32_word(zf, lo_name, hi_name):
    lo = np.frombuffer(zf.read(lo_name), dtype="<u2")
    hi = np.frombuffer(zf.read(hi_name), dtype="<u2")
    out = np.empty(lo.size + hi.size, dtype="<u2")
    out[0::2] = lo
    out[1::2] = hi
    return out.tobytes()


def load_model2_roms():
    with zipfile.ZipFile(ROM_ZIP, "r") as zf:
        main_data = (
            load32_word(zf, "mpr-16528.10", "mpr-16529.11")
            + load32_word(zf, "mpr-16808.8",  "mpr-16809.9")
            + load32_word(zf, "epr-16724a.6", "epr-16725a.7")
        )
        poly_rom = (
            load32_word(zf, "mpr-16523.16", "mpr-16518.20")
            + load32_word(zf, "mpr-16524.17", "mpr-16519.21")
            + load32_word(zf, "mpr-16525.18", "mpr-16520.22")
            + load32_word(zf, "mpr-16772.19", "mpr-16771.23")
        )
        tex_rom = (
            load32_word(zf, "mpr-16522.25", "mpr-16521.24")
            + bytes(0x400000)
            + load32_word(zf, "mpr-16770.27", "mpr-16769.26")
        )
        mpcm = (
            zf.read("mpr-16491.32"), zf.read("mpr-16492.33"),
            zf.read("mpr-16493.4"),  zf.read("mpr-16494.5"),
        )

    pal_off = 0x0284F4EC - 0x02000000
    pal_u16 = np.frombuffer(main_data[pal_off:pal_off + 2048], dtype="<u2")
    pal_rgb = np.zeros((1024, 3), dtype=np.float32)
    pal_rgb[:, 0] = (pal_u16 & 31) * (255.0 / 31.0)
    pal_rgb[:, 1] = ((pal_u16 >> 5) & 31) * (255.0 / 31.0)
    pal_rgb[:, 2] = ((pal_u16 >> 10) & 31) * (255.0 / 31.0)

    def unpack_sheet(raw_u16):
        blk = raw_u16.reshape(1024, 512)
        img = np.empty((2048, 1024), dtype=np.uint8)
        img[0::2, 0::2] = (blk >> 12) & 0xF
        img[0::2, 1::2] = (blk >>  8) & 0xF
        img[1::2, 0::2] = (blk >>  4) & 0xF
        img[1::2, 1::2] = (blk >>  0) & 0xF
        return img

    md1_u16 = np.frombuffer(main_data[0x400000:0x600000], dtype="<u2")
    car_sheets = [unpack_sheet(md1_u16[0:524288]), unpack_sheet(md1_u16[524288:1048576])]
    c0_u16 = np.frombuffer(main_data[0x200000:0x300000], dtype="<u2")
    c0_sheets = [unpack_sheet(c0_u16), car_sheets[1]]
    return main_data, poly_rom, tex_rom, mpcm, pal_rgb, car_sheets, c0_sheets


def decode_m2_object(poly_u32, poly_f32, tex_u16, oba, tpa, tha, obc, offset_xyz=(0.0, 0.0, 0.0)):
    idx = oba & 0x3FFFFF
    if idx + 6 >= len(poly_u32):
        return []
    ox, oy, oz = offset_xyz
    p0 = (float(poly_f32[idx]) + ox,     float(poly_f32[idx + 1]) + oy, float(poly_f32[idx + 2]) + oz)
    p1 = (float(poly_f32[idx + 3]) + ox, float(poly_f32[idx + 4]) + oy, float(poly_f32[idx + 5]) + oz)
    idx += 6
    faces = []
    for _ in range(max(1, obc) if obc > 0 else 4096):
        if idx + 10 >= len(poly_u32):
            break
        attr = int(poly_u32[idx]); idx += 1
        if (attr & 3) == 0:
            break
        nrm = (float(poly_f32[idx]), float(poly_f32[idx + 1]), float(poly_f32[idx + 2])); idx += 3
        p2  = (float(poly_f32[idx]) + ox, float(poly_f32[idx + 1]) + oy, float(poly_f32[idx + 2]) + oz); idx += 3
        if attr & 1:
            p3 = (float(poly_f32[idx]) + ox, float(poly_f32[idx + 1]) + oy, float(poly_f32[idx + 2]) + oz); idx += 3
            verts = [p1, p0, p2, p3]
        else:
            idx += 3
            p3 = p2
            verts = [p1, p0, p2]
        nverts = len(verts)
        uvs = []
        tpa_m = tpa & 0x7FFFFF
        for vi in range(nverts):
            v = int(tex_u16[(tpa_m + vi * 2) & (len(tex_u16) - 1)]) / 8.0
            u = int(tex_u16[(tpa_m + vi * 2 + 1) & (len(tex_u16) - 1)]) / 8.0
            uvs.append((u, v))
        tha_m = tha & 0x7FFFFF
        hdr = [int(tex_u16[(tha_m + j) & (len(tex_u16) - 1)]) for j in range(4)]
        tpa += nverts * 2
        off5 = (attr >> 12) & 31
        if off5 & 16:
            off5 -= 32
        tha += off5 * 4

        lt = (attr >> 8) & 3
        if lt != 0:
            if (hdr[0] & 0x6000) != 0x2000:
                faces.append((verts, nrm, uvs, hdr, attr))
        if lt == 0 or lt == 2:
            p0, p1 = p2, p3
        elif lt == 1:
            p1 = p2
        elif lt == 3:
            p0 = p3
    return faces


def hdr_tile(hdr):
    return ((hdr[2] >> 12) & 1, 32 * (hdr[2] & 0x3F), 32 * ((hdr[2] >> 6) & 0x1F))


def full_tile(sheets, tile, tw, th):
    uu, vv = np.meshgrid(np.arange(tw, dtype=np.int32), np.arange(th, dtype=np.int32))
    x2 = tile[1] + (uu % tw)
    y2 = tile[2] + (vv % th)
    over = x2 >= 1024
    x2 = np.where(over, x2 - 1024, x2)
    y2 = np.where(over, y2 ^ 1024, y2)
    return sheets[tile[0]][y2 & 2047, x2 & 1023]


def box_down(a, out_h, out_w):
    h, w = a.shape[:2]
    if h < out_h:
        a = np.repeat(a, out_h // h, axis=0); h = a.shape[0]
    if w < out_w:
        a = np.repeat(a, out_w // w, axis=1); w = a.shape[1]
    return a.reshape(out_h, h // out_h, out_w, w // out_w, *a.shape[2:]).mean(axis=(1, 3))


def shade_tile(tile, t, col, lumabase, is_trn):
    tf = t.astype(np.float32)
    if tile in ROAD_TILES:
        val = np.where(tf >= 13.0, 236.0 + (tf - 13.0) * 9.0, 88.0 + 112.0 * (tf / 12.0))
        return np.stack([val * 0.99, val, val * 1.02], axis=-1)
    if tile == GRASS_TILE:
        return np.array([50.0, 140.0, 48.0], dtype=np.float32) * (0.34 + 1.05 * (tf / 15.0))[..., None]
    if tile == (0, 1088, 0):
        return np.array([255.0, 255.0, 255.0], dtype=np.float32) * (1.0 - 0.94 * (tf / 15.0))[..., None]
    if tile == (0, 0, 256):
        return (col * 0.55 + col.mean() * 0.36) * (0.33 + 0.90 * (tf / 15.0) ** 1.6)[..., None]
    if tile in TOWER_TILES:
        return np.clip(col * 1.08, 0, 255) * (0.04 + 1.03 * np.clip(tf / 14.0, 0, 1))[..., None]
    if tile == (0, 1152, 0):
        return np.array([200.0, 152.0, 56.0], dtype=np.float32) * (0.36 + 0.78 * ((14.0 - tf) / 14.0))[..., None]
    if tile[0] == 0 and ((512 <= tile[1] < 768 and 256 <= tile[2] < 512) or (512 <= tile[1] < 640 and 512 <= tile[2] < 768)):
        lit = np.clip((tf - 6.0) / 7.0, 0.0, 1.0)[..., None]
        return np.array([40.0, 24.0, 8.0], dtype=np.float32) * (1.0 - lit) + np.array([255.0, 196.0, 48.0], dtype=np.float32) * lit
    if is_trn and lumabase:
        lum = 0.48 + 0.65 * ((14.0 - tf) / 14.0)
    else:
        lum = 0.34 + 0.72 * (tf / 15.0)
    return col * lum[..., None]


def build_tile_rgba(sheets, pal, key, out_w, out_h, is_car=False):
    tile, tw, th, cb, trn, lb, over = key
    t = full_tile(sheets, tile, tw, th)
    if is_car:
        base_col = pal[cb].copy()
        if trn:
            lum = (0.58 + 0.52 * ((14.0 - t.astype(np.float32)) / 14.0))[..., None]
            cov = (t < 14).astype(np.float32)
        else:
            lum = (0.38 + 0.78 * (t.astype(np.float32) / 15.0))[..., None]
            cov = np.ones(t.shape, dtype=np.float32)
        rgb = np.clip(base_col * lum, 0, 255)
    else:
        rgb = shade_tile(tile, t, pal[cb], lb, trn)
        if tile == (1, 768, 0):
            rgb = np.where((t < 14)[..., None], 236.0, 34.0) * np.ones(3, dtype=np.float32)
            trn = False
        elif tile == (1, 768, 32):
            rgb = np.where((t < 14)[..., None], np.array([236.0, 190.0, 24.0]), np.array([150.0, 124.0, 40.0]))
            trn = False
        cov = (t < 14).astype(np.float32) if trn else np.ones(t.shape, dtype=np.float32)
        if tile in TOWER_TILES:
            cov = (t < 15).astype(np.float32)
        if tile == CROWD_BASE:
            for sh, tx, ty, lit, dim in CROWD_OVER:
                o = full_tile(sheets, (sh, tx, ty), tw, th)
                oc = shade_tile((sh, tx, ty), o, pal[lit], 0, True)
                rgb = np.where((o < 14)[..., None], oc, rgb)
            rgb = (rgb * 0.55 + rgb.mean(axis=-1, keepdims=True) * 0.45) * np.array([0.92, 0.86, 0.80], dtype=np.float32)
        if over is not None:
            o = full_tile(sheets, over[0], over[1], over[2])
            rgb = np.where((o < 15)[..., None], shade_tile(over[0], o, pal[over[3]], over[4], True), rgb)
    c = box_down(cov, out_h, out_w)
    r = box_down(rgb * cov[..., None], out_h, out_w) / np.maximum(c, 1e-6)[..., None]
    return np.clip(r, 0, 255).astype(np.uint8), (c > 0.38) if trn else np.ones((out_h, out_w), dtype=bool)


# ============================================================================
# 2. Course 0 Centerline & Track Limits (128 nodes)
# ============================================================================
def cross_section(faces, p, r):
    r2 = np.array([r[0], r[2]]); r2 = r2 / np.linalg.norm(r2)
    o = np.array([p[0], p[2]]); f2 = np.array([-r2[1], r2[0]])
    out = []
    for q in faces:
        w = q[:, [0, 2]] - o; a = w @ r2; b = w @ f2
        if np.abs(b).min() > 30 or np.abs(a).min() > 60: continue
        xs = []
        for i in range(len(q)):
            j = (i + 1) % len(q)
            if (b[i] > 0) != (b[j] > 0):
                f = b[i] / (b[i] - b[j])
                xs.append((a[i] + (a[j] - a[i]) * f, q[i][1] + (q[j][1] - q[i][1]) * f))
        if len(xs) == 2: out.append(sorted(xs))
    out.sort()
    merged = []
    for s in out:
        if merged and s[0][0] <= merged[-1][1][0] + 0.6:
            if s[1][0] > merged[-1][1][0]: merged[-1][1] = s[1]
        else: merged.append([s[0], s[1]])
    return merged


def extract_real_course0_centerline(cell_faces):
    raw_pts, raw_nrms = [], []
    for _, faces in cell_faces:
        for verts, nrm, uvs, hdr, attr in faces:
            h0, h2 = hdr[0], hdr[2]
            if (h0 & 0x4000) and ((h2 >> 12) & 1) == 1:
                tx, ty = 32 * (h2 & 0x3F), 32 * ((h2 >> 6) & 0x1F)
                if tx == 0 and ty == 512 and abs(nrm[1]) > 0.65:
                    ctr = np.mean(verts, axis=0)
                    n = np.array(nrm, dtype=np.float64)
                    if n[1] < 0: n = -n
                    raw_pts.append(ctr); raw_nrms.append(n)

    pts_all = np.array(raw_pts, dtype=np.float64)
    nrms_all = np.array(raw_nrms, dtype=np.float64)
    ang = np.arctan2(pts_all[:, 2], pts_all[:, 0])
    order = np.argsort(ang)
    pts_all = pts_all[order]; nrms_all = nrms_all[order]

    used = np.zeros(len(pts_all), dtype=bool)
    merged_p, merged_n = [], []
    for i in range(len(pts_all)):
        if used[i]: continue
        dists = np.linalg.norm(pts_all[:, [0, 2]] - pts_all[i, [0, 2]], axis=1)
        grp = np.where((~used) & (dists < 22.0))[0]
        used[grp] = True
        merged_p.append(pts_all[grp].mean(axis=0))
        u = nrms_all[grp].mean(axis=0)
        merged_n.append(u / max(1e-6, np.linalg.norm(u)))

    mp = np.array(merged_p, dtype=np.float64)
    mn = np.array(merged_n, dtype=np.float64)
    keep = [i for i in range(len(mp)) if np.sort(np.linalg.norm(mp[:, [0, 2]] - mp[i, [0, 2]], axis=1))[1] < 65.0]
    mp, mn = mp[keep], mn[keep]

    start_idx = int(np.argmin(np.abs(mp[:, 0] - (-165.0)) + np.abs(mp[:, 2] - (-60.0))))
    chain = [start_idx]
    visited = np.zeros(len(mp), dtype=bool); visited[start_idx] = True
    prev_dir = np.array([0.85, 0.0, -0.52], dtype=np.float64); prev_dir /= np.linalg.norm(prev_dir)
    for _ in range(len(mp) - 1):
        cur = mp[chain[-1]]
        best_j, best_score = -1, 1e18
        for j in range(len(mp)):
            if visited[j]: continue
            dvec = mp[j] - cur
            dist = float(np.linalg.norm(dvec[[0, 2]]))
            if dist > 95.0 or dist < 1.0: continue
            dn = dvec / max(1e-6, np.linalg.norm(dvec))
            dot = float(np.dot(dn[[0, 2]], prev_dir[[0, 2]]))
            if dot < 0.05: continue
            score = dist - dot * 18.0
            if score < best_score:
                best_score, best_j = score, j
        if best_j == -1: break
        dvec = mp[best_j] - cur
        prev_dir = dvec / max(1e-6, np.linalg.norm(dvec))
        visited[best_j] = True
        chain.append(best_j)
        if len(chain) > 30 and np.linalg.norm(mp[best_j, [0, 2]] - mp[start_idx, [0, 2]]) < 35.0:
            break

    centers = mp[chain]
    ups_raw = mn[chain]
    N_ch = len(centers)
    for _ in range(2):
        sm = np.zeros_like(centers); smu = np.zeros_like(ups_raw)
        for i in range(N_ch):
            sm[i] = 0.2 * centers[(i - 1) % N_ch] + 0.6 * centers[i] + 0.2 * centers[(i + 1) % N_ch]
            u = 0.2 * ups_raw[(i - 1) % N_ch] + 0.6 * ups_raw[i] + 0.2 * ups_raw[(i + 1) % N_ch]
            smu[i] = u / max(1e-6, np.linalg.norm(u))
        centers, ups_raw = sm, smu

    diffs = np.roll(centers, -1, axis=0) - centers
    seg_l = np.linalg.norm(diffs, axis=1)
    cum = np.concatenate([[0.0], np.cumsum(seg_l)])
    total_l = cum[-1]
    res_p = np.zeros((NUM_NODES, 3), dtype=np.float64)
    for i in range(NUM_NODES):
        target = (i / NUM_NODES) * total_l
        j = max(0, min(N_ch - 1, int(np.searchsorted(cum, target, side="right")) - 1))
        f = (target - cum[j]) / max(1e-6, seg_l[j])
        res_p[i] = centers[j] * (1 - f) + centers[(j + 1) % N_ch] * f

    # Re-center on asphalt & anchor node 0 on start/finish chequered line
    faces = [f for _, cf in cell_faces for f in cf]
    lanes = [np.array(f[0]) for f in faces if (f[3][0] & 0x4000) and hdr_tile(f[3]) == (1, 0, 512) and abs(f[1][1]) > 0.5]
    chk = [np.array(f[0]).mean(axis=0) for f in faces if (f[3][0] & 0x4000) and hdr_tile(f[3]) == (1, 768, 0)][0]
    P = res_p.copy()

    def frame(P):
        T = np.roll(P, -1, 0) - np.roll(P, 1, 0); T /= np.linalg.norm(T, axis=1)[:, None]
        R = np.stack([T[:, 2], 0 * T[:, 0], -T[:, 0]], 1); R /= np.linalg.norm(R, axis=1)[:, None]
        return T, R

    def resample(P, start=0.0):
        seg = np.linalg.norm(np.roll(P, -1, 0) - P, axis=1); cum = np.r_[0.0, np.cumsum(seg)]
        s = (start + np.arange(NUM_NODES) / NUM_NODES * cum[-1]) % cum[-1]; Q = np.r_[P, P[:1]]
        return np.stack([np.interp(s, cum, Q[:, k]) for k in range(3)], 1), cum

    bank_up = np.tile(np.array([0.0, 1.0, 0.0]), (NUM_NODES, 1))
    for _ in range(6):
        T, R = frame(P); Q = P.copy()
        for i in range(NUM_NODES):
            sp = cross_section(lanes, P[i], R[i])
            if not sp: continue
            (a, ya), (b, yb) = min(sp, key=lambda s: max(0.0, s[0][0], -s[1][0]))
            if b - a < 30.0:
                Q[i] = P[i] + R[i] * (a + b) / 2; Q[i][1] = (ya + yb) / 2
                v = R[i] * (b - a); v[1] = yb - ya
                u = np.cross(T[i], v); u /= np.linalg.norm(u)
                bank_up[i] = u if u[1] > 0 else -u
        P, _ = resample(0.25 * np.roll(Q, 1, 0) + 0.5 * Q + 0.25 * np.roll(Q, -1, 0))

    j = int(np.argmin(np.linalg.norm(P[:, [0, 2]] - chk[[0, 2]], axis=1)))
    T, _ = frame(P); _, cum = resample(P)
    s0 = cum[j] + float((chk - P[j]) @ T[j])
    P2, cum = resample(P, s0)
    idx = (s0 / cum[-1] * NUM_NODES + np.arange(NUM_NODES)) % NUM_NODES
    i0 = idx.astype(int) % NUM_NODES; f = (idx - np.floor(idx))[:, None]
    U = bank_up[i0] * (1 - f) + bank_up[(i0 + 1) % NUM_NODES] * f
    for _ in range(2): U = 0.25 * np.roll(U, 1, 0) + 0.5 * U + 0.25 * np.roll(U, -1, 0)
    U /= np.linalg.norm(U, axis=1)[:, None]
    P = P2; T, _ = frame(P)
    R = np.cross(U, T); R /= np.linalg.norm(R, axis=1)[:, None]
    U = np.cross(T, R); U /= np.linalg.norm(U, axis=1)[:, None]
    banks = np.arcsin(np.clip(R[:, 1], -0.6, 0.6))
    seg = np.linalg.norm(np.roll(P, -1, 0) - P, axis=1)
    print(f"  Course 0 centerline: {NUM_NODES} nodes, total len = {seg.sum():.1f}m")
    return P, T, R, U, banks, seg


def measure_track_limits(pts, rights, cell_faces):
    walls, asphalt = [], []
    for _, cf in cell_faces:
        for verts, nrm, uvs, hdr, attr in cf:
            q = np.array(verts)
            if abs(nrm[1]) < 0.5:
                if (hdr[0] & 0x2000) == 0 and np.ptp(q[:, 1]) > 0.5: walls.append(q)
            elif (hdr[0] & 0x4000) and hdr_tile(hdr) in ROAD_TILES: asphalt.append(q)
    out = []
    for i in range(NUM_NODES):
        p, r = pts[i], rights[i]
        r2 = np.array([r[0], r[2]]); r2 /= np.linalg.norm(r2); f2 = np.array([-r2[1], r2[0]])
        lim = [-20.0, 20.0]
        for off in (-6.0, -3.0, 0.0, 3.0, 6.0):
            o = np.array([p[0], p[2]]) + f2 * off
            for q in walls:
                w = q[:, [0, 2]] - o; b = w @ f2
                if (b > 0).all() or (b <= 0).all(): continue
                a = w @ r2
                if np.abs(a).min() > 25: continue
                for k in range(len(q)):
                    j = (k + 1) % len(q)
                    if (b[k] > 0) == (b[j] > 0): continue
                    f = b[k] / (b[k] - b[j]); x = a[k] + (a[j] - a[k]) * f
                    ground = p[1] + r[1] / max(1e-3, math.hypot(r[0], r[2])) * x
                    if q[:, 1].min() > ground + 1.0 or q[:, 1].max() < ground + 0.3: continue
                    if x > 6.0: lim[1] = min(lim[1], x)
                    if x < -6.0: lim[0] = max(lim[0], x)
        a0, a1 = -10.0, 10.0
        for (a, _), (b, _) in cross_section(asphalt, p, r):
            if a < 0 < b: a0, a1 = a, b
        out.append((lim[0], lim[1], max(a0, lim[0]), min(a1, lim[1])))
    a = np.array(out)
    for k, fn in ((0, np.maximum), (1, np.minimum)):
        a[:, k] = fn(a[:, k], fn(np.roll(a[:, k], 1), np.roll(a[:, k], -1)))
    return a


def transform_faces(faces, yaw, pos):
    c, s = math.cos(yaw), math.sin(yaw)
    f3 = lambda v: (v[0] * c + v[2] * s + pos[0], v[1] + pos[1], -v[0] * s + v[2] * c + pos[2])
    return [([f3(v) for v in vs], (n[0] * c + n[2] * s, n[1], -n[0] * s + n[2] * c), uv, h, a) for vs, n, uv, h, a in faces]


def load_extra_scenery(md_u32, dec):
    def obj(addr):
        k = (addr - 0x02000000) // 4
        return dec(int(md_u32[k]), int(md_u32[k + 1]), int(md_u32[k + 2]), int(md_u32[k + 3]))
    extra = list(obj(0x02844E98))  # curved glass grandstand
    # Where the arcade program itself puts them (its object table, read from the running game)
    extra += transform_faces(obj(0x028437A0), 0.0, (314.0, 8.0, 99.8))                              # casino tower
    extra += transform_faces(obj(0x0284373C), -0x8E38 / 65536 * 2 * math.pi, (-119.0, 2.5, -101.0))  # LUCKY DICE sign
    return extra


# ============================================================================
# 4. Sony PS1 SPU 4-bit VAG ADPCM Encoder + Authentic Model 2 SFX & Music
# ============================================================================
VAG_FILTERS = (
    (0.0, 0.0),
    (60.0 / 64.0, 0.0),
    (115.0 / 64.0, -52.0 / 64.0),
    (98.0 / 64.0, -55.0 / 64.0),
    (122.0 / 64.0, -60.0 / 64.0),
)


def encode_psx_vag(pcm_float, loop=False):
    """Encode mono float PCM (-1..1) into Sony PS1 SPU 4-bit VAG ADPCM blocks (16 bytes / 28 samples)."""
    s16 = np.clip(pcm_float * 30000.0, -32767.0, 32767.0).astype(np.float64)
    rem = len(s16) % 28
    if rem:
        if loop:
            s16 = s16[:len(s16) - rem]
        else:
            s16 = np.concatenate([s16, np.zeros(28 - rem, dtype=np.float64)])
    n_blocks = len(s16) // 28
    out = bytearray()
    # One silent lead-in block recommended for clean SPU start on one-shots
    if not loop:
        out.extend(bytes(16))
    s1, s2 = 0.0, 0.0
    for b in range(n_blocks):
        blk = s16[b * 28:(b + 1) * 28]
        best_err = 1e30
        best_bytes = None
        best_s1, best_s2 = s1, s2
        for f_idx, (f0, f1) in enumerate(VAG_FILTERS):
            # Predict residual to pick shift factor
            ts1, ts2 = s1, s2
            max_abs = 0.0
            for x in blk:
                d = x - (ts1 * f0 + ts2 * f1)
                if abs(d) > max_abs:
                    max_abs = abs(d)
                ts2, ts1 = ts1, x
            # Find smallest shift_exp (0..12) so d << shift_exp fits in [-8..7] << 12
            shift = 12
            while shift > 0 and max_abs * (1 << shift) > 7.5 * 4096.0:
                shift -= 1
            # Actually quantize and measure reconstruction error
            ts1, ts2 = s1, s2
            nibs = []
            err = 0.0
            scale = float(1 << shift) / 4096.0
            inv_scale = 4096.0 / float(1 << shift)
            for x in blk:
                pred = ts1 * f0 + ts2 * f1
                q = int(round((x - pred) * scale))
                if q < -8: q = -8
                elif q > 7: q = 7
                rec = pred + q * inv_scale
                if rec < -32768.0: rec = -32768.0
                elif rec > 32767.0: rec = 32767.0
                diff = x - rec
                err += diff * diff
                nibs.append(q & 0x0F)
                ts2, ts1 = ts1, rec
            if err < best_err:
                best_err = err
                best_s1, best_s2 = ts1, ts2
                if loop:
                    if b == 0:
                        flags = 0x06  # loop start + loop bit
                    elif b == n_blocks - 1:
                        flags = 0x03  # loop end + jump to loop start
                    else:
                        flags = 0x02  # loop bit
                else:
                    flags = 0x01 if b == n_blocks - 1 else 0x00
                hdr0 = (f_idx << 4) | (shift & 0x0F)
                packed = bytearray(16)
                packed[0] = hdr0
                packed[1] = flags
                for i in range(14):
                    packed[2 + i] = nibs[i * 2] | (nibs[i * 2 + 1] << 4)
                best_bytes = packed
        s1, s2 = best_s1, best_s2
        out.extend(best_bytes)
    if not loop:
        # Final silent end-flag block so SPU stops cleanly
        endb = bytearray(16)
        endb[1] = 0x07
        out.extend(endb)
    return bytes(out)


def build_psx_sfx_bank(mpcm):
    """Extract all authentic Model 2 voices, SFX, looped V8 engine & tire screech -> PS1 SPU VAG bank."""
    sr = 16000.0  # Crisp 16 kHz for PS1 SPU voices (3.5:1 VAG fits all 17 clips easily in ~320 KB!)
    m1_0, m1_1, m2_0, m2_1 = mpcm

    def get_bank_slot(d0, d1, slot, b2_start, b3_start):
        hdr = d0[slot * 12:slot * 12 + 12]
        st = ((hdr[0] << 16) | (hdr[1] << 8) | hdr[2]) & 0x3FFFFF
        lp = (hdr[3] << 8) | hdr[4]
        en = (hdr[5] << 8) | hdr[6]
        ln = (0x10000 - en) if en else 0
        if st < 0x100000:
            raw = d0[st:st + ln]
        elif slot < b2_start:
            raw = d0[st:st + ln]
        elif slot < b3_start:
            o = st - 0x100000
            raw = d1[o:o + ln]
        else:
            o = st - 0x100000
            raw = d1[0x100000 + o:0x100000 + o + ln]
        arr = np.frombuffer(raw, dtype=np.int8).astype(np.float32) / 128.0
        if len(arr):
            arr = arr - float(np.mean(arr))
        return arr, lp, ln

    def load_m1(slot): return get_bank_slot(m1_0, m1_1, slot, 94, 139)
    def load_m2(slot): return get_bank_slot(m2_0, m2_1, slot, 88, 140)

    def resamp_fft(arr, src_sr, dst_sr=sr):
        pad = 128; x = np.concatenate([np.zeros(pad), arr, np.zeros(pad)])
        n = max(28, int(round(len(x) * dst_sr / src_sr)))
        sp = np.fft.rfft(x); m = n // 2 + 1
        out = np.zeros(m, dtype=complex); k = min(m, len(sp)); out[:k] = sp[:k]
        e = max(1, k // 16); out[k - e:k] *= np.linspace(1.0, 0.0, e)
        y = np.fft.irfft(out, n) * (n / len(x)); p = int(pad * dst_sr / src_sr)
        return y[p:n - p].astype(np.float32)

    M2_RATE = {6: 22322.0, 7: 44643.0, 13: 22322.0, 16: 22322.0, 17: 22322.0, 19: 22322.0,
               23: 16044.0, 47: 11161.0, 55: 11858.0, 56: 16044.0, 57: 16044.0, 58: 16044.0,
               59: 16044.0, 60: 15346.0, 61: 16044.0, 71: 16044.0, 73: 16044.0}

    def m2_clip(slot, trim=True, vol=0.95):
        arr, _, _ = load_m2(slot)
        y = resamp_fft(arr, M2_RATE[slot], sr)
        if trim:
            nz = np.where(np.abs(y) > 0.012)[0]
            if len(nz): y = y[max(0, nz[0] - 32):min(len(y), nz[-1] + 100)]
        mx = float(np.max(np.abs(y))) or 1.0
        y = y / mx * vol
        fd = min(len(y), 64)
        if fd > 1: y[-fd:] *= np.linspace(1.0, 0.0, fd, dtype=np.float32)
        return y

    def cut(y, sec):
        y = y[:int(sr * sec)].copy(); n = min(len(y), int(sr * min(0.30, sec * 0.4)))
        y[-n:] *= np.linspace(1.0, 0.0, n, dtype=np.float32) ** 1.5
        return y

    def layer(a, b, b_off=0.0):
        off = int(round(b_off * sr)); n = max(len(a), off + len(b))
        out = np.zeros(n, dtype=np.float32); out[:len(a)] += a; out[off:off + len(b)] += b
        mx = float(np.max(np.abs(out))) or 1.0
        return out / mx * 0.94

    # Looped V8 Stock Car Engine (MPCM2 slots 5 + 2, exact multiple of 28 samples for seamless SPU hardware loop!)
    eng_a, eng_b = load_m2(5)[0], load_m2(2)[0]
    eng_n = len(eng_a); extra = len(eng_b) - eng_n
    t_xf = np.linspace(0.0, 1.0, extra, dtype=np.float32)
    eng_c = eng_b[:eng_n].copy(); eng_c[:extra] = eng_c[:extra] * t_xf + eng_b[eng_n:] * (1.0 - t_xf)
    eng_mix = eng_a / np.std(eng_a) + 0.7 * eng_c / np.std(eng_c)
    # The whole loop at its own length (22,321 samples, to the nearest 28), so that audio.c can play it at the
    # rates of the arcade as they are. Squeezed shorter, it would sound that much higher.
    eng_len = (eng_n // 28) * 28
    assert abs(eng_len / eng_n - 1.0) < 0.002
    eng_w = np.fft.irfft(np.fft.rfft(eng_mix), eng_len).astype(np.float32)
    eng_w = eng_w / (float(np.max(np.abs(eng_w))) or 1.0) * 0.85

    # Looped Tire Screech (MPCM2 slot 9, multiple of 28 samples)
    scr_raw, slp, sln = load_m2(9)
    scr_cyc = scr_raw[slp:sln] if (0 < slp < sln - 64) else scr_raw
    scr_len = 160 * 28  # 4480 samples
    scr_w = resamp_fft(scr_cyc, len(scr_cyc) / (scr_len / sr), sr)[:scr_len]
    xf = 128; tx = np.linspace(0.0, 1.0, xf, dtype=np.float32)
    scr_w[:xf] = scr_w[:xf] * tx + scr_w[-xf:] * (1.0 - tx)
    scr_w = scr_w / (float(np.max(np.abs(scr_w))) or 1.0) * 0.82

    # Game Over jingle
    beat = 0.2434
    go_clip = np.zeros(int(sr * beat * 11.0), dtype=np.float32)
    for n, (slot, rate) in enumerate([(77, 44643), (78, 47302), (79, 47302), (80, 44643), (81, 47302),
                                      (82, 50093), (80, 44643), (83, 47302), (84, 44643), (85, 47302)]):
        arr, _, _ = load_m1(slot)
        p = resamp_fft(arr, float(rate), sr)[:int(sr * beat * (1.6 if n < 9 else 2.0))]
        o = int(n * beat * sr); p = p[:len(go_clip) - o]
        go_clip[o:o + len(p)] += p * 0.9
    go_clip /= (float(np.max(np.abs(go_clip))) or 1.0); go_clip *= 0.9

    clips = [
        ("SFX_ENGINE",     eng_w, True,  22050),
        ("SFX_SCREECH",    scr_w, True,  16000),
        ("SFX_GENTLEMEN",  m2_clip(47), False, 16000),
        ("SFX_THREE",      layer(m2_clip(16, vol=0.75), m2_clip(56, vol=0.95), 0.02), False, 16000),
        ("SFX_TWO",        layer(m2_clip(16, vol=0.75), m2_clip(57, vol=0.95), 0.02), False, 16000),
        ("SFX_ONE",        layer(m2_clip(16, vol=0.75), m2_clip(58, vol=0.95), 0.02), False, 16000),
        ("SFX_GO",         layer(m2_clip(17, vol=0.80), m2_clip(59, vol=0.95), 0.03), False, 16000),
        ("SFX_TIME_EXT",   layer(m2_clip(19, vol=0.80), m2_clip(23, vol=0.95), 0.25), False, 16000),
        ("SFX_FINAL_LAP",  m2_clip(55), False, 16000),
        ("SFX_VICTORY",    m2_clip(73), False, 16000),
        ("SFX_GAMEOVER",   go_clip, False, 16000),
        ("SFX_ARE_YOU_OK", m2_clip(60), False, 16000),
        ("SFX_WALL_HIT",   cut(m2_clip(6), 0.45), False, 16000),
        ("SFX_CRASH_ROLL", cut(m2_clip(7), 1.40), False, 16000),
        ("SFX_CONE_HIT",   cut(m2_clip(13), 0.40), False, 16000),
        ("SFX_OFF_TRACK",  m2_clip(61), False, 16000),
        ("SFX_GREAT_DRV",  m2_clip(71), False, 16000),
    ]

    vag_blob = bytearray()
    meta = []
    SPU_BASE = 0x1010  # First usable address in PS1 SPU RAM
    for name, wav, is_loop, rate_hz in clips:
        vag = encode_psx_vag(wav, loop=is_loop)
        while len(vag_blob) & 15:
            vag_blob.append(0)
        spu_addr = SPU_BASE + len(vag_blob)
        pitch = int(round(rate_hz * 4096.0 / 44100.0))
        meta.append((name, spu_addr, len(vag), pitch, 1 if is_loop else 0))
        vag_blob.extend(vag)

    print(f"  Baked {len(meta)} PS1 SPU VAG clips: {len(vag_blob) / 1024:.1f} KB (SPU RAM end = 0x{SPU_BASE + len(vag_blob):05X} / 0x7FFFF)")
    assert SPU_BASE + len(vag_blob) < 0x7F000, "SPU bank exceeds 512 KB SPU RAM!"

    # Header: magic "DSFX", count, total_vag_bytes, reserved, then table of (spu_addr, size, pitch, is_loop)
    hdr = bytearray(struct.pack("<4sIII", b"DSFX", len(meta), len(vag_blob), SPU_BASE))
    for _, spu_addr, sz, pitch, is_loop in meta:
        hdr.extend(struct.pack("<IIHH", spu_addr, sz, pitch, is_loop))
    hdr.extend(vag_blob)
    return bytes(hdr), meta


SONG = "A0,01,07"          # "The King of Speed", the Three Seven Speedway race song
SONG_SEC = 253.285         # then it starts over
INTRO_BARS = (0, 1, 4, 5, 8)    # sung during the rolling start; the fill in bar 8 leads into the theme
THEME_BAR = 9              # starts exactly on GO
CHIP_SR = 44643.0          # 10 MHz / 224


def render_cdda_music(out_wav: Path):
    """The arcade sound program played by an emulated sound chip, as a CD audio track. Returns the length of the intro.

    The intro is cut to the bars that are sung during the rolling start, so that the theme starts on GO."""
    info = out_wav.with_suffix(".json")
    src = TOOLS / "m2_sound.c"
    key = hashlib.sha1(src.read_bytes() + repr((SONG, SONG_SEC, INTRO_BARS, THEME_BAR, 3)).encode()).hexdigest()
    if out_wav.exists() and info.exists() and json.loads(info.read_text())["key"] == key:
        return json.loads(info.read_text())["intro"]
    gcc = shutil.which("gcc") or shutil.which("clang")
    if not gcc:
        raise RuntimeError("Rendering the arcade song needs a C compiler (gcc or clang) on the PATH")
    exe, raw = BUILD / "m2_sound.exe", BUILD / "song_raw.bin"
    subprocess.run([gcc, "-O2", "-w", "-o", str(exe), str(src), "-lm"], check=True)
    with zipfile.ZipFile(ROM_ZIP) as zf:
        a = bytearray()
        for f in ("epr-16720.7", "epr-16721.8"):
            d = bytearray(zf.read(f)); d[0::2], d[1::2] = d[1::2], d[0::2]; a.extend(d)
        (BUILD / "snd.bin").write_bytes(bytes(a))
        (BUILD / "pcm1.bin").write_bytes(zf.read("mpr-16491.32") + zf.read("mpr-16492.33"))
        (BUILD / "pcm2.bin").write_bytes(zf.read("mpr-16493.4") + zf.read("mpr-16494.5"))
    log = subprocess.run([str(exe), str(BUILD / "snd.bin"), str(BUILD / "pcm1.bin"), str(BUILD / "pcm2.bin"), str(raw),
                          str(SONG_SEC + 5), f"1.0:{SONG}"], check=True, capture_output=True, text=True).stdout
    st = np.fromfile(raw, np.int16).reshape(-1, 4)[:, :2].astype(np.float32)
    raw.unlink()
    # one long pad note (sample 103) starts every bar; fill in the few bars that lack it
    k = sorted({round(float(q) - 1, 4) for q in re.findall(r"^([\d.]+) c1 s\d+ smp 103 ", log, re.M)})
    bars = [0.0, k[0] / 2]
    for q in [v for v in k if v < SONG_SEC - 1] + [SONG_SEC]:
        gap = q - bars[-1]
        if gap < 0.9: continue
        c = max(1, round(gap / 1.725)); b0 = bars[-1]
        bars += [b0 + gap / c * (i + 1) for i in range(c)]
    sr = 44100
    n = int((SONG_SEC + 3) * sr)
    t = np.arange(n) * (CHIP_SR / sr)
    song = np.stack([np.interp(t, np.arange(len(st)), st[:, c]) for c in (0, 1)], 1).astype(np.float32)
    at = [int(round((b + 1.0) * sr)) for b in bars]         # the command is sent at 1 s
    xf = 220                                                # 5 ms from one bar into the next hides the cut
    pieces = [(at[b], at[b + 1]) for b in INTRO_BARS] + [(at[THEME_BAR], int((SONG_SEC + 1.0) * sr))]
    out = np.zeros((sum(e - b for b, e in pieces) + xf, 2), np.float32)
    ramp = np.linspace(0, 1, xf, dtype=np.float32)[:, None]
    pos = 0
    for i, (b, e) in enumerate(pieces):
        y = song[b:e + xf].copy()
        if i: y[:xf] *= ramp
        y[-xf:] *= ramp[::-1]
        out[pos:pos + len(y)] += y
        pos += e - b
    intro = sum(e - b for b, e in pieces[:-1]) / sr
    out *= 26000.0 / max(float(np.percentile(np.abs(out), 99.9)), 1.0)
    out = np.concatenate([out, np.zeros((-len(out) % 588, 2), np.float32)])        # whole CD sectors
    with wave.open(str(out_wav), "wb") as wf:
        wf.setnchannels(2); wf.setsampwidth(2); wf.setframerate(sr)
        wf.writeframes(np.clip(out, -32767, 32767).astype("<i2").tobytes())
    info.write_text(json.dumps(dict(key=key, intro=intro)))
    print(f"  CD audio track: {len(out) / sr:.1f} s, {intro:.3f} s of it before GO")
    return intro


# ============================================================================
# 5. Everything together
# ============================================================================
# Polygons per place: less around the start line, where most of the opponents are close by, and in the long bend with the
# casino tower, where many near polygons have to be split
MAX_VISIBLE = [900 if i > 108 or i < 10 else 840 if 54 <= i <= 66 else 1000 for i in range(128)]


def load_course(md_u32, dec):
    """Course polygons, cell by cell, without repeats."""
    tbl = (0x0284FCCC - 0x02000000) // 4
    cells, seen = [], set()
    for cell in range(256):
        ptr = int(md_u32[tbl + cell])
        if not 0x02000000 <= ptr < 0x02900000:
            continue
        at, faces = (ptr - 0x02000000) // 4, []
        while at + 4 < len(md_u32) and md_u32[at]:
            key = tuple(int(x) for x in md_u32[at:at + 3])
            count = int(md_u32[at + 3])
            at += 4
            if key not in seen:
                seen.add(key)
                faces.extend(dec(*key, count))
        if faces:
            cells.append((cell, faces))
    return cells


def wheel_side(x, z, r=0.335):
    """The outside of a wheel: one square with the picture of psx_world.wheel_picture()."""
    return ([(x, 2 * r, z - r), (x, 2 * r, z + r), (x, 0.0, z + r), (x, 0.0, z - r)], (-math.copysign(1, x), 0, 0),
            [(0, 0), (32, 0), (32, 32), (0, 32)], "wheel", 1)


def load_cars(md_u32, dec):
    """(body, wheels) of the player's car and the eight opponents."""
    body = dec(0x95FF9D, 0x1EF22E, 0x14A488, 359)
    left, right = (0x8D7B13, 0x19DEE2, 0x124918, 38), (0x8D7C9A, 0x19E01A, 0x1249B0, 38)
    wheels = []
    for wx, wz, w in ((-0.49, 1.42, left), (0.49, 1.42, right), (-0.49, -1.36, left), (0.49, -1.36, right)):
        wheels += dec(*w, (wx, 0.34, wz))
        wheels.append(wheel_side(math.copysign(0.895, wx), wz))
    tyres = []
    for wx, wz in ((-0.68, 1.38), (0.68, 1.38), (-0.68, -1.32), (0.68, -1.32)):
        w, r, top = 0.16, 0.32, 0.60
        sx = wx + math.copysign(w, wx)
        for dz in (-r, r):      # normals point inwards, like those in the ROM
            tyres.append(([(wx - w, 0.0, wz + dz), (wx + w, 0.0, wz + dz), (wx + w, top, wz + dz), (wx - w, top, wz + dz)],
                          (0, 0, -dz), [(0, 0)] * 4, [0, 0, 0, 0], 1))
        tyres.append(wheel_side(sx, wz))
    cars = [(body, wheels)]
    for i in (9, 4, 6, 1, 2, 8, 10, 14):
        o = (0x02840014 + i * 0x50 - 0x02000000) // 4
        cars.append((dec(*[int(x) for x in md_u32[o:o + 4]]), tyres))
    return cars


def main():
    import psx_art as art
    import psx_vram as pv
    import psx_world as pw

    t0 = time.time()
    DISC.mkdir(parents=True, exist_ok=True)
    print("1. Reading the arcade ROMs...")
    main_data, poly_rom, tex_rom, mpcm, pal, car_sheets, c0_sheets = load_model2_roms()
    poly_u32, poly_f32 = np.frombuffer(poly_rom, "<u4"), np.frombuffer(poly_rom, "<f4")
    tex_u16, md_u32 = np.frombuffer(tex_rom, "<u2"), np.frombuffer(main_data, "<u4")

    def dec(a, b, c, n, at=(0.0, 0.0, 0.0)):
        return decode_m2_object(poly_u32, poly_f32, tex_u16, a, b, c, n, at)

    print("2. Course, cars and their textures...")
    cells = load_course(md_u32, dec)
    pts, tan, right, up, banks, seg = extract_real_course0_centerline(cells)
    limits = measure_track_limits(pts, right, cells)
    faces = [f for _, cf in cells for f in cf] + load_extra_scenery(md_u32, dec)

    vram = pv.Vram()
    hud_page = vram.reserve_page(HUD_VRAM_X, HUD_VRAM_Y)
    tx = pw.Textures(pal.copy(), vram)
    course_items = pw.build_course(faces, tx, c0_sheets)
    prop_items = pw.build_props(lambda addr: dec(*[int(x) for x in md_u32[(addr - 0x02000000) // 4:][:4]]), tx, c0_sheets)
    car_items = [pw.build_car(b, w, tx, car_sheets, i == 0) for i, (b, w) in enumerate(load_cars(md_u32, dec))]
    tx.pack(spare=56 * 512 + 8192 + 12288)
    print(f"  {len(tx.art)} textures packed, {vram.room() * 100 // (19 * 65536)}% of texture memory left")

    course = pw.finish_course(course_items, tx)
    ground = pw.ground_heights(course, pts, tan, right, up, seg)
    off, ids = pw.build_visibility(course, course_items, tx, pts, tan, right, up, limits, ground, MAX_VISIBLE)
    course, ids = pw.drop_unseen(course, ids)
    cars = [pw.finish_car(c, tx) for c in car_items] + [pw.cone_mesh()]
    cars += [pw.finish_prop(p, tx) for p in prop_items]
    assert max(len(c.verts) for c in cars) <= 640, "more corners than MAX_CAR_VERTS in render.c"
    print(f"  Cars: {[len(c.polys) for c in cars[:10]]} polygons; {len(prop_items)} moving props")

    print("3. Dashboard, sky and effects...")
    hud, hud_pal = art.build_hud()
    hud_page["pix"][:] = hud
    hud_cluts = [vram.clut(c) for c in hud_pal.values()]
    sprites = []

    def sprite(idx, clut):
        at = vram.add(idx)
        sprites.append(struct.pack("<HH4B", at["tpage"], vram.clut(clut), at["u0"], at["v0"], at["w"], at["h"]))

    for make in (art.build_smoke, art.build_spark, art.build_shadow, art.build_peak):
        sprite(*make())
    flat = vram.flat()
    for c in cars[1:9]:         # small pictures of the opponents for far away
        views = [pw.far_car(c, flat, math.pi / 2 * k / (pw.FAR_VIEWS - 1)) for k in range(pw.FAR_VIEWS)]
        idx, clut = pv.quantize16(np.concatenate([v[0] for v in views]), np.concatenate([v[1] for v in views]))
        for k in range(pw.FAR_VIEWS):
            sprite(idx[k * pw.FAR_H:(k + 1) * pw.FAR_H], clut)
    sky, sky_clut = art.build_sky(SKYBOX_IMG)

    up_list = vram.uploads()
    up_list.append((SKY_VRAM_X, SKY_VRAM_Y, 256, 128, sky.tobytes()))
    up_list.append((SKY_CLUT_X, SKY_CLUT_Y, 256, 1, sky_clut.astype("<u2").tobytes()))
    tex = bytearray(struct.pack("<4sI", b"DTEX", len(up_list)))
    for x, y, w, h, data in up_list:
        tex += struct.pack("<HHHHI", x, y, w, h, len(data)) + data
    tex += struct.pack(f"<{len(hud_cluts)}H", *hud_cluts)       # hud palettes last: the loading screen needs them first
    (DISC / "TEX.BIN").write_bytes(tex)

    print("4. Writing the course file...")
    yaw = np.unwrap(np.arctan2(tan[:, 0], tan[:, 2]))
    turn = np.array([(yaw[(i + 3) % NUM_NODES] - yaw[i] + math.pi) % (2 * math.pi) - math.pi for i in range(NUM_NODES)])
    flip = np.array([1, -1, 1])
    nodes = bytearray()
    for i in range(NUM_NODES):
        nodes += struct.pack("<20h", *np.round(pts[i] * flip * WORLD_SCALE).astype(int),
                             *np.round(tan[i] * flip * 4096).astype(int), *np.round(right[i] * flip * 4096).astype(int),
                             *np.round(up[i] * flip * 4096).astype(int), int(round(banks[i] * 4096)),
                             int(round((yaw[i] + math.pi) / (2 * math.pi) * 4096)) & 4095,
                             *np.round(limits[i] * WORLD_SCALE).astype(int), int(round(seg[i] * WORLD_SCALE)),
                             int(round(turn[i] / (2 * math.pi) * 512 * 16)))
    wv, wp = course.pack()
    desc, cv, cp = bytearray(), bytearray(), bytearray()
    for c in cars:
        v, p = c.pack()
        desc += struct.pack("<4I", len(c.verts), len(c.polys), len(cv) // 8, len(cp) // 28)
        cv += v
        cp += p
    chk = int(np.argmin(np.hypot(pts[:, 0] + 28.0, pts[:, 2] - 144.0)))
    parts = [nodes, wv, wp, struct.pack(f"<{len(off)}I", *off), struct.pack(f"<{len(ids)}H", *ids), desc, cv, cp,
             b"".join(sprites), struct.pack(f"<{len(hud_cluts)}H", *hud_cluts), ground.tobytes()]
    head = struct.calcsize("<4s6I") + 4 * len(parts)
    blob, offs = bytearray(), []
    for p in parts:
        blob += bytes(-len(blob) % 4)
        offs.append(head + len(blob))
        blob += p
    out = struct.pack("<4s6I", b"DCR1", NUM_NODES, len(course.verts), len(course.polys), len(cars), chk,
                      pv.clut_id(SKY_CLUT_X, SKY_CLUT_Y)) + struct.pack(f"<{len(parts)}I", *offs) + blob
    (DISC / "COURSE0.BIN").write_bytes(out)
    print(f"  COURSE0.BIN {len(out) // 1024} KB, TEX.BIN {len(tex) // 1024} KB, {len(vram.cluts)} palettes, "
          f"{vram.room() * 100 // (19 * 65536)}% of texture memory left")

    if "--no-sound" not in sys.argv:
        print("5. Sound...")
        (DISC / "SFX.BIN").write_bytes(build_psx_sfx_bank(mpcm)[0])
        intro = render_cdda_music(DISC / "MUSIC.WAV")
        (ROOT / "src" / "music.h").write_text("/* Written by tools/bake_psx_assets.py */\n"
                                              f"#define MUSIC_INTRO_SECTORS {round(intro * 75)}    /* CD sectors (1/75 s) before GO */\n"
                                              f"#define MUSIC_END_SECTORS   {(DISC / 'MUSIC.WAV').stat().st_size // 2352}  /* length of the track */\n")
    np.savez_compressed(BUILD / "preview.npz", vram=vram.flat(), hud=hud, sky=sky, sky_clut=sky_clut)
    print(f"Done in {time.time() - t0:.1f} s")


if __name__ == "__main__":
    sys.modules.setdefault("bake_psx_assets", sys.modules["__main__"])
    main()
