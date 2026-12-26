"""Dashboard, lettering, sky and effect pictures drawn for the PS1 version."""
import math

import numpy as np
from PIL import Image, ImageDraw, ImageFont

import psx_vram as pv

# 5x7 dashboard lettering
FONT = {
    '0': "0E11131519110E", '1': "040C040404040E", '2': "0E11010608101F", '3': "1E01010E01011E", '4': "02060A121F0202",
    '5': "1F101E0101110E", '6': "0E101E1111110E", '7': "1F010204080808", '8': "0E11110E11110E", '9': "0E11110F01021C",
    'A': "0E11111F111111", 'B': "1E11111E11111E", 'C': "0E11101010110E", 'D': "1C12111111121C", 'E': "1F10101E10101F",
    'F': "1F10101E101010", 'G': "0E11101711110F", 'H': "1111111F111111", 'I': "0E04040404040E", 'J': "0702020212120C",
    'K': "11121418141211", 'L': "1010101010101F", 'M': "111B1515111111", 'N': "11191513111111", 'O': "0E11111111110E",
    'P': "1E11111E101010", 'Q': "0E11111115120D", 'R': "1E11111E141211", 'S': "0F10100E01011E", 'T': "1F040404040404",
    'U': "1111111111110E", 'V': "11111111110A04", 'W': "11111115151B11", 'X': "11110A040A1111", 'Y': "11110A04040404",
    'Z': "1F01020408101F", '/': "01020204080810", ':': "00040400040400", '.': "00000000000606", '!': "04040404040004",
    '-': "0000001F000000", "'": "04040800000000", '"': "0A0A0000000000", '+': "0004041F040400", '<': "02040810080402",
    '>': "08040201020408", '=': "00001F001F0000", '%': "18190204081303", '&': "0C12140815120D", ',': "00000000060408",
    '?': "0E110102040004", '(': "02040808080402", ')': "08040202020408", '*': "00150E1F0E1500", '#': "0A0A1F0A1F0A0A",
}


def grad(*stops, n=7):
    """Seven colours from top to bottom of the lettering."""
    s = np.array(stops, float)
    x = np.linspace(0, len(s) - 1, n)
    return [tuple(s[int(i)] * (1 - (i - int(i))) + s[min(int(i) + 1, len(s) - 1)] * (i - int(i))) for i in x]


INK = (8, 8, 12)


def text_clut(*stops):
    g = grad(*stops)
    return [0, pv.rgb555(*INK)] + [pv.rgb555(*c) for c in g] + [pv.rgb555(*g[-1])] * 7


CLUTS = {
    "white": text_clut((255, 255, 255), (255, 255, 255), (190, 200, 214)),
    "gold": text_clut((255, 250, 170), (255, 206, 40), (238, 128, 12)),
    "green": text_clut((168, 255, 140), (60, 224, 70), (12, 140, 34)),
    "red": text_clut((255, 150, 120), (255, 52, 36), (150, 12, 16)),
    "cyan": text_clut((210, 246, 255), (96, 204, 255), (32, 110, 226)),
}


def outlined(core, px=1):
    ol = core.copy()
    for dy in range(-px, px + 1):
        for dx in range(-px, px + 1):
            ol |= np.roll(core, (dy, dx), (0, 1))
    return ol


def paint(core, px=1, rows=None):
    """Outline 1, fill 2..8 from top to bottom."""
    h = core.shape[0]
    y = np.arange(h)
    top, bot = rows or (px, h - px)
    g = 2 + np.clip((y - top) * 7 // max(1, bot - top), 0, 6)
    out = np.zeros(core.shape, np.uint8)
    out[outlined(core, px)] = 1
    out = np.where(core, g[:, None], out)
    return out.astype(np.uint8)


def lettering(text, w, h, slant=0.18, px=1, font="impact.ttf", squeeze=True):
    """Text stretched to fill w x h, as a mask."""
    f = ImageFont.truetype(font, 160)
    x0, y0, x1, y1 = f.getbbox(text)
    im = Image.new("L", (x1 - x0 + 200, y1 - y0 + 40), 0)
    ImageDraw.Draw(im).text((100 - x0, 20 - y0), text, fill=255, font=f)
    if slant:
        im = im.transform(im.size, Image.AFFINE, (1, slant, -slant * im.size[1] / 2, 0, 1, 0), Image.BICUBIC)
    im = im.crop(im.getbbox())
    iw, ih = w - 2 * px, h - 2 * px
    s = min(iw / im.size[0], ih / im.size[1])
    nw, nh = (iw, ih) if squeeze else (round(im.size[0] * s), round(im.size[1] * s))
    a = np.asarray(im.resize((max(1, nw), max(1, nh)), Image.LANCZOS)) > 118
    out = np.zeros((h, w), bool)
    oy, ox = (h - nh) // 2, (w - nw) // 2
    out[oy:oy + nh, ox:ox + nw] = a
    return out


def smaller(rgba, w, h):
    """Arcade lettering (496x384 screen) at the size it has on a 320x240 one: colours and mask."""
    a = rgba.astype(np.float32)
    a[..., :3] *= a[..., 3:] / 255
    ch = [np.asarray(Image.fromarray(a[..., k]).resize((w, h), Image.BOX)) for k in range(4)]
    cov = ch[3] / 255
    rgb = np.stack(ch[:3], -1) / np.maximum(cov, 1e-3)[..., None]
    return np.clip(rgb, 0, 255).astype(np.uint8), cov > 0.42


def own_display():
    """Display lettering of our own, in the cells and at the 496x384 scale of the arcade's."""
    def pic(text, w, h, stops, ink=(8, 8, 12), px=2, slant=0.0, box=None, back=None):
        """One picture: text inside box (x, y, w, h), coloured from top to bottom, with an outline or on a plain ground."""
        x, y, bw, bh = box or (px, px, w - 2 * px, h - 2 * px)
        core = np.zeros((h, w), bool)
        core[y:y + bh, x:x + bw] = lettering(text, bw, bh, slant)
        out = np.zeros((h, w, 4), np.uint8)
        if back:
            out[:] = (*back, 255)
        elif px:
            out[outlined(core, px)] = (*ink, 255)
        rows = np.array(grad(*stops, n=bh), np.uint8)
        fill = np.zeros((h, w, 3), np.uint8)
        fill[y:y + bh] = rows[:, None]
        out[core, :3], out[core, 3] = fill[core], 255
        return out

    gold, red = ((255, 246, 170), (246, 180, 40), (190, 110, 10)), ((255, 90, 70), (236, 20, 16), (170, 0, 0))
    green, pale = ((110, 255, 90), (20, 235, 40), (0, 190, 20)), ((214, 255, 170), (190, 245, 140))
    thin = {"1": 0.55, "/": 0.8, "'": 0.4}

    def digits(text, w, h, stops, **kw):
        cells = []
        for ch in text:
            px = kw.get("px", 2)
            bw = max(3, int((w - 2 * px) * thin.get(ch, 1.0)))
            cells.append(pic(ch, w, h, stops, box=((w - bw) // 2, px, bw, h - 2 * px), **kw))
        return np.stack(cells)

    A = dict(timer=digits("0123456789", 24, 32, gold), pos=digits("0123456789/", 24, 48, green),
             lap=digits("0123456789", 16, 32, ((20, 20, 24), (20, 20, 24)), back=(236, 238, 242)),
             mph=digits("0123456789", 16, 16, pale, px=1), mphlab=pic("mph", 24, 16, pale, px=1),
             go=np.zeros((112, 184, 4), np.uint8), banner=np.zeros((56, 512, 4), np.uint8))
    A["lap"] = np.concatenate([A["lap"], digits("/", 16, 32, ((255, 255, 255), (220, 226, 236)))])
    # the little clock: the 5x7 letters at their final size, 6x10 cells
    small = np.zeros((12, 10, 6, 4), np.uint8)
    for i, ch in enumerate("0123456789'\""):
        for r in range(7):
            b = int(FONT[ch][r * 2:r * 2 + 2], 16)
            for c in range(5):
                if b & (0x10 >> c): small[i, 1 + r, c] = (190, 255, 80, 255)
    A["time"] = small
    A["go"][13:109, 20:172] = pic("GO!", 152, 96, red, ink=(236, 206, 20), px=3)
    for n in "321":
        A["c" + n] = np.zeros((48, 144, 4), np.uint8)
        A["c" + n][:, 44:108] = pic(n, 64, 48, red, ink=(236, 206, 20), box=(14, 3, 24 if n == "1" else 36, 42))
    bar = A["banner"]
    bar[2:54, 4:508] = (16, 24, 110, 255)
    bar[6:50, 20:492] = pic("ROLLING START!!", 472, 44, ((150, 180, 255), (255, 214, 120), (255, 150, 60)), slant=0.2, back=(16, 24, 110))
    # rev counter: part of a circle, dots and coloured arc
    y, x = np.mgrid[0:42, 0:192]
    r, a = np.hypot(x - 96, (y - 162) * 1.0), np.degrees(np.arctan2(x - 96, 162 - y))
    arc = (np.abs(r - 147) < 2.2) & (np.abs(a) < 33.6)
    t = np.zeros((42, 192, 4), np.uint8)
    t[arc] = (150, 152, 158, 255)
    t[arc & (a > 8)] = (250, 170, 30, 255)
    t[arc & (a > 20)] = (240, 50, 20, 255)
    t[(np.abs(r - 141) < 1) & (np.abs(a) < 33.6)] = (60, 62, 70, 255)
    A["tach"] = t
    return A


def nearest(clut, rgb):
    """The palette entry closest to a colour."""
    c = np.array([((v & 31) * 8, (v >> 5 & 31) * 8, (v >> 10 & 31) * 8) for v in clut[1:]])
    return 1 + int(((c - rgb) ** 2).sum(1).argmin())


def build_hud():
    """256x256 sheet and its palettes. Positions are repeated in hud.c. All of it is drawn here."""
    s = np.zeros((256, 256), np.uint8)
    cl = dict(CLUTS)
    A = own_display()

    def place(name, cells):
        """Pictures that share one palette: (rgba, x, y, w, h)."""
        got = [smaller(c[0], c[3], c[4]) for c in cells]
        flat = np.concatenate([g[0].reshape(-1, 3) for g in got])[None], np.concatenate([g[1].ravel() for g in got])[None]
        idx, cl[name] = pv.quantize16(*flat)
        at = 0
        for _, x, y, w, h in cells:
            assert not s[y:y + h, x:x + w].any(), (name, x, y)
            s[y:y + h, x:x + w] = idx[0, at:at + w * h].reshape(h, w)
            at += w * h

    # 0: small letters, 8x10 cells, ASCII 32..95 in two rows
    for i in range(64):
        g = FONT.get(chr(32 + i))
        if not g:
            continue
        m = np.zeros((10, 8), bool)
        for r in range(7):
            b = int(g[r * 2:r * 2 + 2], 16)
            for c in range(5):
                m[r + 1, c + 1] = bool(b & (0x10 >> c))
        s[i // 32 * 10:i // 32 * 10 + 10, i % 32 * 8:i % 32 * 8 + 8] = paint(m, 1, (1, 8))
    place("pos", [(A["pos"][i], i * 16, 20, 16, 30) for i in range(11)])                    # 0-9 /
    for i in range(12):                                                     # 0-9 ' " : light green on a dark strip
        lit = (A["time"][i][..., 1] > 90).astype(np.float32) * 255
        lit = np.asarray(Image.fromarray(lit).resize((6, 10), Image.BOX)) > 88
        s[20:30, 176 + i * 6:182 + i * 6] = np.where(lit, 2, 1)
    cl["time"] = [0, pv.rgb555(6, 14, 6), pv.rgb555(176, 255, 72)] + [0x0421] * 13
    place("mph", [(A["mph"][i], 176 + i % 8 * 10, 30 + i // 8 * 10, 10, 10) for i in range(10)] + [(A["mphlab"], 196, 40, 16, 10)])
    place("timer", [(A["timer"][i], i * 16, 50, 16, 20) for i in range(10)])
    place("lap", [(A["lap"][i + 1 if i < 8 else 10], 160 + i * 10, 50, 10, 20) for i in range(9)])      # 1-8 /
    place("rolling", [(A["banner"], 0, 70, 240, 27)])
    s[97:161, 0:256] = title()
    # 161: middle-size letters, 14x18 cells
    for i, ch in enumerate("ABCDEFGHIJKLMNOPQRSTUVWXYZ!'.-:/0123"[:36]):
        x, y = i % 18 * 14, 161 + i // 18 * 18
        m = np.zeros((18, 14), bool)
        bw = {"I": 7, "!": 7, "'": 6, ".": 6, ":": 6, "-": 9}.get(ch, 13)
        if ch in ".-:'":
            f = {".": (13, 17), "-": (8, 11), ":": (6, 17), "'": (1, 8)}[ch]
            if ch == ":":
                m[6:9, 1:4] = m[12:15, 1:4] = True
            else:
                m[f[0]:f[1], 1:bw - 1] = True
        else:
            m[:, :bw] = lettering(ch, bw, 18, 0.12)
        s[y:y + 18, x:x + 14] = paint(m, 1)
    place("go", [(A["go"][13:109, 20:172], 0, 197, 98, 59)] + [(A[f"c{3 - k}"][:, 44:108], 98 + k * 41, 223, 41, 30) for k in range(3)])
    dial = A["tach"].copy()
    dial[26:, 40:130] = 0                                               # the speed is drawn by the game
    red = (dial[..., 0].astype(int) > dial[..., 1] + 60) & (np.arange(192)[None, :] < 80)
    dial[red, :3] = (140, 140, 140)
    for x, y, w in ((0, 26, 16), (90, 0, 12), (110, 4, 12), (128, 6, 12), (144, 11, 12), (160, 18, 13), (174, 26, 18)):
        dial[y:y + 12, x:x + w] = 0                                     # numbers: too small to shrink, see below
    place("tach", [(dial[:40], 98, 197, 124, 25)])
    white, gold = (nearest(cl["tach"], c) for c in ((255, 255, 255), (255, 190, 40)))
    tiny = {"0": (7, 5, 5, 5, 7), "1": (2, 6, 2, 2, 7), "5": (7, 4, 7, 1, 7), "6": (7, 4, 7, 5, 7), "7": (7, 1, 2, 2, 2),
            "8": (7, 5, 7, 5, 7), "9": (7, 5, 7, 1, 7)}
    for t, x, y, c in (("0", 2, 17, gold), ("5", 60, 1, gold), ("6", 73, 3, white), ("7", 84, 5, white), ("8", 95, 8, white),
                       ("9", 105, 12, white), ("1", 115, 17, gold), ("0", 119, 17, gold)):
        for r, bits in enumerate(tiny[t]):
            for k in range(3):
                if bits & (4 >> k): s[197 + y + r, 98 + x + k] = c
    # map markers "1" and "P" (11x11)
    for k, ch in enumerate("1P"):
        b = np.full((11, 11), 9 if k == 0 else 7, np.uint8)
        b[1:10, 1:10] = 2
        for r in range(7):
            v = int(FONT[ch][r * 2:r * 2 + 2], 16)
            for c in range(5):
                if v & (0x10 >> c): b[2 + r, 3 + c] = 7 if k == 0 else 11
        s[197:208, 224 + k * 12:224 + k * 12 + 11] = b

    cl["parts"] = [0] + [pv.rgb555(*c) for c in (
        INK, (255, 255, 255), (222, 230, 240), (255, 238, 96), (255, 176, 32), (255, 120, 24), (240, 32, 28), (170, 20, 24),
        (150, 40, 200), (90, 100, 120), (30, 70, 230), (255, 250, 190), (60, 66, 80), (200, 206, 216), (120, 128, 140))]
    cl["title"] = [0] + [pv.rgb555(*c) for c in (
        INK, (255, 252, 190), (255, 232, 96), (255, 200, 32), (255, 160, 16), (250, 112, 16), (232, 60, 20), (196, 20, 24),
        (255, 255, 255), (24, 26, 34), (18, 40, 140), (40, 96, 224), (196, 206, 224), (120, 20, 30), (90, 96, 110))]
    order = ("white", "gold", "green", "red", "cyan", "parts", "title", "pos", "time", "mph", "timer", "lap", "rolling", "go", "tach")
    return s, {k: cl[k] for k in order}         # same order as the HC_ names in game.h


TITLE = "SPEEDWAY"


def title():
    """The name of the game over a chequered flag stripe."""
    w, h, k = 256, 64, 4
    m = lettering(TITLE, 250, 50, 0.20, 2)
    core = np.zeros((h, w), bool)
    core[1:51, 3:253] = m
    out = np.zeros((h, w), np.uint8)
    # flag stripe
    y, x = np.mgrid[0:h, 0:w]
    wave = (np.sin(x / 256 * math.pi * 2.2) * 2).astype(int)
    band = (y >= 48 + wave) & (y < 62 + wave) & (x + y // 2 > 24) & (x - y // 2 < 230)
    chk = (((x + (y - wave) * 0.4) // 7).astype(int) + (y - wave - 48) // 7) & 1
    out[band] = np.where(chk, 9, 10)[band]
    out[outlined(band, 1) & ~band] = 1
    shadow = np.roll(outlined(core, 2), (2, 2), (0, 1))
    out[shadow] = 11
    out[outlined(core, 2)] = 1
    out[outlined(core, 1)] = 9
    g = 2 + np.clip((np.arange(h) - 3) * 7 // 46, 0, 6)
    out = np.where(core, g[:, None], out)
    return out.astype(np.uint8)


# ------------------------------------------------------------------------------------------------------------------ sky
def build_sky(path):
    """512x128 panorama, 8 bit: deep blue, cumulus banks, distant hills. Row 112 is the horizon."""
    W, H, HOR = 512, 128, 112
    im = Image.open(path).convert("RGB")
    w, h = im.size
    a = np.asarray(im.crop((0, int(h * 0.135), w, int(h * 0.925))).resize((544, HOR), Image.LANCZOS), np.float32)
    x = (np.arange(32) / 32.0)[None, :, None]
    out = a[:, :512].copy()
    out[:, :32] = a[:, :32] * x + a[:, 512:] * (1 - x)
    yy = np.linspace(0, 1, HOR)[:, None]
    white = np.clip((out.min(-1) - 120) / 110, 0, 1)[..., None]
    deep = np.stack(np.broadcast_arrays(8 + 66 * yy ** 1.8, 58 + 112 * yy ** 1.4, 214 + 34 * yy), -1)
    sky = (out * 0.35 + deep * 0.65) * (1 - white) + np.clip(out * 1.10 + 10, 0, 255) * white
    hills = np.clip((np.arange(HOR) - 78) / 8.0, 0, 1)[:, None, None]
    out = sky * (1 - hills) + np.clip(out * 0.95, 0, 255) * hills
    full = np.zeros((H, W, 3), np.float32)
    full[:HOR] = out
    full[HOR:] = np.array([84.0, 104.0, 80.0])       # between grass and asphalt: shows in hairline gaps
    img = Image.fromarray(np.clip(full, 0, 255).astype(np.uint8))
    q = img.quantize(250, method=Image.Quantize.MEDIANCUT, kmeans=3)
    p = np.array(q.getpalette()[:750], int).reshape(-1, 3)
    p5 = np.clip(np.round(p * 31 / 255), 0, 31).astype(int)
    pi = Image.new("P", (1, 1))
    pi.putpalette((p5 * 255 // 31).astype(np.uint8).tobytes().ljust(768, b"\0"))
    idx = np.asarray(img.quantize(palette=pi, dither=Image.Dither.FLOYDSTEINBERG), np.uint8)
    clut = np.array([pv.rgb555(*(c * 255 / 31)) for c in p5] + [0x0421] * (256 - len(p5)), np.uint16)
    return idx, clut


def build_peak():
    """The snow-capped mountain behind the back straight, 192x64."""
    W, H = 192, 64
    rng = np.random.default_rng(7)

    def ridge(n, rough, seed):
        r = np.random.default_rng(seed)
        v = np.zeros(n + 1)
        step, amp = n, 1.0
        while step > 1:
            half = step // 2
            for i in range(half, n, step):
                v[i] = (v[i - half] + v[min(n, i + half)]) / 2 + r.uniform(-amp, amp)
            step, amp = half, amp * rough
        return v
    x = np.arange(W)
    base = 58 * np.exp(-((x - 88) / 34.0) ** 2) + 36 * np.exp(-((x - 140) / 24.0) ** 2) + 27 * np.exp(-((x - 38) / 22.0) ** 2)
    top = base + ridge(256, 0.52, 3)[:W] * 5
    top = np.clip(top, 0, H - 2) * np.clip(np.minimum(x, W - 1 - x) / 14.0, 0, 1)
    # light from the left: a slope field from a few overlapping spurs
    spur = sum(np.abs(((x[None, :] + np.arange(H)[:, None] * k + o) / p) % 2 - 1) * a for k, o, p, a in
               ((0.55, 0, 17, 0.5), (-0.6, 9, 13, 0.4), (0.9, 3, 7, 0.25), (-1.1, 5, 5, 0.18)))
    img = np.zeros((H, W, 3))
    msk = np.zeros((H, W), bool)
    for cx in range(W):
        y0 = int(H - top[cx])
        msk[y0:, cx] = top[cx] > 1.5
        dep = np.arange(H) - y0
        lit = np.clip((spur[:, cx] - np.roll(spur, 2, 1)[:, cx]) * 5 + 0.55, 0, 1)[:, None]
        snow = (dep < 15 + 9 * (spur[:, cx] - 0.6) + (top[cx] - 34) * 0.42)[:, None]
        rock = np.array([70, 96, 148]) * (1 - lit) + np.array([128, 152, 190]) * lit
        ice = np.array([158, 184, 226]) * (1 - lit) + np.array([250, 252, 255]) * lit
        c = np.where(snow, ice, rock)
        haze = np.clip((np.arange(H) - 34) / 40.0, 0, 0.65)[:, None]
        img[:, cx] = c * (1 - haze) + np.array([122, 170, 214]) * haze
    return pv.quantize16(np.clip(img, 0, 255).astype(np.uint8), msk)


# -------------------------------------------------------------------------------------------------------------- effects
def grey_clut(peak, tint=(1.0, 1.0, 1.0)):
    """Brightness steps for see-through drawing (bit 15 switches blending on for a colour)."""
    return [0] + [pv.rgb555(*(np.array(tint) * peak * i / 15), opaque=False) | 0x8000 for i in range(1, 16)]


def build_smoke():
    y, x = np.mgrid[0:32, 0:32] - 15.5
    rng = np.random.default_rng(41)
    d = np.zeros((32, 32))
    for _ in range(12):
        a, r, s = rng.uniform(0, 6.28), rng.uniform(0, 7), rng.uniform(4.5, 8)
        d += np.exp(-((x - math.cos(a) * r) ** 2 + (y - math.sin(a) * r) ** 2) / (s * s)) * 0.42
    d *= np.clip((16 - np.hypot(x, y)) / 5, 0, 1)
    return np.clip(d / d.max() * 15 + 0.3, 0, 15).astype(np.uint8), grey_clut(112)


def build_spark():
    rng = np.random.default_rng(5)
    im = np.zeros((32, 32))
    for _ in range(26):
        a, r0, r1 = rng.uniform(0, 6.28), rng.uniform(1, 6), rng.uniform(7, 15.5)
        for t in np.linspace(0, 1, 24):
            r = r0 + (r1 - r0) * t
            px, py = int(15.5 + math.cos(a) * r), int(15.5 + math.sin(a) * r)
            im[py, px] = max(im[py, px], 15 - 9 * t)
    y, x = np.mgrid[0:32, 0:32] - 15.5
    im = np.maximum(im, 15 * np.exp(-(x * x + y * y) / 14))
    cl = [0] + [pv.rgb555(min(255, 40 + 22 * i), min(255, max(0, 20 * i - 40)), max(0, 26 * i - 190), opaque=False) | 0x8000 for i in range(1, 16)]
    return im.astype(np.uint8), cl


def build_shadow():
    """Soft car outline seen from above, subtracted from the road."""
    y, x = np.mgrid[0:64, 0:32]
    dx, dy = np.abs(x - 15.5) / 15.5, np.abs(y - 31.5) / 31.5
    d = np.minimum((1 - dx) * 15.5, (1 - dy) * 31.5)
    corner = np.hypot(np.maximum(dx * 15.5 - 9, 0), np.maximum(dy * 31.5 - 25, 0))
    d = np.minimum(d, 6.5 - corner)
    return np.clip(d * 3.4, 0, 15).astype(np.uint8), grey_clut(78, (1.0, 0.98, 0.92))
