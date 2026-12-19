/*
 * The Xbox's I3DL2 reverb. See reverb.h.
 *
 * Written in GunValkyrie Recomp from effect 0 of the XDK's standard DSP
 * image (its Media/dsstdfx.bin, XDK 4134), checked sample by sample
 * against that code run in tools/dsp56k_sim.py (tools/dsp_reverb_ir.py);
 * Mad Dash's soundBins/dsstdfx.bin has the same effect 0, checked the same
 * way (maddash-facts.md). The effect,
 * every 32-sample frame of mixbin 10:
 *
 *   the send halved, a one-pole filter (room HF), then every other sample:
 *   the reverb runs at 24 kHz, 16 samples a frame, with no filter either
 *   way (the output is each sample twice)
 *
 *   14 delay lines in the GP's scratch memory, read and written by DMA a
 *   frame at a time; 31 taps read before the frame's writes:
 *     A: the input. Taps 0-4 (reflections), 5-12 (into the late part, two
 *        each, with signs), 13-14 (into the B-C-D chain)
 *     B, C, D: A's tap 14, B's tap 16, C's tap 18, each through a one-pole
 *        filter: a chain whose taps (13-20) are summed in two halves
 *     E-H: four feedback combs on reflection taps 1-4 (tap 0 added to each)
 *     I-L: a 4x4 feedback network (the matrix I - J/2) fed by A's taps
 *        5-12 and by a fifth of the chain's sum, each line through a
 *        one-pole filter (decay and HF decay)
 *     M, N: a loop on its own output and the chain's halves (0 as loaded)
 *   each corner: 128 x (reflections comb x gain + network line x gain +
 *   M or N x half that gain), the six gains eased to new values over
 *   about 0.2 s
 *
 *   A listener change rewrites words 0x46-0x87 (delay lengths, filter
 *   pairs, gains). The chain's and the network's taps move at once; the
 *   others one by one, each faded out over 128 samples, moved, and faded
 *   back in, 17 frames apiece.
 *
 * Values are floats; the DSP's 24-bit stores limit to [-1, 1), kept here
 * where the reverb writes its lines and its output.
 */

#include "audio/reverb.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define FRAME   16                  /* DSP samples a frame (24 kHz) */
#define LINES   14
#define TAPS    31
#define POOL    131072              /* samples for all lines (the image: 95000) */

/* State words (DSP X memory from 0x80) */
#define W_IN        5               /* the send's mixbin address */
#define W_OUT       7               /* four output mixbin addresses */
#define W_LINE      0x2a            /* 14 pairs: scratch base, size - 1 (bytes) */
#define W_TAP_A     0x46            /* lengths (bytes): A taps 0-4 */
#define W_LATE_OFS  0x4b            /*   added to the late tap offsets */
#define W_TAP_CHAIN 0x4c            /*   A taps 13-14, B 15-16, C 17-18, D 19-20 */
#define W_TAP_COMB  0x54            /*   E-H */
#define W_TAP_MN    0x58            /*   M and N */
#define W_SIGN      0x59            /* A taps 5-12 into the network, 8 signs */
#define W_CHAIN_MN  0x61            /* the chain's halves into M and N */
#define W_INJECT    0x62            /* the chain's sum into the network */
#define W_GAIN      0x63            /* outputs: 4 reflection gains, late, M/N */
#define W_CHANNELS  0x69
#define W_F_IN      0x6a            /* one-pole filters: state, feedback, input */
#define W_F_CHAIN   0x6d            /*   3: into B, C, D */
#define W_F_NET     0x76            /*   4: the network's lines */
#define W_F_MN      0x82            /*   2 */
#define W_MATRIX    0x88            /* 7 words: row j is 4 words from 0x8b - j */
#define W_COMB      0x8f            /* E-H feedback */
#define W_LATE      0x93            /* A taps 5-12 offsets (bytes) */
#define W_TAP_NET   0x9b            /* I-L (bytes) */
#define W_LAST      0x9f

/* The tap each read goes to, in the image's DMA order, and the line each
 * line's input comes from. */
static const uint8_t tap_line[TAPS] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* A */
    1, 1, 2, 2, 3, 3,                               /* B C D */
    4, 5, 6, 7, 8, 9, 10, 11, 12, 13,               /* E-H, I-L, M N */
};
static const uint8_t line_src[LINES] = { 0, 14, 16, 18, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
/* The taps retuned with a fade, in order. */
static const uint8_t faded[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 21, 22, 23, 24, 29, 30 };
#define FADED ((int)(sizeof faded))

static struct reverb {
    bool     loaded;
    uint32_t w[MDR_REVERB_STATE_WORDS];
    float    f[MDR_REVERB_STATE_WORDS];  /* w as DSP fractions */
    /* lines and taps */
    float   *buf[LINES];
    int      len[LINES], pos[LINES];
    int      delay[TAPS];
    /* filter states, by their state word */
    float    fs[W_MATRIX];
    /* the output gains and their easing (-1: none) */
    float    gain[6];
    int      ease;
    /* the fades: which tap of `faded`, which of its 17 frames (-1: none) */
    int      fade_tap, fade_frame;
    float    fade_g, fade_dg;
    /* 48 kHz in and out, a frame behind */
    float    in[2 * FRAME], out[2 * FRAME][4];
    int      fill;
    float    pool[POOL];
} r;


static float frac(uint32_t w)
{
    return (float)((int32_t)(w << 8) >> 8) / 8388608.0f;
}

/* A 24-bit store: limited to [-1, 1), and under half a step it is 0, so
 * tails end as on the DSP instead of running on in denormals. */
static float lim(float x)
{
    if (fabsf(x) < 1.0f / 16777216.0f)
        return 0.0f;
    return x >= 1.0f ? 0.99999988f : x < -1.0f ? -1.0f : x;
}

static void words_changed(int from, int to)
{
    for (int i = from; i < to; i++)
        r.f[i] = frac(r.w[i]);
}

bool mdr_reverb_image_ok(const uint32_t *w, int words)
{
    int total = 0;

    if (words != MDR_REVERB_STATE_WORDS || w[W_IN] != 0x1540 || w[W_IN + 1] != 0x1540 ||
        w[W_OUT] != 0xcc0 || w[W_OUT + 1] != 0xce0 || w[W_OUT + 2] != 0xd00 ||
        w[W_OUT + 3] != 0xd20 || w[W_CHANNELS] != 4)
        return false;
    for (int k = 0; k < LINES; k++) {
        uint32_t bytes = w[W_LINE + 1 + 2 * k] + 1;
        if (bytes % 4 || bytes / 4 < FRAME)
            return false;
        total += (int)(bytes / 4);
    }
    return total <= POOL;
}

/* A tap length in bytes to a delay in samples. A tap is read FRAME samples
 * at a time from (write position - delay), wrapping in its line; 0 is the
 * line's length. */
static int delay_of(int tap, uint32_t bytes)
{
    int n = r.len[tap_line[tap]];
    int d = (int)(((bytes & 0xffffff) + 15) / 16 * 4) % n;  /* the DSP rounds to 16 bytes */
    return d ? d : n;
}

static uint32_t length_of(int tap)
{
    if (tap < 5)  return r.w[W_TAP_A + tap];
    if (tap < 13) return r.w[W_LATE + tap - 5] + r.w[W_LATE_OFS];
    if (tap < 21) return r.w[W_TAP_CHAIN + tap - 13];
    if (tap < 25) return r.w[W_TAP_COMB + tap - 21];
    if (tap < 29) return r.w[W_TAP_NET + tap - 25];
    return r.w[W_TAP_MN];
}

static void filters_from_words(void)
{
    for (int i = W_F_IN; i < W_MATRIX; i += 3)
        r.fs[i] = r.f[i];
}

void mdr_reverb_image(const uint32_t *state)
{
    float *p = r.pool;

    memset(&r, 0, offsetof(struct reverb, pool));
    memcpy(r.w, state, sizeof r.w);
    words_changed(0, MDR_REVERB_STATE_WORDS);
    for (int k = 0; k < LINES; k++) {
        r.len[k] = (int)((r.w[W_LINE + 1 + 2 * k] + 1) / 4);
        r.buf[k] = p;
        memset(p, 0, sizeof(float) * (size_t)r.len[k]);
        p += r.len[k];
    }
    /* the first frame: every tap at once, the gains as they are */
    for (int t = 0; t < TAPS; t++)
        r.delay[t] = delay_of(t, length_of(t));
    filters_from_words();
    for (int i = 0; i < 6; i++)
        r.gain[i] = r.f[W_GAIN + i];
    r.ease = -1;
    r.fade_tap = r.fade_frame = -1;
    r.loaded = true;
}

void mdr_reverb_set(const mdr_i3dl2 *p, const uint32_t *conv)
{
    (void)p;                        /* lRoom is in conv: the conversion adds it to both levels */
    if (!r.loaded || !conv)
        return;
    for (int i = 0; i < MDR_REVERB_CONV_WORDS; i++)
        r.w[MDR_REVERB_CONV_FIRST + i] = conv[i] & 0xffffff;
    words_changed(MDR_REVERB_CONV_FIRST, MDR_REVERB_CONV_FIRST + MDR_REVERB_CONV_WORDS);
    filters_from_words();           /* DirectSound clears their states */
    /* the chain and the network move at once */
    for (int t = 13; t < 21; t++)
        r.delay[t] = delay_of(t, length_of(t));
    for (int t = 25; t < 29; t++)
        r.delay[t] = delay_of(t, length_of(t));
    r.ease = 0;
    r.fade_tap = r.fade_frame = 0;
}

/* y = a y' + b x over a frame, the state at word i, a and b after it */
static void one_pole(float *x, int n, int i)
{
    float a = r.f[i + 1], b = r.f[i + 2], y = r.fs[i];

    for (int k = 0; k < n; k++)
        x[k] = y = lim(a * y + b * x[k]);
    r.fs[i] = y;
}

/* The gains' easing, and the faded retuning of one tap. */
static void ease_and_fade(float t[TAPS][FRAME])
{
    if (r.ease >= 0) {
        if (r.ease == 0x150) {
            for (int i = 0; i < 6; i++)
                r.gain[i] = r.f[W_GAIN + i];
            r.ease = -1;
        } else {
            const float k = (float)0x7c49ba / 8388608.0f;
            r.ease++;
            for (int i = 0; i < 6; i++)
                r.gain[i] = r.f[W_GAIN + i] + k * (r.gain[i] - r.f[W_GAIN + i]);
        }
    }
    if (r.fade_tap < 0)
        return;
    if (r.fade_tap == FADED) {      /* done; the easing stops too */
        r.fade_tap = r.fade_frame = r.ease = -1;
        return;
    }
    if (r.fade_frame == 16) {       /* a frame's rest, then the next tap */
        r.fade_tap++;
        r.fade_frame = 0;
        return;
    }
    int tap = faded[r.fade_tap];
    if (r.fade_frame == 0) {
        r.fade_g = 127.0f / 128.0f;
        r.fade_dg = -1.0f / 128.0f;
    } else if (r.fade_frame == 8) {
        /* moved after this frame's read, so a frame less, at least 0 */
        uint32_t len = length_of(tap) & 0xffffff;
        len = len >= 64 && len < 0x800000 ? len - 64 : 0;
        int n = r.len[tap_line[tap]];
        int d = ((int)((len + 15) / 16 * 4) + FRAME) % n;
        r.delay[tap] = d ? d : n;
        r.fade_dg = 1.0f / 128.0f;
    }
    for (int k = 0; k < FRAME; k++) {
        t[tap][k] *= r.fade_g;
        r.fade_g += r.fade_dg;
    }
    r.fade_frame++;
}

static void run_frame(const float *in48, float out48[][4])
{
    float t[TAPS][FRAME], x[2 * FRAME], o[4][FRAME];
    const float *f = r.f;

    /* the send: halved, filtered, every other sample */
    for (int k = 0; k < 2 * FRAME; k++)
        x[k] = lim(in48[k]) * 0.5f;
    one_pole(x, 2 * FRAME, W_F_IN);

    /* the frame's reads */
    for (int i = 0; i < TAPS; i++) {
        int l = tap_line[i], n = r.len[l];
        int p = r.pos[l] - r.delay[i];
        if (p < 0) p += n;
        for (int k = 0; k < FRAME; k++) {
            t[i][k] = r.buf[l][p];
            if (++p == n) p = 0;
        }
    }
    ease_and_fade(t);

    for (int k = 0; k < FRAME; k++) {
        /* reflections: tap 0 and a comb into taps 1-4 */
        for (int j = 0; j < 4; j++)
            t[1 + j][k] = lim(lim(t[1 + j][k] + t[0][k]) + f[W_COMB + j] * t[21 + j][k]);
        /* A's late taps into the network's taps, in pairs */
        for (int j = 0; j < 4; j++)
            t[25 + j][k] = lim(lim(t[25 + j][k] + f[W_SIGN + 2 * j] * t[5 + 2 * j][k]) +
                               f[W_SIGN + 2 * j + 1] * t[6 + 2 * j][k]);
        /* the chain's halves, and a fifth of them into the network */
        float h0 = lim(lim(lim(t[14][k] + t[15][k]) + t[17][k]) + t[20][k]);
        float h1 = lim(lim(lim(t[13][k] + t[16][k]) + t[18][k]) + t[19][k]);
        t[11][k] = lim(lim(h0 + h1) * f[W_INJECT]);
        t[9][k] = lim(lim(h0 * f[W_CHAIN_MN]) + t[29][k]);
        t[10][k] = lim(lim(h1 * f[W_CHAIN_MN]) + t[30][k]);
        t[29][k] = t[9][k];
        t[30][k] = t[10][k];
    }
    one_pole(t[9], FRAME, W_F_MN);
    one_pole(t[10], FRAME, W_F_MN + 3);
    for (int j = 0; j < 3; j++)
        one_pole(t[14 + 2 * j], FRAME, W_F_CHAIN + 3 * j);
    /* the network: matrix, the chain's share, decay */
    for (int j = 0; j < 4; j++) {
        const float *m = &f[W_MATRIX + 3 - j];
        for (int k = 0; k < FRAME; k++)
            t[5 + j][k] = lim(m[0] * t[25][k] + m[1] * t[26][k] + m[2] * t[27][k] + m[3] * t[28][k]);
    }
    for (int j = 0; j < 4; j++) {
        for (int k = 0; k < FRAME; k++)
            t[5 + j][k] = lim(t[5 + j][k] + t[11][k]);
        one_pole(t[5 + j], FRAME, W_F_NET + 3 * j);
    }
    for (int k = 0; k < FRAME; k++)
        t[0][k] = x[2 * k];

    /* the corners: FL, FR from taps 1, 2, 25, 26 and M; BL, BR from 3, 4,
     * 27, 28 and N */
    for (int c = 0; c < 4; c++) {
        float half = r.gain[5] * 0.5f;
        for (int k = 0; k < FRAME; k++)
            o[c][k] = lim(128.0f * (t[1 + c][k] * r.gain[c] + t[25 + c][k] * r.gain[4] +
                                    t[29 + c / 2][k] * half));
    }

    /* the frame's writes */
    for (int l = 0; l < LINES; l++) {
        const float *s = t[line_src[l]];
        int p = r.pos[l], n = r.len[l];
        for (int k = 0; k < FRAME; k++) {
            r.buf[l][p] = lim(s[k]);
            if (++p == n) p = 0;
        }
        r.pos[l] = p;
    }

    for (int k = 0; k < 2 * FRAME; k++)
        for (int c = 0; c < 4; c++)
            out48[k][c] = o[c][k / 2];
}

void mdr_reverb_process(const float *send, float *out4, int frames)
{
    static int off = -1;

    if (off < 0) {                  /* MDR_REVERB=0: none, to hear what it adds */
        const char *e = getenv("MDR_REVERB");
        off = e && atoi(e) == 0;
    }
    if (!r.loaded || off)
        return;
    for (int i = 0; i < frames; i++) {
        r.in[r.fill] = send[i];
        for (int c = 0; c < 4; c++)
            out4[i * 4 + c] += r.out[r.fill][c];
        if (++r.fill == 2 * FRAME) {
            run_frame(r.in, r.out);
            r.fill = 0;
        }
    }
}
