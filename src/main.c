#include "game.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

CourseData g_course;
GameState  g_game;

static uint8_t  s_pad_buf[2][34];
static uint16_t s_prev_btn = 0xFFFF;
static volatile int32_t s_vsyncs = 0;

static void vsync_cb(void) { s_vsyncs++; }

/* ------------------------------------------------------------------------------------------------- disc */
int cd_open_file(const char *path, CdlFILE *out_file) {
    for (int attempt = 0; attempt < 8; attempt++) {
        if (CdSearchFile(out_file, path)) return 1;
        printf("CD: %s not found, attempt %d (error %d)\n", path, attempt + 1, (int)CdIsoError());
        for (int i = 0; i < 10; i++) VSync(0);          /* the drive may still be busy with the last command */
    }
    return 0;
}

int cd_read_sectors(int lba, void *dst, int num_sectors) {
    for (int attempt = 0; attempt < 4; attempt++) {
        CdlLOC loc;
        CdIntToPos(lba, &loc);
        CdControl(CdlSetloc, &loc, NULL);
        CdRead(num_sectors, (uint32_t *)dst, CdlModeSpeed);
        if (CdReadSync(0, NULL) >= 0) return 1;
        printf("CD: read error at sector %d, attempt %d\n", lba, attempt + 1);
    }
    return 0;
}

int cd_read_file_alloc(const char *path, uint8_t **out_buf, uint32_t *out_size) {
    CdlFILE cf;
    if (!cd_open_file(path, &cf)) return 0;
    int nsec = (cf.size + 2047) / 2048;
    uint8_t *buf = (uint8_t *)malloc((size_t)nsec * 2048);
    if (!buf) {
        printf("CD: no memory for %s (%d bytes)\n", path, nsec * 2048);
        return 0;
    }
    if (!cd_read_sectors(CdPosToInt(&cf.pos), buf, nsec)) {
        free(buf);
        return 0;
    }
    *out_buf  = buf;
    *out_size = (uint32_t)cf.size;
    return 1;
}

static int load_course(void) {
    uint32_t size = 0;
    if (!cd_read_file_alloc("\\COURSE0.BIN;1", &g_course.raw, &size)) return 0;
    const CourseHeader *h = (const CourseHeader *)g_course.raw;
    if (memcmp(h->magic, "DCR1", 4) != 0) {
        printf("COURSE0: wrong format\n");
        return 0;
    }
#define AT(type, off) ((const type *)(g_course.raw + h->off))
    g_course.hdr       = h;
    g_course.nodes     = AT(TrackNode, off_nodes);
    g_course.wverts    = AT(SVECTOR, off_wverts);
    g_course.wpolys    = AT(Poly, off_wpolys);
    g_course.pvs_off   = AT(uint32_t, off_pvsoff);
    g_course.pvs_ids   = AT(uint16_t, off_pvsids);
    g_course.car_descs = AT(CarMeshDesc, off_cdesc);
    g_course.car_verts = AT(SVECTOR, off_cverts);
    g_course.car_polys = AT(Poly, off_cpolys);
    g_course.sprites   = AT(Sprite, off_sprites);
    g_course.hud_cluts = AT(uint16_t, off_hudcluts);
    g_course.ground    = AT(int8_t, off_ground);
#undef AT
    g_course.chk_node  = (int32_t)h->chk_node;
    render_prepare_course();
    return 1;
}

/* ------------------------------------------------------------------------------------------- controller */
static void read_pad(InputState *in) {
    memset(in, 0, sizeof(*in));
    const PADTYPE *pad = (const PADTYPE *)s_pad_buf[0];
    if (pad->stat != 0) { s_prev_btn = 0xFFFF; return; }

    uint16_t btn = pad->btn;                                /* 0 = pressed */
    uint16_t down = (uint16_t)~btn, edge = (uint16_t)(down & s_prev_btn);
    s_prev_btn = btn;

    if (pad->type == PAD_ID_ANALOG || pad->type == PAD_ID_ANALOG_STICK) {
        /* fine control near the middle, full lock a little before the end of the stick */
        int32_t x = (int32_t)pad->ls_x - 128, a = absi(x) - 16;
        if (a > 0) {
            if (a > 96) a = 96;
            int32_t st = (a * 96 + a * a) / 72;             /* 256 at a = 96 */
            in->steer = (int16_t)(x < 0 ? -st : st);
        }
    }
    if (down & PAD_LEFT)  in->steer = -256;
    if (down & PAD_RIGHT) in->steer = 256;

    if (down & (PAD_CROSS | PAD_R2))  in->throttle = 255;
    if (down & (PAD_SQUARE | PAD_L2)) in->brake = 255;
    in->shift_up = (edge & (PAD_R1 | PAD_UP)) != 0;
    in->shift_dn = (edge & (PAD_L1 | PAD_DOWN)) != 0;
    in->start    = (edge & PAD_START) != 0;
    in->ok       = (edge & PAD_CROSS) != 0;
    in->cam      = (edge & PAD_TRIANGLE) != 0;
    in->select   = (edge & PAD_SELECT) != 0;
    in->music    = (edge & PAD_CIRCLE) != 0;
    in->left     = (edge & PAD_LEFT) != 0;
    in->right    = (edge & PAD_RIGHT) != 0;
}

#ifdef PROFILE
extern uint32_t g_prof[8];
void prof_init(void);
void prof_mark(int i);
#define PROF(i) prof_mark(i)
#else
#define PROF(i)
#endif

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    render_init();
    CdInit();
    audio_init();
    InitPAD(s_pad_buf[0], 34, s_pad_buf[1], 34);
    StartPAD();
    ChangeClearPAD(0);
    VSyncCallback(vsync_cb);

    /* pictures first, so that the title is on screen while the rest loads */
    if (!render_load_vram_from_cd()) printf("ERROR: TEX.BIN not loaded\n");
    hud_loading();
    if (!audio_load_sfx_from_cd()) printf("ERROR: SFX.BIN not loaded\n");
    if (!load_course()) {
        printf("ERROR: COURSE0.BIN not loaded\n");
        for (;;) VSync(0);
    }

    game_init_attract();
    audio_find_music();
    printf("READY\n");
#ifdef PROFILE
    prof_init();
#endif

    int32_t last = s_vsyncs, fps_from = s_vsyncs, frames = 0;
    for (;;) {
        InputState in;
        read_pad(&in);
#ifdef AUTOTEST                         /* drives a race by itself and reports the speed */
        if (g_game.mode == MODE_ATTRACT && g_game.mode_ticks > 30) { in.start = 1; g_game.music_on = 0; }
        if (g_game.mode == MODE_RACING) g_game.demo = 1;
#endif
        PROF(6);

        /* one physics step for every screen refresh since the last picture */
        int32_t now = s_vsyncs, steps = now - last;
        last = now;
        steps = clampi(steps, 1, 4);
        for (int32_t k = 0; k < steps; k++) {
            game_tick(&in);
            in.start = in.ok = in.cam = in.select = in.music = in.left = in.right = in.shift_up = in.shift_dn = 0;
        }

        PROF(0);
        render_begin_frame();
        render_scene();
        hud_draw();
        PROF(1);
        render_end_frame();

        g_game.frame_count++;
        frames++;
        if (s_vsyncs - fps_from >= 60) {
            g_game.fps = (frames * 60 + 30) / (s_vsyncs - fps_from);
#ifdef PRINT_FPS
            printf("FPS=%d mode=%d node=%d mph=%d rank=%d\n", (int)g_game.fps, (int)g_game.mode,
                   (int)(g_game.p.s >> 16), (int)V_TO_MPH(g_game.p.v), (int)g_game.rank);
#endif
#ifdef PROFILE
            printf("PROF node %3d fps %2d  rules %3d sky+hud %3d course %3d near %3d player %3d rivals %3d wait %3d  GPU %3d\n",
                   (int)(g_game.p.s >> 16), (int)g_game.fps, (int)g_prof[0] / (int)frames, (int)g_prof[1] / (int)frames,
                   (int)g_prof[2] / (int)frames, (int)g_prof[3] / (int)frames, (int)g_prof[4] / (int)frames,
                   (int)g_prof[5] / (int)frames, (int)g_prof[6] / (int)frames, (int)g_prof[7] / (int)frames);
            memset(g_prof, 0, sizeof(g_prof));
#endif
            frames = 0;
            fps_from = s_vsyncs;
        }
    }
    return 0;
}
