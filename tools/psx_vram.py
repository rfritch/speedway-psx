"""PS1 video memory: packs 4-bit pictures and 16-colour palettes, plus a small software renderer for checks.

Model 2 textures are 4-bit brightness maps coloured by a palette entry. That is exactly what a PS1 palette (CLUT) can do,
so every texture is stored once at (nearly) full size and each colour variant costs only 32 bytes.
"""
import math

import numba as nb
import numpy as np
from PIL import Image


def rgb555(r, g, b, opaque=True):
    """PS1 colour. 0 means transparent, so opaque black becomes the darkest grey."""
    c = [max(0, min(31, int(round(float(x) * 31.0 / 255.0)))) for x in (r, g, b)]
    v = c[0] | (c[1] << 5) | (c[2] << 10)
    return 0x0421 if opaque and v == 0 else v


def tpage_id(x, y, abr=0, tp=0):
    return ((x & 0x3C0) >> 6) | ((y & 0x100) >> 4) | ((abr & 3) << 5) | ((tp & 3) << 7)


def clut_id(x, y):
    return (y << 6) | ((x >> 4) & 0x3F)


class Vram:
    """Pages of 256x256 4-bit pixels. Pictures sit at multiples of their own size, so a texture window can repeat them."""

    # The frame buffers fill x=0..319. The sky (8-bit) uses the upper halves of the first four pages of the lower row.
    FULL = [(x, 0) for x in range(320, 1024, 64)] + [(x, 256) for x in range(576, 1024, 64)]
    HALF = [(x, 256) for x in range(320, 576, 64)]

    def __init__(self):
        self.pages = []
        for x, y in self.HALF + self.FULL:
            used = np.zeros((32, 32), bool)
            if (x, y) in self.HALF:
                used[:16] = True
            self.pages.append(dict(x=x, y=y, used=used, pix=np.zeros((256, 256), np.uint8)))
        self.cluts, self.clut_at = [], {}

    def room(self):
        return sum(int((~p["used"]).sum()) for p in self.pages) * 64

    def add(self, idx):
        h, w = idx.shape
        cw, ch = max(1, (w + 7) // 8), max(1, (h + 7) // 8)
        aw, ah = 1 << (cw - 1).bit_length(), 1 << (ch - 1).bit_length()
        for p in self.pages:
            for cy in range(0, 33 - ah, ah):
                for cx in range(0, 33 - aw, aw):
                    if not p["used"][cy:cy + ch, cx:cx + cw].any():
                        p["used"][cy:cy + ch, cx:cx + cw] = True
                        p["pix"][cy * 8:cy * 8 + h, cx * 8:cx * 8 + w] = idx
                        return dict(tpage=tpage_id(p["x"], p["y"]), u0=cx * 8, v0=cy * 8, w=w, h=h, page=p)
        raise MemoryError(f"no room for a {w}x{h} picture ({self.room()} pixels free)")

    def reserve_page(self, x, y):
        p = next(q for q in self.pages if (q["x"], q["y"]) == (x, y))
        p["used"][:] = True
        return p

    def clut(self, colours):
        key = tuple(int(c) for c in colours)
        if key not in self.clut_at:
            n = len(self.cluts)
            assert n < 20 * 31, "too many palettes"
            self.clut_at[key] = clut_id((n % 20) * 16, 480 + n // 20)
            self.cluts.append(key)
        return self.clut_at[key]

    def uploads(self):
        out = []
        for p in self.pages:
            top = 128 if (p["x"], p["y"]) in self.HALF else 0
            nib = p["pix"][top:].reshape(256 - top, 64, 4).astype(np.uint16)
            words = nib[:, :, 0] | (nib[:, :, 1] << 4) | (nib[:, :, 2] << 8) | (nib[:, :, 3] << 12)
            out.append((p["x"], p["y"] + top, 64, 256 - top, words.astype("<u2").tobytes()))
        img = np.zeros((31, 320), np.uint16)
        for n, c in enumerate(self.cluts):
            img[n // 20, (n % 20) * 16:(n % 20) * 16 + 16] = c
        out.append((0, 480, 320, 31, img.astype("<u2").tobytes()))
        return out

    def flat(self):
        """(1024x512 halfwords) as the renderer below reads it."""
        v = np.zeros((512, 1024), np.uint16)
        for x, y, w, h, data in self.uploads():
            v[y:y + h, x:x + w] = np.frombuffer(data, "<u2").reshape(h, w)
        return v


def quantize16(rgb, mask=None):
    """Any picture to 4-bit indices plus palette; index 0 is transparent when there is a mask."""
    h, w = rgb.shape[:2]
    cut = mask is not None and not mask.all()
    n = 15 if cut else 16
    pts = rgb[mask] if cut else rgb.reshape(-1, 3)
    if len(pts) == 0:
        return np.zeros((h, w), np.uint8), [0] * 16
    side = int(math.ceil(math.sqrt(len(pts))))
    pad = np.zeros((side * side, 3), np.uint8)
    pad[:len(pts)] = pts
    pad[len(pts):] = pts[-1]
    q = Image.fromarray(pad.reshape(side, side, 3)).quantize(n, method=Image.Quantize.MEDIANCUT, kmeans=2)
    p = np.array(q.getpalette()[:n * 3], np.int32).reshape(-1, 3)
    d = ((rgb.reshape(-1, 1, 3).astype(np.int32) - p[None]) ** 2 * np.array([2, 4, 3])).sum(-1)
    idx = d.argmin(1).reshape(h, w).astype(np.uint8)
    cl = [rgb555(*c) for c in p] + [0x0421] * (n - len(p))
    if cut:
        idx = idx + 1
        idx[~mask] = 0
        cl = [0] + cl
    return idx.astype(np.uint8), cl


# ---------------------------------------------------------------------------------------------------------------------
# Software renderer
# ---------------------------------------------------------------------------------------------------------------------
@nb.njit(cache=True)
def _clip_near(P, n, zn, Q):
    """Clips the polygon P[0..n) (x, y, z, u, v) at z = zn into Q; returns the number of corners."""
    m = 0
    for i in range(n):
        j = i + 1 if i + 1 < n else 0
        a, b = P[i], P[j]
        if a[2] >= zn:
            Q[m] = a
            m += 1
        if (a[2] >= zn) != (b[2] >= zn):
            t = (zn - a[2]) / (b[2] - a[2])
            for k in range(5):
                Q[m, k] = a[k] + (b[k] - a[k]) * t
            m += 1
    return m


@nb.njit(cache=True)
def _raster(Q, m, W, H, f, cx, cy, zb, mode, tol, vram, tex, col, img):
    """mode 0: write depth. 1: count visible pixels. 2: draw with texture and depth test."""
    count = 0
    for k in range(1, m - 1):
        ids = (0, k, k + 1)
        x = np.empty(3); y = np.empty(3); iz = np.empty(3)
        for c in range(3):
            q = Q[ids[c]]
            iz[c] = 1.0 / q[2]
            x[c] = cx + q[0] * f * iz[c]
            y[c] = cy + q[1] * f * iz[c]
        area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0])
        if abs(area) < 1e-9:
            continue
        x0 = max(0, int(math.floor(min(x[0], x[1], x[2])))); x1 = min(W - 1, int(math.ceil(max(x[0], x[1], x[2]))))
        y0 = max(0, int(math.floor(min(y[0], y[1], y[2])))); y1 = min(H - 1, int(math.ceil(max(y[0], y[1], y[2]))))
        for py in range(y0, y1 + 1):
            sy = py + 0.5
            for px in range(x0, x1 + 1):
                sx = px + 0.5
                w0 = ((x[1] - sx) * (y[2] - sy) - (y[1] - sy) * (x[2] - sx)) / area
                w1 = ((x[2] - sx) * (y[0] - sy) - (y[2] - sy) * (x[0] - sx)) / area
                w2 = 1.0 - w0 - w1
                if w0 < 0 or w1 < 0 or w2 < 0:
                    continue
                z = 1.0 / (w0 * iz[0] + w1 * iz[1] + w2 * iz[2])
                if mode == 0:
                    if z < zb[py, px]:
                        zb[py, px] = z
                    continue
                if z > zb[py, px] * (1.0 + tol) + tol * 6.0:
                    continue
                if mode == 1:
                    count += 1
                    continue
                r, g, b = col[0], col[1], col[2]
                if tex[0]:
                    u = z * (w0 * Q[ids[0], 3] * iz[0] + w1 * Q[ids[1], 3] * iz[1] + w2 * Q[ids[2], 3] * iz[2])
                    v = z * (w0 * Q[ids[0], 4] * iz[0] + w1 * Q[ids[1], 4] * iz[1] + w2 * Q[ids[2], 4] * iz[2])
                    iu, iv = int(u) & 255, int(v) & 255
                    tw = tex[3]
                    if tw:
                        mx, my, ox, oy = (tw & 31) * 8, ((tw >> 5) & 31) * 8, ((tw >> 10) & 31) * 8, ((tw >> 15) & 31) * 8
                        iu = (iu & ~mx) | (ox & mx)
                        iv = (iv & ~my) | (oy & my)
                    bx, by = (tex[1] & 15) * 64, ((tex[1] >> 4) & 1) * 256
                    n = (vram[by + iv, bx + (iu >> 2)] >> ((iu & 3) * 4)) & 15
                    c = vram[(tex[2] >> 6) & 511, (tex[2] & 63) * 16 + n]
                    if c == 0:
                        continue
                    r = (c & 31) * 8 * r // 128; g = ((c >> 5) & 31) * 8 * g // 128; b = ((c >> 10) & 31) * 8 * b // 128
                img[py, px, 0] = min(255, r); img[py, px, 1] = min(255, g); img[py, px, 2] = min(255, b)
                if z < zb[py, px]:
                    zb[py, px] = z
                count += 1
    return count


@nb.njit(cache=True)
def _view(V, F, n, solid, far, W, H, f, cx, cy, seen):
    """One camera (vertices already in camera space): seen[p] = max(seen[p], visible pixels of polygon p)."""
    zb = np.full((H, W), 1e9)
    P = np.empty((4, 5)); Q = np.empty((6, 5))
    vr = np.zeros((1, 1), np.uint16); tx = np.zeros(4, np.int64); co = np.zeros(3, np.int64); im = np.zeros((1, 1, 3), np.uint8)
    sx, sy = W / (2 * f), max(cy, H - cy) / f
    for mode in (0, 1):
        for p in range(len(F)):
            if mode == 0 and not solid[p]:
                continue
            lo = 1e9; hi = -1e9
            l = r = t = b = True
            for i in range(n[p]):
                q = V[F[p, i]]
                P[i, 0] = q[0]; P[i, 1] = q[1]; P[i, 2] = q[2]
                lo = min(lo, q[2]); hi = max(hi, q[2])
                s = max(q[2], 0.5)
                l = l and q[0] < -sx * s; r = r and q[0] > sx * s
                t = t and q[1] < -sy * s; b = b and q[1] > sy * s
            if hi < 0.6 or lo > far or l or r or t or b:
                continue
            m = _clip_near(P, n[p], 0.6, Q)
            if m < 3:
                continue
            c = _raster(Q, m, W, H, f, cx, cy, zb, mode, 0.012, vr, tx, co, im)
            if mode == 1 and c > seen[p]:
                seen[p] = c


@nb.njit(parallel=True, cache=True)
def visible_polys(V, F, n, solid, cams, far, W, H, f, cx, cy):
    """cams: (places, views, 12) = position and right/down/forward axes. Returns the most pixels seen, per place and polygon."""
    out = np.zeros((len(cams), len(F)), np.int32)
    for a in nb.prange(len(cams)):
        C = np.empty((len(V), 3))
        for k in range(cams.shape[1]):
            c = cams[a, k]
            for i in range(len(V)):
                dx, dy, dz = V[i, 0] - c[0], V[i, 1] - c[1], V[i, 2] - c[2]
                for j in range(3):
                    C[i, j] = dx * c[3 + j * 3] + dy * c[4 + j * 3] + dz * c[5 + j * 3]
            _view(C, F, n, solid, far, W, H, f, cx, cy, out[a])
    return out


@nb.njit(cache=True)
def _draw(V, F, n, uv, tex, col, order, vram, W, H, f, cx, cy, img, zb, near):
    P = np.empty((4, 5)); Q = np.empty((6, 5))
    for p in order:
        for i in range(n[p]):
            q = V[F[p, i]]
            P[i, 0] = q[0]; P[i, 1] = q[1]; P[i, 2] = q[2]; P[i, 3] = uv[p, i, 0]; P[i, 4] = uv[p, i, 1]
        m = _clip_near(P, n[p], near, Q)
        if m >= 3:
            _raster(Q, m, W, H, f, cx, cy, zb, 2, 0.004, vram, tex[p], col[p], img)


def draw(V, F, n, uv, tex, col, vram, W, H, f, cx, cy, back=(0, 0, 0), near=0.3):
    """Picture of polygons given in camera space, with the real packed textures. tex rows: textured, tpage, clut, window."""
    img = np.zeros((H, W, 3), np.uint8)
    img[:] = back
    zb = np.full((H, W), 1e9)
    order = np.arange(len(F))
    _draw(np.asarray(V, float), np.asarray(F, np.int64), np.asarray(n, np.int64), np.asarray(uv, float),
          np.asarray(tex, np.int64), np.asarray(col, np.int64), order, vram, W, H, float(f), float(cx), float(cy), img, zb, near)
    return img, zb < 1e8
