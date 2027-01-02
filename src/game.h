#ifndef GAME_H
#define GAME_H

#include <stdint.h>
#include <stddef.h>
#include <psxgpu.h>
#include <psxgte.h>
#include <psxspu.h>
#include <psxcd.h>
#include <psxetc.h>
#include <psxapi.h>
#include <psxpad.h>

#define SCREEN_W        320
#define SCREEN_H        240

#define WORLD_SCALE     16      /* 1 m = 16 units */
#define CAR_SCALE       128     /* 1 m = 128 units in the car models */
#define NUM_NODES       128
#ifndef NUM_RIVALS
#define NUM_RIVALS      39      /* the arcade races 40 cars */
#endif
#define TOTAL_CARS      (NUM_RIVALS + 1)
#define TOTAL_LAPS      8
#define NUM_LIVERIES    8

#define SKY_VRAM_X      320
#define SKY_VRAM_Y      256
#define HUD_VRAM_X      640
#define HUD_VRAM_Y      256

/* -------------------------------------------------------------------------
 * COURSE0.BIN, as written by tools/bake_psx_assets.py
 * ------------------------------------------------------------------------- */
typedef struct {
    int16_t x, y, z;        /* WORLD_SCALE, Y down */
    int16_t tx, ty, tz;     /* 4096 = 1.0, forward */
    int16_t rx, ry, rz;     /* right */
    int16_t ux, uy, uz;     /* up */
    int16_t bank;           /* 4096 = 1 rad */
    int16_t yaw;            /* 0..4095 = one turn */
    int16_t wall_l, wall_r; /* WORLD_SCALE */
    int16_t road_l, road_r;
    int16_t seg_len;
    int16_t turn;           /* how much the road turns over the next three nodes, 1/8192 turn, negative = left */
} TrackNode;                /* 40 bytes */

/* Corners in PS1 order (0 1 / 2 3); a triangle repeats corner 2. The loader rearranges the words after v[] so that
   they can be copied straight into a drawing packet. */
typedef struct {
    uint16_t v[4];
    uint32_t uv0;           /* u0 v0 clut */
    uint32_t uv1;           /* u1 v1 tpage */
    uint32_t uv23;          /* u2 v2, u3 v3 */
    uint32_t rgbc;          /* colour and GP0 command */
    uint32_t win;           /* texture window (0 = none), layer << 24, flags << 28 */
} Poly;                     /* 28 bytes */
#define PF_TEX      0x10000000u
#define PF_CUT      0x20000000u
#define PF_CULL     0x40000000u
#define PF_GLASS    0x80000000u
#define POLY_LAYER(w) (((w) >> 24) & 15)
enum { LAYER_GROUND = 0, LAYER_ROAD, LAYER_SOLID, LAYER_PAINT, LAYER_CUTOUT };

typedef struct {
    uint32_t num_verts, num_polys, vert_off, poly_off;
} CarMeshDesc;

typedef struct {
    uint16_t tpage, clut;
    uint8_t  u, v, w, h;    /* w, h: 0 means 256 */
} Sprite;
enum { SPR_SMOKE = 0, SPR_SPARK, SPR_SHADOW, SPR_PEAK, SPR_CARS };
#define FAR_VIEWS   7       /* small pictures of each opponent, 0 to 90 degrees */
#define CONE_MESH   9
/* Scenery that moves: models after the cone, 1/64 m, in the order of PROP_MODELS in tools/psx_world.py */
enum { PROP_WHEEL = 10, PROP_DICE, PROP_BILLBOARD, PROP_SIGN = PROP_BILLBOARD + 3, PROP_NUMBER = PROP_SIGN + 3,
       PROP_CREW = PROP_NUMBER + 40, PROP_REEL = PROP_CREW + 30 };
#define REEL_STEPS  64

typedef struct {
    char     magic[4];      /* "DCR1" */
    uint32_t num_nodes, num_wverts, num_wpolys, num_cars, chk_node, sky_clut;
    uint32_t off_nodes, off_wverts, off_wpolys, off_pvsoff, off_pvsids, off_cdesc, off_cverts, off_cpolys,
             off_sprites, off_hudcluts, off_ground;
} CourseHeader;

typedef struct {
    uint8_t            *raw;
    const CourseHeader *hdr;
    const TrackNode    *nodes;
    const SVECTOR      *wverts;
    const Poly         *wpolys;
    const uint32_t     *pvs_off;
    const uint16_t     *pvs_ids;
    const CarMeshDesc  *car_descs;
    const SVECTOR      *car_verts;
    const Poly         *car_polys;
    const Sprite       *sprites;
    const uint16_t     *hud_cluts;
    const int8_t       *ground;         /* see track.c */
    int32_t             chk_node;
} CourseData;

/* Palettes of the dashboard sheet */
enum { HC_WHITE = 0, HC_GOLD, HC_GREEN, HC_RED, HC_CYAN, HC_PARTS, HC_TITLE, HC_POS, HC_TIME, HC_MPH, HC_TIMER, HC_LAP,
       HC_ROLLING, HC_GO, HC_TACH };

/* Order of the clips in SFX.BIN */
enum {
    SFX_ENGINE = 0, SFX_SCREECH, SFX_GENTLEMEN, SFX_THREE, SFX_TWO, SFX_ONE, SFX_GO, SFX_TIME_EXT, SFX_FINAL_LAP,
    SFX_VICTORY, SFX_GAMEOVER, SFX_ARE_YOU_OK, SFX_WALL_HIT, SFX_CRASH_ROLL, SFX_CONE_HIT, SFX_OFF_TRACK, SFX_GREAT_DRV,
    SFX_COUNT
};

enum { MODE_ATTRACT = 0, MODE_COUNTDOWN, MODE_RACING, MODE_FINISH, MODE_GAMEOVER };
enum { CAM_BUMPER = 0, CAM_ROOF, CAM_CHASE, CAM_FAR, CAM_COUNT };
enum { BANNER_NONE = 0, BANNER_ROLLING, BANNER_3, BANNER_2, BANNER_1, BANNER_GO, BANNER_TIME_EXT, BANNER_FINAL_LAP, BANNER_JACKPOT };

/* -------------------------------------------------------------------------
 * Game state. All integers; one physics step per vertical blank (60 Hz).
 *   s      place on the course, 65536 = one node (about 12.1 m), 128 nodes a lap
 *   lat    sideways from the centre line, 4096 = 1 m, positive = right
 *   v      speed, 25600/268 = 1 mph: 74 << 8 is 198 mph
 * tools/playtest.lua reads this struct as an array of 32-bit words: keep its table in step.
 * ------------------------------------------------------------------------- */
#define FP(x)           ((int32_t)(x) * 256)
#define TRACK_LEN_FP    (NUM_NODES << 16)
#define V_TO_MPH(v)     (((v) * 268) / 25600)

typedef struct {
    int32_t s, lat, v, vl;  /* vl: sideways speed, lat units per tick */
    int32_t drift;          /* tail out, degrees << 4, negative = nose left */
    int32_t brake_time, corner_time, swerve;
    int32_t crash_t, crash_dir, crash_wait;     /* crash_t: ticks into a roll, 0 = driving */
    int32_t knocks, knock_wait;
    int32_t spark_t, spark_side;
    int32_t gear, rpm;      /* gear 0..3; rpm in % << 4 */
    int32_t shift_kick;     /* ticks since a downshift that may unsettle the tail */
    int32_t draft;          /* 0..60, slipstream building up */
    int32_t on_grass, off_grass_t, skidding, braking, scraping;
    int32_t lap;            /* 0 until the start line is crossed */
    int32_t yaw, roll, pitch;   /* how the body sits, 1/4096 turn << 4 */
    int32_t jolt;               /* ticks left of a blow */
} PlayerCar;

typedef struct {
    int32_t s, lat, v, base_v;
    int32_t lap;
    int16_t target_lat, cooldown;
    int16_t livery, yaw;
    int16_t roll, hit;          /* leaning; ticks left of swinging after a blow */
} RivalCar;

typedef struct { int32_t s, lat, v; int16_t vl, t; } ConeState;     /* t: ticks since it was hit, 0 = standing */
#define NUM_CONES   13
#define CONE_FLIGHT 54
#define CRASH_LEN   96

typedef struct {
    int32_t mode;               /* 0 */
    int32_t cam_view;
    int32_t manual;
    int32_t music_on;
    int32_t show_fps;
    int32_t frame_count;        /* 5 */
    int32_t tick;
    int32_t fps;
    int32_t countdown;          /* ticks until GO */
    int32_t timer;              /* ticks of race time left */
    int32_t race_ticks;         /* 10 */
    int32_t lap_ticks;
    int32_t best_lap;
    int32_t banner, banner_timer;
    int32_t rank;               /* 15 */
    int32_t leader_node;
    int32_t paused;
    int32_t chk_passed;
    int32_t banner_lap;         /* lap time shown under TIME EXTENSION */
    int32_t mode_ticks;         /* 20: ticks since the mode began */
    int32_t num_laps;
    int32_t laps[TOTAL_LAPS];   /* 22 */
    int32_t record_lap, record_race;        /* 30: best since power on */
    int32_t demo;               /* 32: driven by the computer */
    int32_t test_view;          /* 33: tools only, 1 = leave the camera view alone in the demo */
    PlayerCar p;                /* 34 */
    RivalCar  rivals[NUM_RIVALS];
    ConeState cones[NUM_CONES];
    int16_t   reel[3];          /* slot machine: position of each reel, 0..63 */
    int16_t   reels_stopped;    /* 0..3 */
    int16_t   reel_paid;        /* seconds won in this race */
    int8_t    order[5];         /* the first five cars, -1 = the player */
} GameState;

typedef struct {
    int16_t steer;              /* -256..256 */
    uint8_t throttle, brake;
    uint8_t shift_up, shift_dn;
    uint8_t start, ok, cam, select, music, left, right;
} InputState;

typedef struct {                /* a place on the course */
    int32_t px, py, pz;         /* 1/4096 m */
    int32_t tx, ty, tz, rx, ry, rz, ux, uy, uz;     /* 16384 = 1.0 */
    int32_t yaw;                /* 1/4096 turn << 4 */
} Spot;

extern CourseData g_course;
extern GameState  g_game;
extern const int16_t g_cone_spots[NUM_CONES][2];

static inline int32_t fx_sin(int32_t a4096) { return isin(a4096 & 4095); }
static inline int32_t fx_cos(int32_t a4096) { return icos(a4096 & 4095); }
static inline int32_t clampi(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int32_t absi(int32_t v) { return v < 0 ? -v : v; }
static inline int32_t wrap_ds(int32_t ds) {         /* shortest way round the course */
    ds &= TRACK_LEN_FP - 1;
    return ds >= TRACK_LEN_FP / 2 ? ds - TRACK_LEN_FP : ds;
}

/* main.c */
int cd_read_file_alloc(const char *path, uint8_t **out_buf, uint32_t *out_size);
int cd_open_file(const char *path, CdlFILE *out_file);
int cd_read_sectors(int lba, void *dst, int num_sectors);

/* render.c */
#define HUD_LAYERS 4
void render_init(void);
int  render_load_vram_from_cd(void);
void render_prepare_course(void);
void render_begin_frame(void);
void render_scene(void);
void render_end_frame(void);
void render_reset_effects(void);
void render_puff(int32_t s, int32_t lat, int32_t v, int kind);     /* v: speed of the car that makes it */
uint32_t *render_hud_ot(int layer);             /* 0 = in front */
uint8_t  *render_alloc(int bytes);
int32_t   crash_lift(int32_t t);
int       slot_machine_ahead(void);              /* close enough to play it */

/* track.c */
void    track_spot(int32_t s, int32_t lat, Spot *o);
int32_t track_bend(int32_t s);                  /* 1/512 turn over three nodes, negative = left */
void    track_limits(int32_t s, int32_t *wall_l, int32_t *wall_r, int32_t *road_l, int32_t *road_r);   /* 1/16 m */

/* physics.c */
void game_init_attract(void);
void game_start_race(void);
void game_tick(const InputState *in);

/* hud.c */
void hud_draw(void);
void hud_loading(void);

/* audio.c */
void audio_init(void);
void audio_find_music(void);
int  audio_load_sfx_from_cd(void);
void audio_play(int sfx_id, int vol);           /* effect, volume 0..127 */
void audio_voice(int sfx_id);                   /* announcer: one at a time, the music steps back */
void audio_quiet(void);                         /* stop engine, tyres, announcer */
void audio_update(int racing);                  /* once per tick */
void audio_start_music(void);
void audio_stop_music(void);
void audio_pause_music(int paused);
int32_t audio_music_sectors(void);              /* sectors of the song played so far, -1 = not known yet */

#endif /* GAME_H */
