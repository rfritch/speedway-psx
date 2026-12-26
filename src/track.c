#include "game.h"

/* Height of the real surface above the banked plane in 1/4096 m: the infield is flat and the banking sags a little.
   Table: two rows per node, 16 places 2 m apart starting 20 m left of the middle, 1/28 m. */
static int32_t ground_at(const int8_t *a, const int8_t *b, int32_t f, int32_t lat) {
    int32_t x = clampi(lat + (20 << 12), 0, (30 << 12) - 1);
    int32_t c = x >> 13, g = (x & 8191) >> 3;                       /* g: 0..1023 */
    int32_t p = a[c] * (1024 - g) + a[c + 1] * g, q = b[c] * (1024 - g) + b[c + 1] * g;
    return (((p * (256 - f) + q * f) >> 8) * 146) >> 10;
}

/* Position and directions at a place on the course. The path between two nodes is a smooth curve through both
   (cubic Hermite), so neither the car nor the camera shakes when it passes a node. */
void track_spot(int32_t s, int32_t lat, Spot *o) {
    int32_t i = (s >> 16) & (NUM_NODES - 1);
    const TrackNode *a = &g_course.nodes[i], *b = &g_course.nodes[(i + 1) & (NUM_NODES - 1)];
    int32_t f = (s >> 2) & 16383, g = 16384 - f;
    int32_t f2 = (f * f) >> 14, f3 = (f2 * f) >> 14;
    int32_t h = 3 * f2 - 2 * f3;                                    /* weight of b */
    int32_t len = a->seg_len * 256;                                 /* 1/4096 m */
    int32_t ka = ((f - 2 * f2 + f3) * len) >> 14, kb = ((f3 - f2) * len) >> 14;

#define AXIS(c) (a->c * 256 + ((((b->c - a->c) * 256) * h) >> 14) + ((a->t##c * ka + b->t##c * kb) >> 12))
    o->px = AXIS(x); o->py = AXIS(y); o->pz = AXIS(z);
#undef AXIS
#define MIX(c) ((a->c * g + b->c * f) >> 12)
    o->tx = MIX(tx); o->ty = MIX(ty); o->tz = MIX(tz);
    o->rx = MIX(rx); o->ry = MIX(ry); o->rz = MIX(rz);
    o->ux = MIX(ux); o->uy = MIX(uy); o->uz = MIX(uz);
#undef MIX
    o->px += (o->rx * (lat >> 2)) >> 12;
    o->py += (o->ry * (lat >> 2)) >> 12;
    o->pz += (o->rz * (lat >> 2)) >> 12;
    const int8_t *ga = g_course.ground + (((s >> 15) & (NUM_NODES * 2 - 1)) << 4);
    const int8_t *gb = g_course.ground + ((((s >> 15) + 1) & (NUM_NODES * 2 - 1)) << 4);
    int32_t gf = (s >> 7) & 255, high = ground_at(ga, gb, gf, lat);
    if (high) {
        o->px += (o->ux * (high >> 1)) >> 13;
        o->py += (o->uy * (high >> 1)) >> 13;
        o->pz += (o->uz * (high >> 1)) >> 13;
    }
    if (lat < -(8 << 12)) {                                         /* off the banking: stand on the slope found there */
        int32_t k = (ground_at(ga, gb, gf, lat + 4096) - ground_at(ga, gb, gf, lat - 4096)) * 2;
        int32_t rx = o->rx, ry = o->ry, rz = o->rz;
        o->rx += (o->ux * k) >> 14; o->ry += (o->uy * k) >> 14; o->rz += (o->uz * k) >> 14;
        o->ux -= (rx * k) >> 14; o->uy -= (ry * k) >> 14; o->uz -= (rz * k) >> 14;
    }
    int32_t dy = (b->yaw - a->yaw) & 4095;
    if (dy > 2047) dy -= 4096;
    o->yaw = (a->yaw << 4) + ((dy * f) >> 10);
}

/* Changes gradually along the course, so nothing that depends on it jumps at a node */
int32_t track_bend(int32_t s) {
    int32_t i = (s >> 16) & (NUM_NODES - 1), f = (s >> 8) & 255;
    int32_t a = g_course.nodes[i].turn, b = g_course.nodes[(i + 1) & (NUM_NODES - 1)].turn;
    return (a * (256 - f) + b * f) >> 12;
}

void track_limits(int32_t s, int32_t *wl, int32_t *wr, int32_t *rl, int32_t *rr) {
    int32_t i = (s >> 16) & (NUM_NODES - 1), f = (s >> 8) & 255, g = 256 - f;
    const TrackNode *a = &g_course.nodes[i], *b = &g_course.nodes[(i + 1) & (NUM_NODES - 1)];
    *wl = (a->wall_l * g + b->wall_l * f) >> 8;
    *wr = (a->wall_r * g + b->wall_r * f) >> 8;
    *rl = (a->road_l * g + b->road_l * f) >> 8;
    *rr = (a->road_r * g + b->road_r * f) >> 8;
}
