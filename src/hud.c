#include "game.h"
#include <stdio.h>
#include <string.h>

/* Dashboard after the arcade screen. The lettering comes from a 256x256 sheet drawn by tools/psx_art.py; the positions
   below repeat the ones there. Layer 0 is in front. */

#define HUD_TPAGE(abr) getTPage(0, abr, HUD_VRAM_X, HUD_VRAM_Y)

static void put(int layer, int x, int y, int u, int v, int w, int h, int clut) {
    SPRT *p = (SPRT *)render_alloc(sizeof(SPRT));
    if (!p) return;
    setSprt(p);
    setRGB0(p, 128, 128, 128);
    p->code |= 1;
    setXY0(p, x, y);
    setUV0(p, u, v);
    setWH(p, w, h);
    p->clut = g_course.hud_cluts[clut];
    addPrim(render_hud_ot(layer), p);
}

static void box(int layer, int x, int y, int w, int h, uint32_t rgb, int see_through) {
    TILE *t = (TILE *)render_alloc(sizeof(TILE));
    if (!t) return;
    setTile(t);
    setRGB0(t, rgb >> 16, (rgb >> 8) & 255, rgb & 255);
    setSemiTrans(t, see_through);
    setXY0(t, x, y);
    setWH(t, w, h);
    addPrim(render_hud_ot(layer), t);
}

static void line(int layer, int x0, int y0, int x1, int y1, uint32_t rgb) {
    LINE_F2 *l = (LINE_F2 *)render_alloc(sizeof(LINE_F2));
    if (!l) return;
    setLineF2(l);
    setRGB0(l, rgb >> 16, (rgb >> 8) & 255, rgb & 255);
    setXY2(l, x0, y0, x1, y1);
    addPrim(render_hud_ot(layer), l);
}

/* ------------------------------------------------------------------------------------------- lettering */
static void small(int layer, int x, int y, const char *s, int clut) {
    for (; *s; s++, x += 6) {
        int c = (*s >= 'a' && *s <= 'z') ? *s - 32 : *s;
        if (c > 32 && c < 96) put(layer, x, y, ((c - 32) & 31) * 8, ((c - 32) >> 5) * 10, 8, 10, clut);
    }
}
static void small_mid(int layer, int y, const char *s, int clut) { small(layer, (SCREEN_W - (int)strlen(s) * 6) / 2, y, s, clut); }

static int medium_width(char c) {
    switch (c) {
    case ' ': return 7;
    case 'I': case '!': return 7;
    case '\'': case '.': case ':': return 6;
    case '-': return 9;
    }
    return 12;
}
static void medium_mid(int layer, int y, const char *s, int clut) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!'.-:/0123";
    int w = 0;
    for (const char *p = s; *p; p++) w += medium_width(*p);
    int x = (SCREEN_W - w) / 2;
    for (; *s; s++) {
        const char *k = (*s == ' ') ? NULL : strchr(set, *s);
        if (k) { int i = (int)(k - set); put(layer, x, y, (i % 18) * 14, 161 + (i / 18) * 18, 14, 18, clut); }
        x += medium_width(*s);
    }
}

/* The arcade's position digits, 16x30, and / */
static void position_digits(int layer, int x, int y, const char *s) {
    for (; *s; s++, x += 15) put(layer, x, y, (*s == '/' ? 10 : *s - '0') * 16, 20, 16, 30, HC_POS);
}

/* The arcade's gold clock digits, 16x20 */
static void clock_digits(int layer, int x, int y, int n) {
    put(layer, x, y, (n / 10) * 16, 50, 16, 20, HC_TIMER);
    put(layer, x + 15, y, (n % 10) * 16, 50, 16, 20, HC_TIMER);
}

static void speed_digits(int layer, int x, int y, int n) {
    int d[3] = { n / 100, (n / 10) % 10, n % 10 };
    for (int i = 0, on = 0; i < 3; i++) {
        on |= d[i] || i == 2;
        if (on) put(layer, x + i * 10, y, 176 + (d[i] & 7) * 10, 30 + (d[i] >> 3) * 10, 10, 10, HC_MPH);
    }
}

static void lap_time(char *b, int32_t ticks) {
    int32_t cs = (ticks * 100) / 60;
    sprintf(b, "%d'%02d\"%02d", (int)(cs / 6000), (int)((cs / 100) % 60), (int)(cs % 100));
}

/* The arcade's little green clock, 6x10 */
static void time_digits(int layer, int x, int y, int32_t ticks) {
    char b[16];
    lap_time(b, ticks);
    for (const char *s = b; *s; s++, x += 6)
        put(layer, x, y, 176 + (*s == '\'' ? 10 : *s == '"' ? 11 : *s - '0') * 6, 20, 6, 10, HC_TIME);
}

/* ------------------------------------------------------------------------------------------------ parts */
#define MAP_X 276
#define MAP_Y 154
static int map_x(const TrackNode *n) { return MAP_X - (n->z * 6) / 1024; }
static int map_y(const TrackNode *n) { return MAP_Y - (n->x * 6) / 1024; }

static void draw_map(void) {
    static int16_t px[NUM_NODES / 2], py[NUM_NODES / 2];
    static int ready = 0;
    int n = NUM_NODES / 2;
    if (!ready) {
        int lo_x = 9999, hi_x = -9999, lo_y = 9999, hi_y = -9999;
        for (int i = 0; i < n; i++) {
            px[i] = (int16_t)map_x(&g_course.nodes[i * 2]); py[i] = (int16_t)map_y(&g_course.nodes[i * 2]);
            if (px[i] < lo_x) lo_x = px[i];
            if (px[i] > hi_x) hi_x = px[i];
            if (py[i] < lo_y) lo_y = py[i];
            if (py[i] > hi_y) hi_y = py[i];
        }
        for (int i = 0; i < n; i++) { px[i] += MAP_X - (lo_x + hi_x) / 2; py[i] += MAP_Y - (lo_y + hi_y) / 2; }
        ready = 1;
    }
    int me = (g_game.p.s >> 17) & (n - 1), first = (g_game.leader_node >> 1) & (n - 1);
    put(0, px[me] - 5, py[me] - 5, 236, 197, 11, 11, HC_PARTS);
    if (g_game.rank > 1) put(0, px[first] - 5, py[first] - 5, 224, 197, 11, 11, HC_PARTS);
    for (int i = 0; i < n; i++) {
        int j = (i + 1) & (n - 1);
        line(1, px[i], py[i], px[j], py[j], 0x000000);              /* black, two pixels thick, like the arcade */
        line(1, px[i] + 1, py[i], px[j] + 1, py[j], 0x000000);
    }
}

/* The cars around us */
#define RAD_X 250
#define RAD_Y 52
#define RAD_W 52
#define RAD_H 54
static void draw_radar(void) {
    const PlayerCar *p = &g_game.p;
    int cx = RAD_X + RAD_W / 2, cy = RAD_Y + RAD_H / 2;
    for (int i = 0; i < NUM_RIVALS; i++) {
        const RivalCar *r = &g_game.rivals[i];
        int32_t d = wrap_ds(r->s - p->s) >> 8, l = (r->lat - p->lat) >> 8;
        int y = cy - d / 24, x = cx + l / 9;
        if (y < RAD_Y + 4 || y > RAD_Y + RAD_H - 5 || x < RAD_X + 4 || x > RAD_X + RAD_W - 5) continue;
        box(0, x - 1, y - 2, 3, 5, 0x20E838, 0);
    }
    box(0, cx - 1, cy - 2, 3, 2, 0x60C0FF, 0);
    box(0, cx - 1, cy, 3, 1, 0xFFFFFF, 0);
    box(0, cx - 1, cy + 1, 3, 2, 0xFF3020, 0);
    for (int i = 0; i < 4; i++) {                       /* corner brackets */
        int r = i & 1, b = i >> 1;
        int hx = r ? RAD_X + RAD_W - 13 : RAD_X, hy = b ? RAD_Y + RAD_H - 2 : RAD_Y;
        int vx = r ? RAD_X + RAD_W - 2 : RAD_X, vy = b ? RAD_Y + RAD_H - 13 : RAD_Y;
        box(1, hx, hy, 13, 2, 0xE8ECF4, 0);
        box(1, vx, vy, 2, 13, 0xE8ECF4, 0);
        box(2, hx - 1, hy - 1, 15, 4, 0x101418, 0);
        box(2, vx - 1, vy - 1, 4, 15, 0x101418, 0);
    }
    box(3, RAD_X + 1, RAD_Y + 1, RAD_W - 2, RAD_H - 2, 0x000810, 1);
    small(1, RAD_X + 5, RAD_Y + RAD_H + 1, "TRAFFIC", HC_WHITE);
}

/* The dial is part of a circle around (160, 131), 33.6 degrees to either side */
static void draw_tach(void) {
    int32_t f = clampi((g_game.p.rpm * 256) / 1600, 0, 256);
    int32_t a = (4096 * 3) / 4 - 382 + (764 * f) / 256;
    int32_t c = fx_cos(a), s = fx_sin(a);
    int x1 = 160 + ((c * 84) >> 12), y1 = 131 + ((s * 81) >> 12);
    int x2 = 160 + ((c * 95) >> 12), y2 = 131 + ((s * 92) >> 12);
    line(0, x1, y1, x2, y2, 0xFFE840);
    line(0, x1 + 1, y1, x2 + 1, y2, 0xFFB818);
    line(1, x1 - 1, y1, x2 - 1, y2, 0x201008);
    put(1, 98, 29, 98, 197, 124, 25, HC_TACH);
}

static void draw_race_panels(void) {
    char b[24];
    const PlayerCar *p = &g_game.p;

    /* Everything keeps 8 lines away from the top and bottom, which televisions and some emulators cut off */
    /* top left: lap number, lap times */
    int lap = clampi(p->lap, 1, TOTAL_LAPS);
    small(1, 35, 8, "LAP", HC_WHITE);
    put(0, 29, 18, 150 + lap * 10, 50, 10, 20, HC_LAP);
    put(0, 39, 18, 240, 50, 10, 20, HC_LAP);
    put(0, 49, 18, 150 + TOTAL_LAPS * 10, 50, 10, 20, HC_LAP);
    int y = 41, rows = g_game.num_laps;
    for (int i = 0; i <= rows && i < TOTAL_LAPS; i++, y += 11) {
        int32_t v = (i < rows) ? g_game.laps[i] : g_game.lap_ticks;
        sprintf(b, "%d", i + 1);
        small(1, 12, y, b, (i < rows && v == g_game.best_lap) ? HC_GOLD : HC_WHITE);
        time_digits(1, 21, y, v);
    }

    /* top middle: time left, rev counter, speed */
    int32_t sec = clampi((g_game.timer + 59) / 60, 0, 99);
    if (!(sec <= 10 && g_game.mode == MODE_RACING && (g_game.tick & 16))) clock_digits(0, 145, 8, (int)sec);
    draw_tach();
    speed_digits(0, 129, 48, V_TO_MPH(p->v));
    put(0, 160, 48, 196, 40, 16, 10, HC_MPH);
    if (g_game.manual) sprintf(b, "%d", (int)p->gear + 1); else strcpy(b, "AT");
    small(0, g_game.manual ? 182 : 179, 49, b, g_game.manual ? HC_RED : HC_WHITE);

    /* top right: position, cars around us, map */
    small(1, 254, 8, "POSITION", HC_WHITE);
    sprintf(b, "%d/%d", (int)g_game.rank, TOTAL_CARS);
    position_digits(0, 312 - (int)strlen(b) * 15, 18, b);
    draw_radar();
    draw_map();
    if (g_game.show_fps) {
        sprintf(b, "%d FPS", (int)g_game.fps);
        small(0, 12, 218, b, HC_WHITE);
    }
}

static void draw_banner(void) {
    switch (g_game.banner) {
    case BANNER_ROLLING: case BANNER_3: case BANNER_2: case BANNER_1: {
        int x = 320 - ((320 - (int)g_game.countdown) * 9) / 4;          /* runs through from right to left */
        if (x < 320 && x > -240) put(1, x, 118, 0, 70, 240, 27, HC_ROLLING);
        if (g_game.banner == BANNER_ROLLING) medium_mid(0, 96, "AUTO DRIVE", HC_GOLD);
        else put(0, 140, 84, 98 + (g_game.banner - BANNER_3) * 41, 223, 41, 30, HC_GO);
        break;
    }
    case BANNER_GO:
        put(0, 111, 72, 0, 197, 98, 59, HC_GO);
        break;
    case BANNER_JACKPOT: {
        char b[24];
        sprintf(b, "%s  %d SECONDS", g_game.reel_paid == 7 ? "THREE SEVENS!" : "THREE BARS!", (int)g_game.reel_paid);
        medium_mid(0, 72, "JACKPOT!!", (g_game.banner_timer & 8) ? HC_GOLD : HC_RED);
        small_mid(0, 94, b, HC_WHITE);
        break;
    }
    case BANNER_TIME_EXT: case BANNER_FINAL_LAP:
        if (g_game.banner_timer & 8 || g_game.banner_timer > 60)
            medium_mid(0, 72, g_game.banner == BANNER_FINAL_LAP ? "FINAL LAP!!" : "TIME EXTENSION!!", HC_GOLD);
        if (g_game.banner_lap > 0) {
            time_digits(0, 139, 92, g_game.banner_lap);
            if (g_game.banner_lap == g_game.best_lap) small_mid(0, 104, "BEST LAP", HC_GOLD);
        }
        break;
    }
}

static void draw_title(void) {
    char b[40], t[16];
    int blink = (g_game.tick & 63) < 44;
    put(0, 32, 22, 0, 97, 256, 64, HC_TITLE);
    small_mid(0, 90, "FAN-MADE RACING ENGINE", HC_WHITE);
    if (blink) medium_mid(0, 142, "PRESS START", HC_GOLD);

    small(0, 100, 168, "AUTOMATIC", g_game.manual ? HC_WHITE : HC_GOLD);
    small(0, 178, 168, "MANUAL", g_game.manual ? HC_GOLD : HC_WHITE);
    small(0, g_game.manual ? 168 : 90, 168, ">", HC_RED);
    if (g_game.record_lap) {
        lap_time(t, g_game.record_lap);
        if (g_game.record_race) {
            char r[16];
            lap_time(r, g_game.record_race);
            sprintf(b, "BEST LAP %s  RACE %s", t, r);
        } else sprintf(b, "BEST LAP %s", t);
        small_mid(0, 182, b, HC_GREEN);
    }
    small_mid(0, 204, "X GAS   SQUARE BRAKE   TRIANGLE VIEW", HC_CYAN);
    small_mid(0, 215, "L1/R1 GEARS   CIRCLE MUSIC   START PAUSE", HC_CYAN);
    box(3, 32, 165, 256, g_game.record_lap ? 28 : 15, 0x000810, 1);
    box(3, 32, 202, 256, 25, 0x000810, 1);
}

static void draw_results(void) {
    char b[40], t[16];
    medium_mid(0, 66, "GOAL!!", HC_GOLD);
    int32_t sum = 0;
    for (int i = 0; i < g_game.num_laps; i++) sum += g_game.laps[i];
    sprintf(b, "%d", (int)g_game.rank);
    small(0, 92, 98, "FINAL POSITION", HC_WHITE);
    position_digits(0, 196, 85, b);
    lap_time(t, sum);
    small(0, 92, 118, "TOTAL TIME", HC_WHITE); small(0, 184, 118, t, HC_WHITE);
    lap_time(t, g_game.best_lap);
    small(0, 92, 130, "BEST LAP", HC_WHITE); small(0, 184, 130, t, HC_GOLD);
    if (g_game.race_ticks == g_game.record_race) small_mid(0, 144, "BEST RACE SO FAR!", HC_GREEN);
    if (g_game.mode_ticks > 90 && (g_game.tick & 32)) small_mid(0, 158, "PRESS START", HC_WHITE);
    box(3, 80, 62, 160, 110, 0x000810, 1);
}

void hud_draw(void) {
    if (g_game.mode == MODE_ATTRACT) {
        draw_title();
    } else {
        draw_race_panels();
        if (g_game.paused) {
            medium_mid(0, 88, "PAUSE", HC_WHITE);
            small_mid(0, 112, "START  CARRY ON", HC_WHITE);
            small_mid(0, 124, "SELECT  LEAVE THE RACE", HC_WHITE);
            box(3, 80, 82, 160, 58, 0x000810, 1);
        } else if (g_game.mode == MODE_FINISH) {
            draw_results();
        } else if (g_game.mode == MODE_GAMEOVER) {
            medium_mid(0, 80, "GAME OVER", HC_RED);
            if (g_game.mode_ticks > 90 && (g_game.tick & 32)) small_mid(0, 104, "PRESS START", HC_WHITE);
        } else {
            draw_banner();
        }
    }
    /* first in every layer: the page the lettering is on, which also sets how see-through boxes mix */
    for (int i = 0; i < HUD_LAYERS; i++) {
        DR_TPAGE *t = (DR_TPAGE *)render_alloc(sizeof(DR_TPAGE));
        if (!t) return;
        setDrawTPage(t, 1, 0, HUD_TPAGE(0));
        addPrim(render_hud_ot(i), t);
    }
}

void hud_loading(void) {
    for (int i = 0; i < 2; i++) {
        render_begin_frame();
        put(0, 32, 80, 0, 97, 256, 64, HC_TITLE);
        small_mid(0, 160, "NOW LOADING", HC_WHITE);
        DR_TPAGE *t = (DR_TPAGE *)render_alloc(sizeof(DR_TPAGE));
        setDrawTPage(t, 1, 0, HUD_TPAGE(0));
        addPrim(render_hud_ot(0), t);
        render_end_frame();
    }
}
