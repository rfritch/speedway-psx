#include "game.h"
#include <inline_c.h>
#include <stdlib.h>
#include <string.h>

/* The scene, drawn with the GTE.
 *
 * Camera space is 1/64 m: the GTE's 16 bits then reach 512 m sideways and the division works down to 1.75 m.
 * The course is painted in strict groups (grass, road, paint, everything that stands up) and by distance within a group,
 * so the road can never flicker through the lane lines or the cars through the road.
 * The PS1 draws textures without perspective. Polygons near the camera where that would show are cut into quarters until
 * the error is a pixel or two, and cut off at the near limit instead of vanishing. */

#ifndef CLEAR_RGB
#define CLEAR_RGB   142, 144, 147
#endif
#define PACKET_BYTES 163840
#define GTE_H       220         /* at rest; the view widens with speed */
#define GTE_H_FAST  198         /* the sides of the view in the tests below are worked out for this one */
#define CX          (SCREEN_W / 2)
#define CY          98
#define NEAR_Z      112         /* nearer than H/2 the GTE cannot divide */
#define CAREFUL_Z   (30 * 64)   /* closer than this the texture error is checked */
#define CAR_3D_DIST 48          /* metres; beyond, an opponent is a small picture */

/* Drawing order, front to back */
#define OT_HUD      0
#define OT_OBJ      HUD_LAYERS
#define OBJ_SLOTS   800         /* 1/4 m each up to 128 m, then 2 m */
#define OBJ_BIAS    30          /* scenery sorts 7.5 m farther away, so it stays behind the cars next to it */
#define OT_MARKS    (OT_OBJ + OBJ_SLOTS)        /* shadows and rubber on the road */
#define OT_PAINT    (OT_MARKS + 2)
#define FLAT_SLOTS  160         /* 4 m each */
#define OT_ROAD     (OT_PAINT + FLAT_SLOTS)
#define OT_GRASS    (OT_ROAD + FLAT_SLOTS)
#define OT_PEAK     (OT_GRASS + FLAT_SLOTS)
#define OT_SKY      (OT_PEAK + 1)
#define OT_LEN      (OT_SKY + 2)

static DISPENV  s_disp[2];
static DRAWENV  s_draw[2];
static uint32_t s_ots[2][OT_LEN];
static uint8_t  s_pkt[2][PACKET_BYTES];
static uint8_t *s_pkt_ptr, *s_pkt_end;
static uint32_t *s_ot;
static int      s_db = 0;

#define MFC2(reg)      ({ uint32_t _v; __asm__ volatile("mfc2 %0, $" #reg "; nop" : "=r"(_v)); _v; })
#define CTC2(reg, val) __asm__ volatile("ctc2 %0, $" #reg "; nop; nop" : : "r"(val))
#define MTC2(reg, val) __asm__ volatile("mtc2 %0, $" #reg : : "r"(val))
/* The GTE macros do not tell the compiler that they read memory: finish all stores first */
#define STORED()       __asm__ volatile("" : : : "memory")
#define LINK(ot, p, len) do { *(uint32_t *)(p) = ((uint32_t)(len) << 24) | *(ot); *(ot) = (uint32_t)(p) & 0xFFFFFF; } while (0)

#define SET_CLEAR(d, ...) setRGB0(d, __VA_ARGS__)

typedef struct {                /* axes as rows, 16384 = 1.0; position 1/4096 m */
    int32_t m[3][3];
    int32_t x, y, z;
    int32_t node;
    int32_t yaw;                /* 65536 = one turn */
} Camera;
static Camera s_cam;
static int32_t s_cam_lat;       /* follows the car across the road */
static int     s_cam_was = -1;
static int32_t s_h = GTE_H;         /* distance of the screen, now */
static int32_t s_swing, s_swing_v;  /* the camera swings round the car on a spring: 65536 = one turn, << 8 */

/* ------------------------------------------------------------------------------------------------ setup */
void render_init(void) {
    ResetGraph(0);
    InitGeom();
    gte_SetGeomOffset(CX, CY);
    gte_SetGeomScreen(GTE_H);
    CTC2(29, 85);               /* average depth of 3 or 4 corners, in 1/4 m */
    CTC2(30, 64);

    SetDefDispEnv(&s_disp[0], 0, 0, SCREEN_W, SCREEN_H);
    SetDefDispEnv(&s_disp[1], 0, SCREEN_H, SCREEN_W, SCREEN_H);
    SetDefDrawEnv(&s_draw[0], 0, SCREEN_H, SCREEN_W, SCREEN_H);
    SetDefDrawEnv(&s_draw[1], 0, 0, SCREEN_W, SCREEN_H);
    for (int i = 0; i < 2; i++) {
        s_draw[i].isbg = 1;     /* asphalt grey: a hairline gap in the road cannot be seen */
        setRGB0(&s_draw[i], 0, 0, 0);
        s_draw[i].dtd = 1;
    }
    PutDispEnv(&s_disp[0]);
    PutDrawEnv(&s_draw[0]);
    s_db = 0;
    render_begin_frame();
}

/* TEX.BIN: "DTEX", number of blocks, then x, y, w, h (16 bit), bytes, data */
int render_load_vram_from_cd(void) {
    uint8_t *buf = NULL;
    uint32_t size = 0, off = 8;
    if (!cd_read_file_alloc("\\TEX.BIN;1", &buf, &size)) return 0;
    if (memcmp(buf, "DTEX", 4) != 0) { free(buf); return 0; }
    uint32_t count = *(uint32_t *)(buf + 4);
    for (uint32_t i = 0; i < count && off + 12 <= size; i++) {
        const uint16_t *h = (const uint16_t *)(buf + off);
        uint32_t bytes = *(uint32_t *)(buf + off + 8);
        off += 12;
        if (off + bytes > size) break;
        RECT r;
        setRECT(&r, h[0], h[1], h[2], h[3]);
        LoadImage(&r, (const uint32_t *)(buf + off));
        DrawSync(0);
        off += bytes;
    }
    static uint16_t cluts[10];          /* palettes of the lettering, for the loading screen */
    if (off + sizeof(cluts) <= size) memcpy(cluts, buf + off, sizeof(cluts));
    g_course.hud_cluts = cluts;
    free(buf);
    return 1;
}

/* Rearranges each polygon into the words of a drawing packet */
static void prepare_polys(const Poly *list, uint32_t n) {
    uint8_t *b = (uint8_t *)list;
    for (uint32_t i = 0; i < n; i++, b += sizeof(Poly)) {
        Poly q;
        const uint16_t *v = (const uint16_t *)b;
        const uint8_t *u = b + 12, *w = b + 16, *c = b + 20;
        uint32_t win = *(uint32_t *)(b + 24);
        int tri = (v[2] == v[3]);
#ifdef NO_TEX
        win &= ~(1u << 24);
#endif
        memcpy(q.v, v, 8);
        q.uv0  = u[0] | (w[0] << 8) | ((uint32_t)v[5] << 16);
        q.uv1  = u[1] | (w[1] << 8) | ((uint32_t)v[4] << 16);
        q.uv23 = u[2] | (w[2] << 8) | ((uint32_t)u[3] << 16) | ((uint32_t)w[3] << 24);
        uint32_t code = tri ? 0x20 : 0x28;
        if (win & (1u << 24)) {
            code |= 4;
            if (c[0] == 128 && c[1] == 128 && c[2] == 128) code |= 1;       /* unshaded: draws faster */
        }
        q.rgbc = c[0] | (c[1] << 8) | (c[2] << 16) | (code << 24);
        q.win  = (win & 0xFFFFF) | ((uint32_t)c[3] << 24) | ((win >> 24) << 28);
        memcpy(b, &q, sizeof(q));
    }
}

void render_prepare_course(void) {
    uint32_t n = 0;
    prepare_polys(g_course.wpolys, g_course.hdr->num_wpolys);
    for (uint32_t i = 0; i < g_course.hdr->num_cars; i++) n += g_course.car_descs[i].num_polys;
    prepare_polys(g_course.car_polys, n);
    for (int i = 0; i < 2; i++) SET_CLEAR(&s_draw[i], CLEAR_RGB);
}

/* ------------------------------------------------------------------------------------------------ frame */
uint32_t *render_hud_ot(int layer) { return s_ot + OT_HUD + layer; }

uint8_t *render_alloc(int bytes) {
    if (s_pkt_ptr + bytes > s_pkt_end) return NULL;
    uint8_t *p = s_pkt_ptr;
    s_pkt_ptr += bytes;
    return p;
}

void render_begin_frame(void) {
    s_ot = s_ots[s_db];
    ClearOTagR(s_ot, OT_LEN);
    s_pkt_ptr = s_pkt[s_db];
    s_pkt_end = s_pkt[s_db] + PACKET_BYTES;
}

#ifdef PROFILE
void prof_gpu_start(void);
#endif
void render_end_frame(void) {
    static int shown = 0;
    static int last = 0;
    DrawSync(0);
    do VSync(0); while (VSync(-1) - last < 2);      /* an even 30 pictures a second, never 60 one moment and 30 the next */
    last = VSync(-1);
    PutDispEnv(&s_disp[s_db]);
    PutDrawEnv(&s_draw[s_db]);
#ifdef PROFILE
    prof_gpu_start();
#endif
    DrawOTag(s_ot + OT_LEN - 1);
    s_db ^= 1;
    if (!shown) { shown = 1; SetDispMask(1); }
}

/* ----------------------------------------------------------------------------------------------- camera */
static uint32_t isqrt(uint32_t n) {
    uint32_t r = 0, b = 1u << 30;
    while (b > n) b >>= 2;
    for (; b; b >>= 2) {
        if (n >= r + b) { n -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
    }
    return r;
}

static void set_camera(void) {
    const PlayerCar *p = &g_game.p;
    int view = g_game.cam_view;
    if (p->crash_t > 0 && view < CAM_CHASE) view = CAM_CHASE;       /* a crash is always shown from outside */
    /* distance behind the car in 1/65536 node (12.1 m), height in 1/4096 m, downward pitch in 1/16384 */
    static const struct { int32_t back, up, pitch; } rig[CAM_COUNT] = {
        { 0, 5700, 420 }, { 9000, 6900, 700 }, { 33000, 9750, 623 }, { 47000, 13600, 1000 },
    };
    Spot c;
    int chase = (view >= CAM_CHASE);
    int32_t want = chase ? (p->lat * 7) >> 3 : p->lat;
    static int32_t s_tick = 0;
    int32_t dt = g_game.tick - s_tick;
    s_tick = g_game.tick;
    int32_t h = GTE_H - clampi(((p->v - FP(36)) * (GTE_H - GTE_H_FAST)) / FP(38), 0, GTE_H - GTE_H_FAST);
    if (view != s_cam_was || dt > 8 || dt < 0) { s_cam_lat = want; s_cam_was = view; s_swing = s_swing_v = 0; s_h = h; }
    /* The camera comes round after the car, late and a little too far, like something on a rope: that is what shows the
       tail stepping out. */
    int32_t round = chase ? clampi((p->yaw * 3) >> 4, -900, 900) * 256 : 0;
    for (; dt > 0; dt--) {
        s_cam_lat += ((want - s_cam_lat) * (chase ? 9 : 13)) >> 6;
        s_swing_v += ((round - s_swing) >> 7) - ((s_swing_v * 3) >> 5);
        s_swing = clampi(s_swing + s_swing_v, -1200 * 256, 1200 * 256);
    }
    s_h += clampi(h - s_h, -1, 1);
    gte_SetGeomScreen(s_h);
    int32_t back = chase ? (rig[view].back * s_h) / GTE_H : rig[view].back;     /* closer as it widens: the car stays as big */
    int32_t s = (p->s - back) & (TRACK_LEN_FP - 1);
    int32_t turn = s_swing >> 8, cw = fx_cos(turn >> 4), sw = fx_sin(turn >> 4);
    int32_t aside = chase ? (((back * 97) >> 7) * sw) >> 12 : 0;    /* round the car: 1/65536 node = 0.757 / 4096 m */
    track_spot(s, s_cam_lat - aside, &c);
    if (turn && chase) {
        int32_t *t = &c.tx, *r = &c.rx;
        for (int i = 0; i < 3; i++) {
            int32_t a = t[i], b = r[i];
            t[i] = (a * cw + b * sw) >> 12; r[i] = (b * cw - a * sw) >> 12;
        }
        c.yaw += turn;
    }

    /* level the horizon most of the way: 5/16 of the banking is left */
    int32_t hl = (int32_t)isqrt((uint32_t)(c.tx * c.tx + c.tz * c.tz));
    if (hl < 64) hl = 64;
    int32_t lrx = (c.tz << 14) / hl, lrz = (-c.tx << 14) / hl;
    int32_t rx = (lrx * 11 + c.rx * 5) >> 4, ry = (c.ry * 5) >> 4, rz = (lrz * 11 + c.rz * 5) >> 4;
    int32_t k = (rx * c.tx + ry * c.ty + rz * c.tz) >> 14;          /* square to the view direction */
    rx -= (k * c.tx) >> 14; ry -= (k * c.ty) >> 14; rz -= (k * c.tz) >> 14;
    int32_t rl = (int32_t)isqrt((uint32_t)(rx * rx + ry * ry + rz * rz));
    if (rl < 64) rl = 64;
    rx = (rx << 14) / rl; ry = (ry << 14) / rl; rz = (rz << 14) / rl;
    int32_t fl = (int32_t)isqrt((uint32_t)(c.tx * c.tx + c.ty * c.ty + c.tz * c.tz));
    int32_t fx = (c.tx << 14) / fl, fy = (c.ty << 14) / fl, fz = (c.tz << 14) / fl;
    /* down = forward x right in this y-down space */
    int32_t dx = (fy * rz - fz * ry) >> 14, dy = (fz * rx - fx * rz) >> 14, dz = (fx * ry - fy * rx) >> 14;
    int32_t sp = rig[view].pitch, cp = 16384 - ((sp * sp) >> 15);

    s_cam.m[0][0] = rx; s_cam.m[0][1] = ry; s_cam.m[0][2] = rz;
    s_cam.m[1][0] = (dx * cp - fx * sp) >> 14;
    s_cam.m[1][1] = (dy * cp - fy * sp) >> 14;
    s_cam.m[1][2] = (dz * cp - fz * sp) >> 14;
    s_cam.m[2][0] = (fx * cp + dx * sp) >> 14;
    s_cam.m[2][1] = (fy * cp + dy * sp) >> 14;
    s_cam.m[2][2] = (fz * cp + dz * sp) >> 14;

    int32_t up = rig[view].up;
    if (p->jolt > 0) up += ((g_game.tick & 2) ? 1 : -1) * p->jolt * (chase ? 34 : 20);
    if (view < CAM_CHASE && p->v > FP(20)) up += ((g_game.tick & 2) ? 60 : 0) * (p->on_grass ? 2 : (p->scraping ? 1 : 0));
    s_cam.x = c.px + ((c.ux * up) >> 14);
    s_cam.y = c.py + ((c.uy * up) >> 14);
    s_cam.z = c.pz + ((c.uz * up) >> 14);
    s_cam.node = (s >> 16) & (NUM_NODES - 1);
    s_cam.yaw = c.yaw & 65535;
}

/* Point in 1/4096 m to camera space, 1 << shift units per... : shift 20 gives 1/64 m, 19 gives 1/128 m */
static void to_camera(int32_t x, int32_t y, int32_t z, int shift, int32_t *o) {
    x -= s_cam.x; y -= s_cam.y; z -= s_cam.z;
    for (int i = 0; i < 3; i++) {
        int64_t t = (int64_t)x * s_cam.m[i][0] + (int64_t)y * s_cam.m[i][1] + (int64_t)z * s_cam.m[i][2];
        o[i] = (int32_t)(t >> 12) >> (shift - 12);
    }
}

static void load_world_matrix(void) {
    MATRIX m;
    int32_t t[3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) m.m[i][j] = (int16_t)s_cam.m[i][j];
    to_camera(0, 0, 0, 20, t);
    m.t[0] = t[0]; m.t[1] = t[1]; m.t[2] = t[2];
    STORED();
    gte_SetRotMatrix(&m);
    gte_SetTransMatrix(&m);
}

/* ------------------------------------------------------------------------------------------------ world */
static inline uint32_t *poly_slot(uint32_t win, int32_t otz) {
    int32_t slot = otz >> 4;
    if (slot >= FLAT_SLOTS) slot = FLAT_SLOTS - 1;
    switch (POLY_LAYER(win)) {
    case LAYER_GROUND: return s_ot + OT_GRASS + slot;
    case LAYER_ROAD:   return s_ot + OT_ROAD + slot;
    case LAYER_PAINT:  return s_ot + OT_PAINT + slot;
    }
    otz += OBJ_BIAS;
    if (win & PF_CUT) otz -= 6;                 /* lettering in front of its board */
    if (otz >= 512) { otz = 512 + ((otz - 512) >> 3); if (otz >= OBJ_SLOTS) otz = OBJ_SLOTS - 1; }
    return s_ot + OT_OBJ + otz;
}

/* All corners inside the area the GPU accepts (edges up to 1023 x 511)? Works on both halves of the word at once. */
#define WINDOW_BIAS ((128 << 16) | 352)
#define WINDOW_MASK 0xFE00FC00u
#define LOWER_RIGHT (((SCREEN_H - 1) << 16) | (SCREEN_W - 1))

static inline uint32_t *emit(const Poly *wp, uint32_t *pk, uint32_t *ot, uint32_t xy0, uint32_t xy1, uint32_t xy2, uint32_t xy3,
                             uint32_t uv0, uint32_t uv1, uint32_t uv23) {
    uint32_t *q = pk + 1;
    uint32_t win = wp->win & 0xFFFFF;
    if (win) *q++ = 0xE2000000 | win;
    *q++ = wp->rgbc;
    if (wp->win & PF_TEX) {
        q[0] = xy0; q[1] = uv0; q[2] = xy1; q[3] = uv1; q[4] = xy2; q[5] = uv23;
        q += 6;
        if (wp->rgbc & 0x08000000) { q[0] = xy3; q[1] = uv23 >> 16; q += 2; }
    } else {
        q[0] = xy0; q[1] = xy1; q[2] = xy2;
        q += 3;
        if (wp->rgbc & 0x08000000) *q++ = xy3;
    }
    if (win) *q++ = 0xE2000000;
    LINK(ot, pk, q - pk - 1);
    return q;
}

/* Texture error allowed, in pixels * 4 or so: road markings show it, rock and concrete hardly do */
#define TEX_ERROR(wp) ((POLY_LAYER((wp)->win) == LAYER_ROAD || POLY_LAYER((wp)->win) == LAYER_PAINT) ? 11 : 26)
#define MAX_CAREFUL 320
static const Poly *s_careful[MAX_CAREFUL];
static int s_num_careful;

static void draw_course(void) {
    const SVECTOR *verts = g_course.wverts;
    const Poly *polys = g_course.wpolys;
    const uint16_t *id = g_course.pvs_ids + g_course.pvs_off[s_cam.node];
    const uint16_t *end = g_course.pvs_ids + g_course.pvs_off[s_cam.node + 1];
    uint32_t *pk = (uint32_t *)s_pkt_ptr, *limit = (uint32_t *)(s_pkt_end - 60000);
    s_num_careful = 0;

    for (; id < end && pk < limit; id++) {
        const Poly *wp = &polys[*id];
        const SVECTOR *v0 = &verts[wp->v[0]], *v1 = &verts[wp->v[1]], *v2 = &verts[wp->v[2]];
        gte_ldv3(v0, v1, v2);
        gte_rtpt();
        uint32_t rgbc = wp->rgbc;
        uint32_t xy0, xy1, xy2, xy3;
        int32_t z1, z2, z3, z4, otz;
        xy0 = MFC2(12); xy1 = MFC2(13); xy2 = MFC2(14);
        z1 = (int32_t)MFC2(17); z2 = (int32_t)MFC2(18); z3 = (int32_t)MFC2(19);
        if (rgbc & 0x08000000) {
            const SVECTOR *v3 = &verts[wp->v[3]];
            gte_ldv0(v3);
            gte_rtps();
            xy3 = MFC2(14); z4 = (int32_t)MFC2(19);
            __asm__ volatile("nop; cop2 0x0168002E");       /* average of four */
        } else {
            xy3 = xy2; z4 = z3;
            __asm__ volatile("nop; cop2 0x0158002D");       /* average of three */
        }
        if (z1 < NEAR_Z && z2 < NEAR_Z && z3 < NEAR_Z && z4 < NEAR_Z) continue;
        int32_t zmin = z1 < z2 ? z1 : z2;
        if (z3 < zmin) zmin = z3;
        if (z4 < zmin) zmin = z4;
        if (zmin >= NEAR_Z) {
            /* everything off one side of the screen? */
            if (((xy0 & xy1 & xy2 & xy3) & 0x80008000u) ||
                (((LOWER_RIGHT - xy0) & (LOWER_RIGHT - xy1) & (LOWER_RIGHT - xy2) & (LOWER_RIGHT - xy3)) & 0x80008000u)) continue;
            int careful = (((xy0 + WINDOW_BIAS) | (xy1 + WINDOW_BIAS) | (xy2 + WINDOW_BIAS) | (xy3 + WINDOW_BIAS)) & WINDOW_MASK) != 0;
            if (zmin < CAREFUL_Z && (wp->win & PF_TEX) && !careful) {
                int32_t zmax = z1 > z2 ? z1 : z2;
                if (z3 > zmax) zmax = z3;
                if (z4 > zmax) zmax = z4;
                int32_t a = absi((int16_t)xy0 - (int16_t)xy3) + absi(((int32_t)xy0 >> 16) - ((int32_t)xy3 >> 16));
                int32_t b = absi((int16_t)xy1 - (int16_t)xy2) + absi(((int32_t)xy1 >> 16) - ((int32_t)xy2 >> 16));
                if (b > a) a = b;
                careful = (a * (zmax - zmin) > TEX_ERROR(wp) * (zmax + zmin));
            }
            if (!careful) {
                otz = (int32_t)MFC2(7);
                pk = emit(wp, pk, poly_slot(wp->win, otz), xy0, xy1, xy2, xy3, wp->uv0, wp->uv1, wp->uv23);
                continue;
            }
        }
        if (s_num_careful < MAX_CAREFUL) s_careful[s_num_careful++] = wp;
    }
    s_pkt_ptr = (uint8_t *)pk;
}

/* A corner in camera space with its place in the texture; laid out like an SVECTOR for the GTE */
typedef struct { int16_t x, y, z; uint8_t u, v; } Corner;

static inline void middle(Corner *o, const Corner *a, const Corner *b) {
    o->x = (int16_t)((a->x + b->x) >> 1); o->y = (int16_t)((a->y + b->y) >> 1); o->z = (int16_t)((a->z + b->z) >> 1);
    o->u = (uint8_t)((a->u + b->u + 1) >> 1); o->v = (uint8_t)((a->v + b->v + 1) >> 1);
}

static uint32_t project(int32_t x, int32_t y, int32_t z) {
    int32_t sx = clampi(CX + (x * s_h) / z, -350, 670), sy = clampi(CY + (y * s_h) / z, -127, 382);
    return ((uint32_t)sy << 16) | (sx & 0xFFFF);
}

static void put_careful(const Poly *wp, int32_t zsum, uint32_t xy0, uint32_t xy1, uint32_t xy2, uint32_t xy3,
                        const Corner *a, const Corner *b, const Corner *c, const Corner *d) {
    uint32_t *pk = (uint32_t *)s_pkt_ptr;
    if (s_pkt_ptr + 64 > s_pkt_end) return;
    Poly q;
    q.win = wp->win;
    q.rgbc = wp->rgbc | 0x08000000;
    pk = emit(&q, pk, poly_slot(wp->win, zsum >> 6), xy0, xy1, xy2, xy3,
              (wp->uv0 & 0xFFFF0000u) | a->u | (a->v << 8), (wp->uv1 & 0xFFFF0000u) | b->u | (b->v << 8),
              c->u | (c->v << 8) | ((uint32_t)d->u << 16) | ((uint32_t)d->v << 24));
    s_pkt_ptr = (uint8_t *)pk;
}

/* What is left of a small piece in front of the near limit */
static void clip_near(const Poly *wp, const Corner *a, const Corner *b, const Corner *c, const Corner *d) {
    const Corner *in[4] = { a, b, d, c };       /* around the edge */
    Corner out[6];
    uint32_t xy[6];
    int n = 0;
    for (int i = 0; i < 4; i++) {
        const Corner *p = in[i], *q = in[(i + 1) & 3];
        if (p->z >= NEAR_Z) out[n++] = *p;
        if ((p->z >= NEAR_Z) != (q->z >= NEAR_Z)) {
            int32_t t = ((NEAR_Z - p->z) << 12) / (q->z - p->z);
            Corner *o = &out[n++];
            o->x = (int16_t)(p->x + (((q->x - p->x) * t) >> 12));
            o->y = (int16_t)(p->y + (((q->y - p->y) * t) >> 12));
            o->z = NEAR_Z;
            o->u = (uint8_t)(p->u + (((q->u - p->u) * t) >> 12));
            o->v = (uint8_t)(p->v + (((q->v - p->v) * t) >> 12));
        }
    }
    if (n < 3) return;
    int32_t z = 0;
    for (int i = 0; i < n; i++) { xy[i] = project(out[i].x, out[i].y, out[i].z); z += out[i].z; }
    z = (z / n) * 4;
    for (int i = 1; i + 1 < n; i += 2) {
        int j = (i + 2 < n) ? i + 2 : i + 1;
        put_careful(wp, z, xy[0], xy[i], xy[j], xy[i + 1], &out[0], &out[i], &out[j], &out[i + 1]);
    }
}

#define SPLIT_CORNERS ((Corner *)0x1F800000)        /* five new corners for each level, in the fast on-chip memory */
static void split(const Poly *wp, const Corner *a, const Corner *b, const Corner *c, const Corner *d, int level) {
    int32_t zmin = a->z, zmax = a->z;
    if (b->z < zmin) zmin = b->z; else zmax = b->z;
    if (c->z < zmin) zmin = c->z; else if (c->z > zmax) zmax = c->z;
    if (d->z < zmin) zmin = d->z; else if (d->z > zmax) zmax = d->z;
    if (zmax < NEAR_Z) return;
    /* outside one side of the view? */
    {
        int32_t az = a->z * 9, bz = b->z * 9, cz = c->z * 9, dz = d->z * 9;
        int32_t ax = a->x * 11, bx = b->x * 11, cx = c->x * 11, dx = d->x * 11;
        if (((ax + az) & (bx + bz) & (cx + cz) & (dx + dz)) < 0) return;
        if (((az - ax) & (bz - bx) & (cz - cx) & (dz - dx)) < 0) return;
        if (((a->z * 79 - a->y * 110) & (b->z * 79 - b->y * 110) & (c->z * 79 - c->y * 110) & (d->z * 79 - d->y * 110)) < 0) return;
        if (((a->z * 55 + a->y * 110) & (b->z * 55 + b->y * 110) & (c->z * 55 + c->y * 110) & (d->z * 55 + d->y * 110)) < 0) return;
    }
    if (zmin >= NEAR_Z) {
        STORED();
        gte_ldv3((const SVECTOR *)a, (const SVECTOR *)b, (const SVECTOR *)c);
        gte_rtpt();
        uint32_t xy0 = MFC2(12), xy1 = MFC2(13), xy2 = MFC2(14);
        gte_ldv0((const SVECTOR *)d);
        gte_rtps();
        uint32_t xy3 = MFC2(14);
        int fits = (((xy0 + WINDOW_BIAS) | (xy1 + WINDOW_BIAS) | (xy2 + WINDOW_BIAS) | (xy3 + WINDOW_BIAS)) & WINDOW_MASK) == 0;
        int fine = !(wp->win & PF_TEX);
        if (!fine) {
            int32_t l = absi((int16_t)xy0 - (int16_t)xy3) + absi(((int32_t)xy0 >> 16) - ((int32_t)xy3 >> 16));
            int32_t m = absi((int16_t)xy1 - (int16_t)xy2) + absi(((int32_t)xy1 >> 16) - ((int32_t)xy2 >> 16));
            if (m > l) l = m;
            fine = (l * (zmax - zmin) <= TEX_ERROR(wp) * (zmax + zmin));
        }
        if ((fits && fine) || level <= 0) {
            if (fits || level < -2) {
                if (fits) put_careful(wp, a->z + b->z + c->z + d->z, xy0, xy1, xy2, xy3, a, b, c, d);
                return;
            }
        }
    } else if (level <= 0) {
        clip_near(wp, a, b, c, d);
        return;
    }
    Corner *n = SPLIT_CORNERS + (level + 3) * 5;        /* ab, cd, ac, bd, middle */
    middle(&n[0], a, b); middle(&n[1], c, d); middle(&n[2], a, c); middle(&n[3], b, d); middle(&n[4], &n[0], &n[1]);
    split(wp, a, &n[0], &n[2], &n[4], level - 1);
    split(wp, &n[0], b, &n[4], &n[3], level - 1);
    split(wp, &n[2], &n[4], c, &n[1], level - 1);
    split(wp, &n[4], &n[3], &n[1], d, level - 1);
}

static Corner s_corners[MAX_CAREFUL][4];

static void draw_careful(void) {
    static const MATRIX unit = { { { 4096, 0, 0 }, { 0, 4096, 0 }, { 0, 0, 4096 } }, { 0, 0, 0 } };
    const SVECTOR *verts = g_course.wverts;
    for (int i = 0; i < s_num_careful; i++) {
        const Poly *wp = s_careful[i];
        const uint8_t *uv[4] = { (const uint8_t *)&wp->uv0, (const uint8_t *)&wp->uv1, (const uint8_t *)&wp->uv23, (const uint8_t *)&wp->uv23 + 2 };
        int n = (wp->rgbc & 0x08000000) ? 4 : 3;
        Corner *o = s_corners[i];
        for (int k = 0; k < n; k++) {
            gte_ldv0(&verts[wp->v[k]]);
            gte_rtv0tr();
            o[k].x = (int16_t)clampi((int32_t)MFC2(25), -32767, 32767);
            o[k].y = (int16_t)clampi((int32_t)MFC2(26), -32767, 32767);
            o[k].z = (int16_t)clampi((int32_t)MFC2(27), -32767, 32767);
            o[k].u = uv[k][0]; o[k].v = uv[k][1];
        }
        if (n == 3) o[3] = o[2];
    }
    gte_SetRotMatrix(&unit);
    gte_SetTransMatrix(&unit);
    int levels = (g_game.cam_view < CAM_CHASE) ? 4 : 3;
    for (int i = 0; i < s_num_careful; i++) {
        Corner *o = SPLIT_CORNERS + 40;
        memcpy(o, s_corners[i], sizeof(s_corners[i]));
        split(s_careful[i], &o[0], &o[1], &o[2], &o[3], levels);
    }
}

/* -------------------------------------------------------------------------------------------- sky, ground */
static void flat_quad(uint32_t *ot, uint32_t rgb, const int32_t *p) {
    uint32_t *q = (uint32_t *)render_alloc(24);
    if (!q) return;
    q[1] = 0x28000000 | rgb;
    for (int i = 0; i < 4; i++) q[2 + i] = ((uint32_t)p[i * 2 + 1] << 16) | (p[i * 2] & 0xFFFF);
    LINK(ot, q, 5);
}

static void picture_quad(uint32_t *ot, uint32_t code, uint32_t tpage, uint32_t clut, int u0, int v0, int u1, int v1, const int32_t *p) {
    uint32_t *q = (uint32_t *)render_alloc(40);
    if (!q) return;
    uint32_t uv[4] = { u0 | (v0 << 8) | (clut << 16), u1 | (v0 << 8) | (tpage << 16), u0 | (v1 << 8), u1 | (v1 << 8) };
    q[1] = code;
    for (int i = 0; i < 4; i++) {
        q[2 + i * 2] = ((uint32_t)p[i * 2 + 1] << 16) | (p[i * 2] & 0xFFFF);
        q[3 + i * 2] = uv[i];
    }
    LINK(ot, q, 9);
}

/* The panorama is a cylinder around the camera. It hangs on the true horizon, tilted with the view. */
static void draw_sky(void) {
    int32_t dx = s_cam.m[0][1], dy = s_cam.m[1][1], dz = s_cam.m[2][1];     /* straight down, seen by the camera */
    if (dy < 4096) dy = 4096;
    int32_t hy = CY - (s_h * dz) / dy;                      /* horizon below the middle of the screen */
    dx = (dx * s_h) / GTE_H; dy = (dy * s_h) / GTE_H;       /* the panorama is measured for the view at rest */
    int32_t ex = dy, ey = -dx;                              /* along the horizon; (dx, dy) points down */
#define PX(t, d) (CX + (((t) * ex + (d) * dx) >> 14))
#define PY(t, d) (hy + (((t) * ey + (d) * dy) >> 14))
    int32_t pos = (s_cam.yaw * 1382) >> 16;                 /* 1382 pixels for a full turn */

    for (int32_t k = (pos - 212) * 10 / 1152 - 1; k <= (pos + 212) * 10 / 1152; k++) {
        int32_t t0 = (k * 1152) / 10 - pos, t1 = ((k + 1) * 1152) / 10 - pos;
        if (t1 < -212 || t0 > 212) continue;
        int32_t p[8] = { PX(t0, -101), PY(t0, -101), PX(t1, -101), PY(t1, -101), PX(t0, 14), PY(t0, 14), PX(t1, 14), PY(t1, 14) };
        int page = k & 3;
        picture_quad(s_ot + OT_SKY, 0x2D808080, getTPage(1, 0, SKY_VRAM_X + page * 64, SKY_VRAM_Y), g_course.hdr->sky_clut,
                     0, 0, 127, 127, p);
    }
    int32_t top[8] = { PX(-225, -265), PY(-225, -265), PX(225, -265), PY(225, -265), PX(-225, -100), PY(-225, -100), PX(225, -100), PY(225, -100) };
    flat_quad(s_ot + OT_SKY + 1, 16 | (66 << 8) | (250 << 16), top);
    int32_t low[8] = { PX(-225, 12), PY(-225, 12), PX(225, 12), PY(225, 12), PX(-225, 24), PY(-225, 24), PX(225, 24), PY(225, 24) };
    flat_quad(s_ot + OT_SKY + 1, 128 | (136 << 8) | (130 << 16), low);

    /* the snow-capped mountain beyond the back straight */
    int32_t a = (int16_t)(uint16_t)(s_cam.yaw - 36864);     /* 65536 * (-157.5 / 360) */
    int32_t at = -((a * 1382) >> 16);
    if (at > -300 && at < 300) {
        const Sprite *s = &g_course.sprites[SPR_PEAK];
        int32_t p[8] = { PX(at - 96, -62), PY(at - 96, -62), PX(at + 96, -62), PY(at + 96, -62),
                         PX(at - 96, 2), PY(at - 96, 2), PX(at + 96, 2), PY(at + 96, 2) };
        picture_quad(s_ot + OT_PEAK, 0x2D808080, s->tpage, s->clut, s->u, s->v, s->u + s->w - 1, s->v + s->h - 1, p);
    }
#undef PX
#undef PY
}

/* ------------------------------------------------------------------------------------------------- cars */
#define SCRATCH ((uint32_t *)0x1F800000)
#define MAX_CAR_VERTS 640
static uint32_t s_car_xy[MAX_CAR_VERTS];
static uint8_t  s_car_z[MAX_CAR_VERTS];

/* A model at a place on the course. t, r, u: its axes, 16384 = 1.0. Its polygons are sorted among themselves and then
   take one slot of the scene. */
static void draw_model(int mesh, const int32_t *at, const int32_t *axes, int32_t lift) {
    const CarMeshDesc *md = &g_course.car_descs[mesh];
    MATRIX m;
    int32_t c[3];
    to_camera(at[0] + ((axes[6] * lift) >> 14), at[1] + ((axes[7] * lift) >> 14), at[2] + ((axes[8] * lift) >> 14), 19, c);
    int32_t reach = 3 * CAR_SCALE;
    if (c[2] < -reach || c[2] > 60 * CAR_SCALE) return;
    if (absi(c[0]) - reach * 2 > ((c[2] + reach) * 9) / 11) return;
    for (int i = 0; i < 3; i++) {
        const int32_t *q = s_cam.m[i];
        m.m[i][0] = (int16_t)((q[0] * axes[3] + q[1] * axes[4] + q[2] * axes[5]) >> 16);
        m.m[i][1] = (int16_t)(-((q[0] * axes[6] + q[1] * axes[7] + q[2] * axes[8]) >> 16));
        m.m[i][2] = (int16_t)((q[0] * axes[0] + q[1] * axes[1] + q[2] * axes[2]) >> 16);
        m.t[i] = c[i];
    }
    STORED();
    gte_SetRotMatrix(&m);
    gte_SetTransMatrix(&m);

    /* corners first: screen place and depth, in the fast on-chip memory when they fit */
    int nv = (int)md->num_verts;
    if (nv > MAX_CAR_VERTS) return;
    uint32_t *xy = (nv <= 200) ? SCRATCH : s_car_xy;
    uint8_t *zz = (nv <= 200) ? (uint8_t *)(SCRATCH + 200) : s_car_z;
    const SVECTOR *v = g_course.car_verts + md->vert_off;
    int32_t z0 = c[2] - reach;
    for (int i = 0; i < nv; i += 3) {
        gte_ldv3(&v[i], &v[i + 1], &v[i + 2]);
        gte_rtpt();
        xy[i] = MFC2(12);
        int32_t a = (int32_t)MFC2(17);
        if (i + 1 < nv) xy[i + 1] = MFC2(13);
        int32_t b = (int32_t)MFC2(18);
        if (i + 2 < nv) xy[i + 2] = MFC2(14);
        int32_t d = (int32_t)MFC2(19);
        zz[i] = (a < NEAR_Z) ? 0 : (uint8_t)clampi(((a - z0) >> 2) + 1, 1, 255);
        if (i + 1 < nv) zz[i + 1] = (b < NEAR_Z) ? 0 : (uint8_t)clampi(((b - z0) >> 2) + 1, 1, 255);
        if (i + 2 < nv) zz[i + 2] = (d < NEAR_Z) ? 0 : (uint8_t)clampi(((d - z0) >> 2) + 1, 1, 255);
    }

    /* own little ordering table */
    int bits = (mesh == 0) ? 7 : 6, slots = 1 << bits;
    uint32_t *ot = (uint32_t *)render_alloc(slots * 4 + (int)md->num_polys * 40);
    if (!ot) return;
    for (int i = 1; i < slots; i++) ot[i] = (uint32_t)&ot[i - 1] & 0xFFFFFF;
    uint32_t *pk = ot + slots;
    int32_t otz = c[2] >> 5;
    if (otz < 1) otz = 1;
    uint32_t *slot = s_ot + OT_OBJ + (otz >= 512 ? 512 + ((otz - 512) >> 3) : otz);
    ot[0] = *slot;
    *slot = (uint32_t)&ot[slots - 1] & 0xFFFFFF;

    const Poly *wp = g_course.car_polys + md->poly_off, *end = wp + md->num_polys;
    for (; wp < end; wp++) {
        uint32_t a = wp->v[0], b = wp->v[1], e = wp->v[2], d = wp->v[3];
        int32_t za = zz[a], zb = zz[b], ze = zz[e], zd = zz[d];
        if (!za || !zb || !ze || !zd) continue;
        uint32_t xa = xy[a], xb = xy[b], xe = xy[e];
        MTC2(12, xa); MTC2(13, xb); MTC2(14, xe);
        gte_nclip();
        int32_t area = (int32_t)MFC2(24);
        if (area >= 0 && (wp->win & PF_CULL)) continue;
        int32_t depth = za + zb + ze + zd;
        if (wp->win & PF_CUT) { depth -= 64; if (depth < 0) depth = 0; }        /* lettering lies on the bodywork */
        pk = emit(wp, pk, ot + (depth >> (10 - bits)), xa, xb, xe, xy[d], wp->uv0, wp->uv1, wp->uv23);
    }
    s_pkt_ptr = (uint8_t *)pk;
}

/* Turns the axes of a place on the course: yaw to the right, roll clockwise, pitch nose down (65536 = one turn) */
static void turn_axes(const Spot *s, int32_t yaw, int32_t roll, int32_t pitch, int32_t *a) {
    int32_t cy = fx_cos(yaw >> 4), sy = fx_sin(yaw >> 4);
    const int32_t *t = &s->tx, *r = &s->rx, *u = &s->ux;
    for (int i = 0; i < 3; i++) {
        a[i]     = (t[i] * cy + r[i] * sy) >> 12;
        a[3 + i] = (r[i] * cy - t[i] * sy) >> 12;
        a[6 + i] = u[i];
    }
    if (pitch) {
        int32_t c = fx_cos(pitch >> 4), n = fx_sin(pitch >> 4);
        for (int i = 0; i < 3; i++) {
            int32_t f = a[i], v = a[6 + i];
            a[i] = (f * c - v * n) >> 12; a[6 + i] = (v * c + f * n) >> 12;
        }
    }
    if (roll) {
        int32_t c = fx_cos(roll >> 4), n = fx_sin(roll >> 4);
        for (int i = 0; i < 3; i++) {
            int32_t f = a[3 + i], v = a[6 + i];
            a[3 + i] = (f * c - v * n) >> 12; a[6 + i] = (v * c + f * n) >> 12;
        }
    }
}

/* Soft shadow on the road under a car */
static void draw_shadow(const Spot *s, const int32_t *axes, int32_t half_w, int32_t half_l) {
    int32_t c[3], p[8];
    for (int i = 0; i < 4; i++) {
        int32_t w = (i & 1) ? half_w : -half_w, l = (i & 2) ? -half_l : half_l;
        to_camera(s->px + ((axes[3] * w + axes[0] * l) >> 14), s->py + ((axes[4] * w + axes[1] * l) >> 14),
                  s->pz + ((axes[5] * w + axes[2] * l) >> 14), 20, c);
        if (c[2] < NEAR_Z) return;
        uint32_t xy = project(c[0], c[1], c[2]);
        p[i * 2] = (int16_t)xy; p[i * 2 + 1] = (int32_t)xy >> 16;
    }
    const Sprite *q = &g_course.sprites[SPR_SHADOW];
    picture_quad(s_ot + OT_MARKS, 0x2F808080, q->tpage | (2 << 5), q->clut, q->u, q->v, q->u + q->w - 1, q->v + q->h - 1, p);
}

/* In a crowd the farther cars change to pictures sooner, which keeps an even 30 frames a second */
static int32_t s_model_dist = CAR_3D_DIST;
static int s_models;

static void draw_rival(const RivalCar *r) {
    int32_t ds = wrap_ds(r->s - g_game.p.s);
    if (ds < -(4 << 16) || ds > (40 << 16)) return;
    Spot s;
    int32_t c[3], ax[9];
    track_spot(r->s, r->lat, &s);
    to_camera(s.px, s.py, s.pz, 20, c);
    if (c[2] < -200 || absi(c[0]) - 400 > (c[2] * 9) / 11) return;
    if (c[2] < s_model_dist * 64) {
        s_models++;
        int32_t yaw = r->yaw + (r->hit ? (fx_sin(r->hit * 300) * r->hit) >> 7 : 0);     /* struck: the tail wags and settles */
        turn_axes(&s, yaw, 0, 0, ax);
        draw_shadow(&s, ax, 3900, 9700);
        turn_axes(&s, yaw, r->roll, 0, ax);
        draw_model(1 + r->livery, &s.px, ax, (((g_game.tick >> 1) + r->livery * 3) & 7) == 0 ? 60 : 0);
        return;
    }
    /* far away: one of seven little pictures by the angle we see it from */
    int32_t fx = (s.tx * s_cam.m[0][0] + s.ty * s_cam.m[0][1] + s.tz * s_cam.m[0][2]) >> 14;
    int32_t fz = (s.tx * s_cam.m[2][0] + s.ty * s_cam.m[2][1] + s.tz * s_cam.m[2][2]) >> 14;
    int32_t side = (fx * c[2] - fz * c[0]) >> 12, ahead = (fz * c[2] + fx * c[0]) >> 12;
    int32_t angle = ahead > 0 ? (absi(side) * 57) / ahead : 90;     /* degrees, near enough */
    int view = angle > 90 ? 6 : (angle + 7) / 15;
    const Sprite *q = &g_course.sprites[SPR_CARS + r->livery * FAR_VIEWS + view];
    int32_t x = CX + (c[0] * s_h) / c[2], y = CY + (c[1] * s_h) / c[2];
    int32_t w = (353 * s_h / 2) / c[2], h = (177 * s_h) / c[2];     /* 5.5 x 2.8 m */
    if (h < 3) h = 3;
    if (w < 3) w = 3;
    int32_t p[8] = { x - w, y - h, x + w, y - h, x - w, y + 1, x + w, y + 1 };
    int u0 = q->u, u1 = q->u + q->w - 1;
    if (side < 0) { int t = u0; u0 = u1; u1 = t; }
    int32_t otz = c[2] >> 4;
    picture_quad(s_ot + OT_OBJ + (otz >= 512 ? 512 + ((otz - 512) >> 3) : otz), 0x2D808080, q->tpage, q->clut,
                 u0, q->v, u1, q->v + q->h - 1, p);
}

static int32_t hop(int32_t t, int32_t n, int32_t peak) { return (4 * peak * t * (n - t)) / (n * n); }
int32_t crash_lift(int32_t t) {         /* three shrinking hops, 1/4096 m */
    if (t < 50) return hop(t, 50, 6500);
    if (t < 80) return hop(t - 50, 30, 2500);
    return hop(t - 80, 16, 700);
}

static void draw_player(void) {
    const PlayerCar *p = &g_game.p;
    Spot s;
    int32_t ax[9];
    track_spot(p->s, p->lat, &s);
    if (p->crash_t > 0) {
        turn_axes(&s, p->yaw, 0, 0, ax);
        draw_shadow(&s, ax, 4100, 10100);
        int32_t t = p->crash_t;
        turn_axes(&s, p->yaw, -p->crash_dir * ((t * 131072) / CRASH_LEN), 0, ax);
        /* the car turns about its middle, not about the road */
        int32_t half = 2900, up = crash_lift(t) + half;
        s.px += (s.ux * up) >> 14; s.py += (s.uy * up) >> 14; s.pz += (s.uz * up) >> 14;
        draw_model(0, &s.px, ax, -half);
        return;
    }
    turn_axes(&s, p->yaw, 0, 0, ax);
    draw_shadow(&s, ax, 4000, 9700);                /* stays flat on the road while the body moves above it */
    /* the springs at work: small, uneven, and growing with speed */
    static const int8_t bump[16] = { 0, 5, 2, -4, 7, 1, -6, 3, 0, -3, 8, -1, 4, -7, 2, -2 };
    int k = g_game.tick >> 1;
    int32_t fast = clampi((p->v - FP(24)) >> 8, 0, 50) * ((p->on_grass || p->scraping) ? 3 : 1);
    int32_t shake = (absi(bump[k & 15]) * fast) >> 2;
    int32_t roll = p->roll + ((bump[(k * 3) & 15] * fast) >> 3), pitch = p->pitch + ((bump[(k * 5 + 7) & 15] * fast) >> 4);
    if (p->jolt > 0) { roll += ((p->jolt & 2) ? 30 : -30) * p->jolt; shake += p->jolt * 14; }
    turn_axes(&s, p->yaw, roll, pitch, ax);
    draw_model(0, &s.px, ax, shake);
}

static void draw_cones(void) {
    for (int i = 0; i < NUM_CONES; i++) {
        const ConeState *c = &g_game.cones[i];
        int32_t cs = c->t ? c->s : g_cone_spots[i][0] << 8, cl = c->t ? c->lat : g_cone_spots[i][1] << 8;
        int32_t ds = wrap_ds(cs - g_game.p.s);
        if (ds < -(1 << 16) || ds > (5 << 16)) continue;
        Spot s;
        int32_t ax[9];
        track_spot(cs, cl, &s);
        int32_t roll = 0, pitch = 0, lift = 0;
        if (c->t > 0 && c->t < CONE_FLIGHT) { pitch = c->t * 5200; roll = c->t * 2100; lift = hop(c->t, CONE_FLIGHT, 11000); }
        else if (c->t) { pitch = 16384; lift = 700; }
        turn_axes(&s, 0, roll, pitch, ax);
        s.px += (s.ux * lift) >> 14; s.py += (s.uy * lift) >> 14; s.pz += (s.uz * lift) >> 14;
        draw_model(CONE_MESH, &s.px, ax, 0);
    }
}

/* ----------------------------------------------------------------------------------------- moving scenery */
/* Places and speeds are the arcade's own: x, y, z in 1/16 m (y up), angles 65536 = one turn */
#define TENTHS(v) ((int16_t)((v) * 16 / 10))
typedef struct { int16_t mesh, x, y, z; uint16_t yaw; } Prop;
static const Prop s_crew[] = {
    { 2, TENTHS(-480), TENTHS(31), TENTHS(-420), 0 }, { 3, TENTHS(-400), TENTHS(31), TENTHS(-420), 0 },
    { 7, TENTHS(-270), TENTHS(31), TENTHS(-420), 0 }, { 6, TENTHS(80), TENTHS(31), TENTHS(-420), 0 },
    { 5, TENTHS(180), TENTHS(31), TENTHS(-420), 0 }, { 0, TENTHS(840), TENTHS(31), TENTHS(-420), 0 },
    { 8, TENTHS(950), TENTHS(31), TENTHS(-420), 0 }, { 1, TENTHS(740), TENTHS(31), TENTHS(-420), 0 },
    { 1, TENTHS(1380), TENTHS(31), TENTHS(-420), 0 }, { 4, TENTHS(1930), TENTHS(31), TENTHS(-420), 0 },
    { 9, TENTHS(2000), TENTHS(31), TENTHS(-420), 0 }, { 2, TENTHS(2060), TENTHS(31), TENTHS(-420), 0 },
    { 3, TENTHS(2500), TENTHS(31), TENTHS(-45), 0x2AAA }, { 0, TENTHS(2565), TENTHS(31), TENTHS(67), 0x2AAA },
};
static const int16_t s_board_at[5][2] = {       /* leader board, 1/16 m */
    { -1599, -1302 }, { -1627, -1351 }, { -1655, -1399 }, { -1683, -1448 }, { -1711, -1496 },
};
static const int16_t s_reel_at[3][2] = { { -461, 2251 }, { -450, 2310 }, { -439, 2369 } };
#define SLOT_NODE_FROM 14           /* the reels can be played from this many nodes before the arch */

int slot_machine_ahead(void) {
    int32_t d = g_course.chk_node - (g_game.p.s >> 16);
    return d >= 0 && d <= SLOT_NODE_FROM;
}

/* Draws a model standing in the scenery. nearer: 1/4 m towards us in the drawing order */
static void draw_prop(int mesh, int32_t x, int32_t y, int32_t z, uint32_t yaw, uint32_t turn, int32_t far, int32_t nearer) {
    const CarMeshDesc *md = &g_course.car_descs[mesh];
    int32_t c[3], w[3][3];
    to_camera(x << 8, -y * 256, z << 8, 20, c);
    if (far) {                  /* 0: a model in course coordinates, its origin says nothing about where it is */
        if (c[2] < -(20 << 6) || c[2] > (far << 6) || absi(c[0]) - (24 << 6) > (c[2] * 9) / 11 + (20 << 6)) return;
    }
    int32_t cy = fx_cos((int32_t)yaw >> 4), sy = fx_sin((int32_t)yaw >> 4), ct = fx_cos((int32_t)turn >> 4), st = fx_sin((int32_t)turn >> 4);
    /* columns: where the model's right, down and depth go; clockwise by turn, then round the upright */
    w[0][0] = (ct * cy) >> 12;  w[1][0] = st;   w[2][0] = (ct * sy) >> 12;
    w[0][1] = -(st * cy) >> 12; w[1][1] = ct;   w[2][1] = -(st * sy) >> 12;
    w[0][2] = -sy;              w[1][2] = 0;    w[2][2] = cy;
    MATRIX m;
    for (int i = 0; i < 3; i++) {
        const int32_t *q = s_cam.m[i];
        for (int j = 0; j < 3; j++) m.m[i][j] = (int16_t)((q[0] * w[0][j] + q[1] * w[1][j] + q[2] * w[2][j]) >> 14);
        m.t[i] = c[i];
    }
    STORED();
    gte_SetRotMatrix(&m);
    gte_SetTransMatrix(&m);
    const SVECTOR *v = g_course.car_verts + md->vert_off;
    const Poly *wp = g_course.car_polys + md->poly_off, *end = wp + md->num_polys;
    uint32_t *pk = (uint32_t *)render_alloc((int)md->num_polys * 48);
    if (!pk) return;
    for (int n = 0; wp < end; wp++, n++) {
        gte_ldv3(&v[wp->v[0]], &v[wp->v[1]], &v[wp->v[2]]);
        gte_rtpt();
        uint32_t a = MFC2(12), b = MFC2(13), e = MFC2(14);
        int32_t z1 = (int32_t)MFC2(17), z2 = (int32_t)MFC2(18), z3 = (int32_t)MFC2(19);
        gte_ldv0(&v[wp->v[3]]);
        gte_rtps();
        uint32_t d = MFC2(14);
        int32_t z4 = (int32_t)MFC2(19);
        if (z1 < NEAR_Z || z2 < NEAR_Z || z3 < NEAR_Z || z4 < NEAR_Z) continue;
        if (((a & b & e & d) & 0x80008000u) ||
            (((LOWER_RIGHT - a) & (LOWER_RIGHT - b) & (LOWER_RIGHT - e) & (LOWER_RIGHT - d)) & 0x80008000u)) continue;
        if ((((a + WINDOW_BIAS) | (b + WINDOW_BIAS) | (e + WINDOW_BIAS) | (d + WINDOW_BIAS)) & WINDOW_MASK) != 0) continue;
        int32_t otz = ((z1 + z2 + z3 + z4) >> 6) - nearer - n;          /* layers of a sign in their order */
        if (otz < 0) otz = 0;
        pk = emit(wp, pk, poly_slot(wp->win, otz), a, b, e, d, wp->uv0, wp->uv1, wp->uv23);
    }
    s_pkt_ptr = (uint8_t *)pk;
}

static void draw_props(void) {
    uint32_t t = (uint32_t)g_game.tick;
    static const int8_t swing[4] = { 0, 1, 2, 1 };
    int k = swing[(t >> 3) % 3];                                        /* the arcade never reaches the fourth */
    draw_prop(PROP_WHEEL, 5024, 448, 1597, 0, (t << 8) & 65535, 460, 6);                    /* one turn in 256 ticks */
    draw_prop(PROP_DICE, -1904, 262, -1616, (0x99AF - (t << 8)) & 65535, 0, 400, 2);
    draw_prop(PROP_BILLBOARD + k, -2912, 18, 2576, 0x2AAA, 0, 400, 0);
    int sign = (g_game.mode == MODE_COUNTDOWN || g_game.p.lap == 0) ? 2 : (g_game.p.lap >= TOTAL_LAPS ? 1 : 0);
    int node = g_game.p.s >> 16;
    if (node > 96 || node < 2) draw_prop(PROP_SIGN + sign, 0, 0, 0, 0, 0, 0, 40);       /* well in front of its panel */
    for (int i = 0; i < 5; i++) draw_prop(PROP_NUMBER + 1 + g_game.order[i], s_board_at[i][0], 0, s_board_at[i][1], 0, 0, 340, 32);
    for (int i = 0; i < (int)(sizeof(s_crew) / sizeof(s_crew[0])); i++)
        draw_prop(PROP_CREW + s_crew[i].mesh * 3 + k, s_crew[i].x, s_crew[i].y, s_crew[i].z, s_crew[i].yaw, 0, 340, 0);
    for (int i = 0; i < 3; i++)
        draw_prop(PROP_REEL + g_game.reel[i], s_reel_at[i][0], 152, s_reel_at[i][1], 0x382D, 0, 420, 8);
}

/* ---------------------------------------------------------------------------------- smoke, sparks, rubber */
typedef struct { int32_t s, lat, v; int16_t born, kind; } Puff;    /* drags along behind the car that made it */
#define MAX_PUFFS 32
#define PUFF_LIFE 40
static Puff s_puffs[MAX_PUFFS];
static int  s_next_puff = 0;

typedef struct { SVECTOR v[4]; int16_t joined, used; } Mark;        /* inner and outer edge of both tyres, 1/16 m */
#define MAX_MARKS 56
static Mark s_marks[MAX_MARKS];
static int  s_mark = 0, s_marking = 0;
static int32_t s_mark_s;

void render_reset_effects(void) {
    memset(s_puffs, 0, sizeof(s_puffs));
    memset(s_marks, 0, sizeof(s_marks));
    s_marking = 0;
    s_cam_was = -1;
}

void render_puff(int32_t s, int32_t lat, int32_t v, int kind) {
    Puff *f = &s_puffs[s_next_puff];
    s_next_puff = (s_next_puff + 1) % MAX_PUFFS;
    f->s = s; f->lat = lat; f->v = v;
    f->born = (int16_t)g_game.tick;
    f->kind = (int16_t)(kind + 1);
}

static void sprite_at(const int32_t *c, int spr, int32_t size, uint32_t rgb, int32_t nearer) {
    if (c[2] < NEAR_Z + 40) return;
    int32_t x = CX + (c[0] * s_h) / c[2], y = CY + (c[1] * s_h) / c[2], w = (size * s_h) / c[2];
    if (x < -300 || x > 600 || y < -100 || y > 340) return;
    const Sprite *q = &g_course.sprites[spr];
    int32_t p[8] = { x - w, y - w, x + w, y - w, x - w, y + w, x + w, y + w };
    int32_t otz = (c[2] >> 4) - nearer;
    if (otz < 0) otz = 0;
    if (otz >= 512) return;
    picture_quad(s_ot + OT_OBJ + otz, 0x2E000000 | rgb, q->tpage | (1 << 5), q->clut, q->u, q->v, q->u + q->w - 1, q->v + q->h - 1, p);
}

static void draw_puffs(void) {
    for (int i = 0; i < MAX_PUFFS; i++) {
        Puff *f = &s_puffs[i];
        if (!f->kind) continue;
        int32_t age = (int16_t)((int16_t)g_game.tick - f->born);
        if (age < 0 || age >= PUFF_LIFE) { f->kind = 0; continue; }
        int32_t c[3], fade = 60 - (age * 60) / PUFF_LIFE;
        Spot q;
        track_spot((f->s + ((f->v * 25) >> 6) * age) & (TRACK_LEN_FP - 1), f->lat, &q);     /* at 25/27 of its speed */
        int32_t up = 900 + age * 75;
        to_camera(q.px + ((q.ux * up) >> 14), q.py + ((q.uy * up) >> 14), q.pz + ((q.uz * up) >> 14), 20, c);
        uint32_t rgb = (f->kind == 2) ? (uint32_t)(fade | ((fade * 13 / 16) << 8) | ((fade / 2) << 16))
                                      : (uint32_t)(fade | (fade << 8) | ((fade + (fade >> 3)) << 16));
        sprite_at(c, SPR_SMOKE, 22 + age * 2, rgb, 6);
    }
}

static void draw_sparks(void) {
    const PlayerCar *p = &g_game.p;
    if (p->spark_t <= 0) return;
    for (int i = 0; i < (p->jolt > 0 ? 4 : 2); i++) {       /* a shower after a blow, a pair from scraping */
        Spot s;
        int32_t c[3];
        uint32_t r = (uint32_t)((g_game.tick >> 1) * 4 + i) * 2654435761u;
        int32_t up = 900 + ((r >> 8) & 2047);
        track_spot((p->s + (int32_t)((r >> 18) & 8191) - 5200) & (TRACK_LEN_FP - 1),
                   p->lat + p->spark_side * (FP(15) + (int32_t)((r >> 4) & 1023)), &s);
        to_camera(s.px + ((s.ux * up) >> 14), s.py + ((s.uy * up) >> 14), s.pz + ((s.uz * up) >> 14), 20, c);
        sprite_at(c, SPR_SPARK, 22 + (int32_t)((r >> 12) & 31), 0x808080, 12);
    }
}

static void lay_rubber(void) {
    const PlayerCar *p = &g_game.p;
    int32_t gone = wrap_ds(p->s - s_mark_s);
    if (!p->skidding) { s_marking = 0; return; }
    if (s_marking && gone >= 0 && gone < (40 << 8)) return;
    Spot s;
    track_spot((p->s - (28 << 8)) & (TRACK_LEN_FP - 1), p->lat - ((fx_sin(p->yaw >> 4) * 5600) >> 12), &s);    /* under the rear tyres */
    s_mark = (s_mark + 1) % MAX_MARKS;
    Mark *m = &s_marks[s_mark];
    static const int16_t edge[4] = { -3700, -2700, 2700, 3700 };
    for (int i = 0; i < 4; i++) {
        m->v[i].vx = (int16_t)((s.px + ((s.rx * edge[i]) >> 14)) >> 8);
        m->v[i].vy = (int16_t)((s.py + ((s.ry * edge[i]) >> 14)) >> 8);
        m->v[i].vz = (int16_t)((s.pz + ((s.rz * edge[i]) >> 14)) >> 8);
    }
    m->used = 1;
    m->joined = (int16_t)(s_marking && gone < (400 << 8));
    s_marking = 1;
    s_mark_s = p->s;
}

/* Called while the world matrix is loaded */
static void draw_rubber(void) {
    const Sprite *q = &g_course.sprites[SPR_SHADOW];
    int u = q->u + q->w / 2, v = q->v + q->h / 2;
    for (int i = 0; i < MAX_MARKS; i++) {
        const Mark *b = &s_marks[i], *a = &s_marks[(i + MAX_MARKS - 1) % MAX_MARKS];
        if (!b->used || !b->joined || !a->used || i == (s_mark + 1) % MAX_MARKS) continue;
        for (int k = 0; k < 4; k += 2) {
            gte_ldv3(&b->v[k], &b->v[k + 1], &a->v[k]);
            gte_rtpt();
            uint32_t xy0 = MFC2(12), xy1 = MFC2(13), xy2 = MFC2(14);
            int32_t z0 = (int32_t)MFC2(17), z2 = (int32_t)MFC2(19);
            if (z0 < NEAR_Z || z2 < NEAR_Z || z0 > 6000) break;
            gte_ldv0(&a->v[k + 1]);
            gte_rtps();
            uint32_t xy3 = MFC2(14);
            if ((xy0 & xy1 & xy2 & xy3) & 0x80008000u) continue;
            int32_t p[8] = { (int16_t)xy0, (int32_t)xy0 >> 16, (int16_t)xy1, (int32_t)xy1 >> 16,
                             (int16_t)xy2, (int32_t)xy2 >> 16, (int16_t)xy3, (int32_t)xy3 >> 16 };
            picture_quad(s_ot + OT_MARKS + 1, 0x2E585858, q->tpage | (2 << 5), q->clut, u, v, u, v, p);
        }
    }
}

/* ------------------------------------------------------------------------------------------------ scene */
#ifdef PROFILE
#include <hwregs_c.h>
/* Test builds: time of each part in screen lines (263 = 1/60 s) */
uint32_t g_prof[8];
static uint16_t s_prof_t, s_gpu_from;
void prof_mark(int i) { uint16_t t = (uint16_t)TIMER_VALUE(1); g_prof[i] += (uint16_t)(t - s_prof_t); s_prof_t = t; }
static void gpu_done(void) { g_prof[7] += (uint16_t)((uint16_t)TIMER_VALUE(1) - s_gpu_from); }
void prof_init(void) { TIMER_CTRL(1) = 0x0100; DrawSyncCallback(gpu_done); }
#define PROF(i) prof_mark(i)
void prof_gpu_start(void) { s_gpu_from = (uint16_t)TIMER_VALUE(1); }
#else
#define PROF(i)
#endif

void render_scene(void) {
    set_camera();
    draw_sky();
    PROF(1);
    load_world_matrix();
    draw_course();
    PROF(2);
    lay_rubber();
    draw_rubber();
    draw_careful();                     /* leaves the unit matrix in the GTE */
    PROF(3);
    int view = (g_game.p.crash_t > 0 && g_game.cam_view < CAM_CHASE) ? CAM_CHASE : g_game.cam_view;
    if (view >= CAM_CHASE) draw_player();
    PROF(4);
    s_models = 0;
    for (int i = 0; i < NUM_RIVALS; i++) draw_rival(&g_game.rivals[i]);
    if (s_models > 4 && s_model_dist > 30) s_model_dist -= 2;
    else if (s_models < 4 && s_model_dist < CAR_3D_DIST) s_model_dist++;
    draw_cones();
    draw_props();
    draw_puffs();
    if (view >= CAM_CHASE) draw_sparks();
    PROF(5);
}
