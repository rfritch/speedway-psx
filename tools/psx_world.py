"""Turns the arcade course and cars into PS1 polygons, textures and per-place visibility lists."""
import math
import struct
from collections import Counter, defaultdict

import numpy as np

import bake_psx_assets as m2
import psx_vram as pv

WORLD_SCALE, CAR_SCALE = m2.WORLD_SCALE, m2.CAR_SCALE
NUM_NODES = m2.NUM_NODES

# Flags stored above the 20-bit texture window command in every polygon
F_TEX, F_CUT, F_CULL, F_GLASS = 1, 2, 4, 8
GROUND, ROAD, SOLID, PAINT, CUTOUT = 0, 1, 2, 3, 4

TOWER_SIGN = m2.TOWER_SIGN
START_TILES = ((1, 768, 0), (1, 768, 32))
CATCH_FENCE = (1, 768, 256)
# Big textures on a handful of polygons, or plain ones: half size is plenty
HALVE = {(1, 0, 768), (1, 0, 256), (1, 256, 256), (0, 1280, 0), (0, 384, 0), (0, 256, 0), (0, 1024, 0), (0, 1152, 0),
         (0, 704, 896), (0, 640, 512), (1, 512, 128), (1, 640, 192), (1, 256, 256), (0, 0, 768), (0, 896, 768)}

FOCAL, VIEW_CY = 220.0, 98.0        # same as render.c


# ------------------------------------------------------------------------------------------------------------- textures
def shrink(t, div, trn):
    h, w = t.shape
    b = t.reshape(h // div, div, w // div, div).transpose(0, 2, 1, 3).reshape(h // div, w // div, -1)
    if not trn:
        return (b.mean(-1) + 0.5).astype(np.uint8)
    solid = b < 14
    n = solid.sum(-1)
    return np.where(n * 2 >= div * div, (np.where(solid, b, 0).sum(-1) / np.maximum(n, 1) + 0.5).astype(int), 15).astype(np.uint8)


def rescaled(q, art):
    """Corners with texture coordinates for the size the picture ended up with."""
    return [c * np.array([1, 1, 1, art["scale"], art["scale"]]) for c in q] if art else q


class Textures:
    def __init__(self, pal, vram):
        self.pal, self.vram, self.art, self.wanted = pal, vram, {}, []

    def colours(self, tile, cb, trn, lb, car):
        """The 16 colours of a brightness map under palette entry cb."""
        t = np.arange(16)[None, :]
        tf = t.astype(np.float32)
        col = self.pal[cb]
        clear = np.zeros(16, bool)
        if car:
            lum = (0.58 + 0.52 * ((14.0 - tf) / 14.0)) if trn else (0.38 + 0.78 * (tf / 15.0))
            rgb = col * lum[..., None]
            if trn:
                clear[14:] = True
        else:
            rgb = m2.shade_tile(tile, t, col, lb, trn)
            if tile == START_TILES[0]:
                rgb = np.where((t < 14)[..., None], 236.0, 34.0) * np.ones(3, np.float32)
            elif tile == START_TILES[1]:
                rgb = np.where((t < 14)[..., None], np.array([236.0, 190.0, 24.0]), np.array([150.0, 124.0, 40.0]))
            elif trn:
                clear[14:] = True
            if tile in m2.TOWER_TILES:
                clear[:] = False
                clear[15] = trn
        rgb = np.clip(rgb[0], 0, 255)
        return [0 if clear[i] else pv.rgb555(*rgb[i]) for i in range(16)]

    def raw(self, sheets, name, tile, tw, th, trn, mx, my, div=1):
        """Brightness map, optionally halved, mirrored copies included."""
        key = (name, tile, tw, th, trn, mx, my, div)
        if key not in self.art:
            t = m2.full_tile(sheets, tile, tw, th).astype(np.int32)
            if mx:
                t = np.concatenate([t, t[:, ::-1]], 1)
            if my:
                t = np.concatenate([t, t[::-1]], 0)
            if div > 1:
                t = shrink(t, div, trn)
            self.art[key] = dict(idx=t.astype(np.uint8), at=None, trn=trn, name=key[:5], scale=1.0, use=0.0)
        return self.art[key]

    def composite(self, sheets, key):
        """Several layers of lettering merged into one picture with its own palette."""
        k = ("mix",) + key
        if k not in self.art:
            rgb, msk = m2.build_tile_rgba(sheets, self.pal, key, key[1], key[2])
            idx, cl = pv.quantize16(rgb, msk)
            self.art[k] = dict(idx=idx, at=None, clut=cl, rgb=rgb, msk=msk, name=k[:4], scale=1.0, use=0.0)
        return self.art[k]

    def halve(self, a):
        """Next smaller size of a picture; its polygons follow through a["scale"]."""
        if "rgb" in a:
            h, w = a["msk"].shape
            m = a["msk"].reshape(h // 2, 2, w // 2, 2).mean((1, 3))
            c = (a["rgb"] * a["msk"][..., None].astype(float)).reshape(h // 2, 2, w // 2, 2, 3).mean((1, 3)) / np.maximum(m, 1e-3)[..., None]
            a["rgb"], a["msk"] = np.clip(c, 0, 255).astype(np.uint8), m > 0.38
            a["idx"], a["clut"] = pv.quantize16(a["rgb"], a["msk"])
        else:
            a["idx"] = shrink(a["idx"].astype(int), 2, a["trn"])
        a["scale"] /= 2

    def pack(self, spare):
        """Halves whatever wastes the most texels for the area it covers until everything fits."""
        need = lambda: sum(a["idx"].size for a in self.art.values())
        while need() + spare > self.vram.room():
            a = max((a for a in self.art.values() if min(a["idx"].shape) > 16 and a["scale"] == 1 and not a.get("keep")), key=lambda a: a["idx"].size ** 0.8 / (a["use"] + 1))
            self.halve(a)
            print(f"    halved {a['name']} to {a['idx'].shape[1]}x{a['idx'].shape[0]}")
        todo = sorted((a for a in self.art.values() if a["at"] is None), key=lambda a: (-a["idx"].size, -max(a["idx"].shape)))
        for a in todo:
            a["at"] = self.vram.add(a["idx"])


# ------------------------------------------------------------------------------------------------- cutting of polygons
def cut(poly, value, limit):
    """Splits a polygon (list of (x, y, z, u, v) arrays) where value(corner) crosses the limit."""
    lo, hi = [], []
    n = len(poly)
    for i in range(n):
        a, b = poly[i], poly[(i + 1) % n]
        fa, fb = value(a) - limit, value(b) - limit
        if fa <= 0: lo.append(a)
        if fa >= 0: hi.append(a)
        if fa * fb < 0:
            c = a + (b - a) * (fa / (fa - fb))
            lo.append(c); hi.append(c)
    return [p for p in (lo, hi) if len(p) >= 3 and poly_area(p) > 0.004]


def poly_area(p):
    q = np.array(p)[:, :3]
    return 0.5 * np.linalg.norm(sum(np.cross(q[i] - q[0], q[i + 1] - q[0]) for i in range(1, len(q) - 1)))


def quads(poly):
    """A convex polygon as pieces with three or four corners."""
    out = []
    while len(poly) > 4:
        out.append(poly[:4])
        poly = [poly[0]] + poly[3:]
    return out + [poly]


def fit_texture(poly, w, h):
    """Cuts a polygon until its texture coordinates fit in 8 bits. Yields (corners with u, v from 0, needs a window)."""
    todo, out = [poly], []
    while todo:
        p = todo.pop()
        q = np.array(p)
        done, win = True, False
        for ax, size in ((3, w), (4, h)):
            base = math.floor(q[:, ax].min() / size + 0.02) * size
            cap = max(size, 256 // size * size)
            if q[:, ax].max() - base > cap + 0.03 * size:
                parts = cut(p, lambda c, ax=ax: c[ax], base + cap)
                if len(parts) == 2:
                    todo += parts
                    done = False
                    break
            q[:, ax] -= base
            win |= q[:, ax].max() > size * 1.03
        if done:
            out += [(np.array(x), win) for x in quads(list(q))]
    return out


def halve_long(poly, limit):
    """Cuts across the longest edge until no edge is longer than the limit."""
    todo, out = [poly], []
    while todo:
        p = todo.pop()
        q = np.array(p)
        e = np.linalg.norm(np.roll(q, -1, 0)[:, :3] - q[:, :3], axis=1)
        i = int(e.argmax())
        if e[i] <= limit:
            out.append(p)
            continue
        d = q[(i + 1) % len(q), :3] - q[i, :3]
        mid = float((q[i, :3] + d / 2) @ d)
        parts = cut(p, lambda c: float(c[:3] @ d), mid)
        if len(parts) == 2:
            todo += parts
        else:
            out.append(p)
    return out


def place_uv(q, at, win):
    """Corner texture coordinates as bytes, and the texture window command (0 = none)."""
    w, h = at["w"], at["h"]
    if win:
        uv = np.clip(np.round(q[:, 3:5]), 0, 255).astype(int)
        mx, my = ((256 - w) // 8) & 31, ((256 - h) // 8) & 31
        return uv, mx | (my << 5) | ((at["u0"] // 8) << 10) | ((at["v0"] // 8) << 15)
    uv = np.clip(np.round(q[:, 3:5]), 0, [w - 1, h - 1]).astype(int)
    return uv + [at["u0"], at["v0"]], 0


class Mesh:
    def __init__(self, scale):
        self.scale, self.index, self.verts, self.polys = scale, {}, [], []

    def vid(self, p):
        k = tuple(max(-32767, min(32767, int(round(c)))) for c in (p[0] * self.scale, -p[1] * self.scale, p[2] * self.scale))
        if k not in self.index:
            self.index[k] = len(self.verts)
            self.verts.append(k)
        return self.index[k]

    def add(self, q, uv, tpage, clut, window, col, layer, flags):
        ids = [self.vid(p) for p in q]
        if len(set(ids)) < 3:
            return False
        o = (0, 1, 3, 2) if len(ids) == 4 else (0, 1, 2, 2)     # PS1 corner order; triangles repeat the last corner
        self.polys.append(([ids[i] for i in o], tpage, clut, [int(uv[i][0]) for i in o], [int(uv[i][1]) for i in o],
                           tuple(int(c) for c in col), layer, window, flags))
        return True

    def pack(self):
        v = b"".join(struct.pack("<4h", *p, 0) for p in self.verts)
        p = b"".join(struct.pack("<4HHH4B4B4BI", *ids, tp, cl, *u, *vv, *col, layer, window | (flags << 24))
                     for ids, tp, cl, u, vv, col, layer, window, flags in self.polys)
        return v, p

    def arrays(self):
        """For the software renderer: corners in drawing order."""
        n = np.array([3 if p[0][3] == p[0][2] else 4 for p in self.polys])
        o = [0, 1, 3, 2]
        F = np.array([[p[0][i] for i in o] if k == 4 else p[0] for p, k in zip(self.polys, n)])
        uv = np.array([[(p[3][i], p[4][i]) for i in (o if k == 4 else range(4))] for p, k in zip(self.polys, n)])
        tex = np.array([(p[8] & F_TEX, p[1], p[2], p[7]) for p in self.polys])
        col = np.array([p[5] for p in self.polys])
        return np.array(self.verts, float), F, n, uv, tex, col


# --------------------------------------------------------------------------------------------------------------- course
# Scenery that moves, in the order of the PROP_ names in game.h. All of it, the timing in render.c and the slot machine
# game in physics.c included, follows the arcade program.
CREW = [0x028459EC + 60 * k for k in range(10)]         # groups of people along the pit lane, 3 pictures each
PROP_MODELS = ([0x0284378C, 0x02843728]                                     # roulette wheel, dice
               + [0x02843750, 0x02843764, 0x02843778]                       # blinking billboard
               + [0x02843A48, 0x02843A5C, 0x02843A84]                       # CHECK!! GOAL!! START!!
               + [0x02843610] + [0x028432F0 + 20 * k for k in range(39)]    # leader board: 1P and the other cars' numbers
               + [a + 20 * k for a in CREW for k in range(3)]
               + [0x028443E4 + 20 * k for k in range(64)])                  # one reel of the slot machine in 64 positions
PROP_SCALE = 64


def build_props(obj, tx, sheets):
    out = []
    for n, addr in enumerate(PROP_MODELS):
        if n == 0 or addr >= CREW[0]:
            out.append([flattened(obj(addr), tx, sheets, addr, *((128, 128) if n == 0 else (64, 32)))])
            continue
        items = build_course(obj(addr), tx, sheets)
        assert items, hex(addr)
        for it in items:
            if it[1]: it[1]["keep"] = True
        out.append(items)
    return out


def flattened(faces, tx, sheets, name, w, h):
    """A flat model made of several layers, turned into a single picture on one rectangle."""
    vr = pv.Vram()
    own = Textures(tx.pal, vr)
    items = build_course(faces, own, sheets)
    own.pack(0)
    V, F, n, uv, tex, col = finish_course(items, own).arrays()
    V = V / WORLD_SCALE
    lo, hi = V.min(0), V.max(0)
    ss, d = 4, 4000.0
    sx, sy = w * ss / (hi[0] - lo[0]), h * ss / (hi[1] - lo[1])
    cam = np.stack([(V[:, 0] - (lo[0] + hi[0]) / 2) * sx / sy, V[:, 1] - (lo[1] + hi[1]) / 2, V[:, 2] + d], 1)
    img, msk = pv.draw(cam, F, n, uv, tex, col, vr.flat(), w * ss, h * ss, sy * d, w * ss / 2, h * ss / 2)
    m = msk.reshape(h, ss, w, ss).mean((1, 3))
    rgb = (img * msk[..., None].astype(float)).reshape(h, ss, w, ss, 3).mean((1, 3)) / np.maximum(m, 1e-3)[..., None]
    idx, cl = pv.quantize16(np.clip(rgb, 0, 255).astype(np.uint8), m > 0.42)
    a = tx.art[("flat", name)] = dict(idx=idx, at=None, clut=cl, name=("flat", name), scale=1.0, use=1e9, trn=1, keep=True)
    q = [np.array([x, -y, 0.0, u, v]) for x, y, u, v in ((lo[0], lo[1], 0, 0), (hi[0], lo[1], w, 0), (hi[0], hi[1], w, h), (lo[0], hi[1], 0, h))]
    return (q, a, cl, (128, 128, 128), CUTOUT, 1)


def finish_prop(items, tx):
    mesh = Mesh(PROP_SCALE)
    for q, art, clut, col, layer, trn in items:
        q = rescaled(q, art)
        if art is None:
            for x in quads(list(q)):
                mesh.add(np.array(x), np.zeros((4, 2), int), 0, 0, 0, col, SOLID, 0)
            continue
        clut, at = art.get("clut", clut), art["at"]
        for x, win in fit_texture(list(q), at["w"], at["h"]):
            uv, tw = place_uv(x, at, win)
            mesh.add(x, uv, at["tpage"], tx.vram.clut(clut), tw, col, CUTOUT if trn else SOLID, F_TEX | (F_CUT if trn else 0))
    return mesh


def build_course(faces, tx, sheets):
    """Prepares every course polygon. The mesh itself is made once all textures have their place."""
    vkey = lambda vs: frozenset(tuple(int(round(c * 8)) for c in v) for v in vs)
    over, bases = {}, set()
    for vs, nrm, uvs, hdr, attr in faces:
        if hdr[0] & 0x4000:
            if hdr[0] & 0x2000: over.setdefault(vkey(vs), hdr)
            else: bases.add((vkey(vs), hdr[0] & 0x3F))
    crowd = {c[:3] for c in m2.CROWD_OVER}
    mean_span = defaultdict(list)
    for vs, nrm, uvs, hdr, attr in faces:
        if hdr[0] & 0x4000:
            mean_span[m2.hdr_tile(hdr)].append(max(np.ptp([u[0] for u in uvs]) / (32 << (hdr[0] & 7)),
                                                   np.ptp([u[1] for u in uvs]) / (32 << ((hdr[0] >> 3) & 7))))
    tiny = {t for t, s in mean_span.items() if np.mean(s) > 7.0}

    items = []
    sun = np.array([0.35, 0.85, -0.35]); sun /= np.linalg.norm(sun)
    for vs, nrm, uvs, hdr, attr in faces:
        h0, cb = hdr[0], (hdr[3] >> 6) & 0x3FF
        textured, trn = bool(h0 & 0x4000), 1 if h0 & 0x2000 else 0
        tile = m2.hdr_tile(hdr) if textured else None
        # The see-through wire of the catch fence: too fine for 320x240, it only darkens the stands behind it
        if (tile is None and cb == 622) or tile == CATCH_FENCE or tile == m2.IVY_TILE or tile in crowd:
            continue
        q = [np.array([*map(float, v), 0.0, 0.0]) for v in vs]
        if poly_area(q) < 0.02:
            continue
        nl = float(np.linalg.norm(nrm))
        shd = min(1.15, 0.80 + 0.34 * abs(float(np.dot(np.array(nrm) / max(nl, 1e-5), sun)))) if nl > 1e-4 else 1.0
        art = clut = None
        if textured:
            tw, th = 32 << (h0 & 7), 32 << ((h0 >> 3) & 7)
            mx, my = (h0 >> 8) & 1, (h0 >> 9) & 1
            vk = vkey(vs)
            if trn and (vk, h0 & 0x3F) in bases:
                continue                                    # lettering, merged into the picture below it
            o = over.get(vk) if not trn else None
            if tile == m2.CROWD_BASE or (o is not None and (o[0] & 0x3F) == (h0 & 0x3F)):
                ov = None
                if o is not None and tile != m2.CROWD_BASE:
                    ov = (m2.hdr_tile(o), tw, th, (o[3] >> 6) & 0x3FF, o[1] & 0xFF)
                art, mx, my, div = tx.composite(sheets, (tile, tw, th, cb, trn, hdr[1] & 0xFF, ov)), 0, 0, 1
                clut = art["clut"]
            else:
                if tile in m2.ROAD_TILES or tile == m2.GRASS_TILE:
                    cb = 561
                div = 2 if tile in HALVE or tile in tiny else 1
                clut = tx.colours(tile, cb, trn, hdr[1] & 0xFF, False)
                art = tx.raw(sheets, "w", tile, tw, th, trn, mx, my, div)
            for c, u in zip(q, uvs):
                c[3], c[4] = u[0] / div, u[1] / div
            if tile in m2.ROAD_TILES or tile in m2.TOWER_TILES or tile == TOWER_SIGN:
                shd = 1.0
            lum = max(84, min(150, int(round(128.0 * shd))))
            col = (lum, lum, lum)
        else:
            col = np.clip(m2_pal(tx, cb) * shd, 0, 255)
        if tile in START_TILES: layer = PAINT
        elif tile in m2.ROAD_TILES: layer = ROAD
        elif trn: layer = CUTOUT
        elif abs(nrm[1]) > 0.55 and (tile == m2.GRASS_TILE or max(v[1] for v in vs) < 3.0): layer = GROUND
        else: layer = SOLID
        if art: art["use"] += min(poly_area(q), 200.0) * (8.0 if layer in (ROAD, PAINT) else 1.0)
        items.append((q, art, clut, col, layer, trn))
    return items


def m2_pal(tx, cb):
    return tx.pal[cb]


def finish_course(items, tx):
    """Every surface in pieces small enough to be seen from close by. mesh.own: which item each piece belongs to."""
    mesh = Mesh(WORLD_SCALE)
    mesh.own = []
    limit = {GROUND: 40.0, ROAD: 14.0, PAINT: 14.0, SOLID: 22.0, CUTOUT: 30.0}
    for item, (q, art, clut, col, layer, trn) in enumerate(items):
        mesh.own += [item - 1] * (len(mesh.polys) - len(mesh.own))
        if art: clut = art.get("clut", clut)
        for p in halve_long(rescaled(q, art), limit[layer]):
            if art is None:
                for x in quads(p):
                    mesh.add(np.array(x), np.zeros((4, 2), int), 0, 0, 0, col, layer, 0)
                continue
            at = art["at"]
            for x, win in fit_texture(p, at["w"], at["h"]):
                uv, tw = place_uv(x, at, win)
                mesh.add(x, uv, at["tpage"], tx.vram.clut(clut), tw, col, layer, F_TEX | (F_CUT if trn else 0))
    mesh.own += [len(items) - 1] * (len(mesh.polys) - len(mesh.own))
    return mesh


FAR_FROM = 130.0        # metres; from here on a place shows the coarse pieces


def add_far_pieces(mesh, items, tx):
    """The same surfaces once more in as few polygons as possible, for places that see them from far away. A texture that
    repeats too often for one polygon repeats less often there. Returns the polygon numbers for each item, None where
    nothing would be gained."""
    limit = {GROUND: 1e9, ROAD: 1e9, PAINT: 1e9, SOLID: 60.0, CUTOUT: 60.0}
    count = np.bincount(mesh.own, minlength=len(items))
    far = []
    for item, (q, art, clut, col, layer, trn) in enumerate(items):
        start = len(mesh.polys)
        far.append(None)
        if count[item] < 2:
            continue
        todo = []
        for p in halve_long(rescaled(q, art), limit[layer]):
            if art is None:
                todo += [(np.array(x), None) for x in quads(p)]
                continue
            p = [np.array(c) for c in p]
            for ax, size in ((3, art["at"]["w"]), (4, art["at"]["h"])):
                v = [c[ax] for c in p]
                base, cap = math.floor(min(v) / size + 0.02) * size, 256 // size * size
                if max(v) - base > cap and layer != CUTOUT:
                    for c in p: c[ax] = base + (c[ax] - base) * cap / (max(v) - base)
            todo += fit_texture(p, art["at"]["w"], art["at"]["h"])
        if len(todo) >= count[item]:
            continue
        for x, win in todo:
            if art is None:
                mesh.add(x, np.zeros((4, 2), int), 0, 0, 0, col, layer, 0)
            else:
                uv, tw = place_uv(x, art["at"], win)
                mesh.add(x, uv, art["at"]["tpage"], tx.vram.clut(art.get("clut", clut)), tw, col, layer, F_TEX | (F_CUT if trn else 0))
        far[item] = list(range(start, len(mesh.polys)))
    return far


def camera_axes(tan, right, up, yaw=0.0, pitch=0.038):
    """Camera axes (right, down, forward) in the PS1's Y-down space, as render.c sets them up."""
    f = tan * math.cos(yaw) + right * math.sin(yaw)
    r0 = right * math.cos(yaw) - tan * math.sin(yaw)
    level = np.array([f[2], 0.0, -f[0]]); level /= np.linalg.norm(level)
    r = level * 11 / 16 + r0 * 5 / 16
    r -= f * (r @ f); r /= np.linalg.norm(r)
    u = np.cross(f, r)
    f2, u2 = f * math.cos(pitch) - u * math.sin(pitch), u * math.cos(pitch) + f * math.sin(pitch)
    flip = np.array([1.0, -1.0, 1.0])
    return r * flip, -u2 * flip, f2 * flip


def along(a, i, f):
    v = a[i % NUM_NODES] * (1 - f) + a[(i + 1) % NUM_NODES] * f
    return v


GROUND_COLS, GROUND_LEFT, GROUND_STEP, GROUND_SCALE = 16, -20.0, 2.0, 28.0      # same as track.c


def ground_heights(mesh, pts, tan, right, up, seg):
    """How far the real surface lies above the banked plane: twice per node, every 2 m across, in 1/28 m."""
    tris = []
    V = np.array(mesh.verts, float) / WORLD_SCALE * [1, -1, 1]
    for p in mesh.polys:
        if p[6] in (ROAD, GROUND):
            c = p[0]
            tris.append((c[0], c[1], c[2]))
            if c[2] != c[3]: tris.append((c[1], c[3], c[2]))
    A, B, C = (V[np.array(tris)[:, k]] for k in range(3))
    e1, e2 = B - A, C - A

    def height(p, u):
        pv_ = np.cross(u, e2)
        det = (e1 * pv_).sum(1)
        ok = np.abs(det) > 1e-9
        det = np.where(ok, det, 1.0)
        t = p - A
        a = (t * pv_).sum(1) / det
        q = np.cross(t, e1)
        b = (q @ u) / det
        k = -(e2 * q).sum(1) / det
        hit = ok & (a > -0.01) & (b > -0.01) & (a + b < 1.01) & (np.abs(k) < 5.0)
        return -k[hit][np.argmin(np.abs(k[hit]))] if hit.any() else np.nan

    rows = []
    for i in range(NUM_NODES):
        j = (i + 1) % NUM_NODES
        for f in (0.0, 0.5):
            h = 3 * f * f - 2 * f ** 3
            p = pts[i] + (pts[j] - pts[i]) * h + (tan[i] * (f - 2 * f * f + f ** 3) + tan[j] * (f ** 3 - f * f)) * seg[i]
            r, u = along(right, i, f), along(up, i, f)
            row = np.array([height(p + r * (GROUND_LEFT + GROUND_STEP * c), u) for c in range(GROUND_COLS)])
            good = np.where(~np.isnan(row))[0]
            rows.append(np.interp(np.arange(GROUND_COLS), good, row[good]) if len(good) else np.zeros(GROUND_COLS))
    rows = np.array(rows)
    print(f"  Ground lies {rows.min():.2f} to {rows.max():.2f} m from the banked plane")
    return np.clip(np.round(rows * GROUND_SCALE), -127, 127).astype(np.int8)


def build_visibility(mesh, items, tx, pts, tan, right, up, limits, ground, budget):
    """budget: the most polygons for each place."""
    V, F, n, _, _, _ = mesh.arrays()
    V = V / WORLD_SCALE
    layer = np.array([p[6] for p in mesh.polys])
    solid = np.array([not (p[8] & F_CUT) for p in mesh.polys])
    cams = []
    for i in range(NUM_NODES):
        views = []
        for f in (0.0, 0.5, 1.0):
            p, t, r, u = along(pts, i, f), along(tan, i, f), along(right, i, f), along(up, i, f)
            t, r, u = (v / np.linalg.norm(v) for v in (t, r, u))
            R, D, Fw = camera_axes(t, r, u)
            wl, wr = along(limits[:, 0], i, f), along(limits[:, 1], i, f)
            for k in (0.06, 0.3, 0.5, 0.7, 0.94):
                for hgt in (1.0, 2.6):
                    x = wl + (wr - wl) * k
                    over = np.interp(x, GROUND_LEFT + GROUND_STEP * np.arange(GROUND_COLS), ground[(2 * i + int(2 * f)) % len(ground)]) / GROUND_SCALE
                    c = p + r * x + u * (hgt + over)
                    views.append(np.concatenate([c * [1, -1, 1], R, D, Fw]))
        cams.append(views)
    f = FOCAL / 2
    seen = pv.visible_polys(V, F, n, solid, np.array(cams), 620.0, 264, 150, f, 132.0, VIEW_CY / 2 + 14)
    keep = seen >= np.where(np.isin(layer, (ROAD, GROUND, PAINT)), 1, 4)[None]
    centre = np.array([V[F[p, :n[p]]].mean(0) for p in range(len(F))])
    dist = np.array([np.linalg.norm(centre - pts[i] * [1, -1, 1], axis=1) for i in range(NUM_NODES)])
    # far away: the coarse version of every surface that has one, if enough of the surface shows
    own, fine = np.array(mesh.own), len(F)
    far = add_far_pieces(mesh, items, tx)
    V, F, n, _, _, _ = mesh.arrays()
    V = V / WORLD_SCALE
    centre = np.array([V[F[p, :n[p]]].mean(0) for p in range(len(F))])
    layer = np.array([p[6] for p in mesh.polys])
    grow = np.zeros((NUM_NODES, len(F) - fine), seen.dtype)
    seen, keep = np.hstack([seen, grow]), np.hstack([keep, grow > 0])
    for i in range(NUM_NODES):
        near = np.full(len(items), 1e9)
        np.minimum.at(near, own, dist[i])
        shown = np.bincount(own, seen[i, :fine], len(items))
        for item, polys in enumerate(far):
            if polys and near[item] > FAR_FROM:
                keep[i, :fine][own == item] = False
                keep[i, polys] = shown[item] >= 4
                seen[i, polys] = shown[item] / len(polys)
    # what a neighbouring place shows well should not come and go here
    calm = np.maximum(seen, np.maximum(np.roll(seen, 1, 0), np.roll(seen, -1, 0)))
    off, ids, cut_n = [0], [], 0
    for i in range(NUM_NODES):
        k = np.where(keep[i])[0]
        if len(k) > budget[i]:
            score = calm[i, k] + np.where(np.isin(layer[k], (ROAD, GROUND, PAINT)), 30, 0)
            cut_n += len(k) - budget[i]
            k = k[np.argsort(-score, kind="stable")[:budget[i]]]
        # nearest first: if the drawing list ever ran out, only the farthest scenery would be missing
        k = k[np.argsort(np.linalg.norm(centre[k] - pts[i] * [1, -1, 1], axis=1), kind="stable")]
        ids += k.tolist()
        off.append(len(ids))
    c = np.diff(off)
    print(f"  Visible from each of {NUM_NODES} places: mean {c.mean():.0f}, max {c.max()} of {len(F)} polygons"
          f" ({len(np.unique(ids))} ever seen, {cut_n} cut by the limit)")
    return off, ids


def drop_unseen(mesh, ids):
    """Removes polygons nobody can ever see."""
    used = np.unique(ids)
    new = {int(p): i for i, p in enumerate(used)}
    out = Mesh(mesh.scale)
    remap = {}
    for p in used:
        q = mesh.polys[int(p)]
        c = []
        for v in q[0]:
            if v not in remap:
                remap[v] = len(out.verts)
                out.verts.append(mesh.verts[v])
            c.append(remap[v])
        out.polys.append((c,) + q[1:])
    return out, [new[i] for i in ids]


# ----------------------------------------------------------------------------------------------------------------- cars
GLASS_REAR = [(-0.63, 1.205, -0.58), (0.63, 1.205, -0.58), (0.75, 0.785, -1.42), (-0.75, 0.785, -1.42)]
GLASS_FRONT = [(0.65, 1.205, 0.56), (-0.65, 1.205, 0.56), (-0.77, 0.785, 1.26), (0.77, 0.785, 1.26)]


def glass_picture(straps):
    """What shows in a car window: the sky and a few clouds, as in the arcade, and the straps of the rear window."""
    w, h = 64, 32
    y, x = np.mgrid[0:h, 0:w] / np.array([h - 1.0, w - 1.0])[:, None, None]
    img = np.array([72.0, 98.0, 128.0]) + np.array([64.0, 78.0, 84.0]) * (np.clip(1 - y * 1.15, 0, 1))[..., None]
    for cx, cy, r in ((0.12, 0.35, 0.20), (0.34, 0.62, 0.17), (0.55, 0.30, 0.16), (0.72, 0.55, 0.2), (0.92, 0.25, 0.15)):
        d = np.hypot((x - cx) * 1.0, (y - cy) * 0.62) / r
        img += (np.clip(1 - d, 0, 1) ** 1.3 * 78)[..., None] * np.array([1.0, 0.94, 0.86])
    img[y > 0.88] = [52, 60, 72]                                        # parcel shelf
    if straps:
        for c in (0.22, 0.41, 0.59, 0.78):
            img[np.abs(x - c) < 0.024] = [44, 50, 60]
            img[np.abs(x - c) < 0.012] = [226, 230, 236]
    img[(x < 0.02) | (x > 0.98)] = [20, 22, 28]
    return np.clip(img, 0, 255).astype(np.uint8)


def wheel_picture():
    """Tyre, and a rim with five spokes, as on the arcade cars."""
    y, x = np.mgrid[0:32, 0:32] - 15.5
    d, a = np.hypot(x, y), np.arctan2(y, x)
    img = np.zeros((32, 32, 3)) + [20, 20, 23]
    img[(d < 15.5) & (d > 13.2)] = [34, 34, 38]
    spoke = np.abs((a * 5 / (2 * math.pi)) % 1.0 - 0.5) < 0.24
    img[(d < 10) & spoke] = [112, 114, 122]
    img[(d < 10) & ~spoke] = [34, 35, 40]
    img[(d < 10.4) & (d > 8.6)] = [142, 144, 152]
    img[d < 3.2] = [156, 158, 166]
    img[d < 1.3] = [60, 60, 66]
    return img.astype(np.uint8), d < 15.8


def build_car(body, wheels, tx, sheets, player):
    """Prepares one car; corners stay in arcade metres until the textures are placed."""
    items = []
    # Measured on the arcade game's own car: full light from above and a little from the left, upright faces at less than half
    sun = np.array([-0.34, 0.92, 0.10]); sun /= np.linalg.norm(sun)

    def face(vs, nrm, uvs, hdr, wheel):
        if hdr == "wheel":
            if "wheel" not in tx.art:
                idx, cl = pv.quantize16(*wheel_picture())
                tx.art["wheel"] = dict(idx=idx, at=None, clut=cl, name="wheel", scale=1.0, use=1e9)
            q = [np.array([*map(float, v), *map(float, u)]) for v, u in zip(vs, uvs)]
            items.append((q, tx.art["wheel"], tx.art["wheel"]["clut"], (128, 128, 128), nrm, 1))
            return
        h0, cb = hdr[0], (hdr[3] >> 6) & 0x3FF
        textured, trn = bool(h0 & 0x4000) and not wheel, 1 if h0 & 0x2000 else 0
        hi = max(v[1] for v in vs)
        c = np.mean(vs, axis=0)
        if player and not wheel:
            if nrm[1] < -0.55 and hi < 0.45:
                return                                                  # floor pan
            if abs(c[0]) < 0.70 and 0.40 < c[1] < 1.17 and -1.38 < c[2] < 1.2 and not trn:
                inside = np.array([-c[0], 0.55 - c[1], -c[2]])
                if abs(c[0]) < 0.62 or np.dot(inside, nrm) > 0:
                    return                                              # cabin, hidden behind the window pictures
        elif not wheel and nrm[1] < -0.8 and hi < 0.35:
            return
        col = tx.pal[cb].copy()
        if player and not wheel:
            if col[1] > 200 and col[0] < 40: col = np.array([0.0, 158.0, 84.0])
        if wheel:
            col = np.array([30.0, 30.0, 34.0])
        nl = float(np.linalg.norm(nrm))
        out = -np.array(nrm) / max(nl, 1e-5)                                # the ROM's normals point inwards
        shd = 0.50 + 0.64 * max(0.0, float(out @ sun)) if nl > 1e-4 else 0.98
        if out[1] < -0.12: shd = 0.50 + 0.40 * max(-0.5, float(out[1]))      # under the bumpers and sills
        if wheel: shd = 1.0
        art = clut = None
        div = 1
        q = [np.array([*map(float, v), 0.0, 0.0]) for v in vs]
        if textured:
            tile = m2.hdr_tile(hdr)
            tw, th = 32 << (h0 & 7), 32 << ((h0 >> 3) & 7)
            div = 2 if tile in HALVE else 1
            art = tx.raw(sheets, "c", tile, tw, th, trn, (h0 >> 8) & 1, (h0 >> 9) & 1, div)
            save = tx.pal[cb].copy()
            tx.pal[cb] = col
            clut = tx.colours(tile, cb, trn, hdr[1] & 0xFF, True)
            tx.pal[cb] = save
            for p, u in zip(q, uvs):
                p[3], p[4] = u[0] / div, u[1] / div
            lum = max(36, min(160, int(round(128 * shd))))
            col = (lum, lum, lum)
        else:
            col = np.clip(col * shd, 0, 255)
        if art: art["use"] += poly_area(q) * (400.0 if player else 60.0)
        items.append((q, art, clut, col, nrm if nl > 1e-4 else None, trn))

    for vs, nrm, uvs, hdr, attr in body:
        face(vs, nrm, uvs, hdr, False)
    for vs, nrm, uvs, hdr, attr in wheels:
        face(vs, nrm, uvs, hdr, True)
    for k, (vs, nz) in enumerate(((GLASS_REAR, -0.7), (GLASS_FRONT, 0.7))):
        key = ("glass", player and k == 0)
        if key not in tx.art:
            idx, cl = pv.quantize16(glass_picture(key[1]))
            tx.art[key] = dict(idx=idx, at=None, clut=cl, name=key, scale=1.0, use=1e9)
        q = [np.array([*v, u, w], float) for v, (u, w) in zip(vs, ((0, 0), (64, 0), (64, 32), (0, 32)))]
        nu, nv = (6, 3) if key[1] else (2, 1)       # the PS1 bends pictures inside large polygons, so ours is cut up
        at = lambda i, j: (q[0] * (nu - i) + q[1] * i) / nu * (nv - j) / nv + (q[3] * (nu - i) + q[2] * i) / nu * j / nv
        for i in range(nu):
            for j in range(nv):
                items.append(([at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1)], tx.art[key], tx.art[key]["clut"],
                              (128, 128, 128), (0.0, -0.7, -nz), F_GLASS))      # the ROM's normals point inwards
    return items


def finish_car(items, tx):
    mesh = Mesh(CAR_SCALE)
    for q, art, clut, col, nrm, kind in items:
        flags = 0
        q = rescaled(q, art)
        if art: clut = art.get("clut", clut)
        if nrm is not None:
            a = np.array(q)[:, :3]
            if np.dot(np.cross(a[1] - a[0], a[2] - a[0]), nrm) < 0:
                q = q[::-1]                                             # same winding for all: lets the GTE drop faces turned away
            flags = F_CULL
        if kind == F_GLASS: flags |= F_GLASS
        elif kind: flags |= F_CUT
        if art is None:
            mesh.add(np.array(q), np.zeros((4, 2), int), 0, 0, 0, col, 0, flags)
            continue
        at = art["at"]
        for x, win in fit_texture(list(q), at["w"], at["h"]):
            uv, tw = place_uv(x, at, win)
            mesh.add(x, uv, at["tpage"], tx.vram.clut(clut), tw, col, 0, flags | F_TEX)
    return mesh


def cone_mesh():
    """Traffic cone, 0.75 m tall."""
    mesh = Mesh(CAR_SCALE)
    z = np.zeros((4, 2), int)
    rings = [(0.0, 0.24), (0.22, 0.17), (0.42, 0.11), (0.75, 0.03)]
    cols = [(238, 84, 20), (236, 236, 232), (244, 92, 24)]
    b = 0.32
    mesh.add(np.array([(-b, 0.03, -b), (-b, 0.03, b), (b, 0.03, b), (b, 0.03, -b)], float), z, 0, 0, 0, (44, 44, 48), 0, 0)
    for (y0, r0), (y1, r1), c in zip(rings, rings[1:], cols):
        for k in range(4):
            a0, a1 = math.pi / 4 + k * math.pi / 2, math.pi / 4 + (k + 1) * math.pi / 2
            s = (0.72, 0.86, 1.0, 0.86)[k]
            q = np.array([(math.cos(a0) * r0, y0, math.sin(a0) * r0), (math.cos(a0) * r1, y1, math.sin(a0) * r1),
                          (math.cos(a1) * r1, y1, math.sin(a1) * r1), (math.cos(a1) * r0, y0, math.sin(a1) * r0)])
            mid = (a0 + a1) / 2
            if np.cross(q[1] - q[0], q[2] - q[0]) @ np.array([math.cos(mid), 0.3, math.sin(mid)]) > 0:
                q = q[::-1]
            mesh.add(q, z, 0, 0, 0, [x * s for x in c], 0, F_CULL)
    return mesh


FAR_W, FAR_H, FAR_VIEWS, FAR_PX = 32, 16, 7, 5.8        # small pictures of distant cars: 7 angles, 0 to 90 degrees


def far_car(mesh, flat_vram, angle):
    V, F, n, uv, tex, col = mesh.arrays()
    V = V / CAR_SCALE
    c, s = math.cos(angle), math.sin(angle)
    d, ss = 60.0, 4
    cam = np.stack([V[:, 0] * c + V[:, 2] * s, V[:, 1] + 2.2, -V[:, 0] * s + V[:, 2] * c + d], 1)
    # seen from slightly above; the ground under the car lands on the last row
    W, H = FAR_W * ss, FAR_H * ss
    f = FAR_PX * ss * d
    img, msk = pv.draw(cam, F, n, uv, tex, col, flat_vram, W, H, f, W / 2, H - 2.2 * FAR_PX * ss - 2, near=1.0)
    # its shadow, or it would float: the ground under the car, in near black
    G = np.array([(-0.86, 0, -2.3), (0.86, 0, -2.3), (0.86, 0, 2.3), (-0.86, 0, 2.3)], float)
    gx, gz = W / 2 + f * (G[:, 0] * c + G[:, 2] * s) / (d - G[:, 0] * s + G[:, 2] * c), d - G[:, 0] * s + G[:, 2] * c
    gy = H - 2.2 * FAR_PX * ss - 2 + f * 2.2 / gz
    yy, xx = np.mgrid[0:H, 0:W] + 0.5
    side = np.array([(gx[(k + 1) % 4] - gx[k]) * (yy - gy[k]) - (gy[(k + 1) % 4] - gy[k]) * (xx - gx[k]) for k in range(4)])
    under = ((side >= 0).all(0) | (side <= 0).all(0)) & ~(msk > 0)
    img, msk = np.where(under[..., None], 26, img), (msk > 0) | under
    m = msk.reshape(FAR_H, ss, FAR_W, ss).mean((1, 3))
    rgb = (img * msk[..., None]).reshape(FAR_H, ss, FAR_W, ss, 3).mean((1, 3)) / np.maximum(m, 1e-3)[..., None]
    return np.clip(rgb * 1.08, 0, 255).astype(np.uint8), m > 0.4
