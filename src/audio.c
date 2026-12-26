#include <stdio.h>
#include "game.h"
#include "music.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t spu_addr;
    uint32_t size;
    uint16_t pitch;
    uint16_t is_loop;
} SfxEntry;

/* Sound channels */
enum { CH_ENGINE = 0, CH_TYRES, CH_RIVAL, CH_VOICE, CH_EFFECT, CH_EFFECTS = 6 };
#define CD_VOL_FULL  0x3000
#define CD_VOL_VOICE 0x1C00         /* the music steps back while the announcer speaks */
#define KHZ(hz)      (((hz) * 4096) / 44100)

static SfxEntry s_sfx[SFX_COUNT];
static int      s_sfx_loaded = 0;
static int      s_next_effect = 0;
static int      s_loops_on = 0;     /* engine, tyres and rival are keyed on */
static int32_t  s_voice_left = 0;   /* ticks the announcer keeps talking */
static int32_t  s_cd_vol = CD_VOL_FULL, s_tyre_vol = 0, s_rival_vol = 0, s_engine_hz = 7500;

/* Music: CD audio, track 2 */
static CdlLOC   s_track2;
static int      s_has_track2 = 0, s_music_on = 0;
static int      s_poll_wait = 0, s_poll_out = 0;
static uint8_t  s_poll_res[16];
static int32_t  s_song_at = -1, s_song_tick = 0;    /* song position and when it was read */
static int32_t  s_song_abs = 0;                     /* the same place on the disc */
static int32_t  s_stuck = 0;

/* Full volume at once, held until the key is let go, then a quick fade. The SDK's SpuSetVoiceADSR always lets the held
 * note fall, and with a rate of 0 it falls to nothing within a millisecond. */
static void hold_envelope(int ch) {
    SPU_CH_ADSR1(ch) = 0x000F;
    SPU_CH_ADSR2(ch) = 0x0006;
}

static void loop_voice(int ch, int sfx) {
    SpuSetVoiceStartAddr(ch, s_sfx[sfx].spu_addr);
    SpuSetVoicePitch(ch, s_sfx[sfx].pitch);
    SpuSetVoiceVolume(ch, 0, 0);
    hold_envelope(ch);
}

void audio_init(void) {
    SpuInit();
    SpuSetCommonMasterVolume(0x3FFF, 0x3FFF);
    SpuSetCommonCDVolume(CD_VOL_FULL, CD_VOL_FULL);
    SpuSetCommonCDReverb(0);
    SPU_CTRL |= 0x0001;             /* CD audio on */

    CdlATV atv;
    atv.val0 = 128; atv.val1 = 0;
    atv.val2 = 128; atv.val3 = 0;
    CdMix(&atv);

    SpuSetKey(0, 0x00FFFFFF);
    for (int ch = 0; ch < 24; ch++) {
        SpuSetVoiceVolume(ch, 0, 0);
        hold_envelope(ch);
    }
}

/* The drive answers only when it has settled, so this runs after the files are loaded, and more than once if need be */
void audio_find_music(void) {
    static CdlLOC toc[100];
    for (int attempt = 0; attempt < 10; attempt++) {
        int tracks = CdGetToc(toc);
        if (tracks >= 2) { s_track2 = toc[1]; s_has_track2 = 1; return; }
        if (tracks == 1) break;                                 /* a disc without music */
        for (int i = 0; i < 10; i++) VSync(0);
    }
    printf("CD: no music track\n");
}

/* SFX.BIN: "DSFX", number of clips, bytes of sound, address in sound memory, table of clips, sound */
int audio_load_sfx_from_cd(void) {
    uint8_t *buf;
    uint32_t size;
    if (!cd_read_file_alloc("\\SFX.BIN;1", &buf, &size)) return 0;
    const uint32_t *h = (const uint32_t *)buf;
    uint32_t head = 16 + h[1] * sizeof(SfxEntry);
    int ok = (memcmp(buf, "DSFX", 4) == 0 && h[1] == SFX_COUNT && head + h[2] <= size);
    if (ok) {
        memcpy(s_sfx, buf + 16, sizeof(s_sfx));
        /* the transfer moves blocks of 64 bytes from a word address */
        uint32_t bytes = h[2];
        memmove(buf, buf + head, bytes);
        SpuSetTransferMode(SPU_TRANSFER_BY_DMA);
        SpuSetTransferStartAddr(s_sfx[0].spu_addr);
        SpuWrite((const uint32_t *)buf, (bytes + 63) & ~63u);
        SpuIsTransferCompleted(SPU_TRANSFER_WAIT);
        s_sfx_loaded = 1;
    }
    free(buf);
    return ok;
}

static void play_on(int ch, int sfx_id, int vol) {
    const SfxEntry *e = &s_sfx[sfx_id];
    SpuSetKey(0, 1u << ch);
    SpuSetVoiceStartAddr(ch, e->spu_addr);
    SpuSetVoicePitch(ch, e->pitch);
    SpuSetVoiceVolume(ch, vol, vol);
    hold_envelope(ch);
    SpuSetKey(1, 1u << ch);
}

void audio_play(int sfx_id, int vol) {
    if (!s_sfx_loaded) return;
    play_on(CH_EFFECT + s_next_effect, sfx_id, vol * 0x60);
    s_next_effect = (s_next_effect + 1) % CH_EFFECTS;
}

void audio_voice(int sfx_id) {
    if (!s_sfx_loaded) return;
    play_on(CH_VOICE, sfx_id, 0x3C00);
    /* 16 bytes hold 28 samples */
    s_voice_left = (int32_t)(((s_sfx[sfx_id].size * 7 / 4) * 60) / (((uint32_t)s_sfx[sfx_id].pitch * 44100) >> 12)) + 6;
}

void audio_quiet(void) {
    SpuSetKey(0, (1u << CH_ENGINE) | (1u << CH_TYRES) | (1u << CH_RIVAL) | (1u << CH_VOICE));
    s_loops_on = 0;
    s_voice_left = 0;
    s_tyre_vol = s_rival_vol = 0;
}

/* The arcade engine: 7.5 kHz idling, 24 to 32 kHz at racing revs */
static int32_t engine_hz(int32_t rpm16) {
    int32_t pct = rpm16 >> 4;
    int32_t hz = (pct < 58) ? 7500 + ((rpm16 - 256) * 398) / 16 : 24200 + ((rpm16 - 58 * 16) * 200) / 16;
    return hz < 7500 ? 7500 : hz;
}

static void poll_music(void);

void audio_update(int racing) {
    const PlayerCar *p = &g_game.p;
    poll_music();

    /* announcer: fade the music down and up again */
    if (s_voice_left > 0) s_voice_left--;
    int32_t want = s_voice_left > 0 ? CD_VOL_VOICE : CD_VOL_FULL;
    if (s_cd_vol != want) {
        s_cd_vol += clampi(want - s_cd_vol, -0x300, 0x100);
        SpuSetCommonCDVolume(s_cd_vol, s_cd_vol);
    }

    if (!s_sfx_loaded || !racing) return;
    if (!s_loops_on) {
        loop_voice(CH_ENGINE, SFX_ENGINE);
        loop_voice(CH_TYRES, SFX_SCREECH);
        loop_voice(CH_RIVAL, SFX_ENGINE);
        SpuSetKey(1, (1u << CH_ENGINE) | (1u << CH_TYRES) | (1u << CH_RIVAL));
        s_loops_on = 1;
    }

    int32_t hz = engine_hz(p->rpm);
    s_engine_hz += (hz - s_engine_hz) >> 2;
    int32_t vol = p->crash_t > 0 ? 0x0C00 : 0x1E00 + (p->rpm * 3) / 2;
    SpuSetVoicePitch(CH_ENGINE, KHZ(s_engine_hz));
    SpuSetVoiceVolume(CH_ENGINE, vol, vol);

    /* tyres: louder the further the tail is out */
    int32_t tyre = 0;
    if (p->v > FP(14) && !p->on_grass) {
        if (p->skidding) tyre = 0x0C00 + absi(p->drift) * 6;
        if (p->crash_t > 0) tyre = 0x1400;
    }
    s_tyre_vol += (tyre - s_tyre_vol) >> 2;
    SpuSetVoicePitch(CH_TYRES, s_sfx[SFX_SCREECH].pitch + (p->v >> 5) - 300);
    SpuSetVoiceVolume(CH_TYRES, s_tyre_vol, s_tyre_vol);

    /* the nearest other car, from its side of the road */
    int32_t best = 700, lat = 0, rv = 0;
    for (int i = 0; i < NUM_RIVALS; i++) {
        const RivalCar *c = &g_game.rivals[i];
        int32_t d = absi(wrap_ds(c->s - p->s)) >> 8;
        if (d < best) { best = d; lat = (c->lat - p->lat) >> 8; rv = c->v; }
    }
    int32_t near = ((700 - best) * 0x1700) / 700;
    s_rival_vol += (near - s_rival_vol) >> 3;
    int32_t pan = clampi(lat, -100, 100);
    SpuSetVoicePitch(CH_RIVAL, KHZ(17000 + (rv >> 8) * 150));
    SpuSetVoiceVolume(CH_RIVAL, (s_rival_vol * (128 - pan)) >> 7, (s_rival_vol * (128 + pan)) >> 7);
}

/* ------------------------------------------------------------------------------------------------- music */
static void play_from(const CdlLOC *at) {
    uint8_t mode = CdlModeDA;
    CdControlB(CdlSetmode, &mode, NULL);
    CdControlB(CdlSetloc, at, NULL);
    CdControl(CdlPlay, NULL, NULL);
    s_music_on = 1;
    s_poll_out = 0;
    s_poll_wait = 10;
    s_song_at = -1;
    s_stuck = 0;
}

void audio_start_music(void) {
#ifdef MUSIC_SKIP                       /* test builds: start this many sectors into the song */
    CdlLOC at;
    CdIntToPos(CdPosToInt(&s_track2) + MUSIC_SKIP, &at);
    if (s_has_track2 && g_game.music_on) play_from(&at);
#else
    if (s_has_track2 && g_game.music_on) play_from(&s_track2);
#endif
}

void audio_stop_music(void) {
    if (!s_music_on) return;
    CdControlB(CdlPause, NULL, NULL);
    s_music_on = 0;
    s_song_at = -1;
}

void audio_pause_music(int paused) {
    if (!s_has_track2 || !g_game.music_on) return;
    if (paused) {
        int32_t at = s_song_at;
        audio_stop_music();
        s_song_at = at;
    } else if (s_song_at < 0) {
        play_from(&s_track2);
    } else {                        /* carry on where it stopped */
        CdlLOC loc;
        CdIntToPos(s_song_abs, &loc);
        play_from(&loc);
    }
}

int32_t audio_music_sectors(void) {
    if (!s_music_on || s_song_at < 0) return -1;
    return s_song_at + ((g_game.tick - s_song_tick) * 5) / 4;
}

/* Asks the drive now and then where it is, without waiting for the answer */
static void poll_music(void) {
    if (s_music_on && !s_poll_out && audio_music_sectors() >= MUSIC_END_SECTORS - 12) {   /* nearly over: back to the main theme */
        CdlLOC loc;
        CdIntToPos(s_song_abs - s_song_at + MUSIC_INTRO_SECTORS, &loc);
        play_from(&loc);
        return;
    }
    if (!s_music_on || --s_poll_wait > 0) return;
    if (!s_poll_out) {
        CdControl(CdlGetlocP, NULL, s_poll_res);
        s_poll_out = 1;
        s_poll_wait = 2;
        return;
    }
    int st = CdSync(1, NULL);
    if (st == CdlNoIntr) { s_poll_wait = 1; if (++s_poll_out < 60) return; }
    s_poll_out = 0;
    s_poll_wait = (g_game.mode == MODE_COUNTDOWN) ? 8 : 24;
    const CdlLOCINFOP *r = (const CdlLOCINFOP *)s_poll_res;
    if (st == CdlComplete && r->track == 0x02 && r->index == 0x01) {
        int32_t at = (btoi(r->track_minute) * 60 + btoi(r->track_second)) * 75 + btoi(r->track_sector);
        s_stuck = (at == s_song_at) ? s_stuck + 1 : 0;
        s_song_at = at;
        s_song_tick = g_game.tick - 2;
        CdlLOC now;
        now.minute = r->minute; now.second = r->second; now.sector = r->sector; now.track = 0;
        s_song_abs = CdPosToInt(&now);
    } else if (s_song_at >= 0) {
        s_stuck++;
    }
    if (s_stuck >= 4 && s_song_at > MUSIC_INTRO_SECTORS) {     /* it stopped by itself: the same */
        CdlLOC loc;
        CdIntToPos(s_song_abs - s_song_at + MUSIC_INTRO_SECTORS, &loc);
        play_from(&loc);
    }
}
