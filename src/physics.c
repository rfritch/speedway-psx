#include "game.h"
#include "music.h"
#include <string.h>

/* Driving, rivals and race rules. The handling was tuned against the arcade game for the 32X version of this course and
   is carried over number for number: speeds, grip and bends are in the same units, one step per vertical blank. */

#define CAR_HALF_W      15              /* 1/16 m */
#define CAR_WIDTH       30
#define CAR_LEN         (104 << 8)      /* along the course; 256 << 8 is one node */
#define ADVANCE(v)      (((v) * 27) >> 6)       /* distance per tick: v = 74 << 8 is really 198 mph */
#define COUNTDOWN_TICKS ((MUSIC_INTRO_SECTORS * 4) / 5)
#define START_BACK      (40 << 16)      /* the rolling start begins this far before the line */
#define MAX_TIMER       (99 * 60)

#define START_SECONDS       45
#define CHECKPOINT_SECONDS  7
#define LAP_SECONDS         13

const int16_t g_cone_spots[NUM_CONES][2] = {        /* pit lane entry and exit: { node * 256, 1/16 m } */
    { 28 * 256, -168 }, { 30 * 256, -172 }, { 32 * 256, -174 }, { 34 * 256, -174 }, { 36 * 256, -176 },
    { 114 * 256, -178 }, { 115 * 256 + 128, -178 }, { 117 * 256, -178 }, { 118 * 256 + 128, -178 },
    { 120 * 256, -178 }, { 121 * 256 + 128, -178 }, { 123 * 256, -178 }, { 124 * 256 + 128, -178 },
};
static const int8_t  k_lane[4] = { -120, -40, 40, 120 };
static const int16_t k_gear_top[4] = { 70, 115, 160, 215 };     /* mph at the red line */

static int32_t s_wall_cd, s_voice_cd, s_music_wait;
static int32_t s_ending_rank;

static inline int32_t approach(int32_t v, int32_t target, int32_t step) {
    if (v < target) { v += step; return v > target ? target : v; }
    v -= step;
    return v < target ? target : v;
}

/* A blow: shakes car and camera */
static void jolt(int32_t ticks) { if (g_game.p.jolt < ticks) g_game.p.jolt = ticks; }

/* ------------------------------------------------------------------------------------------------ rivals */
/* The cars in the order they lie along the track, so that each only has to look at the few in front of it */
static uint8_t s_along[NUM_RIVALS];

static void init_rivals(int32_t from) {
    for (int i = 0; i < NUM_RIVALS; i++) {
        RivalCar *c = &g_game.rivals[i];
        int32_t s = from + (((i < 10) ? 240 + i * 200 : 2240 + (i - 9) * 440) << 8);
        c->lap = 0;
        if (s >= TRACK_LEN_FP) { s -= TRACK_LEN_FP; c->lap = 1; }
        c->s = s;
        c->target_lat = k_lane[(i * 3 + 2) & 3];
        c->lat = FP(c->target_lat);
        c->v = FP(46);
        c->base_v = FP(50) + (i * 235 * 18) / (NUM_RIVALS - 1);
        c->cooldown = (int16_t)(120 + i * 37);
        c->livery = (int16_t)(i % NUM_LIVERIES);
        c->yaw = c->roll = c->hit = 0;
        s_along[i] = (uint8_t)i;
    }
}

static int lane_is_free(int self, int32_t s, int32_t lat) {
    int32_t d = wrap_ds(g_game.p.s - s) >> 8, l = (g_game.p.lat >> 8) - lat;
    if (d > -230 && d < 260 && l > -40 && l < 40) return 0;
    for (int k = 0; k < NUM_RIVALS; k++) {
        if (k == self) continue;
        d = wrap_ds(g_game.rivals[k].s - s) >> 8;
        l = g_game.rivals[k].target_lat - lat;
        if (d > -230 && d < 260 && l > -40 && l < 40) return 0;
    }
    return 1;
}

static void sort_along(void) {
    for (int i = 1; i < NUM_RIVALS; i++) {              /* hardly anything moves from one tick to the next */
        uint8_t c = s_along[i];
        int32_t s = g_game.rivals[c].s;
        int k = i;
        for (; k > 0 && g_game.rivals[s_along[k - 1]].s > s; k--) s_along[k] = s_along[k - 1];
        s_along[k] = c;
    }
}

static void step_rivals(int racing, int32_t pace) {
    const PlayerCar *p = &g_game.p;
    sort_along();
    for (int n = 0; n < NUM_RIVALS; n++) {
        int r = s_along[n];
        RivalCar *c = &g_game.rivals[r];
        int32_t bend = track_bend(c->s), ab = absi(bend), lat = c->lat >> 8;
        int32_t want = racing ? c->base_v : pace;
        int32_t corner = FP(70) - ab * 90;
        if (racing && want > corner) want = corner;

        /* the nearest car ahead in the same lane */
        int32_t gap = 420, lead_v = 0;
        int32_t l = (p->lat >> 8) - lat, d = wrap_ds(p->s - c->s) >> 8;
        if (l > -34 && l < 34 && d > 0 && d < gap) { gap = d; lead_v = p->v; }
        for (int i = 1, k = n; i < NUM_RIVALS; i++) {
            if (++k == NUM_RIVALS) k = 0;
            const RivalCar *o = &g_game.rivals[s_along[k]];
            d = wrap_ds(o->s - c->s) >> 8;
            if (d >= gap || d < -40) break;
            l = (o->lat >> 8) - lat;
            if (l <= -34 || l >= 34 || d <= 0) continue;
            gap = d; lead_v = o->v;
            break;
        }
        c->cooldown--;
        int blocked = (gap < 420 && lead_v < want);
        if (blocked && gap < 230) {
            int32_t m = lead_v - ((gap < 150) ? FP(3) : 0);
            if (m < 0) m = 0;
            if (want > m) want = m;
        }
        if (racing && c->cooldown <= 0 && (blocked || c->cooldown < -400)) {
            int lane = 0;
            while (lane < 3 && c->target_lat > k_lane[lane]) lane++;
            int side = ((r + (c->s >> 17)) & 1) ? 1 : -1;
            for (int k = 0; k < 2; k++, side = -side) {
                int nl = lane + side;
                if (nl < 0 || nl > 3 || !lane_is_free(r, c->s, k_lane[nl])) continue;
                c->target_lat = k_lane[nl];
                break;
            }
            c->cooldown = 110;
        }

        c->v = approach(c->v, want, c->v > want ? 170 : 60);
        c->s += ADVANCE(c->v);
        if (c->s >= TRACK_LEN_FP) { c->s -= TRACK_LEN_FP; c->lap++; }

        int32_t wl, wr, rl, rr, t = c->target_lat;
        track_limits(c->s, &wl, &wr, &rl, &rr);
        t = clampi(t, rl + CAR_HALF_W + 4, rr - CAR_HALF_W - 4);
        int32_t rate = 24 + (absi((t << 8) - c->lat) >> 5);     /* ease out of a lane change */
        if (rate > 170) rate = 170;
        int32_t was = c->lat;
        c->lat = approach(c->lat, t << 8, rate);
        /* nose into the bend and into the lane change */
        int32_t yaw = (c->lat - was) * 3 + clampi((bend * (c->v >> 8)) >> 4, -500, 500);
        c->yaw += (int16_t)((yaw - c->yaw) >> 3);
        c->roll += (int16_t)((clampi(-yaw, -420, 420) - c->roll) >> 3);     /* leans out of the bend */
        if (c->hit > 0) c->hit--;
    }
}

/* The slot machine over the back straight, exactly as in the arcade program: the reels turn at a half, one and two steps
   a tick; each press of START lets the next one run on to a multiple of four and stop. Three sevens (position 0) are
   worth 7 seconds, three BARs (32) 5 seconds, once a race. */
static void step_reels(void) {
    int16_t *r = g_game.reel;
    for (int k = 0; k < 3; k++) {
        if (g_game.reels_stopped > k && (r[k] & 3) == 0) continue;
        if (k == 0) r[0] += g_game.tick & 1; else r[k] += k;
        r[k] &= REEL_STEPS - 1;
    }
    if (g_game.mode != MODE_RACING || g_game.reels_stopped < 3 || g_game.reel_paid) return;
    if ((r[2] & 3) || r[0] != r[1] || r[1] != r[2] || (r[0] != 0 && r[0] != 32)) return;
    g_game.reel_paid = (r[0] == 0) ? 7 : 5;
    g_game.timer += g_game.reel_paid * 60;
    g_game.banner = BANNER_JACKPOT; g_game.banner_timer = 120;
    audio_voice(SFX_TIME_EXT);
}

/* Cars touching: they push each other apart instead of passing through */
static void step_contacts(void) {
    PlayerCar *p = &g_game.p;
    int32_t draft = 0;
    for (int r = 0; r < NUM_RIVALS; r++) {
        RivalCar *c = &g_game.rivals[r];
        int32_t ds = wrap_ds(c->s - p->s), dl = (c->lat - p->lat) >> 8;
        int32_t as = absi(ds), al = absi(dl);
        if (ds > (90 << 8) && ds < (430 << 8) && al < 24 && c->v > FP(34)) draft = 1;
        if (as >= CAR_LEN || al >= CAR_WIDTH || (p->crash_t > 0 && p->crash_t <= 80)) continue;

        int beside = (CAR_WIDTH - al <= ((CAR_LEN - as) * 3) >> 10);
        /* the blow itself, not the rubbing or pushing that follows */
        int fresh = (p->knock_wait == 0 && (beside || absi(p->v - c->v) > FP(3)));
        p->spark_side = (dl >= 0) ? 1 : -1;
        if (p->spark_t < 7) p->spark_t = 7;
        if (fresh) { p->knocks++; p->knock_wait = 40; p->spark_t = 18; c->hit = 40; jolt(16); }
        if (s_wall_cd == 0 && g_game.mode != MODE_ATTRACT) { audio_play(SFX_WALL_HIT, fresh ? 120 : 64); s_wall_cd = 22; }
        int32_t over_l = CAR_WIDTH - al, over_s = ((CAR_LEN - as) * 3) >> 10;
        if (over_l <= over_s) {
            /* side by side: push both cars apart, a little every tick so that nothing jumps */
            int32_t dir = (dl >= 0) ? 1 : -1, half = over_l * 128;
            if (half > 320) half = 320;
            p->lat -= dir * half;
            c->lat += dir * half;
            if (p->vl * dir > 0) p->vl = -(p->vl >> 1);
            p->vl -= dir * (fresh ? 190 : 24);
            if (fresh) c->lat += dir * 500;
            p->v -= p->v >> 8;
        } else {
            int32_t part = CAR_LEN - as;
            if (part > 6 << 8) part = 6 << 8;
            if (ds >= 0) {              /* we ran into the back of them: trade speed */
                if (p->v > c->v) { int32_t v = c->v; c->v = v + ((p->v - v) >> 1) + FP(2); p->v = v - FP(1); }
                c->s += part;
            } else {                    /* they ran into us */
                if (c->v > p->v) { int32_t v = p->v; p->v = v + ((c->v - v) >> 1); c->v = v - FP(1); }
                c->s -= part;
            }
        }
        if (p->v < 0) p->v = 0;
        if (c->v < 0) c->v = 0;
        if (c->s < 0) { c->s += TRACK_LEN_FP; c->lap--; }
        if (c->s >= TRACK_LEN_FP) { c->s -= TRACK_LEN_FP; c->lap++; }
    }
    if (draft && p->v > FP(48)) { if (p->draft < 60) p->draft++; }
    else if (p->draft > 0) p->draft--;
}

static void rank_cars(void) {
    const PlayerCar *p = &g_game.p;
    int32_t rank = 1, mine = p->lap * NUM_NODES * 256 + (p->s >> 8), best = mine;
    int32_t leader = p->s >> 16;
    for (int r = 0; r < NUM_RIVALS; r++) {
        int32_t g = g_game.rivals[r].lap * NUM_NODES * 256 + (g_game.rivals[r].s >> 8);
        if (g > mine) rank++;
        if (g > best) { best = g; leader = g_game.rivals[r].s >> 16; }
    }
    g_game.rank = rank;
    g_game.leader_node = leader & (NUM_NODES - 1);

    /* the first five for the board at the start line, now and then */
    if ((g_game.tick & 15) == 0 || g_game.mode_ticks < 2) {
        int32_t last = 0x7FFFFFFF;
        for (int k = 0; k < 5; k++) {
            int32_t top = (mine < last) ? mine : -0x7FFFFFFF;
            int who = -1;
            for (int r = 0; r < NUM_RIVALS; r++) {
                int32_t g = g_game.rivals[r].lap * NUM_NODES * 256 + (g_game.rivals[r].s >> 8);
                if (g < last && g > top) { top = g; who = r; }
            }
            g_game.order[k] = (int8_t)who;
            last = top;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ player */
/* The demo driver: picks the clearest lane and brakes for the tight bend */
static void autopilot(int32_t bend, int32_t *steer, int *throttle, int *braking) {
    const PlayerCar *p = &g_game.p;
    int32_t ab = absi(bend), lat = p->lat >> 8, v = p->v >> 8;
    int32_t want = -40;
    *throttle = 1; *braking = 0;
    if (g_game.mode != MODE_COUNTDOWN) {
        want = ab > 6 ? -60 : -40;
        int32_t best = -100000, usual = want;
        for (int k = 0; k < 4; k++) {
            int32_t room = 900;
            for (int r = 0; r < NUM_RIVALS; r++) {
                int32_t l = (g_game.rivals[r].lat >> 8) - k_lane[k];
                if (l <= -42 || l >= 42) continue;
                int32_t d = wrap_ds(g_game.rivals[r].s - p->s) >> 8;
                if (d > -130 && d < room) room = d < 0 ? 0 : d;
            }
            int32_t score = room * 2 - absi(k_lane[k] - usual) - absi(k_lane[k] - lat);
            if (score > best) { best = score; want = (room < 900 || k != 1) ? k_lane[k] : usual; }
        }
        int32_t next = absi(track_bend(p->s + (500 << 8)));
        if (next > 24 && p->v > FP(62)) { *throttle = 0; *braking = p->v > FP(66); }
    }
    int32_t st = (want - lat) * 8 - ((p->vl * 3) >> 2);
    st -= (bend < 0 ? 1 : -1) * ((ab * v * v) >> 11);       /* hold the line against the outward push */
    *steer = clampi(st, -256, 256);
}

static void step_gears(const InputState *in, int automatic) {
    PlayerCar *p = &g_game.p;
    int32_t mph = V_TO_MPH(p->v);
#define RPM_IN(g) (256 + (mph * 84 * 16) / k_gear_top[g])
    if (automatic) {
        if (p->gear < 3 && RPM_IN(p->gear) > 92 * 16) p->gear++;
        else if (p->gear > 0 && RPM_IN(p->gear - 1) < 84 * 16) p->gear--;
    } else {
        if (in->shift_up && p->gear < 3) p->gear++;
        if (in->shift_dn && p->gear > 0) { p->gear--; p->shift_kick = 34; }
    }
    if (p->shift_kick > 0) p->shift_kick--;
    int32_t rpm = RPM_IN(p->gear);
    if (rpm > 100 * 16) rpm = 100 * 16 - ((g_game.tick & 2) ? 40 : 0);      /* on the limiter */
    p->rpm += (rpm - p->rpm) >> 2;
}

static void crash_start(int side) {
    PlayerCar *p = &g_game.p;
    p->crash_t = 1; p->crash_wait = 480; p->crash_dir = side;
    p->knocks += 4; p->knock_wait = 120;
    jolt(24);
    audio_play(SFX_CRASH_ROLL, 127);
    s_wall_cd = 90;
}

static void step_cones(void) {
    PlayerCar *p = &g_game.p;
    for (int i = 0; i < NUM_CONES; i++) {
        ConeState *c = &g_game.cones[i];
        int32_t home_s = g_cone_spots[i][0] << 8, home_l = g_cone_spots[i][1];
        if (c->t == 0) {
            int32_t ds = wrap_ds(home_s - p->s) >> 8, dl = home_l - (p->lat >> 8);
            if (ds > -46 && ds < 58 && dl > -21 && dl < 21 && p->v > FP(6) && p->crash_t == 0) {
                c->t = 1;
                c->s = home_s; c->lat = FP(home_l);
                c->v = p->v + (p->v >> 3);
                c->vl = (int16_t)(dl * 14 + (p->vl >> 1) + ((i & 1) ? 60 : -60));
                p->v -= p->v >> 5;
                audio_play(SFX_CONE_HIT, 110);
            }
        } else if (c->t < CONE_FLIGHT) {
            c->t++;
            c->s += ADVANCE(c->v); c->lat += c->vl;
            c->v -= c->v >> 6;
            if (c->s >= TRACK_LEN_FP) c->s -= TRACK_LEN_FP;
        } else {                    /* lies there until we are well past, then a marshal puts it back */
            int32_t ds = wrap_ds(c->s - p->s) >> 8;
            if (ds < -1500 || ds > 6000) c->t = 0;
        }
    }
}

static void finish_lap(void) {
    PlayerCar *p = &g_game.p;
    int32_t t = g_game.lap_ticks;
    if (g_game.num_laps < TOTAL_LAPS) g_game.laps[g_game.num_laps++] = t;
    int best = (g_game.best_lap == 0 || t < g_game.best_lap);
    if (best) g_game.best_lap = t;
    if (g_game.record_lap == 0 || t < g_game.record_lap) g_game.record_lap = t;
    g_game.banner_lap = t;
    g_game.lap_ticks = 0;
    if (p->lap >= TOTAL_LAPS) {
        g_game.mode = MODE_FINISH;
        g_game.mode_ticks = 0;
        g_game.banner = BANNER_NONE;
        p->lap++;                       /* the distance has just started again from the line */
        rank_cars();
        p->lap--;
        s_ending_rank = g_game.rank;
        if (g_game.record_race == 0 || g_game.race_ticks < g_game.record_race) g_game.record_race = g_game.race_ticks;
        audio_voice(SFX_VICTORY);
        return;
    }
    p->lap++;
    g_game.timer += LAP_SECONDS * 60;
    g_game.banner = (p->lap == TOTAL_LAPS) ? BANNER_FINAL_LAP : BANNER_TIME_EXT;
    g_game.banner_timer = 110;
    if (p->lap == TOTAL_LAPS)           audio_voice(SFX_FINAL_LAP);
    else if (best && p->lap > 2)        audio_voice(SFX_GREAT_DRV);
    else                                audio_voice(SFX_TIME_EXT);
}

static void step_player(const InputState *in, int32_t pace) {
    PlayerCar *p = &g_game.p;
    int racing = (g_game.mode == MODE_RACING), rolling = (g_game.mode == MODE_COUNTDOWN);
    int32_t bend = track_bend(p->s), ab = absi(bend);
    int32_t steer = in->steer;
    int throttle = in->throttle > 20, braking = in->brake > 20;
    int by_computer = !racing || g_game.demo;
    if (by_computer) autopilot(bend, &steer, &throttle, &braking);
    if (g_game.mode == MODE_GAMEOVER) { throttle = 0; braking = 1; }
    if (g_game.mode == MODE_FINISH && p->v > FP(52)) throttle = 0;
    if (p->crash_t > 0) { steer = 0; throttle = 0; braking = 0; }
    int hard = (steer > 200 || steer < -200);
    p->braking = braking;

    step_gears(in, by_computer || !g_game.manual);

    int32_t wl, wr, rl, rr;
    track_limits(p->s, &wl, &wr, &rl, &rr);
    int32_t lat = p->lat >> 8;
    p->on_grass = (lat < rl - 4 || lat > rr + 4);
    if (p->on_grass && racing && p->v > FP(16)) {
        if (++p->off_grass_t == 48 && s_voice_cd == 0) { audio_voice(SFX_OFF_TRACK); s_voice_cd = 360; }
    } else {
        p->off_grass_t = 0;
    }

    /* --- speed --- */
    int32_t old_v = p->v;
    int32_t top = FP(74) + ((p->draft * FP(4)) / 60);
    if (ab > 12) top = FP(76) - ab * 90;                    /* tyres scrub in the bends */
    int32_t pull = (p->v < FP(34)) ? 128 : ((p->v < FP(58)) ? 77 : 31);
    if (g_game.manual && !by_computer) {
        top += FP(1);
        if (p->rpm < 58 * 16) pull = (pull * p->rpm) / (58 * 16);       /* too high a gear */
        else pull += pull >> 3;
        int32_t red = (k_gear_top[p->gear] * 25600) / 268;
        if (top > red) top = red;
    }
    if (p->on_grass) top = FP(38);
    if (rolling) { p->v = approach(p->v, pace, 40); }
    else if (p->v > top) p->v = approach(p->v, top, p->on_grass ? 110 : 60);
    else if (throttle)   p->v = approach(p->v, top, pull);
    else                 p->v = approach(p->v, 0, 40);
    if (braking && !rolling) p->v = approach(p->v, 0, 230);

    if (steer > 200)       p->swerve = (p->swerve < 0) ? 1 : p->swerve + 1;
    else if (steer < -200) p->swerve = (p->swerve > 0) ? -1 : p->swerve - 1;
    else                   p->swerve = 0;
    if (p->crash_wait > 0) p->crash_wait--;

    /* --- steering: sideways speed builds up smoothly and bends push the car outwards --- */
    int32_t grip = (p->v > FP(25)) ? 440 : ((p->v * 440) / FP(25));
    if (p->on_grass) grip = (grip * 5) >> 3;
    int32_t want_vl = (steer * grip) >> 8;
    p->vl += (want_vl - p->vl) / 8;
    if (p->vl > -8 && p->vl < 8 && want_vl == 0) p->vl = 0;
    int32_t v = p->v >> 8;
    int32_t push = (ab * v * v) >> 10;
    if (push > 160) push = 160;
    p->lat += p->vl + ((bend < 0) ? push : -push);

    /* --- the tail steps out when braking (or dropping a gear) into a real bend, or a little after leaning on a tight
       one flat out for a long time. Never on a straight. --- */
    int into = (hard && ((steer < 0) == (bend < 0)));
    int unsettle = braking || p->shift_kick > 0;
    if (into && unsettle && ab >= 12 && p->v > FP(38)) { if (p->brake_time < 46) p->brake_time++; }
    else if (p->brake_time > 0) p->brake_time -= 2;
    if (into && ab >= 26 && p->v > FP(62)) { if (p->corner_time < 130) p->corner_time++; }
    else if (p->corner_time > 0) p->corner_time -= 3;
    int32_t slide = 0;
    if (p->brake_time > 10)       slide = 10 + (p->brake_time - 10);
    else if (p->corner_time > 96) slide = 11;
    if (slide > 38) slide = 38;
    if (steer < 0) slide = -slide;
    if (!into) slide = 0;
    /* bites quickly, and comes back quicker still when steering against it */
    int against = (p->drift < 0 && steer > 64) || (p->drift > 0 && steer < -64);
    p->drift = approach(p->drift, slide * 16, slide ? 22 : (against ? 38 : 24));
    if (p->knock_wait > 0) p->knock_wait--;
    if (p->spark_t > 0) p->spark_t--;
    if (p->jolt > 0) p->jolt--;

    /* --- rolling over: no grip, sliding away from the wall and losing speed --- */
    if (p->crash_t > 0) {
        if (p->v > FP(20)) p->v -= 90;
        p->vl = -p->crash_dir * (CRASH_LEN - p->crash_t) * 3;
        p->drift = 0;
        if (p->crash_t == 50 || p->crash_t == 80 || p->crash_t == CRASH_LEN) {      /* touches down */
            p->spark_t = 8; p->spark_side = -p->crash_dir;
            render_puff(p->s, p->lat - FP(12), p->v, 1); render_puff(p->s, p->lat + FP(12), p->v, 1);
            if (p->crash_t == 80) audio_voice(SFX_ARE_YOU_OK);
        }
        if (++p->crash_t > CRASH_LEN) p->crash_t = 0;
    }

    step_cones();

    /* --- walls --- */
    int32_t max_l = FP(wl + CAR_HALF_W), max_r = FP(wr - CAR_HALF_W);
    p->scraping = 0;
    if (p->lat > max_r || p->lat < max_l) {
        int32_t hit = absi(p->vl);
        int side = (p->lat > max_r) ? 1 : -1;
        p->lat = (side > 0) ? max_r : max_l;
        /* A long swerve straight into the wall nearly flat out: over she goes. Anything less only scrapes. */
        if (racing && !g_game.demo && p->crash_t == 0 && p->crash_wait == 0 && p->swerve * side > 34 &&
            p->vl * side > 380 && p->v > FP(62)) crash_start(side);
        if (hit > 150) p->v -= hit * 4;
        p->vl = -(p->vl >> 2);
        if (p->v > FP(40)) p->v -= 50;
        if (p->v < 0) p->v = 0;
        p->scraping = 1;
        if (p->v > FP(30)) { p->spark_t = 5; p->spark_side = side; }
        if (hit > 110 && p->jolt == 0) jolt(hit > 260 ? 18 : 10);
        if (hit > 110 && s_wall_cd == 0 && g_game.mode != MODE_ATTRACT) { audio_play(SFX_WALL_HIT, 110); s_wall_cd = 24; }
        if (hit > 200 && p->knock_wait == 0) { p->knocks++; p->knock_wait = 40; }
    }

    /* --- how the body sits: nose into the slide and the steering, leaning out of the bend, dipping under braking --- */
    int32_t yaw = (p->drift * 182) / 16 + clampi((bend * v) >> 10, -3, 3) * 182 + p->vl * 2;
    p->yaw += (yaw - p->yaw) >> 2;
    int32_t lean = clampi(-(p->vl + ((bend * v * v) >> 9) + p->drift), -860, 860);
    p->roll += (lean - p->roll) >> 3;
    int32_t dip = clampi((old_v - p->v) * 3, -240, 460);
    p->pitch += (dip - p->pitch) >> 3;

    /* --- tyre smoke, dust, rubber --- */
    int sliding = (absi(p->drift) > 12 * 16);
    int locked = (braking && p->v > FP(38) && racing);
    p->skidding = (!p->on_grass && p->crash_t == 0 && p->v > FP(30) && (sliding || locked));
    if (p->crash_t == 0 && (g_game.tick & 3) == 0) {
        int32_t tail = p->lat - ((fx_sin(p->yaw >> 4) * 5600) >> 12);       /* where the rear axle has swung to */
        if (sliding || (locked && ab >= 12)) {
            render_puff(p->s - FP(30), tail - FP(13), p->v, 0);
            render_puff(p->s - FP(30), tail + FP(13), p->v, 0);
        } else if (p->on_grass && p->v > FP(20)) {
            render_puff(p->s - FP(30), tail + ((g_game.tick & 4) ? FP(13) : -FP(13)), p->v, 1);
        }
    }

    /* --- distance, checkpoint, start line --- */
    int32_t before = p->s, chk = g_course.chk_node << 16;
    p->s += ADVANCE(p->v);
    if (racing && !g_game.chk_passed && before < chk && p->s >= chk) {
        g_game.chk_passed = 1;
        g_game.timer += CHECKPOINT_SECONDS * 60;
        g_game.banner = BANNER_TIME_EXT; g_game.banner_timer = 85; g_game.banner_lap = 0;
        audio_voice(SFX_TIME_EXT);
    }
    if (p->s >= TRACK_LEN_FP) {
        p->s -= TRACK_LEN_FP;
        g_game.chk_passed = 0;
        if (p->lap == 0)                                p->lap = 1;
        else if (racing && g_game.lap_ticks > 240)      finish_lap();
        else if (!racing)                               p->lap++;
    }
    p->s &= TRACK_LEN_FP - 1;
}

/* ------------------------------------------------------------------------------------------------ rules */
static void place_cars(int32_t s, int32_t v) {
    PlayerCar *p = &g_game.p;
    memset(p, 0, sizeof(*p));
    memset(g_game.cones, 0, sizeof(g_game.cones));
    p->s = s & (TRACK_LEN_FP - 1);
    p->lat = FP(-40);
    p->v = v;
    p->gear = 2;
    p->rpm = 60 * 16;
    init_rivals(p->s);
    s_wall_cd = 0; s_voice_cd = 240;
    render_reset_effects();
}

static void start_demo(void) {
    static uint8_t n = 0;
    static const uint8_t from[4] = { 112, 64, 28, 90 };
    place_cars(from[n++ & 3] << 16, FP(66));
    for (int i = 0; i < NUM_RIVALS; i++) g_game.rivals[i].v = g_game.rivals[i].base_v;
    g_game.mode_ticks = 0;
    rank_cars();
}

void game_init_attract(void) {
    int32_t keep_manual = g_game.manual, music = g_game.music_on, frames = g_game.frame_count, fps = g_game.fps;
    int32_t lap = g_game.record_lap, race = g_game.record_race, show = g_game.show_fps, tick = g_game.tick;
    memset(&g_game, 0, sizeof(g_game));
    g_game.manual = keep_manual;
    g_game.music_on = tick ? music : 1;
    g_game.show_fps = show;
    g_game.frame_count = frames; g_game.fps = fps; g_game.tick = tick;
    g_game.record_lap = lap; g_game.record_race = race;
    g_game.mode = MODE_ATTRACT;
    g_game.cam_view = CAM_CHASE;
    g_game.demo = 1;
    audio_stop_music();
    audio_quiet();
    start_demo();
}

void game_start_race(void) {
    int32_t cam = g_game.cam_view;
    g_game.mode = MODE_COUNTDOWN;
    g_game.mode_ticks = 0;
    g_game.cam_view = g_game.test_view ? cam : CAM_CHASE;
    g_game.countdown = COUNTDOWN_TICKS;
    g_game.timer = START_SECONDS * 60;
    g_game.race_ticks = g_game.lap_ticks = g_game.best_lap = 0;
    g_game.banner = BANNER_ROLLING;
    g_game.banner_timer = 0;
    g_game.chk_passed = 0;
    g_game.num_laps = 0;
    g_game.paused = 0;
    g_game.demo = 0;
    s_music_wait = 0;
    place_cars(TRACK_LEN_FP - START_BACK, FP(46));
    rank_cars();
    audio_quiet();
    audio_start_music();
    audio_voice(SFX_GENTLEMEN);
}

/* The song leads into its main theme exactly on GO, so the countdown follows the disc */
static void step_countdown(void) {
    int32_t at = g_game.music_on ? audio_music_sectors() : -1;
    int32_t old = g_game.countdown;
    if (g_game.music_on && at < 0 && s_music_wait < 200) {
        s_music_wait++;                                     /* the drive is still looking for the track */
    } else if (at >= 0) {
        int32_t due = ((MUSIC_INTRO_SECTORS - at) * 4) / 5;
        if (due <= g_game.countdown) g_game.countdown--;
        if (due < g_game.countdown - 1) g_game.countdown--;
    } else {
        g_game.countdown--;
    }
#define PASSED(t) (old > (t) && g_game.countdown <= (t))
    if (PASSED(135))     { g_game.banner = BANNER_3; audio_voice(SFX_THREE); }
    else if (PASSED(90)) { g_game.banner = BANNER_2; audio_voice(SFX_TWO); }
    else if (PASSED(45)) { g_game.banner = BANNER_1; audio_voice(SFX_ONE); }
    else if (g_game.countdown <= 0) {
        g_game.countdown = 0;
        g_game.mode = MODE_RACING;
        g_game.mode_ticks = 0;
        g_game.banner = BANNER_GO; g_game.banner_timer = 60;
        audio_voice(SFX_GO);
    }
}

/* Speed that brings the field to the line just as the countdown ends */
static int32_t start_pace(void) {
    int32_t left = g_game.p.lap ? 0 : TRACK_LEN_FP - g_game.p.s;
    int32_t t = g_game.countdown < 1 ? 1 : g_game.countdown;
    return clampi(((left / t) * 64) / 27, FP(34), FP(58));
}

static void step_world(const InputState *in, int racing) {
    int32_t pace = racing ? 0 : start_pace();
    step_player(in, pace);
    step_rivals(racing, pace);
    if (racing) step_contacts();
    step_reels();
    if (g_game.mode != MODE_FINISH) rank_cars();
}

void game_tick(const InputState *in) {
    int busy = (g_game.mode == MODE_COUNTDOWN || g_game.mode == MODE_RACING);
    if (busy && in->start && !g_game.paused && slot_machine_ahead()) {      /* START plays the slot machine, as in the arcade */
        g_game.reels_stopped = (g_game.reels_stopped + 1) & 3;
        audio_play(SFX_CONE_HIT, 60);
    } else if (busy && in->start) {
        g_game.paused ^= 1;
        audio_pause_music(g_game.paused);
        if (g_game.paused) audio_quiet();
    }
    if (in->cam && !g_game.paused) g_game.cam_view = (g_game.cam_view + 1) % CAM_COUNT;
    if (in->select && !g_game.paused) g_game.show_fps ^= 1;
    if (in->music) {
        g_game.music_on ^= 1;
        if (!g_game.music_on) audio_stop_music();
        else if (g_game.mode != MODE_ATTRACT && !g_game.paused) audio_start_music();
    }
    if (g_game.paused) {
        if (in->select) game_init_attract();
        return;
    }

    g_game.tick++;
    g_game.mode_ticks++;
    if (s_wall_cd > 0) s_wall_cd--;
    if (s_voice_cd > 0) s_voice_cd--;
    if (g_game.banner_timer > 0 && --g_game.banner_timer == 0) g_game.banner = BANNER_NONE;

    switch (g_game.mode) {
    case MODE_ATTRACT:
        if (in->left)  g_game.manual = 0;
        if (in->right) g_game.manual = 1;
        if (in->start || in->ok) { game_start_race(); return; }
        if (!g_game.test_view) {        /* a different view every few seconds */
            static const uint8_t view[4] = { CAM_CHASE, CAM_FAR, CAM_ROOF, CAM_CHASE };
            g_game.cam_view = view[(g_game.mode_ticks / 480) & 3];
        }
        step_world(in, 1);
        if (g_game.mode_ticks > 1900) start_demo();
        break;
    case MODE_COUNTDOWN:
        step_countdown();
        step_world(in, g_game.mode == MODE_RACING);
        break;
    case MODE_RACING:
        g_game.race_ticks++;
        g_game.lap_ticks++;
        g_game.timer--;
        step_world(in, 1);
        if (g_game.timer > MAX_TIMER) g_game.timer = MAX_TIMER;
        if (g_game.mode == MODE_RACING && g_game.timer <= 0) {
            g_game.timer = 0;
            g_game.mode = MODE_GAMEOVER;
            g_game.mode_ticks = 0;
            g_game.banner = BANNER_NONE;
            audio_stop_music();
            audio_voice(SFX_GAMEOVER);
        }
        break;
    case MODE_FINISH:
        step_world(in, 1);
        g_game.rank = s_ending_rank;
        if (g_game.mode_ticks > 90 && (in->start || in->ok || g_game.mode_ticks > 60 * 25)) { game_init_attract(); return; }
        break;
    case MODE_GAMEOVER:
        step_world(in, 1);
        if (g_game.mode_ticks > 90 && (in->start || in->ok || g_game.mode_ticks > 60 * 10)) { game_init_attract(); return; }
        break;
    }
    audio_update(g_game.mode != MODE_ATTRACT);
}
