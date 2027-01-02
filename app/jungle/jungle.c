/* SPDX-License-Identifier: GPL-3.0-only */
/* JUNGLE engine. See jungle.h.
 *
 * Clock: an integer accumulator gains bpm_x10 * 4 * JUNGLE_TICKS per sample
 * and emits a tick at JUNGLE_RATE * 600, so tempo is exact with no drift.
 * Sequencer, rolls and one-shots act on ticks; voices render per sample.
 *
 * The break is SEA5 in the memory-mapped sample bank. Each voice decodes
 * 20-frame groups on demand and keeps the last two, so playback forward
 * costs one group decode per 20 source frames; a new start decodes from its
 * 320-frame chunk's seed.
 *
 * STRETCH hits: the voice's timeline moves at half speed while two grains
 * read the slice at full speed. Every `hop` samples a new grain starts at
 * the timeline and fades in over `fade` samples while the previous one
 * fades out (the two always sum to one), so each piece sounds twice. At a
 * trigger both grains start at the slice, which keeps the attack whole.
 * The defaults, 38 ms pieces and a 10 ms splice, are the user's pick: the
 * closest to an Akaizer-style 200% stretch. The splices bubble a little in
 * the lows; that is part of the sound (a band split did not help).
 *
 * No division by variables in audio code: everything it calls must stay
 * safe while Flash is being written. */
#include "plat.h"
#include "jungle.h"
#include "jungle_clock.h"
#include "fm1_sea.h"
#include "jungle_libc.h"
#include "jungle_mul.h"

#ifndef FM1_AUDIO_DATA
#define FM1_AUDIO_DATA
#endif
#include "jungle_sea_dqt.inc"
#include "jungle_fx_tables.inc"

#ifndef JUNGLE_FADE_IN
#define JUNGLE_FADE_IN 48   /* samples, ~1.1 ms; equal fades keep a crossfade flat */
#endif
#ifndef JUNGLE_FADE_OUT
#define JUNGLE_FADE_OUT 48
#endif

#define TICK_THRESHOLD ((uint32_t)JUNGLE_RATE * 600U)
#define BAR_TICKS (JUNGLE_STEPS * JUNGLE_TICKS)
#define TRIPLET_TICKS (4U * JUNGLE_TICKS / 3U)   /* 8th triplets: three to a beat */
#define BEAT_TICKS (4 * JUNGLE_TICKS)
#define FULL 32767
#define SHOT_TICKS (JUNGLE_TICKS * 2)     /* the slice keys, MUTE and SOLO act on the 8th */
#define SEA_BYTES 228U
#define NO_GROUP 0xffffffffU
#define ONE_Q24 (1U << 24)

/* 2^(n/12) in Q16 for n = -24..+24. */
static FM1_AUDIO_DATA const uint32_t pitch_q16[49] = {
    16384, 17358, 18390, 19484, 20643, 21870, 23170, 24548,
    26008, 27554, 29193, 30929, 32768, 34716, 36781, 38968,
    41285, 43740, 46341, 49097, 52016, 55109, 58386, 61858,
    65536, 69433, 73562, 77936, 82570, 87480, 92682, 98193,
    104032, 110218, 116772, 123715, 131072, 138866, 147123, 155872,
    165140, 174960, 185364, 196386, 208064, 220436, 233544, 247431,
    262144,
};
/* DJ filter: Chamberlin state-variable, run twice per sample (88.2 kHz)
 * to stay stable up to its 12 kHz top. Q15 frequency coefficients and the
 * cutoff in Hz per knob value; 64 is off. Q 1.4 gives a sweep some edge
 * (the level moves at most ~1 dB above the dry break); the panel uses it
 * only while the knob turns and rests at a flat Q 0.8. */
static FM1_AUDIO_DATA const uint16_t filter_f[128] = {
    350, 375, 402, 430, 460, 493, 528, 565, 606, 648, 694, 744,
    796, 853, 913, 978, 1047, 1121, 1201, 1286, 1377, 1475, 1579, 1691,
    1811, 1939, 2076, 2223, 2381, 2550, 2730, 2924, 3131, 3352, 3590, 3844,
    4116, 4407, 4719, 5053, 5410, 5792, 6202, 6640, 7108, 7610, 8147, 8721,
    9334, 9991, 10693, 11443, 12245, 13101, 14016, 14992, 16033, 17144, 18327, 19587,
    20928, 22353, 23865, 25469, 0, 70, 76, 82, 89, 96, 104, 112,
    122, 132, 142, 154, 167, 181, 195, 211, 229, 248, 268, 290,
    314, 339, 367, 397, 430, 465, 504, 545, 590, 638, 691, 747,
    809, 875, 947, 1025, 1109, 1200, 1298, 1405, 1520, 1645, 1780, 1926,
    2084, 2255, 2440, 2641, 2857, 3092, 3346, 3620, 3917, 4238, 4586, 4962,
    5368, 5808, 6283, 6797, 7353, 7954, 8604, 9306,
};
static const uint16_t filter_hz[128] = {
    150, 161, 172, 184, 197, 211, 226, 242, 259, 278, 297, 319,
    341, 365, 391, 419, 449, 480, 514, 551, 590, 632, 677, 724,
    776, 831, 890, 953, 1020, 1093, 1170, 1253, 1342, 1437, 1539, 1648,
    1764, 1889, 2023, 2167, 2320, 2485, 2661, 2849, 3051, 3267, 3499, 3747,
    4012, 4297, 4601, 4927, 5277, 5651, 6051, 6480, 6939, 7431, 7957, 8521,
    9125, 9772, 10464, 11206, 0, 30, 32, 35, 38, 41, 45, 48,
    52, 56, 61, 66, 71, 77, 84, 91, 98, 106, 115, 124,
    134, 145, 157, 170, 184, 199, 216, 233, 253, 273, 296, 320,
    346, 375, 406, 439, 475, 514, 556, 602, 651, 705, 763, 825,
    893, 966, 1046, 1132, 1225, 1325, 1434, 1552, 1679, 1817, 1966, 2128,
    2302, 2491, 2696, 2917, 3157, 3416, 3696, 4000,
};
#define FILTER_OPEN 64
/* Damping 1/Q in Q14; jungle_filter_resonance sets it (host listening tests). */
static volatile int32_t ctl_filter_damp = 20480; /* Q 0.8: flat; the panel raises it while sweeping */

enum { REPEAT, DOWN, UP, SHRINK, BUILD, ECHO, STRETCH_ALL, GATE };
enum { STRETCH_KEY = 2 };
#define BEAT (4 * JUNGLE_TICKS)
/* Per roll key: ticks between hits and what each hit does. */
static FM1_AUDIO_DATA const struct { uint8_t ticks, kind; } rolls[JUNGLE_ROLL_KEYS] = {
    { BEAT, REPEAT }, { BEAT, BUILD }, { 0, STRETCH_ALL }, { BEAT * 3 / 4, ECHO },
    { BEAT / 2, REPEAT }, { BEAT / 2, DOWN }, { BEAT / 2, UP }, { BEAT / 2, GATE },
    { BEAT / 4, REPEAT }, { BEAT / 4, DOWN }, { BEAT / 4, UP }, { BEAT / 4, SHRINK },
    { BEAT / 8, REPEAT }, { BEAT / 8, DOWN }, { BEAT / 8, UP }, { BEAT / 8, SHRINK },
};

/* Reads the SEA5 source, keeping the last two decoded 20-frame groups. */
struct reader {
    uint32_t pos, frac;              /* grain position, Q24 fraction */
    uint32_t cached[2], state_group; /* decoded group per slot; group the state follows */
    int32_t state[8];
    int16_t pcm[2][FM1_SEA_GROUP];
};
struct voice {
    uint32_t pos, frac, rate; /* timeline: source frame, Q24 fraction and step */
    uint32_t grain_rate;      /* stretch: grain step, Q24; 0 = read at the timeline */
    uint32_t grain_step;      /* crossfade rise per sample, Q24 */
    uint16_t grain_hop, grain_fade, grain_age;
    int32_t env, gain;        /* Q15 */
    int32_t tone, low;        /* one-pole low-pass: Q15 coefficient (FULL = open) and state */
    uint16_t gate;            /* ticks until release, 0 = play to the end */
    uint8_t active, releasing, rising; /* rising: the reader whose window goes up */
    struct reader read[2];
    const uint8_t *data;      /* the break it plays: a new one bound plays from the next hit */
    uint32_t frames;
};

/* Control task -> audio: single-word writes only. */
static volatile uint16_t ctl_bpm = JUNGLE_NATIVE_BPM_X10;   /* the tempo: the one shown, the clock's */
/* Half time / double time (jungle_time): the break runs at ctl_eff, the tempo scaled by 2^ctl_time, while the
 * tempo and the clock out stay; ticks, ctl_reciprocal and ctl_speed are at ctl_eff. */
static volatile int8_t ctl_time;
static volatile uint16_t ctl_eff = JUNGLE_NATIVE_BPM_X10;
static volatile uint32_t ctl_reciprocal = 0xffffffffU / (JUNGLE_NATIVE_BPM_X10 * 4U * JUNGLE_TICKS);
static volatile uint8_t ctl_playing, ctl_rhythm, ctl_auto, ctl_freeze;
static volatile uint8_t ctl_roll;     /* 0, or 1 + rate * 4 + variant */
static volatile uint8_t ctl_straight; /* request counter */
static volatile uint16_t ctl_shot;    /* request counter << 4 | slice */
static volatile uint32_t ctl_seed;
static volatile int8_t ctl_transpose;
static volatile uint8_t ctl_filter = FILTER_OPEN;
static volatile uint8_t ctl_triplets, view_made_triplets;
static uint8_t trip_left, trip_wait;
static volatile uint8_t ctl_candy;
/* KICK: an 808-style drum on every beat, synthesised; the rest of the mix pumps out of its way */
static volatile uint8_t ctl_kick, ctl_kick_vol = 100;
static uint32_t kick_phase, kick_inc, kick_age = 1U << 30, kick_hold, pump_hold, pump_len;
static int32_t kick_env, pump_now, kick_low;
static uint16_t candy_left, candy_at;          /* ticks left of the burst, ticks into it */
static uint8_t candy_kind, candy_every, candy_slice, candy_rest;
static uint16_t candy_mask;
static uint8_t to_candy;                       /* trigger() is for the candy's own voices */
/* Candy has its own stereo path, past the break's effects: the break is always the same on both sides. */
enum { ECHO_SIZE = 16384, EAR_SIZE = 1024, BANK = 16 };
static struct { const uint8_t *data; uint32_t frames; uint8_t shots[8]; } bank[BANK];
static const uint8_t *candy_shots;
static volatile uint8_t bank_n;
static const uint8_t *candy_data;
static uint32_t candy_frames;
static int16_t ear[EAR_SIZE] PLAT_POOL;
static uint32_t ear_at;
enum { SPACE_SIDE, SPACE_ORBIT, SPACE_JUMP, SPACE_SPLIT, SPACE_PINGPONG };
static uint8_t candy_space, candy_gate, candy_send, echo_cross, last_kind;
static int32_t pos_to, pos_step, pos_now, far_low, echo_fb, damp_l, damp_r;
static uint32_t echo_time_r = 3000;
static uint32_t boom_phase, boom_wait;
static int32_t boom_env;
static volatile int32_t ctl_limit, ctl_trans, ctl_ott;
static uint16_t candy_next, candy_len;
/* SNAPBACK: the bar's first hit, kept with a smear behind it and played backwards into the next downbeat. */
enum { SNAP_SIZE = 16384, STEM_MAX = 512 };
static int16_t snap[SNAP_SIZE] PLAT_POOL;
static uint32_t snap_len, snap_in, snap_out, snap_total;   /* captured length; write position; samples left to play */
static int32_t duck = 256;
/* the block's two parts, for USB channels 3 to 6 */
static int32_t stem_break[2 * STEM_MAX], stem_candy[2 * STEM_MAX];
/* a candy hit's own attack */
enum { HIT_PLAIN, HIT_DIVE, HIT_RISE, HIT_ZAP, HIT_CRUNCH, HIT_RING, HIT_STUTTER };
static uint8_t hit_kind;
static uint32_t hit_age, hit_rate, hit_phase, hit_step, hit_noise = 22222, hit_loop;
static int16_t hit_mem[1024] PLAT_POOL;
static volatile uint8_t ctl_mute, ctl_solo, ctl_mash, ctl_trip;
static volatile uint8_t ctl_hp, ctl_lvl_break = 100, ctl_lvl_candy = 100;
static uint8_t hp_now;
static uint32_t jungle_log_tick;
/* FREEZE plays back what was played: every hit of the last two bars, and the held keys, by position */
enum { LOG_SLOTS = 96, LOG_DEEP = 4 };
struct played { uint8_t type, off, slice, set, stretch, kind, ckind, hot; int8_t pitch; int16_t where; uint16_t gate;
                int32_t level, tone; const uint8_t *data; uint32_t frames; };
static struct played played[LOG_SLOTS][LOG_DEEP] PLAT_POOL;
static uint8_t played_n[LOG_SLOTS], played_keys[LOG_SLOTS];      /* 1 mute, 2 dub, 4.. the instant effects */
static struct played *last_played;
static volatile uint8_t ctl_loop, ctl_fill;
static uint8_t loop_on, fill_now, fill_kind, loop_instant;
static uint32_t fill_t;

static struct played *log_new(void)
{
    unsigned s = jungle_log_tick / 16U;
    if (loop_on || s >= LOG_SLOTS || played_n[s] >= LOG_DEEP) return 0;
    struct played *e = &played[s][played_n[s]++];
    e->off = (uint8_t)(jungle_log_tick % 16U);
    return e;
}
/* DRUMS (the SEQ page): one of Jungle, DnB or UKG in one of 8 patterns, and MAGIC beside it */
static volatile uint8_t ctl_style, ctl_pattern, ctl_magic, ctl_lvl_magic = 100;
static uint8_t drum_style, drum_pattern, into_snare;
static int32_t magic_l[64], magic_r[64];
static uint32_t dk_phase, dk_inc, ds_phase, hat_noise = 7777;
static int32_t dk_env, ds_env, hat_env, hat_last, hat_hp;
static uint8_t hat_shift = 8;
static struct { uint32_t phase, mod, inc, minc; int32_t env, index; uint8_t shift; } mg[2];
static uint16_t magic_rhythm;
static uint8_t magic_bar, magic_note[4], magic_next, magic_decay, magic_ratio;
static int32_t magic_index, magic_pan, magic_drift;
static uint32_t hp_from;
static int32_t hp_a, hp_to, hp_state[3][2];
static uint8_t odd_at;
static int32_t candy_peak;
static uint8_t mash_now, trip_now, trip_at, trip_slice;
static int8_t trip_pitch;
static uint32_t dub_held;
static uint8_t mute_now, solo_now, shot_hold, candy_vowel, vowel_a, vowel_b;
static int32_t vow_low[3], vow_band[3];
static uint32_t buzz, buzz_inc;
static volatile uint32_t view_candy;
static uint8_t mashing, mash_groove, mash_split;   /* CANDY SOLO: this hit is from another break */
/* the two held echoes share one line */
enum { DUB_SIZE = 32768 };
static int16_t dub[DUB_SIZE] PLAT_POOL;
static int32_t dub_fb = 170, dub_out, stem_kick[STEM_MAX];
static volatile uint8_t ctl_dub;
static uint8_t dub_send;
static uint32_t dub_at, dub_time = 8000, dub_lfo;
static int32_t dub_damp;
static int32_t tr_peak, tr_l1, tr_l2, tr_h1, tr_h2, boom_in, boom_lp, boom_bp;
/* sparkles: little glassy pings, each placed round the head (the far ear a little later and quieter) */
enum { SPARKS = 4, SPARK_RING = 64 };
static struct { uint32_t phase, inc; int32_t env; int16_t pan, move; } spark[SPARKS];
static int32_t spark_l[SPARK_RING], spark_r[SPARK_RING];
static uint32_t spark_at;
static uint8_t spark_next, candy_sparkle, perc_hits, perc_turn, candy_hot;
/* 0 to half way: the steady figures; above that, more and more of them frantic (0..252) */
static inline unsigned candy_heat(void) { return ctl_candy > 64U ? (ctl_candy - 64U) * 4U : 0U; }
static uint8_t candy_shape, candy_shift;
static int32_t shape_now = 32767, shape_to = 32767;
static int32_t lim_env, lim_gain = 4096, tr_fast, tr_slow, tr_short, tr_long, tr_gain = 4096;
static uint32_t fx_n;
static int16_t echo_l[ECHO_SIZE] PLAT_POOL, echo_r[ECHO_SIZE] PLAT_POOL;
static uint32_t echo_at, echo_time = 3000;
static int32_t candy_side, candy_env, candy_level = 256;
static volatile uint8_t ctl_warp, ctl_stretch_hold;
static volatile uint32_t ctl_stretch_ratio = 16384; /* timeline / grain speed, Q16: 1 / slow; 4x, the user's pick */
/* Slower holds each slice's loud attack longer: -0.8, -1.4, -2.0 dB for
 * 2x, 3x, 4x keep stretch hits level with the rest (measured at 38/10 ms). */
static volatile int32_t ctl_stretch_gain = 26029;
/* Piece and splice in output samples; crossfade rise per sample, Q24. */
static volatile uint16_t ctl_grain_hop = 1675, ctl_grain_fade = 441; /* 38 ms, 10 ms */
static volatile uint32_t ctl_grain_step = ONE_Q24 / 441;
/* Sample binding: pointer last, so audio never sees new data with old sizes. */
static const uint8_t *volatile src_data;
static volatile uint32_t src_frames, src_slice;
static volatile uint32_t ctl_speed; /* source frames per output sample at the tempo, Q24 */
static volatile uint8_t src_generation;
/* The binding as this block found it (read once, consistent), for the hits it triggers. */
static const uint8_t *blk_data;
static uint32_t blk_frames, blk_slice;

/* Audio -> control task. */
static volatile int8_t view_step = -1, view_roll = -1;

/* Audio state. */
static struct voice voices[2];
static struct jungle_step steps[JUNGLE_STEPS];
static uint8_t fill_key;     /* SEQ fill this phrase: 0, 1 + white key, or 17 + instant effect (0..2) */
enum { FILL_INSTANT = 17 };
static uint8_t fill_sweep;   /* this phrase's fill sweeps the filter too */
#define SWEEP_DAMP 11702     /* Q 1.4, as when K4 turns */
static volatile uint8_t ctl_instant, view_instant;
static uint8_t instant;      /* this block's instant effects: held, and the fill's */
static int32_t lofi_max_rate;
static uint8_t lofi_max_shift;
#define INSTANT_FB 24576     /* 0.75, Q15 */
#define INSTANT_FB_GAIN 21674 /* sqrt(1 - 0.75^2), Q15: the level held, as the knob does */
static uint16_t fill_start;  /* its first tick in the phrase */
static uint8_t stretch_all;  /* the STRETCH key holds: every hit stretched */
static uint32_t tick_acc, tick_late, rng = 0x9e3779b9U; /* tick_late: Q16 samples since the tick */
static uint16_t bar_tick;
/* The clock's own time over 4 bars, in half ticks of the tempo (an engine tick is 1 at double time, 2 at normal, 4 at
 * half): where its bars and its 1 fall, whatever the time (jungle_time) has been. */
static uint16_t real_u;
#define REAL_BEAT (2U * BEAT_TICKS)
#define REAL_BAR (4U * REAL_BEAT)
#define REAL_CYCLE (16U * REAL_BEAT)
static uint8_t was_playing, pattern_ready, last_slice, seen_straight, seen_generation;
static volatile uint8_t view_made_rhythm, view_made_warp;   /* what the pattern playing was made with */
static volatile int8_t view_slice = -1;                      /* the slice last hit, -1 when none sounds */
static volatile uint8_t view_filter = FILTER_OPEN;           /* the filter's value this block, the sweep's too */
/* Following MIDI clock (jungle_clock.c): the n-th pulse after Start marks
 * tick ext_base + 8n. The break runs at the period the delay-locked loop has
 * found and is steered gently onto its time line, LOCK_GAIN faster per tick
 * behind (at most 25%); more than LOCK_FAR ticks out it jumps or waits. It
 * never sees a pulse itself, only the loop's smooth time. */
enum { LOCK_FAR = 48 };          /* six pulses */
/* engine ticks per clock pulse: 8, half as many at half time, twice at double (the time line, the clock out) */
#define TICKS_PER_PULSE() (8U << (ctl_time + 1) >> 1)
#ifndef LOCK_GAIN
#define LOCK_GAIN 0.01f
#endif
static uint8_t ext, seen_start;
volatile int16_t jungle_behind_log[JUNGLE_LOG_N];
volatile uint32_t jungle_behind_count;
static uint32_t ext_ticks, ext_base;
/* Clock out: ticks since the internal clock started, F8 every 8th, each with
 * the time of its sample (block_now: the block's first frame). */
static uint32_t run_ticks, block_now, sample_now;
static volatile uint8_t view_playing;
static int8_t last_pitch;
static uint16_t seen_shot;
static int8_t shot_pending = -1;
static uint8_t roll_now, roll_slice; /* roll_now: 0, or 1 + key */
static int8_t roll_pitch;
static uint16_t roll_wait, roll_count, roll_elapsed; /* ticks to the next hit, hits, ticks since start */
static int32_t roll_gain, roll_tone;
static int32_t filter_low, filter_band, filter_coefficient;
static uint8_t filter_was_open = 1; /* leaving open jumps straight to the cutoff */
/* Comb: a feedback delay line of 23 ms, power of two for a mask. The output
 * is scaled by sqrt(1 - fb^2), which holds the average power of a broad
 * signal steady whatever the feedback. Feedback and scale glide per block. */
enum { COMB_SIZE = 1024 };
static int32_t comb[COMB_SIZE];
static uint32_t comb_write;
static int32_t comb_fb, comb_gain = FULL;
static volatile int32_t ctl_comb_fb, ctl_comb_gain = FULL;
static volatile uint16_t ctl_comb_delay = 535; /* E2, ~12 ms */
/* EQ: the control task writes a band's coefficients, then bumps eq_change;
 * audio copies all four at its next block. A band at 0 dB is skipped. */
static volatile int32_t ctl_eq[4][5];
static volatile uint8_t ctl_eq_on, eq_change;
static int32_t eq_c[4][5], eq_z[4][4]; /* coefficients; x1, x2, y1, y2 */
static uint8_t eq_on, eq_seen;
/* LO-FI: sample-and-hold at `rate` (Q16 of 44.1 kHz) and quantization to
 * a step of 1 << shift; 0 rate = off. */
static volatile uint32_t ctl_lofi_rate;
static volatile uint8_t ctl_lofi_shift;
static uint32_t lofi_phase;
static int32_t lofi_held;
/* Saturation: drive and make-up gain, Q12; 0 drive = off. */
static volatile int32_t ctl_sat_drive, ctl_sat_makeup = 4096;
/* Compression: gain per envelope level (index = envelope / 128), Q12,
 * written by the control task. A peak envelope (0.5 ms attack, 120 ms
 * release) picks the gain, which drops at once and recovers smoothly; the
 * signal is delayed 64 samples (1.5 ms) so the gain is down before a hit's
 * attack arrives. */
enum { COMP_AHEAD = 64 };
static int16_t comp_table[256];
static volatile uint8_t ctl_comp_on;
static int32_t comp_env, comp_gain = 4096; /* envelope Q8 */
static int32_t comp_delay[COMP_AHEAD];
static uint32_t comp_write;
/* Delay in samples for C2..B2: 44100 / f. */
static const uint16_t comb_notes[12] = {674, 636, 601, 567, 535, 505, 477, 450, 425, 401, 378, 357};
#ifdef JUNGLE_TRACE
uint32_t jungle_host_frame;
void jungle_host_trigger(uint32_t frame, unsigned slice, int pitch, int32_t gain);
#endif

void jungle_init(void)
{
    memset(voices, 0, sizeof voices);
    fill_key = 0;
    {
        unsigned hz, bits;   /* LO-FI at its last step, for the instant effect */
        jungle_lofi_view(127U, &hz, &bits);
        lofi_max_rate = (int32_t)(((uint64_t)hz << 16) / 44100U);
        lofi_max_shift = (uint8_t)(16U - bits);
    }
    for (unsigned i = 0; i < JUNGLE_STEPS; ++i) {
        steps[i].active = !(i & 1U);
        steps[i].slice = (uint8_t)(i / 2U % JUNGLE_SLICES);
        steps[i].pitch = 0;
    }
    was_playing = pattern_ready = roll_now = 0;
    shot_pending = -1;
    seen_shot = ctl_shot;
    seen_straight = ctl_straight;
    view_step = view_roll = -1;
}
/* The loop is two bars: its own tempo is 480 s / duration, so at bpm the
 * source advances frames * bpm_x10 / (44100 * 4800) frames per sample. */
/* A time waiting for the next bar (jungle_time_next): worked out here, swapped in by the audio interrupt on the
 * bar's first tick, so the bar's first hit has it already. */
static volatile int8_t pend_time;
static volatile uint16_t pend_eff;
static volatile uint32_t pend_reciprocal, pend_speed;
static volatile uint8_t pend_on;
static uint8_t tempo_switched;
static int8_t time_switched;     /* by how much the time changed at that tick (the clock's time line rescaled) */
static uint32_t speed_for(unsigned bpm)
{
    return (uint32_t)(((umul64(src_frames, bpm) << 24) + 105840000U) / 211680000U);
}
static unsigned scaled(unsigned bpm, int t) { return t > 0 ? bpm << t : bpm >> -t; }
static void update_speed(void)
{
    ctl_speed = speed_for(ctl_bpm);            /* half and double time keep the pitch */
    if (pend_on) pend_speed = speed_for(pend_eff);   /* (another break: its own speed) */
}
/* the time t waiting, worked out at the tempo now */
static void pend_set(int t)
{
    unsigned eff = scaled(ctl_bpm, t);
    pend_on = 0;
    JUNGLE_BARRIER();
    pend_time = (int8_t)t;
    pend_eff = (uint16_t)eff;
    pend_reciprocal = 0xffffffffU / (eff * 4U * JUNGLE_TICKS);
    pend_speed = speed_for(ctl_bpm);
    JUNGLE_BARRIER();
    pend_on = 1;
}
int jungle_bind(const uint8_t *sea, unsigned bytes, unsigned frames)
{
    int ok = sea && frames >= JUNGLE_SLICES * FM1_SEA_FRAMES &&
             bytes >= (frames + FM1_SEA_FRAMES - 1U) / FM1_SEA_FRAMES * SEA_BYTES;
    /* src_generation is odd while the binding is written: the audio keeps the last one meanwhile. */
    src_generation = (uint8_t)(src_generation + 1U);
    JUNGLE_BARRIER();
    src_data = ok ? sea : NULL;
    src_frames = ok ? frames : 0U;
    src_slice = ok ? frames / JUNGLE_SLICES : 0U;
    JUNGLE_BARRIER();
    src_generation = (uint8_t)(src_generation + 1U);
    if (ok) update_speed();
    return ok ? 0 : -1;
}
const uint8_t *jungle_bound(void) { return src_data; }
unsigned jungle_native_bpm_x10(void)
{
    uint32_t frames = src_frames;
    return frames ? (unsigned)((153600000U + frames / 2U) / frames) : 0U;
}
void jungle_play(unsigned on) { ctl_playing = on ? 1U : 0U; }
void jungle_seed(uint32_t seed) { ctl_seed = seed; }
static unsigned bpm_clamp(unsigned bpm_x10)
{
    return bpm_x10 < JUNGLE_BPM_MIN_X10 ? JUNGLE_BPM_MIN_X10 : bpm_x10 > JUNGLE_BPM_MAX_X10 ? JUNGLE_BPM_MAX_X10 : bpm_x10;
}
void jungle_tempo(unsigned bpm_x10)
{
    unsigned bpm = bpm_clamp(bpm_x10), eff = scaled(bpm, ctl_time);
    ctl_reciprocal = 0xffffffffU / (eff * 4U * JUNGLE_TICKS);
    ctl_bpm = (uint16_t)bpm;
    ctl_eff = (uint16_t)eff;
    update_speed();
    if (pend_on) pend_set(pend_time);   /* (the time waiting: at the new tempo) */
}
void jungle_time_next(int t)
{
    t = t < -1 ? -1 : t > 1 ? 1 : t;
    if (!view_playing) {                 /* stopped: at once */
        unsigned eff = scaled(ctl_bpm, t);
        pend_on = 0;
        ctl_time = (int8_t)t;
        ctl_reciprocal = 0xffffffffU / (eff * 4U * JUNGLE_TICKS);
        ctl_eff = (uint16_t)eff;
        update_speed();
        return;
    }
    if (t == ctl_time) { pend_on = 0; return; }
    pend_set(t);
}
int jungle_time(void) { return ctl_time; }
int jungle_time_target(void) { return pend_on ? pend_time : ctl_time; }
unsigned jungle_time_pending(void) { return pend_on; }
static uint8_t clamp127(unsigned v) { return (uint8_t)(v > 127U ? 127U : v); }
void jungle_variation(unsigned rhythm) { ctl_rhythm = clamp127(rhythm); }
void jungle_pitch(int semitones)
{
    ctl_transpose = (int8_t)(semitones < -12 ? -12 : semitones > 12 ? 12 : semitones);
}
void jungle_filter(unsigned value) { ctl_filter = clamp127(value); }
void jungle_warp(unsigned amount) { ctl_warp = clamp127(amount); }
void jungle_triplets(unsigned amount) { ctl_triplets = clamp127(amount); }
void jungle_candy(unsigned amount) { ctl_candy = clamp127(amount); }
void jungle_kick(unsigned amount) { ctl_kick = clamp127(amount); }
void jungle_kick_volume(unsigned amount) { ctl_kick_vol = clamp127(amount); }
void jungle_limiter(unsigned amount) { ctl_limit = (int32_t)clamp127(amount); }
void jungle_transients(unsigned amount) { ctl_trans = (int32_t)clamp127(amount); }
void jungle_candy_bank_clear(void)
{
    bank_n = 0;
    for (unsigned i = 0; i < LOG_SLOTS; ++i) played_n[i] = 0;   /* (a break's memory may be going) */
    last_played = 0;
}
void jungle_candy_bank_add(const uint8_t *data, unsigned frames, const uint8_t *shots)
{
    unsigned n = bank_n;
    if (!data || n >= BANK) return;
    bank[n].data = data;
    bank[n].frames = frames;
    for (unsigned i = 0; i < 8U; ++i) bank[n].shots[i] = shots[i];
    bank_n = (uint8_t)(n + 1U);
}
static uint32_t isqrt(uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = 1U << 30; bit; bit >>= 2) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
    }
    return r;
}
void jungle_feedback(unsigned amount)
{
    /* 0..99%, Q15: the top of the knob reads 100% and rings on for seconds (at 100% it would never stop, and
     * the level held would take all of the break away). sqrt(1 - fb^2) keeps the level within about 2 dB all the
     * way up, depending on the root (measured on the Amen). */
    int32_t fb = (int32_t)(clamp127(amount) * 32440U / 127U);
    ctl_comb_gain = (int32_t)isqrt((1U << 30) - (uint32_t)(fb * fb));
    ctl_comb_fb = fb;
}
#ifdef JUNGLE_TRACE
void jungle_feedback_raw(int32_t fb, int32_t gain) { ctl_comb_fb = fb; ctl_comb_gain = gain; }   /* (host tests) */
#endif
void jungle_eq(unsigned band, int db)
{
    if (band > 3U) return;
    db = db < -12 ? -12 : db > 12 ? 12 : db;
    for (unsigned k = 0; k < 5; ++k) ctl_eq[band][k] = eq_coef[band][db + 12][k];
    ctl_eq_on = (uint8_t)(db ? ctl_eq_on | (1U << band) : ctl_eq_on & ~(1U << band));
    eq_change = (uint8_t)(eq_change + 1U);
}
/* Gain for a level in half-dB (-96..+48), Q12. */
static unsigned half_db_gain(int half_db)
{
    return db_gain[(half_db < -96 ? -96 : half_db > 48 ? 48 : half_db) + 96];
}
/* Rate falls by up to 17.3 dB (44.1 kHz -> 6 kHz), so the gain table
 * serves as the exponential; bits go 16 -> 6. */
void jungle_lofi_view(unsigned amount, unsigned *hz, unsigned *bits)
{
    unsigned a = clamp127(amount);
    *hz = a ? (44100U * half_db_gain(-(int)(a * 346U / 127U) / 10) + 2048U) / 4096U : 44100U;
    *bits = 16U - a * 10U / 127U;
}
void jungle_instant(unsigned mask) { ctl_instant = (uint8_t)(mask & 7U); }
unsigned jungle_instant_active(void) { return view_instant; }
void jungle_lofi(unsigned amount)
{
    unsigned hz, bits;
    jungle_lofi_view(amount, &hz, &bits);
    ctl_lofi_shift = (uint8_t)(16U - bits);
    ctl_lofi_rate = amount ? (uint32_t)(((uint64_t)hz << 16) / 44100U) : 0U;
}
void jungle_saturation(unsigned amount)
{
    /* Drive up to +18 dB. The clipper's 3/2 scale adds 3.5 dB to quiet
     * signals and the clipping takes back about 47% of the drive, so the
     * make-up is -3.5 dB - 53% of the drive (measured on the break). */
    int drive = (int)(clamp127(amount) * clamp127(amount)) * 22 / (127 * 127); /* half-dB */
    ctl_sat_makeup = (int32_t)half_db_gain(-7 - drive * 53 / 100);
    ctl_sat_drive = amount ? (int32_t)half_db_gain(drive) : 0;
}
void jungle_compression(unsigned amount)
{
    ctl_ott = (int32_t)clamp127(amount);
    ctl_comp_on = 0U;
}
void jungle_feedback_note(unsigned pitch_class) { ctl_comb_delay = comb_notes[pitch_class % 12U]; }
void jungle_feedback_delay(unsigned tenths)
{
    unsigned samples = (tenths < 1U ? 1U : tenths > 230U ? 230U : tenths) * 441U / 100U;
    ctl_comb_delay = (uint16_t)(samples ? samples : 1U);
}
void jungle_stretch_hold(unsigned on) { ctl_stretch_hold = on ? 1U : 0U; }
void jungle_stretch_slow(unsigned times)
{
    static const uint16_t gains[3] = {29889, 27853, 26029};
    times = times < 2U ? 2U : times > 4U ? 4U : times;
    ctl_stretch_gain = gains[times - 2U];
    ctl_stretch_ratio = 65536U / times;
}
void jungle_stretch_grain(unsigned piece_ms, unsigned fade_tenths)
{
    unsigned hop = (piece_ms < 3U ? 3U : piece_ms > 80U ? 80U : piece_ms) * 441U / 10U;
    unsigned fade = (fade_tenths < 1U ? 1U : fade_tenths > 300U ? 300U : fade_tenths) * 441U / 100U;
    if (fade > hop) fade = hop;
    /* A single hop write switches; the fields are read once per hit. */
    ctl_grain_fade = (uint16_t)fade;
    ctl_grain_step = ONE_Q24 / fade;
    ctl_grain_hop = (uint16_t)hop;
}
void jungle_filter_resonance(unsigned q_tenths) { ctl_filter_damp = (int32_t)(163840U / (q_tenths < 5U ? 5U : q_tenths > 30U ? 30U : q_tenths)); }
unsigned jungle_filter_hz(unsigned value) { return filter_hz[value > 127U ? 127U : value]; }
void jungle_auto_roll(unsigned on) { ctl_auto = on ? 1U : 0U; }
void jungle_freeze(unsigned on) { ctl_freeze = on ? 1U : 0U; }
void jungle_straight(void) { ctl_straight = (uint8_t)(ctl_straight + 1U); }
void jungle_roll(unsigned key)
{
    if (key < JUNGLE_ROLL_KEYS) ctl_roll = (uint8_t)(1U + key);
}
void jungle_roll_off(void) { ctl_roll = 0; }
void jungle_break_mute(int on) { ctl_mute = on != 0; }
void jungle_candy_solo(int on) { ctl_solo = on != 0; }
void jungle_mash(int on) { ctl_mash = on != 0; }
void jungle_fill(int on) { ctl_fill = on != 0; }
void jungle_loop(int on) { ctl_loop = on != 0; }
unsigned jungle_loop_instant(void) { return loop_instant; }
void jungle_drums(unsigned style, unsigned pattern, unsigned magic)
{
    ctl_style = (uint8_t)style;
    ctl_pattern = (uint8_t)(pattern > 8U ? 8U : pattern);
    ctl_magic = clamp127(magic);
}
void jungle_magic_level(unsigned v) { ctl_lvl_magic = clamp127(v); }
void jungle_levels(unsigned brk, unsigned candy) { ctl_lvl_break = clamp127(brk); ctl_lvl_candy = clamp127(candy); }
int jungle_candy_active(void) { return candy_left > 0; }
uint32_t jungle_candy_steps(void) { return view_candy; }
void jungle_echo_keys(int tape, int triplet) { ctl_dub = tape != 0; ctl_trip = triplet != 0; }
void jungle_one_shot(unsigned slice)
{
    if (slice < JUNGLE_SLICES)
        ctl_shot = (uint16_t)(((ctl_shot >> 4) + 1U) << 4 | slice);
}
int jungle_current_step(void) { return view_step; }
unsigned jungle_filter_now(void) { return view_filter; }
int jungle_current_slice(void) { return voices[0].active || voices[1].active ? view_slice : -1; }
unsigned jungle_triplets_made(void) { return view_made_triplets; }
void jungle_pattern_made(unsigned *rhythm, unsigned *warp)
{
    *rhythm = view_made_rhythm;
    *warp = view_made_warp;
}
int jungle_playing(void) { return view_playing; }
unsigned jungle_tempo_x10(void) { return ctl_bpm; }
int jungle_roll_active(void) { return view_roll; }
void jungle_pattern(struct jungle_step out[JUNGLE_STEPS]) { memcpy(out, steps, sizeof steps); }

/* ---- Audio interrupt ---------------------------------------------------- */

static JUNGLE_AUDIO_CODE unsigned rnd(void)
{
    uint32_t x = rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng = x;
    return x >> 16; /* 0..65535 */
}
/* 0..n-1 without division. */
static JUNGLE_AUDIO_CODE unsigned rnd_below(unsigned n) { return (rnd() * n) >> 16; }

static JUNGLE_AUDIO_CODE void straight_pattern(void)
{
    for (unsigned i = 0; i < JUNGLE_STEPS; ++i) {
        steps[i].active = !(i & 1U);
        steps[i].slice = (uint8_t)((i >> 1) & (JUNGLE_SLICES - 1));
        steps[i].pitch = 0;
        steps[i].stretch = 0;
        steps[i].flip = 0;
        steps[i].triplet = 0;
    }
    fill_key = 0;
}

/* The plugin's generator: 8th-note base, 16th retrigger fills and slice
 * swaps, plus STRETCH hits; the first four 8ths stay plain to anchor the
 * groove. Probabilities are Q16: 0.55 and 0.2 of the 0..127 amount. */
static JUNGLE_AUDIO_CODE void generate(void)
{
    unsigned rhythm = ctl_rhythm, warp = ctl_warp;
    view_made_rhythm = (uint8_t)rhythm;
    view_made_warp = (uint8_t)warp;
    unsigned triplets = ctl_triplets;
    view_made_triplets = (uint8_t)triplets;
    straight_pattern();
    for (unsigned i = 0; i < JUNGLE_STEPS; i += 2) {
        unsigned early = i < 8;
        if (rnd() < rhythm * 284U) {
            steps[i + 1].active = 1;
            steps[i + 1].slice = steps[i].slice;
        }
        if (rnd() < rhythm * 103U)
            steps[i].slice = (uint8_t)rnd_below(JUNGLE_SLICES);
        /* Warp: up to a one-in-two chance per 8th at the top of the knob;
         * two in three stretch, one in three half speed (an octave down). */
        if (!early && rnd() < warp * 258U) {
            if (rnd() < 43691U) steps[i].stretch = 1;
            else if (rnd() < 24576U) steps[i].stretch = 1;   /* so half speed is rare */
            else steps[i].pitch = -12;
        }
    }
    /* TRIPLETS knob: a half bar (never the first) takes one slower cross-rhythm in place of its own hits. Three in
     * four are dotted 8ths, one hit on 16ths 1, 4 and 7; the rest are 8th triplets, one hit three times over a beat.
     * (At 0 no random number is drawn, so the patterns are as before.) */
    /* The flip: on the "and" of beat 3 the break starts again from the top (its kick) and plays on to the
     * end of the bar; the next bar is itself again. A chance per bar that follows the variation: never at
     * 0 (the straight break stays straight), one in four at the middle, one in two at the top. */
    for (unsigned bar = 0; bar < JUNGLE_STEPS; bar += 16U)
        if (rnd() < rhythm * 258U)
            for (unsigned i = 10; i < 16U; ++i) {
                struct jungle_step *st = &steps[bar + i];
                st->active = !(i & 1U);
                st->slice = (uint8_t)((i - 10U) / 2U);
                st->pitch = 0;
                st->stretch = 0;
                st->flip = 1;
                st->triplet = 0;
            }
    /* SEQ fill: the phrase ends with one effect, from 8, 4 or 2 steps before
     * the end. 1/32 rolls only fit the last 2 steps, so 2 steps choose among
     * the 1/16 and 1/32 rolls and STRETCH; longer fills among the other keys. */
    if (ctl_auto) {
        /* (and the three instant effects, in fills of any length) */
        unsigned length = 8U >> rnd_below(3), key;
        if (length == 2U) {
            key = rnd_below(12);
            key = key >= 9U ? FILL_INSTANT - 1U + key - 9U : key == 8U ? STRETCH_KEY : 8U + key;
        } else {
            key = rnd_below(15);
            key = key >= 12U ? FILL_INSTANT - 1U + key - 12U : key;
        }
        fill_key = (uint8_t)(1U + key);
        fill_start = (uint16_t)((JUNGLE_STEPS - length) * JUNGLE_TICKS);
        fill_sweep = rnd_below(4) == 0U;
    }
    pattern_ready = 1;
}

/* A slice pitched up runs fast into the next one, so it stops after
 * `ticks`; a stretch slice runs at half speed and needs no cut. */
static JUNGLE_AUDIO_CODE unsigned pitch_gate(int pitch, unsigned stretch, unsigned ticks)
{
    return pitch > 0 && !stretch ? ticks : 0U;
}

static struct voice candy_voices[2], snare_voices[2];
static JUNGLE_AUDIO_CODE int32_t render_voice(struct voice *v);
static JUNGLE_AUDIO_CODE void trigger(unsigned slice, int pitch, int32_t gain, unsigned gate, int32_t tone, unsigned stretch)
{
    const int asked = pitch;                    /* (before the panel's pitch, for FREEZE) */
    pitch += (instant & JUNGLE_FX_OCTAVE) ? -12 : ctl_transpose;
    if (pitch < -24) pitch = -24;
    if (pitch > 24) pitch = 24;
    stretch |= ctl_stretch_hold | stretch_all;
    if (!blk_data) return;
    if (mute_now && !to_candy) return;
    int other = (to_candy || mashing) && candy_data;
    const uint8_t *from = other ? candy_data : blk_data;
    uint32_t from_frames = other ? candy_frames : blk_frames;
    uint32_t from_slice = other ? candy_frames / JUNGLE_SLICES : blk_slice;
    uint32_t tempo = ctl_speed; /* Q24 */
    /* Two voices: the new one fades in while the old one fades out. */
    struct voice *set = into_snare ? snare_voices : to_candy ? candy_voices : voices;
    struct voice *v = !set[0].active ? &set[0] : !set[1].active ? &set[1] :
                      set[0].env <= set[1].env ? &set[0] : &set[1];
    for (unsigned i = 0; i < 2; ++i) {
        if (set[i].active) set[i].releasing = 1;
        if (!into_snare && candy_voices[i].active) candy_voices[i].releasing = 1;   /* the break coming back ends the burst */
    }
    uint32_t pitched = umul_shr(tempo, pitch_q16[pitch + 24], 16);
    v->rate = stretch ? umul_shr(pitched, ctl_stretch_ratio, 16) : pitched;
    v->grain_rate = stretch ? pitched : 0U;
    if (!into_snare && (last_played = log_new()) != 0) {
        struct played *e = last_played;
        e->type = 0, e->slice = (uint8_t)slice, e->set = (uint8_t)to_candy, e->stretch = (uint8_t)stretch;
        e->pitch = (int8_t)asked, e->gate = (uint16_t)gate, e->level = gain, e->tone = tone;
        e->data = from, e->frames = from_frames, e->kind = 0;
    }
    if (!stretch && ctl_time < 0 && !to_candy) {     /* half time: drawn out to fill its step, at pitch */
        v->rate = pitched >> 1;
        v->grain_rate = pitched;
    }
    v->grain_hop = ctl_grain_hop;
    v->grain_fade = ctl_grain_fade;
    v->grain_step = ctl_grain_step;
    v->grain_age = 0;
    v->rising = 1;
    /* The tick fell between samples: start where the slice would be by now. */
    uint32_t ahead = umul_shr(tick_late, v->rate, 16);
    v->data = from;
    v->frames = from_frames;
    view_slice = (int8_t)slice;
    v->pos = slice * from_slice + (ahead >> 24);
    v->frac = ahead & 0xffffffU;
    for (unsigned r = 0; r < 2; ++r) {
        struct reader *g = &v->read[r];
        g->pos = v->pos;
        g->frac = v->frac;
        g->cached[0] = g->cached[1] = g->state_group = NO_GROUP;
    }
    v->env = 0;
    v->gain = stretch ? (gain * ctl_stretch_gain) >> 15 : gain;
    v->tone = tone;
    v->low = 0;
    v->gate = (uint16_t)gate;
    v->active = 1;
    v->releasing = 0;
#ifdef JUNGLE_TRACE
    jungle_host_trigger(jungle_host_frame, slice, pitch, gain);
#endif
}

static JUNGLE_AUDIO_CODE unsigned auto_request(void)
{
    return ctl_auto && fill_key && fill_key < FILL_INSTANT && bar_tick >= fill_start ? fill_key : 0U;
}

static JUNGLE_AUDIO_CODE void fire_roll(void)
{
    unsigned key = (unsigned)(roll_now - 1U), variant = rolls[key].kind;
    unsigned every = rolls[key].ticks, gate = 0, n = roll_count < 12 ? roll_count : 12;
    /* Build: a beat each of 1/4, 1/8 and 1/16, then 1/32 until release. */
    if (variant == BUILD)
        every = roll_elapsed < BEAT ? BEAT : roll_elapsed < 2 * BEAT ? BEAT / 2 :
                roll_elapsed < 3 * BEAT ? BEAT / 4 : BEAT / 8;
    int pitch = roll_pitch;
    int32_t gain = FULL, tone = FULL;
    if (variant == DOWN) pitch -= 2 * (int)n;
    else if (variant == UP) pitch += 2 * (int)n;
    else if (variant == SHRINK) {
        gain = roll_gain;
        roll_gain = (roll_gain * 27853) >> 15; /* -1.4 dB per repeat */
        gate = (every * (8U - (n < 7 ? n : 7U))) >> 3;
        if (!gate) gate = 1;
    } else if (variant == GATE) {
        gate = every * 2U / 5U;                    /* on, off */
    } else if (variant == ECHO) {
        /* -2.5 dB and a lower cutoff per repeat: ~5 kHz, 2 kHz, 900 Hz ... */
        gain = roll_gain;
        tone = roll_tone;
        roll_gain = (roll_gain * 24576) >> 15;
        roll_tone = (roll_tone * 22938) >> 15;
    }
    if (!gate) gate = pitch_gate(pitch, 0, every);
    trigger(roll_slice, pitch, gain, gate, tone, 0);
    ++roll_count;
    roll_wait = (uint16_t)every;
}

/* A three-band up-and-down compressor after the manner of OTT, leaning to a U: low and top forward, the
 * middle back. The bands add back to the input exactly when left alone. */
struct ott { int32_t l1, l2, h1, h2, env[3], gain[3], to[3], peak; uint32_t n; };
static struct ott ott_break, ott_candy, ott_magic;
/* Q12 gains of low, middle and top */
static const int32_t tilt_break[3] = {6200, 3900, 7000}, tilt_candy[3] = {7200, 2600, 10500};
static inline int32_t ott_run(struct ott *o, int32_t x, int32_t amount, const int32_t *tilt)
{
    static const int32_t aim[3] = {10500, 4200, 5200};
    static const uint8_t attack[3] = {8, 7, 6}, release[3] = {13, 12, 11};
    o->l1 += mul_shr((x << 8) - o->l1, 560, 15);                /* 120 Hz */
    o->l2 += mul_shr(o->l1 - o->l2, 560, 15);
    o->h1 += mul_shr((x << 8) - o->h1, 9800, 15);               /* 2.5 kHz */
    o->h2 += mul_shr(o->h1 - o->h2, 9800, 15);
    int32_t band[3], y = 0;
    band[0] = o->l2 >> 8;
    band[1] = (o->h2 >> 8) - band[0];
    band[2] = x - (o->h2 >> 8);
    for (unsigned i = 0; i < 3; ++i) {
        int32_t m = band[i] < 0 ? -band[i] : band[i], e = o->env[i];
        e += (m - e) >> (m > e ? attack[i] - 2 : release[i]);
        o->env[i] = e;
        if (!(o->n & 15U)) {
            int32_t want = (aim[i] << 12) / (e > 200 ? e : 200);
            if (want > 3 * 4096) want = 3 * 4096;               /* up to 10 dB of lift */
            if (e < 600) want = 4096 + (want - 4096) * e / 600; /* leave the noise floor down */
            o->to[i] = mul_shr(3 * want / 4 + 1024, tilt[i], 12);
        }
        if (!o->gain[i]) o->gain[i] = 4096;
        o->gain[i] += (o->to[i] - o->gain[i]) >> 6;             /* smooth: no buzz */
        y += mul_shr(band[i], o->gain[i], 12);
    }
    ++o->n;
    int32_t a = y < 0 ? -y : y;                                 /* soft top */
    o->peak = a > o->peak ? a : o->peak - (o->peak >> 11);      /* turned down, not clipped */
    if (o->peak > 27000) y = y * (int32_t)((27000 << 10) / o->peak) >> 10;
    return x + (y - x) * amount / 127;
}

/* CANDY: on a 16th the break may drop out (it ducks completely) for a burst, all on the grid, with a rest
 * after it. Each burst draws a break, a figure, a note length, a gate, a place in the stereo field and how
 * much of an echo it leaves, as it plays, so it does not come back with the loop. */
enum { CANDY_SCATTER, CANDY_RISE, CANDY_FALL, CANDY_BOOM, CANDY_ROLL, CANDY_POLY, CANDY_STAB, CANDY_BROKEN,
       CANDY_CLOUD, CANDY_HALF, CANDY_SWELL, CANDY_DRONE, CANDY_ZIP, CANDY_ERRATIC, CANDY_PERC,
       CANDY_SPARKLE, CANDY_KINDS };
enum { SHAPE_FLAT, SHAPE_SWELL, SHAPE_DIE, SHAPE_PULSE };
static JUNGLE_AUDIO_CODE void candy_break(void)
{
    unsigned n = bank_n;
    candy_data = 0;
    if (!n) return;
    unsigned i = rnd_below(n);
    candy_data = bank[i].data;
    candy_frames = bank[i].frames;
    candy_shots = bank[i].shots;
}

static JUNGLE_AUDIO_CODE void candy_start(unsigned step)
{
    static const uint8_t lengths[8] = {2, 3, 4, 4, 6, 6, 8, 12};
    /* 16th, dotted 16th, dotted 8th (three against four), 8th, quarter (half time) */
    static const uint8_t grid[8] = {48, 24, 48, 96, 48, 144, 96, 48};
    if (candy_rest && !solo_now) { --candy_rest; return; }
    unsigned weight = (step & 15U) == 12U ? 300U : (step & 15U) == 8U || (step & 15U) == 14U ? 160U :
                      !(step & 1U) ? 40U : 12U;
    if (!solo_now && (step < 4U || rnd() >= ctl_candy * (uint32_t)weight))
        return;
    /* Below 100 the groove is held: a bar's first beat is never taken, its third (half way) only one time in eight */
    unsigned beat = step & 15U, held = ctl_candy < 100U && !solo_now;
    if (held && (beat < 4U || (beat >= 8U && beat < 12U && rnd() >= 8192U)))
        return;
    unsigned room = !held ? JUNGLE_STEPS - step : beat < 8U && rnd() >= 8192U ? 8U - beat : 16U - beat;
    unsigned len = lengths[rnd_below(8)];
    candy_hot = rnd_below(256) < candy_heat();
    static const uint8_t calm[16] = {CANDY_SCATTER, CANDY_SCATTER, CANDY_BROKEN, CANDY_BROKEN, CANDY_POLY,
        CANDY_POLY, CANDY_STAB, CANDY_STAB, CANDY_HALF, CANDY_BOOM, CANDY_CLOUD, CANDY_ERRATIC, CANDY_FALL,
        CANDY_SPARKLE, CANDY_SWELL, CANDY_RISE};
    static const uint8_t wild[8] = {CANDY_PERC, CANDY_PERC, CANDY_PERC, CANDY_ERRATIC, CANDY_ZIP, CANDY_BROKEN,
        CANDY_ROLL, CANDY_SPARKLE};
    candy_kind = candy_hot ? wild[rnd_below(8)] : calm[rnd_below(16)];
    if (candy_kind == last_kind && candy_kind != CANDY_PERC) candy_kind = candy_hot ? CANDY_PERC : CANDY_BROKEN;
    last_kind = candy_kind;
    if ((candy_kind == CANDY_RISE || candy_kind == CANDY_ROLL || candy_kind == CANDY_POLY) && len < 6U) len = 6;
    if (step + len > JUNGLE_STEPS) len = JUNGLE_STEPS - step;
    candy_left = (uint16_t)(len * JUNGLE_TICKS);
    candy_at = 0;
    candy_rest = (uint8_t)(candy_hot ? rnd_below(3) : 2U + rnd_below(8));
    candy_every = grid[rnd_below(8)];
    if (candy_kind == CANDY_BROKEN) candy_every = JUNGLE_TICKS;
    if (candy_kind == CANDY_CLOUD) candy_every = JUNGLE_TICKS / 2;
    if (candy_kind == CANDY_POLY) candy_every = rnd() & 1U ? 144 : 72;
    if (candy_kind == CANDY_HALF) candy_every = 192;
    candy_gate = (uint8_t)rnd_below(3);        /* short, whole, ringing */
    candy_mask = (uint16_t)(rnd() | 1U);
    candy_slice = (uint8_t)rnd_below(JUNGLE_SLICES);
    candy_break();
    if ((candy_kind == CANDY_SWELL || candy_kind == CANDY_DRONE) && len < 6U) {
        len = 6U + rnd_below(7);
        if (step + len > JUNGLE_STEPS) len = JUNGLE_STEPS - step;
        candy_left = (uint16_t)(len * JUNGLE_TICKS);
    }
    if (candy_left > room * JUNGLE_TICKS)         /* stop short of the beat that is held */
        candy_left = (uint16_t)(room * JUNGLE_TICKS);
    candy_len = candy_left;
    candy_next = 0;
    candy_shift = (uint8_t)rnd_below(11);        /* the whole burst up or down, -5 to +5 */
    candy_shape = rnd() < 49152U ? SHAPE_FLAT : rnd() & 1U ? SHAPE_DIE : SHAPE_PULSE;
    if (candy_kind == CANDY_PERC) {              /* a new rhythm every time */
        candy_every = rnd() < 60000U ? 24 : 32;  /* 32nds, rarely triplets */
        candy_shape = SHAPE_FLAT;
        perc_hits = (uint8_t)(3U + rnd_below(6));       /* of every 8 places */
        perc_turn = (uint8_t)rnd_below(8);
    }
    if (candy_hot && candy_every > 48U && candy_kind != CANDY_PERC) candy_every = rnd() & 1U ? 24 : 48;
    candy_sparkle = candy_kind == CANDY_SPARKLE || rnd() < (candy_hot ? 20000U : 8000U);
    if (candy_kind == CANDY_SWELL) candy_shape = SHAPE_SWELL;
    if (candy_kind == CANDY_STAB || candy_kind == CANDY_BOOM) candy_shape = SHAPE_FLAT;
    /* higher up the knob: tighter and faster; nothing long */
    unsigned heat = candy_heat();
    if (heat > 128U && (candy_kind == CANDY_SWELL || candy_kind == CANDY_DRONE || candy_kind == CANDY_BOOM ||
                        candy_kind == CANDY_HALF || candy_kind == CANDY_CLOUD || candy_kind == CANDY_RISE))
        candy_kind = CANDY_PERC, candy_every = rnd() & 1U ? 24 : 48;
    if (rnd_below(256) < heat && candy_every > 48U) candy_every = rnd() & 1U ? 24 : 48;
    if (ctl_eff >= 1650 && candy_every > 96U) candy_every = 96;
    candy_vowel = rnd() < 8000U;                /* a burst speaks now and then */
    /* where it sits: ping-pong only now and then */
    unsigned where = rnd_below(16);
    candy_space = where < 5U ? SPACE_SIDE : where < 9U ? SPACE_ORBIT : where < 12U ? SPACE_JUMP :
                  where < 15U ? SPACE_SPLIT : SPACE_PINGPONG;
    candy_side = rnd() & 1U ? 1 : -1;
    pos_to = candy_side * 256;
    pos_step = 0;
    if (candy_space == SPACE_ORBIT) {
        pos_now = -pos_to;
        pos_step = candy_side * (int32_t)(512U / (len * 4U) + 1U);
        pos_to = pos_now;
    }
    /* the tail: mostly none, sometimes a short one, now and then a long one */
    unsigned tail = rnd_below(16);
    candy_send = tail >= 13U;
    if (candy_send) {
        unsigned s = (unsigned)JUNGLE_RATE * 150U / (ctl_eff ? (unsigned)ctl_eff : 1600U);
        unsigned a = s * 3U, b = s * 2U;       /* dotted 8th and 8th: on the grid, never the same */
        if (a >= ECHO_SIZE) a = ECHO_SIZE - 1U;
        if (b >= ECHO_SIZE) b = ECHO_SIZE - 1U;
        echo_time = candy_side > 0 ? a : b;
        echo_time_r = candy_side > 0 ? b : a;
        echo_fb = tail == 15U ? 205 : 80;
        echo_cross = candy_space == SPACE_PINGPONG;
        if (tail == 14U) {                     /* a wash: short uneven lines, long to die */
            echo_time = 1499;
            echo_time_r = 2111;
            echo_fb = 212;
            echo_cross = 1;
        }
    }
    for (unsigned i = 0; i < 2; ++i)
        if (voices[i].active) voices[i].releasing = 1;
}

static JUNGLE_AUDIO_CODE void sparkle(void)
{
    unsigned i = spark_next++ % SPARKS;
    spark[i].inc = (180U + rnd_below(520)) << 21;         /* about 3.9 to 15 kHz */
    spark[i].phase = 0;
    spark[i].env = 32767;
    spark[i].pan = (int16_t)((int)rnd_below(513) - 256);
    spark[i].move = (int16_t)(spark[i].pan > 0 ? -(int)rnd_below(5) : (int)rnd_below(5));  /* some cross over */
}

static JUNGLE_AUDIO_CODE void spark_render(int32_t *l, int32_t *r)
{
    uint32_t w = spark_at & (SPARK_RING - 1);
    for (unsigned i = 0; i < SPARKS; ++i) {
        if (spark[i].env < 40) continue;
        spark[i].phase += spark[i].inc;
        int32_t t = (int32_t)spark[i].phase >> 16;                        /* -32768..32767 */
        int32_t a = t < 0 ? -t : t;
        int32_t y = (t * (32768 - a)) >> 13;                              /* near enough a sine */
        y = y * (spark[i].env >> 3) >> 14;                                /* up to about 8000 */
        spark[i].env -= (spark[i].env >> 10) + 1;
        if (!(spark_at & 255U)) {
            int32_t pan = spark[i].pan + spark[i].move * 2;
            spark[i].pan = (int16_t)(pan > 256 ? 256 : pan < -256 ? -256 : pan);
        }
        int32_t pan = spark[i].pan, p = pan < 0 ? -pan : pan;
        uint32_t late = (uint32_t)(p * 30 >> 8);
        int32_t near = y, far = y * (256 - (p * 180 >> 8)) >> 8;
        spark_l[(w + (pan > 0 ? late : 0U)) & (SPARK_RING - 1)] += pan > 0 ? far : near;
        spark_r[(w + (pan < 0 ? late : 0U)) & (SPARK_RING - 1)] += pan < 0 ? far : near;
    }
    *l = spark_l[w];
    *r = spark_r[w];
    spark_l[w] = spark_r[w] = 0;
    ++spark_at;
}

static JUNGLE_AUDIO_CODE void candy_note(void);
static JUNGLE_AUDIO_CODE void candy_fire(void)
{
    if (candy_sparkle && !(candy_at % 24U) && rnd() < (candy_kind == CANDY_SPARKLE ? 40000U : 12000U)) sparkle();
    static const int8_t far[] = {-24, -19, -12, -5, 7, 12, 19, 24};
    unsigned every = candy_every, gate, n, slice = candy_slice, stretch = 0;
    int pitch = 0;
    int32_t tone = FULL;
    if (pos_step && !(candy_at % 12U)) {       /* circling the head */
        pos_to += pos_step;
        if (pos_to > 256 || pos_to < -256) pos_step = -pos_step;
    }
    if (candy_kind == CANDY_ROLL && candy_left <= 2U * JUNGLE_TICKS)
        every = JUNGLE_TICKS / 2;              /* the roll doubles for its last 8th */
    if (candy_at < candy_next) return;
    n = candy_at / every;
    if (candy_kind == CANDY_ZIP) {               /* speeds up or slows down, on the 64ths */
        unsigned left = candy_shift & 1U ? candy_left : candy_at;
        every = 12U * (1U + left / 96U);
        n = candy_at / 24U;
    } else if (candy_kind == CANDY_ERRATIC) {
        static const uint8_t any[6] = {24, 24, 48, 48, 96, 48};
        every = any[rnd_below(6)];
        n = candy_at / 48U;
    }
    candy_next = (uint16_t)(candy_at + every);
    gate = candy_gate == 0 ? every / 2U : candy_gate == 1 ? every : every * 3U;
    if (gate < JUNGLE_TICKS / 2) gate = JUNGLE_TICKS / 2;
    switch (candy_kind) {
    case CANDY_RISE:   pitch = -12 + 2 * (int)n; break;
    case CANDY_FALL:   pitch = 19 - 4 * (int)n; break;
    case CANDY_ROLL:   pitch = (int)n; gate = every; break;
    case CANDY_BOOM:   if (n) return; pitch = -24; stretch = rnd() & 1U; gate = candy_left; break;
    case CANDY_STAB:   if (n) return; pitch = far[rnd_below(8)]; break;
    case CANDY_POLY:   pitch = n % 3U == 2U ? 12 : 0; break;
    case CANDY_HALF:   pitch = -12; gate = every; slice = rnd_below(JUNGLE_SLICES); break;
    case CANDY_BROKEN: if (!(candy_mask >> (n & 15U) & 1U)) return; candy_break(); pitch = far[rnd_below(8)];
                       slice = rnd_below(JUNGLE_SLICES); break;
    case CANDY_CLOUD:  pitch = 12 + (int)rnd_below(13); slice = rnd_below(JUNGLE_SLICES); stretch = 1;
                       gate = every / 2U; break;
    case CANDY_SWELL:  if (n && candy_gate) return; pitch = -12; stretch = 1; gate = candy_gate ? candy_left : every; break;
    case CANDY_DRONE:  if (candy_at) return; pitch = -24; stretch = 1; gate = candy_left; break;
    case CANDY_ZIP:    pitch = (int)(n & 7U) * 3; gate = every; break;
    case CANDY_ERRATIC: candy_break(); pitch = far[rnd_below(8)]; slice = rnd_below(JUNGLE_SLICES);
                       stretch = rnd() < 8192U; gate = every; break;
    case CANDY_PERC:
        if (!(((n + perc_turn) * perc_hits) % 8U < perc_hits) && rnd() > 9000U) return;
        candy_break(); pitch = far[rnd_below(8)]; slice = rnd_below(JUNGLE_SLICES); gate = every;
        if (!(n & 7U)) perc_hits = (uint8_t)(2U + rnd_below(6));
        break;
    case CANDY_SPARKLE: if (rnd() < 40000U) return; pitch = 24; gate = every / 2U; break;
    default:           candy_break(); pitch = far[rnd_below(8)]; slice = rnd_below(JUNGLE_SLICES);
                       stretch = rnd() < 16384U; break;
    }
    if (rnd() < 16384U && candy_kind != CANDY_BOOM) tone = FULL / 3;   /* now and then a darker hit */
    if (candy_space == SPACE_JUMP) pos_to = (int32_t)rnd_below(513) - 256;
    if (candy_space == SPACE_PINGPONG) { candy_side = -candy_side; pos_to = candy_side * 256; }
    if (candy_data && candy_kind != CANDY_RISE && candy_kind != CANDY_ROLL && candy_kind != CANDY_SWELL &&
        candy_kind != CANDY_DRONE && candy_kind != CANDY_BOOM) {
        /* the shots: 0 and 2 kicks, 1 3 4 5 snares, 6 hat, 7 ride */
        unsigned what = rnd_below(16);
        if (what < 7U) { slice = candy_shots[6U + (what & 1U)]; pitch = (int)rnd_below(13); }
        else if (what < 11U) { slice = candy_shots[what == 7U ? 1 : what - 5U]; pitch = (int)rnd_below(8); }
        else if (what < 14U) { slice = candy_shots[what & 1U ? 0 : 2]; pitch = -(int)(5U + rnd_below(8)); }
    }
    if (candy_hot && gate > JUNGLE_TICKS) gate = JUNGLE_TICKS;
    pitch += (int)candy_shift - 5;
    if (pitch < -7 && candy_kind != CANDY_BOOM && candy_kind != CANDY_DRONE) pitch = -7;  /* low is slow to speak */
    int32_t level = rnd() < 16384U ? FULL / 2 : FULL;  /* accents */
    to_candy = 1;
    trigger(slice, pitch, level, gate, tone, stretch);
    to_candy = 0;
    {   /* mostly things that bite at the front: zaps, noise snaps, dives, stutters; a rise is rare */
        static const uint8_t bite[16] = {HIT_PLAIN, HIT_PLAIN, HIT_PLAIN, HIT_DIVE, HIT_DIVE, HIT_DIVE, HIT_ZAP,
            HIT_ZAP, HIT_ZAP, HIT_CRUNCH, HIT_CRUNCH, HIT_CRUNCH, HIT_RING, HIT_RING, HIT_CRUNCH, HIT_ZAP};
        hit_kind = candy_hot || rnd() < 32768U ? bite[rnd_below(16)] : HIT_PLAIN;
    }
    if (candy_vowel || rnd() < 1500U) {         /* a vowel, sliding into another */
        hit_kind = 255;
        vowel_a = (uint8_t)rnd_below(5);
        vowel_b = (uint8_t)rnd_below(5);
        buzz_inc = (100U + rnd_below(140)) * 97392U;     /* a voice: 100 to 240 Hz */
    }
    hit_age = 0;
    hit_phase = 0;
    hit_step = 0x08000000U + (rnd() << 14);              /* the zap's and the ring's pitch */
    hit_loop = 180U + rnd_below(800);                    /* the stutter's length */
    hit_rate = 0;
    for (unsigned k = 0; k < 2; ++k) {
        struct voice *v = &candy_voices[k];
        if (v->active && !v->releasing && !v->grain_rate && (hit_kind == HIT_DIVE || hit_kind == HIT_RISE)) {
            hit_rate = v->rate;
            v->rate = hit_kind == HIT_DIVE ? v->rate * 5U : v->rate / 4U;
        }
    }
    candy_note();
}

/* One sample of candy: levelled, placed round the head (the far ear later, quieter and duller, as a head
 * does it), and into the echo if this burst leaves one. */
static JUNGLE_AUDIO_CODE void candy_note(void)      /* the last hit's character, for FREEZE */
{
    if (!last_played || loop_on) return;
    last_played->kind = hit_kind, last_played->ckind = candy_kind, last_played->hot = candy_hot;
    last_played->where = (int16_t)pos_to;
}

static JUNGLE_AUDIO_CODE void candy_render(int32_t *l, int32_t *r)
{
    int32_t x = 0;
    for (unsigned k = 0; k < 2; ++k)
        if (candy_voices[k].active) x += render_voice(&candy_voices[k]);
    if (hit_rate && !(hit_age & 31U))            /* the dive or the rise settles on its pitch in some 20 ms */
        for (unsigned k = 0; k < 2; ++k) {
            struct voice *v = &candy_voices[k];
            if (v->active && !v->releasing && !v->grain_rate)
                v->rate = (uint32_t)((int32_t)v->rate + ((int32_t)hit_rate - (int32_t)v->rate) / 6);
        }
    int32_t mag = x < 0 ? -x : x;
    candy_env = mag > candy_env ? mag : candy_env - (candy_env >> 10);
    if (!(echo_at & 255U)) {
        int32_t want = (18000 << 8) / (candy_env > 3700 ? candy_env : 3700);
        candy_level += (want - candy_level) / 4;
    }
    x = (x * candy_level) >> 8;
    x = x > 14000 ? 14000 + (x - 14000) / 4 : x < -14000 ? -14000 + (x + 14000) / 4 : x;
    x = x > 19000 ? 19000 : x < -19000 ? -19000 : x;
    if (hit_kind == HIT_ZAP && hit_age < 900U) {          /* a falling square chirp */
        hit_phase += hit_step;
        hit_step -= hit_step >> 8;
        x += (hit_phase >> 31 ? 1 : -1) * (int32_t)((900U - hit_age) * 11U);
    } else if (hit_kind == HIT_CRUNCH && hit_age < 500U) { /* a snap of noise */
        hit_noise = hit_noise * 1664525U + 1013904223U;
        x += ((int32_t)(hit_noise >> 17) - 16384) * (int32_t)(500U - hit_age) / 500;
    } else if (hit_kind == HIT_RING && hit_age < 2600U) {
        hit_phase += hit_step << 1;
        if (hit_phase >> 31) x = -x;
    } else if (hit_kind == HIT_STUTTER && hit_age < hit_loop * 4U) {   /* the very front, four times */
        if (hit_age < hit_loop) hit_mem[hit_age] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
        else x = hit_mem[hit_age % hit_loop];
    }
    if (hit_kind == 255) {                        /* two formants over the hit and a little throat */
        static const int16_t vowel[5][2] = {{3400, 5080}, {2470, 8550}, {1260, 10560}, {2660, 3920}, {1400, 4060}};
        int32_t glide = hit_age < 4096U ? (int32_t)hit_age : 4096, out = 0;
        buzz += buzz_inc + (uint32_t)(((int32_t)(hit_age >> 2 & 2047U) - 1024) * (int32_t)(buzz_inc >> 16));  /* vibrato */
        int32_t in = x + (candy_voices[0].active || candy_voices[1].active ? ((int32_t)(buzz >> 19) - 4096) : 0);
        for (unsigned k = 0; k < 2; ++k) {
            int32_t f = vowel[vowel_a][k] + (((vowel[vowel_b][k] - vowel[vowel_a][k]) * glide) >> 12);
            int32_t high = in - vow_low[k] - mul_shr(vow_band[k], 4200, 15);
            vow_band[k] += mul_shr(high, f, 15);
            vow_low[k] += mul_shr(vow_band[k], f, 15);
            out += vow_band[k];
        }
        int32_t high3 = in - vow_low[2] - mul_shr(vow_band[2], 3200, 15);   /* the throat's 2.8 kHz */
        vow_band[2] += mul_shr(high3, 13000, 15);
        vow_low[2] += mul_shr(vow_band[2], 13000, 15);
        x = out / 4 + vow_band[2] / 12 + x / 10;
    }
    ++hit_age;
    x = ott_run(&ott_candy, x, 127, tilt_candy);
    {   /* driven hard into a soft curve: dense and saturated */
        int32_t t = x * 5 / 2;
        t = t > 60000 ? 60000 : t < -60000 ? -60000 : t;
        x = t * 1024 / ((32768 + (t < 0 ? -t : t)) >> 5);
        x = x * 15 / 16;
    }
    if (candy_kind != CANDY_SWELL && candy_kind != CANDY_DRONE && hit_age > 300U) {   /* a hit, not a wash */
        int32_t g = 256 - (int32_t)((hit_age - 300U) >> (candy_hot ? 3 : 4));
        x = x * (g > 0 ? g : 0) >> 8;
    }
    /* the front of the hit stands up over its body */
    int32_t accent = !candy_hot ? 256 :
                     hit_age < 300U ? 330 : hit_age < 1800U ? 330 - (int32_t)(hit_age - 300U) / 9 : 164;
    x = x * accent >> 8;
    x = x > 24000 ? 24000 : x < -24000 ? -24000 : x;
    if (candy_left && !(echo_at & 63U)) {
        int32_t done = candy_len ? (int32_t)(((uint32_t)(candy_len - candy_left) << 15) / candy_len) : 0;
        shape_to = candy_shape == SHAPE_SWELL ? 1500 + mul_shr(done, done, 15) * 31 / 32 :
                   candy_shape == SHAPE_DIE ? 32767 - done * 7 / 8 :
                   candy_shape == SHAPE_PULSE ? (candy_at / 48U & 1U ? 9000 : 32767) : 32767;
    }
    shape_now += (shape_to - shape_now) >> 6;
    x = mul_shr(x, shape_now, 15);
    {   /* forward in the mix: peaks held, then the whole made up */
        int32_t top = x < 0 ? -x : x;
        candy_peak = top > candy_peak ? top : candy_peak - (candy_peak >> 9);
        if (candy_peak > 11000) x = x * ((11000 << 10) / candy_peak + 1024) >> 11;   /* 2:1 above */
        x = x * 2;
        x = x > 22000 ? 22000 + (x - 22000) / 5 : x < -22000 ? -22000 + (x + 22000) / 5 : x;
    }
    if (!(echo_at & 7U)) pos_now += pos_to > pos_now ? 1 : pos_to < pos_now ? -1 : 0;
    if ((candy_space == SPACE_JUMP || candy_space == SPACE_PINGPONG) && !candy_env) pos_now = pos_to;
    ear[ear_at & (EAR_SIZE - 1)] = (int16_t)x;
    int32_t nl, nr;
    if (candy_space == SPACE_SPLIT) {          /* very wide: the other side 11 ms behind */
        nl = x;
        nr = ear[(ear_at - 480U) & (EAR_SIZE - 1)];
        if (candy_side < 0) { int32_t t = nl; nl = nr; nr = t; }
    } else {
        int32_t a = pos_now < 0 ? -pos_now : pos_now;
        int32_t late = ear[(ear_at - (uint32_t)(a * 31 >> 8)) & (EAR_SIZE - 1)];
        far_low += (late - far_low) >> 2;
        int32_t far = late + (((far_low - late) * a) >> 8);
        far = (far * (256 - (a * 170 >> 8))) >> 8;
        nl = pos_now > 0 ? far : x;
        nr = pos_now > 0 ? x : far;
    }
    ++ear_at;
    int32_t el = echo_l[(echo_at - echo_time) & (ECHO_SIZE - 1)];
    int32_t er = echo_r[(echo_at - echo_time_r) & (ECHO_SIZE - 1)];
    damp_l += ((echo_cross ? er : el) - damp_l) / 2;
    damp_r += ((echo_cross ? el : er) - damp_r) / 2;
    int32_t wl = (candy_send ? nl * 3 / 8 : 0) + damp_l * echo_fb / 256;
    int32_t wr = (candy_send ? nr * 3 / 8 : 0) + damp_r * echo_fb / 256;
    echo_l[echo_at & (ECHO_SIZE - 1)] = (int16_t)(wl > 32767 ? 32767 : wl < -32768 ? -32768 : wl);
    echo_r[echo_at & (ECHO_SIZE - 1)] = (int16_t)(wr > 32767 ? 32767 : wr < -32768 ? -32768 : wr);
    ++echo_at;
    if (!candy_left && !candy_env) candy_send = 0;
    int32_t kl, kr;
    spark_render(&kl, &kr);
    *l = nl + el + kl;
    *r = nr + er + kr;
}

/* Nothing leaves louder than full scale: the last few dB are rounded off. */
static inline int32_t ceiling(int32_t x)
{
    int32_t a = x < 0 ? -x : x;
    if (a <= 29500) return x;
    a = 29500 + ((a - 29500) >> 3);
    if (a > 32767) a = 32767;
    return x < 0 ? -a : a;
}

/* The break's last effects: TRANSIENTS, then the LIMITER. */
static JUNGLE_AUDIO_CODE int32_t punch(int32_t x)
{
    int32_t amount = ctl_trans, limit = ctl_limit, m;
    if (ctl_ott) x = ott_run(&ott_break, x, ctl_ott * (ctl_ott + 64) / 191, tilt_break);
    m = x < 0 ? -x : x;
    if (amount) {
        int32_t in = x;
        tr_short = m > tr_short ? m : tr_short - (tr_short >> 8);   /* the outline of the waveform */
        tr_fast += (tr_short - tr_fast) >> 4;
        tr_slow += (tr_short - tr_slow) >> (tr_short > tr_slow ? 10 : 9);   /* what it has been lately */
        tr_long = tr_short > tr_long ? tr_short : tr_long - (tr_long >> 13);
        if (!(fx_n & 7U)) {
            /* Q8: only a real jump, over half as much again as lately, counts as a hit */
            int32_t over = tr_fast - tr_slow - (tr_slow >> 1);
            int32_t hit = over > 0 ? (over << 8) / (tr_fast + 1) : 0;
            int32_t tail = 256 - ((tr_short << 8) / (tr_long + 1));
            if (tail < 0) tail = 0;
            int32_t want = 4096 + hit * amount * 160 / 127;                      /* the hit */
            want = (want * (256 - tail * amount * 6 / (127 * 8))) >> 8;         /* the tail: gated */
            tr_gain += (want - tr_gain) / (want > tr_gain ? 2 : 6);
        }
        /* below 400 Hz left as it is, the middle barely touched, the top (snares, hats) takes the sharpening */
        tr_l1 += mul_shr((x << 8) - tr_l1, 1870, 15);       /* 400 Hz */
        tr_l2 += mul_shr(tr_l1 - tr_l2, 1870, 15);
        tr_h1 += mul_shr((x << 8) - tr_h1, 11500, 15);      /* 3 kHz */
        tr_h2 += mul_shr(tr_h1 - tr_h2, 11500, 15);
        int32_t low = tr_l2 >> 8, mid = (tr_h2 >> 8) - low, high = x - (tr_h2 >> 8);
        x = mul_shr(mid, 4096 + (tr_gain - 4096) / 4, 12) + mul_shr(high, tr_gain, 12);
        /* BOOM: a resonance at 55 Hz that the kick sets ringing, held well under full scale */
        boom_in += mul_shr((in << 8) - boom_in, 900, 15);
        boom_bp += mul_shr(boom_in - boom_lp - mul_shr(boom_bp, 6000, 15), 257, 15);
        boom_lp += mul_shr(boom_bp, 257, 15);
        int32_t boom = mul_shr(boom_bp >> 8, 17000, 15) * amount / 127;
        boom = boom > 7000 ? 7000 + (boom - 7000) / 4 : boom < -7000 ? -7000 + (boom + 7000) / 4 : boom;
        /* the sharpened part gives way if the sum would clip: the kick is not turned down with it */
        int32_t room = 31000 - (low < 0 ? -low : low), top = x < 0 ? -x : x;
        if (room < 2000) room = 2000;
        tr_peak = top > tr_peak ? top : tr_peak - (tr_peak >> 10);
        if (tr_peak > room) x = x * ((room << 10) / tr_peak) >> 10;
        x += low + boom / 2;
    }
    if (limit) {
        x = mul_shr(x, 256 + limit * limit * 320 / (127 * 127), 8);  /* up to +7 dB into it */
        m = x < 0 ? -x : x;
        int32_t was = lim_env;
        lim_env = m > lim_env ? m : lim_env - (lim_env >> 13);
        if (lim_env != was && (m >= lim_env || !(fx_n & 31U)))
            lim_gain = lim_env > 28000 ? (int32_t)((28000U << 12) / (uint32_t)lim_env) : 4096;
        x = mul_shr(x, lim_gain, 12);
        if (limit > 112) {                                     /* the top of the knob: grit */
            int32_t knee = 28000 - (limit - 112) * 400;
            x = x > knee ? knee + (x - knee) / 4 : x < -knee ? -knee + (x + knee) / 4 : x;
        }
    }
    ++fx_n;
    return x;
}

/* One hit of the mash-up, on an 8th: the groove says kick, snare or hat; which break it comes from is new each
 * time. So the kicks and snares stay where the ear wants them while the sound keeps changing. */
static JUNGLE_AUDIO_CODE void mash_hit(unsigned step)
{
    enum { K, S, H };
    static const uint8_t groove[4][8] = {{K, H, S, H, H, K, S, H}, {K, K, S, H, H, K, S, H},
                                         {K, H, S, H, K, K, S, H}, {K, H, S, H, H, K, S, S}};
    static const uint8_t shot[3][4] = {{0, 2, 0, 2}, {1, 3, 4, 5}, {6, 7, 6, 7}};
    unsigned at = step >> 1 & 7U, gate = 2U * JUNGLE_TICKS;
    if (!(step & 15U)) mash_groove = (uint8_t)rnd_below(4);
    unsigned kind = groove[mash_groove][at];
    if (step & 1U) {                            /* the odd 16th: now and then the hit again, or a ghost */
        if (!mash_split) return;
        gate = JUNGLE_TICKS;
        if (kind == K) kind = H;
    } else {
        mash_split = kind == H && rnd() < 16384U;
        if (mash_split) gate = JUNGLE_TICKS;
    }
    candy_break();
    if (!candy_data) return;
    mashing = 1;
    trigger(candy_shots[shot[kind][rnd_below(4)]], 0, FULL, gate, FULL, 0);
    mashing = 0;
}

/* the knob's 1..127 run from what used to be 23 to the top */
static inline unsigned kick_drive_of(unsigned knob) { return knob ? 23U + (knob - 1U) * 104U / 126U : 0U; }
static JUNGLE_AUDIO_CODE void kick_hit(void)
{
    unsigned a = kick_drive_of(ctl_kick);
    unsigned sixteenth = (unsigned)JUNGLE_RATE * 150U / (ctl_eff ? (unsigned)ctl_eff : 1600U);
    kick_age = 0;
    kick_phase = 0;
    kick_env = 32767;
    kick_inc = (250U + a * 2U) * 97392U;                  /* falls from here to 50 Hz */
    kick_hold = 1500U + a * 36U;                          /* longer and fatter up the knob */
    pump_len = 4400U;                                     /* down and back in 100 ms: the break's own kick only */
    if (pump_len > sixteenth * 2U) pump_len = sixteenth * 2U;
    pump_hold = pump_len / 3U;
}

/* one sample of the drum, and how far the rest is held down (0..256) */
static JUNGLE_AUDIO_CODE int32_t kick_render(int32_t *held)
{
    *held = 0;
    if (kick_age >= (1U << 30)) return 0;
    int32_t amount = (int32_t)kick_drive_of(ctl_kick), vol = ctl_kick_vol;
    kick_phase += kick_inc;
    uint32_t floor = 50U * 97392U;
    if (kick_inc > floor) kick_inc -= (kick_inc - floor) >> (amount > 90 ? 10 : 9);
    int32_t t = (int32_t)kick_phase >> 16, a = t < 0 ? -t : t;
    int32_t y = (t * (32768 - a)) >> 13;                  /* near enough a sine */
    if (kick_age > kick_hold) kick_env -= (kick_env >> 10) + 1;
    if (kick_env < 0) kick_env = 0;
    int32_t x = y * kick_env >> 15;
    if (kick_age < 90U) x += (y > 0 ? 6000 : -6000) * (int32_t)(90U - kick_age) / 90;   /* the beater */
    int32_t drive = 256 + amount * amount * 3072 / (127 * 127);          /* up to 13 times */
    int32_t d = (x >> 4) * drive >> 4;
    d = d > 200000 ? 200000 : d < -200000 ? -200000 : d;
    int32_t mag = d < 0 ? -d : d;
    x = d * 1024 / ((32768 + mag) >> 5);                  /* soft curve */
    x = x * 3 / 2;
    if (amount > 60) {                                    /* a second stage, driven into the first's output */
        int32_t e = x * (256 + (amount - 60) * 20) >> 8;  /* up to 6 times more */
        e = e > 200000 ? 200000 : e < -200000 ? -200000 : e;
        x = e * 1024 / ((32768 + (e < 0 ? -e : e)) >> 5) * 3 / 2;
        int32_t fold = 30000 - (amount - 60) * 110;       /* and at the very top the peaks fold back */
        if (x > fold) x = fold - (x - fold) / 4;
        else if (x < -fold) x = -fold - (x + fold) / 4;
    }
    int32_t top = 24000 - (amount > 80 ? (amount - 80) * 120 : 0);       /* gabber: the tops sheared off */
    x = x > top ? top : x < -top ? -top : x;
    if (amount > 80) x = x * 24000 / top;
    x = x * vol / 127;
    /* the pump: down in a millisecond or two, back on a curve */
    int32_t want = 0;
    if (kick_age < pump_hold) want = 256;
    else if (kick_age < pump_len) {
        int32_t left = (int32_t)((pump_len - kick_age) * 256U / (pump_len - pump_hold));
        want = left * left >> 8;
    }
    pump_now += want > pump_now ? 16 : want < pump_now ? -1 : 0;
    if (pump_now < 0) pump_now = 0;
    if (pump_now > 256) pump_now = 256;
    *held = pump_now * (vol < 100 ? vol : 100) / 100;                      /* turned down with the kick */
    if (++kick_age >= pump_len && !kick_env) kick_age = 1U << 30;
    return x;
}


/* ---- DRUMS: 16 steps to a bar; bit 0 is the first 16th ---- */
#define S(a) (1U << (a))
struct groove { uint16_t kick, snare, hat, open; };
static const struct groove grooves[3][8] = {
  { /* JUNGLE: syncopated kicks, snare on 2 and 4 with ghosts after */
    {S(0)|S(10), S(4)|S(12), 0x5555, 0}, {S(0)|S(2)|S(10), S(4)|S(12), 0x5555, S(14)},
    {S(0)|S(10)|S(11), S(4)|S(7)|S(12), 0x5555, 0}, {S(0)|S(2)|S(10)|S(11), S(4)|S(7)|S(9)|S(12), 0x5555, 0},
    {S(0)|S(8)|S(10), S(4)|S(7)|S(12)|S(15), 0x7777, 0}, {S(0)|S(3)|S(10), S(4)|S(9)|S(12)|S(14), 0x5555, S(6)},
    {S(0)|S(2)|S(8)|S(11), S(4)|S(7)|S(9)|S(14), 0xFFFF, 0}, {S(0)|S(1)|S(6)|S(10)|S(11), S(4)|S(7)|S(9)|S(12)|S(13)|S(15), 0xFFFF, S(2)} },
  { /* DnB: the two-step, and its relations */
    {S(0)|S(10), S(4)|S(12), 0x1111, 0}, {S(0)|S(10), S(4)|S(12), 0x5555, 0},
    {S(0)|S(10), S(4)|S(12), 0x1111, S(2)|S(6)|S(10)|S(14)}, {S(0)|S(9)|S(10), S(4)|S(12), 0x5555, S(14)},
    {S(0)|S(7)|S(10), S(4)|S(12), 0x7575, 0}, {S(0)|S(3)|S(10), S(4)|S(12)|S(15), 0x5555, S(8)},
    {S(0)|S(6)|S(9)|S(10), S(4)|S(12), 0xDDDD, 0}, {S(0)|S(2)|S(7)|S(10)|S(13), S(4)|S(12)|S(15), 0xFFFF, S(6)} },
  { /* UKG: 2-step and 4x4, swung */
    {S(0)|S(10), S(4)|S(12), S(2)|S(6)|S(10)|S(14), 0}, {S(0)|S(10), S(4)|S(12), 0x4444, S(2)|S(10)},
    {S(0)|S(7)|S(10), S(4)|S(12), S(2)|S(3)|S(6)|S(11)|S(14), 0}, {S(0)|S(3)|S(10), S(4)|S(12), S(2)|S(6)|S(9)|S(14), S(10)},
    {S(0)|S(9), S(4)|S(12)|S(15), 0x6666, 0}, {S(0)|S(4)|S(8)|S(12), S(4)|S(12), 0, S(2)|S(6)|S(10)|S(14)},
    {S(0)|S(7)|S(10)|S(11), S(4)|S(12), 0xEEEE, S(6)}, {S(0)|S(3)|S(11), S(4)|S(9)|S(12), 0x6E6E, S(2)|S(14)} },
};

static JUNGLE_AUDIO_CODE void drum_snare(unsigned style, int ghost)
{
    ds_env = ghost ? 9000 : 26000;
    ds_phase = 0;
    if (!bank_n) return;
    /* the crack is the first break's own snare, pitched for the style */
    const uint8_t *kept = candy_data;
    uint32_t kept_frames = candy_frames;
    candy_data = bank[0].data;
    candy_frames = bank[0].frames;
    static const int8_t tune[3] = {0, 3, 7};
    to_candy = 1;
    into_snare = 1;
    trigger(bank[0].shots[1], tune[style], ghost ? FULL / 3 : FULL, JUNGLE_TICKS + JUNGLE_TICKS / 2U, FULL, 0);
    into_snare = 0;
    to_candy = 0;
    candy_data = kept;
    candy_frames = kept_frames;
}

static JUNGLE_AUDIO_CODE void magic_new(void)          /* a new sound and figure, every four bars */
{
    static const uint8_t figures[8] = {3, 4, 5, 5, 6, 7, 3, 5};
    unsigned k = figures[rnd_below(8)], turn = rnd_below(16);
    magic_rhythm = 0;
    for (unsigned i = 0; i < 16U; ++i)
        if ((i * k) % 16U < k) magic_rhythm |= (uint16_t)(1U << ((i + turn) & 15U));
    static const uint8_t scale[8] = {0, 3, 5, 7, 10, 12, 15, 19};
    for (unsigned i = 0; i < 4U; ++i) magic_note[i] = scale[rnd_below(8)];
    magic_ratio = (uint8_t)rnd_below(5);
    magic_index = 300 + (int32_t)rnd_below(1500);
    magic_decay = (uint8_t)(8U + rnd_below(3));
    magic_pan = rnd() & 1U ? 200 : -200;
}

static JUNGLE_AUDIO_CODE void magic_hit(unsigned note, int accent)
{
    /* semitones up from A: one octave of increments */
    static const uint32_t semi[12] = {21426000, 22700000, 24050000, 25480000, 26995000, 28600000,
                                      30301000, 32103000, 34012000, 36034000, 38177000, 40447000};
    static const uint16_t ratio[5] = {256, 362, 512, 693, 896};          /* mod to carrier, Q8 */
    unsigned n = magic_next++ & 1U, up = note / 12U;
    mg[n].inc = semi[note % 12U] << up;                                  /* from 220 Hz */
    mg[n].minc = (mg[n].inc >> 8) * ratio[magic_ratio];
    mg[n].phase = mg[n].mod = 0;
    mg[n].env = accent ? 30000 : 17000;
    mg[n].index = magic_index + magic_drift;
    mg[n].shift = magic_decay;
    magic_pan = -magic_pan;
    struct played *e = log_new();
    if (e) {
        e->type = 1, e->slice = (uint8_t)note, e->set = (uint8_t)accent, e->kind = magic_ratio;
        e->level = mg[n].index, e->ckind = magic_decay;
    }
}

static inline int32_t para_sine(uint32_t phase)
{
    int32_t t = (int32_t)phase >> 16, a = t < 0 ? -t : t;
    return (t * (32768 - a)) >> 13;
}

/* on every tick: the grid, UKG's swing, MAGIC's figure */
static JUNGLE_AUDIO_CODE void drums_tick(void)
{
    uint32_t in_bar = bar_tick % (16U * JUNGLE_TICKS);
    if (!in_bar) {                               /* changes land on the bar */
        drum_style = ctl_style;
        drum_pattern = ctl_pattern;
        if (!(magic_bar & 3U) && !loop_on) magic_new();
        ++magic_bar;
        magic_drift = 0;
    }
    unsigned step = in_bar / JUNGLE_TICKS, off = in_bar % JUNGLE_TICKS;
    unsigned swing = drum_style == 2U && (step & 1U) ? JUNGLE_TICKS / 4U : 0U;
    if (drum_style < 3U && drum_pattern && off == swing) {
        const struct groove *g = &grooves[drum_style][drum_pattern - 1U];
        unsigned bit = 1U << step;
        if ((g->kick & bit) && ctl_kick) kick_hit();   /* K4 is the kit's kick: off, up to gabber */
        if (g->snare & bit) drum_snare(drum_style, step != 4U && step != 12U);
        if (g->hat & bit) { hat_env = step & 2U ? 11000 : 7000; hat_shift = 8; }
        if (g->open & bit) { hat_env = 10000; hat_shift = 11; }
    }
    if (ctl_magic && !off && !loop_on) {
        int hit = magic_rhythm >> step & 1U;
        int extra = ctl_magic > 80U && (magic_bar & 3U) == 0U && step >= 12U;      /* the fourth bar turns */
        if (hit || extra || (ctl_magic > 50U && (step & 3U) == 2U && rnd() < ctl_magic * 120U)) {
            magic_drift += 90;                                                     /* brighter through the bar */
            magic_hit(magic_note[(step >> 2) & 3U] + (extra ? 12U : 0U), hit && !(step & 3U));
        }
    }
}

static JUNGLE_AUDIO_CODE int32_t drums_render(void)
{
    int32_t x = 0;
    if (dk_env > 30) {
        uint32_t floor = 52U * 97392U;
        dk_phase += dk_inc;
        if (dk_inc > floor) dk_inc -= (dk_inc - floor) >> 9;
        x += para_sine(dk_phase) * dk_env >> 15;
        dk_env -= (dk_env >> 11) + 1;
    }
    hat_noise = hat_noise * 1664525U + 1013904223U;
    int32_t white = (int32_t)(hat_noise >> 17) - 16384;
    hat_hp = (white - hat_last) >> 1;            /* only the top of the noise */
    hat_last = white;
    if (hat_env > 20) {
        x += hat_hp * hat_env >> 14;
        hat_env -= (hat_env >> hat_shift) + 1;
    }
    if (ds_env > 20) {
        ds_phase += 190U * 97392U;
        x += ((para_sine(ds_phase) >> 1) + (white >> 2)) * ds_env >> 15;
        ds_env -= (ds_env >> 9) + 1;
    }
    for (unsigned k = 0; k < 2; ++k)
        if (snare_voices[k].active) x += render_voice(&snare_voices[k]) >> 1;
    return x;
}

/* MAGIC: two FM voices, squeezed and curved like CANDY, thrown from side to side round the head */
static JUNGLE_AUDIO_CODE void magic_render(int32_t *l, int32_t *r)
{
    int32_t x = 0;
    for (unsigned n = 0; n < 2; ++n) {
        if (mg[n].env < 24) continue;
        mg[n].phase += mg[n].inc;
        mg[n].mod += mg[n].minc;
        int32_t m = para_sine(mg[n].mod);
        uint32_t bend = (uint32_t)((m * mg[n].index) >> 8) << 15;
        x += para_sine(mg[n].phase + bend) * mg[n].env >> 16;
        if (!(ear_at & 63U)) mg[n].index -= mg[n].index >> 4;      /* a bright front that mellows */
        mg[n].env -= (mg[n].env >> mg[n].shift) + 1;
        if (mg[n].env > 24000) x += hat_hp >> 3;                   /* the tick at the front */
    }
    x = ott_run(&ott_magic, x, 100, tilt_candy);
    {
        int32_t t = x * 3 / 2;
        t = t > 60000 ? 60000 : t < -60000 ? -60000 : t;
        x = t * 1024 / ((32768 + (t < 0 ? -t : t)) >> 5);
    }
    x = x * 5 / 2;                                /* forward, its peaks held */
    x = x > 18000 ? 18000 + (x - 18000) / 6 : x < -18000 ? -18000 + (x + 18000) / 6 : x;
    if (ctl_magic < 24U) x = x * (int32_t)ctl_magic / 24;
    x = x * (int32_t)ctl_lvl_magic / 100;
    int32_t p = magic_pan < 0 ? -magic_pan : magic_pan, far = x * (256 - (p * 150 >> 8)) >> 8;
    uint32_t w = spark_at & (SPARK_RING - 1), late = (uint32_t)(p * 30 >> 8);
    magic_l[(w + (magic_pan > 0 ? late : 0U)) & (SPARK_RING - 1)] += magic_pan > 0 ? far : x;
    magic_r[(w + (magic_pan < 0 ? late : 0U)) & (SPARK_RING - 1)] += magic_pan < 0 ? far : x;
    *l = magic_l[w];
    *r = magic_r[w];
    magic_l[w] = magic_r[w] = 0;
}

/* FILL: a new figure each beat, all on the grid: a 16th run, a 32nd trill, flams, or a shuffle */
static JUNGLE_AUDIO_CODE void fill_tick(uint32_t t)
{
    unsigned at = bar_tick % BEAT_TICKS, eighth = bar_tick % (2U * JUNGLE_TICKS);
    unsigned kick = steps[0].slice, snare = steps[4].slice;
    if (!t || !at) fill_kind = (uint8_t)rnd_below(4);
    mashing = mash_now;
    switch (fill_kind) {
    case 0:
        if (!(at % JUNGLE_TICKS))
            trigger(!at || rnd() < 16384U ? kick : snare, 0, FULL, JUNGLE_TICKS, FULL, 0);
        break;
    case 1:
        if (!(at % (JUNGLE_TICKS / 2U)))
            trigger(snare, 0, FULL / 3 + (int32_t)(at * (FULL * 2 / 3) / BEAT_TICKS), JUNGLE_TICKS / 2U, FULL, 0);
        break;
    case 2:                                    /* a soft grace note just ahead of the 8th */
        if (eighth == 2U * JUNGLE_TICKS - 12U) trigger(snare, 0, FULL / 3, 12U, FULL, 0);
        else if (!eighth) trigger(snare, 0, FULL, 2U * JUNGLE_TICKS, FULL, 0);
        break;
    default:                                   /* swung: long, short */
        if (!eighth) trigger(snare, 0, FULL, 64U, FULL, 0);
        else if (eighth == 64U) trigger(kick, 0, FULL * 2 / 3, 32U, FULL, 0);
        break;
    }
    mashing = 0;
}

static JUNGLE_AUDIO_CODE void loop_tick(void)
{
    unsigned s = bar_tick / 16U, off = bar_tick % 16U;
    if (s >= LOG_SLOTS) return;
    for (unsigned i = 0; i < played_n[s]; ++i) {
        const struct played *e = &played[s][i];
        if (e->off != off) continue;
        if (e->type == 1U) {
            magic_ratio = e->kind, magic_decay = e->ckind, magic_index = e->level - magic_drift;
            magic_hit(e->slice, e->set);
            continue;
        }
        const uint8_t *kept = candy_data;
        uint32_t kept_frames = candy_frames;
        candy_data = e->data, candy_frames = e->frames;
        to_candy = e->set, mashing = !e->set;
        trigger(e->slice, e->pitch, e->level, e->gate, e->tone, e->stretch);
        if (e->set) {
            hit_kind = e->kind, candy_kind = e->ckind, candy_hot = e->hot, pos_to = e->where;
            hit_age = 0, hit_phase = 0, hit_step = 0x09000000U, hit_loop = 400U;
        }
        to_candy = 0, mashing = 0;
        candy_data = kept, candy_frames = kept_frames;
    }
}

static JUNGLE_AUDIO_CODE void on_tick(void)
{
    if (pend_on && real_u % REAL_BAR == 0) {   /* the clock's next bar: the time waiting comes in, and the pattern
                                                * goes where it would be had it run at that time from the start,
                                                * so its first step falls on a 1 of the clock's (every 4 bars) */
        unsigned beat = real_u / REAL_BEAT;    /* the clock's beat in its 4 bars, 0..15 */
        time_switched = (int8_t)(pend_time - ctl_time);
        ctl_time = pend_time;
        ctl_eff = pend_eff;
        ctl_reciprocal = pend_reciprocal;
        ctl_speed = pend_speed;
        pend_on = 0;
        tempo_switched = 1;
        beat = ctl_time > 0 ? beat << 1 : ctl_time < 0 ? beat >> 1 : beat;
        bar_tick = (uint16_t)((beat & 7U) * BEAT_TICKS);
    }
    unsigned step = bar_tick / JUNGLE_TICKS, offset = bar_tick % JUNGLE_TICKS;

    for (unsigned i = 0; i < 2; ++i) {
        struct voice *v = &voices[i];
        if (v->active && v->gate && --v->gate == 0) v->releasing = 1;
    }
    for (unsigned i = 0; i < 2; ++i)
        if (snare_voices[i].active && snare_voices[i].gate && --snare_voices[i].gate == 0) snare_voices[i].releasing = 1;
    for (unsigned i = 0; i < 2; ++i) {
        struct voice *v = &candy_voices[i];
        if (v->active && v->gate && --v->gate == 0) v->releasing = 1;
    }
    if (bar_tick == 0 && (!ctl_freeze || !pattern_ready)) generate();
    if (offset == 0) {
        uint8_t request = ctl_straight;
        if (request != seen_straight) {
            seen_straight = request;
            straight_pattern();
            view_made_rhythm = view_made_warp = view_made_triplets = 0;
        }
        view_step = (int8_t)step;
    }

    unsigned seq_fire = offset == 0;
    const struct jungle_step *s = &steps[step];

    /* Manual rolls win over auto-rolls. A new roll waits for the next 16th
     * (32nd for 1/32 rolls); until then the previous roll or the pattern
     * keeps playing. Switching keys keeps the repeated slice. */
    unsigned request = ctl_roll;
    if (!request) request = auto_request();
    if (!request) {
        /* Released: carry on to the pattern's next hit, or the next 8th. */
        if (roll_now && ((seq_fire && s->active) || (offset == 0 && !(step & 1U)))) roll_now = 0;
    } else if (request != roll_now) {
        unsigned on_grid = rolls[request - 1U].ticks <= JUNGLE_TICKS / 2 ? bar_tick % (JUNGLE_TICKS / 2) == 0 : offset == 0;
        if (on_grid) {
            if (!roll_now) {
                unsigned here = seq_fire && s->active;
                roll_slice = here ? s->slice : last_slice;
                roll_pitch = here ? s->pitch : last_pitch;
            }
            roll_now = (uint8_t)request;
            roll_wait = 0;
            roll_count = 0;
            roll_elapsed = 0;
            roll_gain = roll_tone = FULL;
        }
    }
    if (roll_now != 7U) odd_at = 0;
    stretch_all = roll_now && rolls[roll_now - 1U].kind == STRETCH_ALL;
    if (!(bar_tick % SHOT_TICKS)) {
        if (solo_now && !ctl_solo) candy_left = 0;
        {
            unsigned was = mute_now;
            mute_now = ctl_mute || (loop_on && (played_keys[bar_tick / 16U % LOG_SLOTS] & 1U));
            if (mute_now && !was)
                for (unsigned i = 0; i < 2; ++i)
                    if (voices[i].active) voices[i].releasing = 1;
            if (was && !mute_now && !steps[bar_tick / JUNGLE_TICKS].active) {   /* mid-hit: pick it up here */
                unsigned at = bar_tick / JUNGLE_TICKS;
                trigger((at >> 1) % JUNGLE_SLICES, 0, FULL, 2U * JUNGLE_TICKS, FULL, 0);
            }
        }
        solo_now = ctl_solo;
        mash_now = ctl_mash;
        if (mash_now && !solo_now) candy_left = 0;
        if (ctl_trip && !trip_now) {             /* the hit under the key, three to the beat */
            const struct jungle_step *h = &steps[bar_tick / JUNGLE_TICKS];
            trip_slice = h->active ? h->slice : last_slice;
            trip_pitch = h->active ? h->pitch : 0;
            trip_at = 0;
            candy_left = 0;
        }
        trip_now = ctl_trip;
        if (ctl_fill && !fill_now) fill_t = 0, candy_left = 0;
        fill_now = ctl_fill;
        dub_send = ctl_dub || (loop_on && (played_keys[bar_tick / 16U % LOG_SLOTS] & 2U));
        if (dub_send) {
            unsigned sx = (unsigned)JUNGLE_RATE * 150U / (ctl_eff ? (unsigned)ctl_eff : 1600U);
            unsigned want = sx * 6U;                     /* a dotted quarter; a slow tempo: a quarter */
            if (want > DUB_SIZE - 800U) want = sx * 4U;
            dub_time = want < DUB_SIZE - 800U ? want : DUB_SIZE - 800U;
        }
    }
    if (shot_hold) --shot_hold;
    {
        unsigned s = bar_tick / 16U;
        jungle_log_tick = bar_tick;
        if (ctl_loop && !loop_on) candy_left = 0;
        loop_on = ctl_loop;
        if (s < LOG_SLOTS) {
            if (!loop_on) {
                if (!(bar_tick % 16U)) played_n[s] = 0;
                played_keys[s] = (uint8_t)((ctl_mute != 0) | (ctl_dub != 0) << 1 | jungle_instant_active() << 2);
            }
            loop_instant = loop_on ? (uint8_t)(played_keys[s] >> 2) : 0U;
        }
    }
    drums_tick();
    {
        uint32_t in_bar = bar_tick % (16U * JUNGLE_TICKS);
        if (!(bar_tick % SHOT_TICKS)) {
            if (ctl_hp && !hp_now) hp_from = in_bar;
            hp_now = ctl_hp;
        }
        if (!in_bar) hp_from = 0;
        uint32_t t = hp_now ? (in_bar - hp_from + 1U) * 256U / (16U * JUNGLE_TICKS - hp_from) : 0U;
        hp_to = hp_now ? (int32_t)(200U + ((t * t) >> 8) * 45U) : 0;   /* to some 3 kHz */
    }
    if (ctl_kick && !(drum_style < 3U && drum_pattern) && !(bar_tick % BEAT_TICKS)) kick_hit();
    if (offset == 0 && ctl_candy && !loop_on && !roll_now && !snap_total && !solo_now && !mash_now && !trip_now) {
        unsigned sixteenth = (unsigned)JUNGLE_RATE * 150U / (ctl_eff ? (unsigned)ctl_eff : 1600U);
        unsigned steps = sixteenth * 2U <= SNAP_SIZE ? 2U : 1U;
        if ((step & 15U) == 16U - steps && !candy_left && snap_len >= sixteenth * steps &&
            rnd() < ctl_candy * 70U)
            snap_total = snap_out = sixteenth * steps;
        if (!(step & 15U) && !candy_left) {       /* a downbeat: keep what it sounds like */
            snap_len = sixteenth * steps < SNAP_SIZE ? sixteenth * steps : SNAP_SIZE;
            snap_in = 0;
        }
    }
    if (roll_now) snap_out = snap_total = 0;
    if (offset == 0 && !candy_left && !snap_total && !trip_now && !loop_on && !fill_now && ((ctl_candy && !mash_now) || solo_now)) candy_start(step);
    if (offset == 0) view_candy = candy_left ? view_candy | 1U << step : view_candy & ~(1U << step);
    if (roll_now) candy_left = 0;              /* a held roll or a fill wins */
    if (roll_now || (seq_fire && s->active)) trip_left = 0;   /* a roll or a new hit ends the triplet */
    if (fill_now && !roll_now) {               /* GLO: FILL */
        fill_tick(fill_t++);
        trip_left = 0;
    } else if (loop_on && !roll_now) {
        loop_tick();
        trip_left = 0;
    } else if (roll_now == 7U) {               /* ODD TIME: the loop cut to 7/8 while held */
        if (offset == 0) {
            const struct jungle_step *o = &steps[odd_at];
            mashing = mash_now;
            if (o->active) trigger(o->slice, o->pitch, FULL, JUNGLE_TICKS, FULL, o->stretch);
            mashing = 0;
            odd_at = (uint8_t)((odd_at + 1U) % 14U);
        }
        trip_left = 0;
    } else if (roll_now && !stretch_all) {
        mashing = mash_now;                    /* in MASH the white keys work on the mash's break */
        if (roll_wait == 0) fire_roll();
        mashing = 0;
        --roll_wait;
        if (roll_elapsed < 0xffffU) ++roll_elapsed;
    } else if (trip_now) {                     /* OP6: triplets */
        if (!trip_at) trigger(trip_slice, trip_pitch, FULL, 4U * JUNGLE_TICKS / 3U, FULL, 0);
        trip_at = (uint8_t)((trip_at + 1U) % (4U * JUNGLE_TICKS / 3U));
        trip_left = 0;
    } else if (candy_left) {                   /* the break is out: only the burst sounds */
        candy_fire();
        ++candy_at;
        --candy_left;
        trip_left = 0;
    } else if (mash_now && !shot_hold) {       /* MASH: the mash-up in the break's place */
        if (offset == 0) mash_hit(step);
        trip_left = 0;
    } else if (seq_fire && s->active && !shot_hold) {
        /* With STRETCH held the pattern itself plays, every hit stretched. */
        trigger(s->slice, s->pitch, FULL, pitch_gate(s->pitch, s->stretch | ctl_stretch_hold | stretch_all, JUNGLE_TICKS), FULL, s->stretch);
        last_slice = s->slice;
        last_pitch = s->pitch;
        if (s->triplet) {
            trip_left = 2;
            trip_wait = TRIPLET_TICKS;
        }
    } else if (trip_left && !--trip_wait) {
        trigger(last_slice, last_pitch, FULL, TRIPLET_TICKS, FULL, 0);
        --trip_left;
        trip_wait = TRIPLET_TICKS;
    }
    view_roll = (int8_t)(roll_now ? roll_now - 1 : -1);

    if (shot_pending >= 0 && bar_tick % SHOT_TICKS == 0) {
        trigger((unsigned)shot_pending, 0, FULL, 0, FULL, 0);
        last_slice = (uint8_t)shot_pending;
        last_pitch = 0;
        shot_pending = -1;
        shot_hold = SHOT_TICKS;
    }
    if (++bar_tick >= BAR_TICKS) bar_tick = 0;
    real_u = (uint16_t)(real_u + (ctl_time > 0 ? 1U : ctl_time < 0 ? 4U : 2U));   /* the clock's time: half a tick */
    if (real_u >= REAL_CYCLE) real_u = (uint16_t)(real_u - REAL_CYCLE);             /* an engine tick at double */
    if (!ext && !(run_ticks++ & (TICKS_PER_PULSE() - 1U))) {   /* 24 per beat, timed by the tick's own sample */
        float late = (float)sample_now - (float)tick_late * (1.0f / 65536.0f);
        jungle_midi_out(0xf8U, block_now + (uint32_t)(int32_t)(late * ((float)JUNGLE_TICK_HZ / JUNGLE_RATE)));
    }
}

/* One decoded source frame. Groups after the one the state follows continue
 * from it; anything else restarts at the chunk's seed. */
static JUNGLE_AUDIO_CODE int32_t fetch(struct reader *r, const uint8_t *data, uint32_t frame)
{
    uint32_t group = frame / FM1_SEA_GROUP, slot = group & 1U;
    if (r->cached[slot] != group) {
        unsigned g = group & 15U;
        unsigned first = g && r->state_group + 1U == group ? g : 0U;
        if (fm1_sea_decode_groups(data + (group >> 4) * SEA_BYTES, SEA_BYTES, 5, jungle_dqt,
                                  first, g, r->state, r->pcm[slot]))
            return 0;
        r->state_group = group;
        r->cached[slot] = group;
    }
    return r->pcm[slot][frame - group * FM1_SEA_GROUP];
}
/* Interpolated source at the reader, then a step forward; silent past the end. */
static JUNGLE_AUDIO_CODE int32_t read_step(struct reader *r, const uint8_t *data, uint32_t frames, uint32_t rate)
{
    int32_t s = 0;
    if (r->pos + 1U < frames) {
        int32_t a = fetch(r, data, r->pos), b = fetch(r, data, r->pos + 1U);
        s = a + (((b - a) * (int32_t)(r->frac >> 9)) >> 15);
    }
    r->frac += rate;
    r->pos += r->frac >> 24;
    r->frac &= 0xffffffU;
    return s;
}

static JUNGLE_AUDIO_CODE int32_t render_voice(struct voice *v)
{
    const uint8_t *data = v->data;
    uint32_t frames = v->frames;
    if (v->releasing) {
        v->env -= FULL / JUNGLE_FADE_OUT;
        if (v->env <= 0) { v->active = 0; return 0; }
    } else if (v->env < FULL) {
        v->env += FULL / JUNGLE_FADE_IN;
        if (v->env > FULL) v->env = FULL;
    }
    if (v->pos + 1U >= frames) { v->active = 0; return 0; }
    uint32_t left = frames - 1U - v->pos;
    if (!v->releasing && left <= ((JUNGLE_FADE_OUT * v->rate) >> 24) + 1U) v->releasing = 1;
    int32_t s;
    if (!v->grain_rate) {
        /* Turntable: read at the timeline. */
        v->read[0].pos = v->pos;
        v->read[0].frac = v->frac;
        s = read_step(&v->read[0], data, frames, 0);
    } else {
        /* Stretch: the newest grain alone, after the splice crossfade. */
        s = read_step(&v->read[v->rising], data, frames, v->grain_rate);
        if (v->grain_age < v->grain_fade) {
            uint32_t w = v->grain_age * v->grain_step;
            int32_t b = read_step(&v->read[v->rising ^ 1U], data, frames, v->grain_rate);
            s = (int32_t)((mul64(s, w) + mul64(b, ONE_Q24 - w)) >> 24);
        }
    }
    if (v->tone < FULL) {
        v->low += ((s - v->low) * v->tone + 16384) >> 15; /* rounded: no stuck offset */
        s = v->low;
    }
    s = (((s * v->env) >> 15) * v->gain) >> 15;
    v->frac += v->rate;
    v->pos += v->frac >> 24;
    v->frac &= 0xffffffU;
    if (v->grain_rate && ++v->grain_age >= v->grain_hop) {
        /* The older grain is done: it restarts, rising, at the timeline
         * (after this sample's step); the current one fades out. */
        struct reader *done = &v->read[v->rising ^ 1U];
        v->grain_age = 0;
        v->rising ^= 1U;
        done->pos = v->pos;
        done->frac = v->frac;
    }
    return s;
}

JUNGLE_AUDIO_CODE void jungle_render(int32_t *out, unsigned frames, uint32_t now)
{
    /* The break bound now, read whole (the generation even and the same before and after), else the last
     * one. Breaks are in the firmware and never go away: a voice of the one bound before plays on until the
     * next hit. Unbound (NULL) silences. */
    uint8_t generation = src_generation;
    if (!(generation & 1U) && generation != seen_generation) {
        const uint8_t *d = src_data;
        uint32_t f = src_frames, sl = src_slice;
        if (src_generation == generation) {
            seen_generation = generation;
            blk_data = d;
            blk_frames = f;
            blk_slice = sl;
            if (!d) voices[0].active = voices[1].active = 0;
        }
    }
    const uint8_t *data = blk_data;
    /* MIDI clock in: the loop's state and time line. Start restarts at
     * step 1, Continue goes on from the break's next pulse, Stop or a lost
     * clock stops. */
    struct jungle_follow f;
    jungle_follow_read(&f);
    block_now = now;
    unsigned resume = 0;
    if (f.state != CLOCK_OFF && f.start != seen_start) {
        seen_start = f.start;
        if (!ext && was_playing) jungle_midi_out(0xfcU, now); /* the internal clock gives way */
        if (f.resume) {
            resume = 1;
            ext_base = (ext_ticks + TICKS_PER_PULSE() - 1U) & ~(TICKS_PER_PULSE() - 1U);
        } else {
            ext_ticks = ext_base = 0;
            was_playing = 0;     /* restart below at step 1 */
        }
    }
    ext = f.state != CLOCK_OFF;
    unsigned playing = data ? (ext ? f.state == CLOCK_ARMED || f.state == CLOCK_RUNNING : ctl_playing) : 0U;
    view_playing = (uint8_t)playing;
    uint32_t increment = (uint32_t)ctl_eff * 4U * JUNGLE_TICKS, reciprocal = ctl_reciprocal;
    if (playing != was_playing && resume && playing) was_playing = 1; /* no restart */
    if (playing != was_playing) {
        if (!ext) jungle_midi_out(playing ? 0xfaU : 0xfcU, now);
        run_ticks = 0;
        was_playing = (uint8_t)playing;
        for (unsigned i = 0; i < 2; ++i) if (voices[i].active) voices[i].releasing = 1;
        for (unsigned i = 0; i < 2; ++i) if (candy_voices[i].active) candy_voices[i].releasing = 1;
        candy_left = candy_rest = 0;
        hp_now = fill_now = 0;
        dk_env = ds_env = hat_env = mg[0].env = mg[1].env = 0;
        magic_bar = 0;
        mute_now = solo_now = mash_now = trip_now = shot_hold = dub_send = 0;
        view_candy = 0;
        snap_len = snap_in = snap_out = snap_total = 0;
        roll_now = 0;
        view_roll = -1;
        view_step = -1;
        if (playing) {
            rng ^= ctl_seed * 2654435761U;
            if (!rng) rng = 1;
            bar_tick = 0;
            real_u = 0;
            pattern_ready = 0;
            tick_acc = TICK_THRESHOLD - increment;
        }
    }
    /* Locked to a MIDI clock: how far behind the loop's time line the break
     * is at this block's start (in ticks; the whole part exact), and the rate
     * for the block. */
    uint32_t rate = increment;
    unsigned wait = 0;
    if (ext && playing) {
        if (f.state != CLOCK_RUNNING) wait = 1;   /* armed: until the first pulse */
        else {
            float since = ((float)(int32_t)(now - f.t0) - f.t0_frac) * f.inv_per;   /* pulses since pulse f.pulse */
            uint32_t tpp = TICKS_PER_PULSE();
            float behind = (float)(int32_t)(ext_base + tpp * f.pulse + 1U - ext_ticks) + (float)tpp * since -
                           (float)tick_acc * (1.0f / (float)TICK_THRESHOLD);
            {
                float b16 = behind * 16.0f;
                b16 = b16 > 32767.0f ? 32767.0f : b16 < -32768.0f ? -32768.0f : b16;
                jungle_behind_log[jungle_behind_count % JUNGLE_LOG_N] = (int16_t)b16;
                ++jungle_behind_count;
            }
            if (behind > (float)LOCK_FAR) {
                for (int32_t n = (int32_t)behind; n > 0; --n) { tick_late = 0; sample_now = 0; on_tick(); ++ext_ticks; }
                tick_acc = 0;
            } else if (behind < -(float)LOCK_FAR) wait = 1;
            else {
                float steer = behind * LOCK_GAIN;
                steer = steer > 0.25f ? 0.25f : steer < -0.25f ? -0.25f : steer;
                rate = (uint32_t)((float)tpp * f.inv_per * ((float)JUNGLE_TICK_HZ / JUNGLE_RATE) * (float)TICK_THRESHOLD *
                                  (1.0f + steer));
            }
        }
    }
    uint16_t shot = ctl_shot;
    if (shot != seen_shot && data) {
        seen_shot = shot;
        if (playing) shot_pending = (int8_t)(shot & 15U);
        else {
            tick_late = 0;
            trigger(shot & 15U, 0, FULL, 0, FULL, 0);
            last_slice = (uint8_t)(shot & 15U);
        }
    }
    /* The fill's filter sweep: from the knob's value (or from open, when the knob is on high-pass) down to
     * the lowest over the fill, linearly in the knob's steps; the knob's value again at the phrase's start. */
    unsigned filter = ctl_filter;
    int32_t filter_damp = ctl_filter_damp;
    unsigned sweeping = ctl_auto && fill_key && fill_sweep && was_playing && bar_tick >= fill_start;
    if (sweeping) {
        unsigned from = filter > FILTER_OPEN ? FILTER_OPEN : filter;
        unsigned span = BAR_TICKS - fill_start, done = bar_tick - fill_start;
        filter = from - from * done / span;
        if (filter == FILTER_OPEN) filter = FILTER_OPEN - 1U;   /* (open is a bypass: sweep from just below) */
        filter_damp = SWEEP_DAMP;
    }
    /* Glide the cutoff a quarter of the way per block: no zipper steps. */
    if (filter != FILTER_OPEN)
        filter_coefficient = filter_was_open ? (int32_t)filter_f[filter] :
            filter_coefficient + ((int32_t)filter_f[filter] - filter_coefficient) / 4;
    filter_was_open = filter == FILTER_OPEN;
    /* Instant effects: held, or the SEQ fill's from its first tick (taken a block at a time). */
    instant = ctl_instant;
    if (ctl_auto && fill_key >= FILL_INSTANT && bar_tick >= fill_start && was_playing)
        instant |= (uint8_t)(1U << (fill_key - FILL_INSTANT));
    view_instant = (uint8_t)(instant | (sweeping ? JUNGLE_FX_SWEEP : 0U));
    view_filter = (uint8_t)filter;
    int32_t fb_to = (instant & JUNGLE_FX_FEEDBACK) ? INSTANT_FB : ctl_comb_fb;
    int32_t fb_gain_to = (instant & JUNGLE_FX_FEEDBACK) ? INSTANT_FB_GAIN : ctl_comb_gain;
    comb_fb += (fb_to - comb_fb) / 4;
    comb_gain += (fb_gain_to - comb_gain) / 4;
    uint32_t comb_delay = ctl_comb_delay;
    if (eq_seen != eq_change) {
        eq_seen = eq_change;
        for (unsigned b = 0; b < 4; ++b)
            for (unsigned k = 0; k < 5; ++k) eq_c[b][k] = ctl_eq[b][k];
        eq_on = ctl_eq_on;
    }
    int32_t sat_drive = ctl_sat_drive, sat_makeup = ctl_sat_makeup;
    uint32_t lofi_rate = ctl_lofi_rate, lofi_shift = ctl_lofi_shift;
    if (instant & JUNGLE_FX_LOFI) {
        lofi_rate = (uint32_t)lofi_max_rate;
        lofi_shift = lofi_max_shift;
    }
    unsigned comp_on = ctl_comp_on;
    for (unsigned i = 0; i < frames; ++i) {
        sample_now = i;
        if (playing && !wait) {
            tick_acc += rate;
            while (tick_acc >= TICK_THRESHOLD) {
                tick_acc -= TICK_THRESHOLD;
                tick_late = umul_shr(tick_acc, reciprocal, 16);
                on_tick();
                ++ext_ticks;
                if (tempo_switched) {        /* from this tick on, the new time's rate */
                    tempo_switched = 0;
                    reciprocal = ctl_reciprocal;
                    if (!ext) rate = increment = (uint32_t)ctl_eff * 4U * JUNGLE_TICKS;
                    else if (time_switched) {   /* the clock's time line in the new ticks: as far along it */
                        uint32_t d = ext_ticks - ext_base;
                        int k = time_switched;
                        d = k > 0 ? d << k : d >> -k;
                        ext_base = ext_ticks - d;
                        rate = k > 0 ? rate << k : rate >> -k;
                    }
                    time_switched = 0;
                }
            }
        }
        int32_t mix = 0;
        for (unsigned k = 0; k < 2; ++k)
            if (voices[k].active) mix += render_voice(&voices[k]);
        /* LO-FI: take a new sample only when the slow clock ticks, rounded
         * to the coarse step; hold it in between. */
        if (lofi_rate) {
            lofi_phase += lofi_rate;
            if (lofi_phase >= 65536U) {
                lofi_phase -= 65536U;
                int32_t half = lofi_shift ? 1 << (lofi_shift - 1U) : 0;
                lofi_held = ((mix + half) >> lofi_shift) << lofi_shift;
            }
            mix = lofi_held;
        }
        /* Comb. The line always runs, so raising the feedback starts clean. */
        int32_t y = mix + mul_shr(comb[(comb_write - comb_delay) & (COMB_SIZE - 1)], comb_fb, 15);
        y = y > (1 << 20) ? 1 << 20 : y < -(1 << 20) ? -(1 << 20) : y;
        comb[comb_write] = y;
        comb_write = (comb_write + 1U) & (COMB_SIZE - 1);
        mix = mul_shr(y, comb_gain, 15);
        /* EQ: direct form I, Q28 coefficients, rounded. */
        for (unsigned b = 0; eq_on && b < 4; ++b) {
            if (!(eq_on & (1U << b))) continue;
            int32_t *c = eq_c[b], *z = eq_z[b];
            int64_t acc = mul64(c[0], mix) + mul64(c[1], z[0]) + mul64(c[2], z[1])
                        - mul64(c[3], z[2]) - mul64(c[4], z[3]) + (1 << 27);
            int32_t out_b = (int32_t)(acc >> 28);
            z[1] = z[0]; z[0] = mix; z[3] = z[2]; z[2] = out_b;
            mix = out_b;
        }
        /* Saturation: a cubic soft clipper, full scale at +-32768. */
        if (sat_drive) {
            int32_t u = mul_shr(mix, sat_drive, 12);
            u = u > 32768 ? 32768 : u < -32768 ? -32768 : u;
            int32_t c3 = (int32_t)((mul64(u * u, u) >> 30) / 3); /* |u| <= 32768: u * u fits */
            mix = mul_shr((u - c3) * 3 / 2, sat_makeup, 12);
        }
        /* Compression: peak envelope, gain from the table, smoothed. */
        if (comp_on) {
            int32_t level = (mix < 0 ? -mix : mix) << 8;
            comp_env += mul_shr(level - comp_env, level > comp_env ? 1468 : 6, 15);
            int32_t index = comp_env >> 15;
            int32_t target = comp_table[index > 255 ? 255 : index];
            comp_gain = target < comp_gain ? target : comp_gain + (target - comp_gain) / 64;
            int32_t ahead = comp_delay[comp_write];
            comp_delay[comp_write] = mix;
            comp_write = (comp_write + 1U) & (COMP_AHEAD - 1U);
            mix = mul_shr(ahead, comp_gain, 12);
        }
        /* Half level inside the filter; 64-bit products, since EQ boosts,
         * feedback and resonance can all lift the band state. */
        int32_t x = mix >> 1;
        for (unsigned k = 0; k < 2; ++k) {
            filter_low += mul_add_shr(filter_coefficient, filter_band, 16384, 15);
            int32_t high = x - filter_low - mul_add_shr(filter_damp, filter_band, 8192, 14);
            filter_band += mul_add_shr(filter_coefficient, high, 16384, 15);
            if (k) x = filter < FILTER_OPEN ? filter_low : filter > FILTER_OPEN ? high : x;
        }
        mix = x << 1;
        int32_t cl, cr;
        candy_render(&cl, &cr);
        mix = punch(mix);
        if (snap_in < snap_len) {                /* capturing, with a smear that reads as a swell backwards */
            int32_t v = mix + (snap_in >= 1499U ? snap[snap_in - 1499U] * 9 / 16 : 0);
            snap[snap_in++] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        int32_t sl = 0, sr = 0;
        if (snap_out) {
            uint32_t at = --snap_out, done = snap_total - at;
            int32_t rise = 64 + (int32_t)(done * 192U / snap_total);
            sl = snap[at] * rise >> 8;
            sr = snap[at + 260U < snap_total ? at + 260U : at] * rise >> 8;     /* wide */
            if (!snap_out) snap_total = 0;
        }
        duck += snap_total ? (duck > 0 ? -1 : 0) : (duck < 256 ? 8 : 0);
        if (duck < 0) duck = 0;       /* out gently, back at once */
        if (duck > 256) duck = 256;
        mix = mix * duck >> 8;
        cl += sl;
        cr += sr;
        int32_t echo_wl, echo_wr;
        {   /* OP5, DUB: a worn tape. The longer it is held, the faster its feedback climbs, into howling in some
             * two seconds. Both sides repeat together; a copy 11 ms behind, added on the left and taken off the
             * right, throws it wide (and vanishes again in mono). */
            ++dub_lfo;
            int32_t wow = (int32_t)(dub_lfo >> 9 & 127U);
            wow = wow < 64 ? wow : 127 - wow;
            if (!(dub_lfo & 511U)) {
                if (dub_send) {
                    if (dub_held < 400U) ++dub_held;
                } else dub_held = 0;
                uint32_t up = 170U + dub_held * dub_held / 300U;
                dub_fb = (int32_t)(!dub_send ? 90U : up < 300U ? up : 300U);
            }
            uint32_t at = dub_at - dub_time - (uint32_t)wow / 2U;
            int32_t wet = dub[at & (DUB_SIZE - 1)];
            int32_t late = dub[(at - 500U) & (DUB_SIZE - 1)];
            dub_damp += (wet - dub_damp) * 110 / 256;
            int32_t w = (dub_send ? (mix + (cl + cr) / 2) * 5 / 8 : 0) + dub_damp * dub_fb / 256;
            w = w > 16000 ? 16000 + (w - 16000) / 5 : w < -16000 ? -16000 + (w + 16000) / 5 : w;
            w = w > 24000 ? 24000 : w < -24000 ? -24000 : w;
            dub[dub_at++ & (DUB_SIZE - 1)] = (int16_t)w;
            echo_wl = (wet + late * 7 / 8) * 5 / 8;
            echo_wr = (wet - late * 7 / 8) * 5 / 8;
            if (dub_send) dub_out = 32767;
            else if (!(dub_lfo & 7U)) dub_out -= (dub_out >> 10) + (dub_out ? 1 : 0);   /* a fifth of a second */
            echo_wl = echo_wl * dub_out >> 15;
            echo_wr = echo_wr * dub_out >> 15;
        }
        int32_t held;
        int32_t kick = kick_render(&held);
        mix = mix * (int32_t)ctl_lvl_break / 100;
        cl = cl * (int32_t)ctl_lvl_candy / 100;
        cr = cr * (int32_t)ctl_lvl_candy / 100;
        if (!(fx_n & 15U)) hp_a += hp_to > hp_a ? (hp_to - hp_a + 7) >> 3 : -((hp_a - hp_to + 1) >> 1);
        if (hp_a) {                              /* two poles of high-pass on all but the kick */
            int32_t *part[3] = {&mix, &cl, &cr};
            for (unsigned c = 0; c < 3U; ++c)
                for (unsigned p = 0; p < 2U; ++p) {
                    hp_state[c][p] += mul_shr((*part[c] << 8) - hp_state[c][p], hp_a, 15);
                    *part[c] -= hp_state[c][p] >> 8;
                }
        }
        int32_t ml, mr, drums = drums_render() * 3 / 4;
        magic_render(&ml, &mr);
        cl += ml;
        cr += mr;
        if (i < STEM_MAX) {
            stem_break[2 * i] = mix + echo_wl + drums;
            stem_break[2 * i + 1] = mix + echo_wr + drums;
            stem_kick[i] = kick;
            stem_candy[2 * i] = cl;
            stem_candy[2 * i + 1] = cr;
        }
        /* Only the bass steps aside, under 200 Hz where the break's kick lives; snares and hats barely dip. */
        kick_low += mul_shr((mix << 8) - kick_low, 930, 15);
        if (held) {
            int32_t low = kick_low >> 8, g = 256 - held * 48 / 256;
            mix = ((mix - low) * g >> 8) + (low * (256 - held * 224 / 256) >> 8);
            cl = cl * g >> 8;
            cr = cr * g >> 8;
            echo_wl = echo_wl * g >> 8;
            echo_wr = echo_wr * g >> 8;
        }
        out[2 * i] += ceiling(mix + cl + echo_wl + kick + drums) << 7;
        out[2 * i + 1] += ceiling(mix + cr + echo_wr + kick + drums) << 7;
#ifdef JUNGLE_TRACE
        ++jungle_host_frame;
#endif
    }
}

/* the block just rendered, apart: the break (both sides alike) and CANDY, as int32 at the mix's scale */
void jungle_stems(const int32_t **brk, const int32_t **candy, unsigned *max)
{
    *brk = stem_break;
    *candy = stem_candy;
    *max = STEM_MAX;
}

const int32_t *jungle_stem_kick(void) { return stem_kick; }
