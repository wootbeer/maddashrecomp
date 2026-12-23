/*
 * DirectSound for Mad Dash Racing, replaced at its API.
 *
 * Carried over from Orta Recomp's src/hle/dsound_hle.c (first written for
 * JSRF), re-addressed for Mad Dash's DSOUND 3936 from XbSymbolDatabase
 * names; every `ret N` checked in Mad Dash's own code. Where 3936 differs
 * from Orta's 4928 it says so: mix bins are bit masks (bit n = mix bin n)
 * in DSBUFFERDESC, DSSTREAMDESC and SetMixBins, not DSMIXBINS lists; the
 * 3D filters are the "light" HRTF (azimuth only).
 *
 * The title links the XDK's DirectSound library, which drives the Xbox's
 * MCPX audio processor directly; with no such hardware its voice lists are
 * never set up and CMcpxAPU_Commit3dSettings loops for ever. Every
 * DirectSound entry point the game (and Bink's audio) calls is replaced
 * here and routed to our mixer (src/audio/mixer.c). The library's
 * internals are then never reached.
 *
 * Conventions: each function is __stdcall. At entry g_esp points at the
 * return address and argument n is at g_esp + 4 + 4n. Each one pops the
 * return address and exactly the argument bytes the original's `ret N` did
 * (measured from the binary), and returns its HRESULT in g_eax.
 *
 * Objects handed to the game are small blocks of guest memory holding a tag
 * and our ids; the game treats them as opaque interface pointers.
 *
 * The DSP effects image (the XDK's dsstdfx.bin) is not run as a program:
 * its effect 0, the I3DL2 reverb, runs in C (src/audio/reverb.c) on the
 * image's own state words and on DirectSound's own conversion of the
 * listener (the recompiled 0x002882F5); the rest of its chain is the
 * mixer's chain(). Each 3D voice's I3DL2 room level is its reverb send,
 * which is all Mad Dash sets (its SetI3DL2Source calls give 0 for the HF
 * levels, rolloff, obstruction and occlusion; a call that sets one is
 * logged). 3D voices are placed by 3936's own rules (see "3D sound").
 *
 * MDR_DSOUND_TRACE=1 logs every call; MDR_HRTF=n sets the HRTF filters'
 * scale (below).
 */

#include "recomp_types.h"

#include "audio/mixer.h"
#include "config.h"
#include "guest/guest.h"
#include "xbox_memory_layout.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARG(n)      MEM32(g_esp + 4 + 4 * (n))
#define RETURN(argbytes, hr) do { g_eax = (uint32_t)(hr); g_esp += 4 + (argbytes); return; } while (0)

#define DS_OK               0x00000000u
#define DSERR_INVALIDCALL   0x88780032u
#define DSERR_OUTOFMEMORY   0x8007000Eu

#define TAG_DSOUND  0x534F4450u     /* "PDOS" */
#define TAG_BUFFER  0x464F4450u     /* "PDOF" */

/* Object layout in guest memory. */
#define OBJ_TAG     0
#define OBJ_VOICE   4
#define OBJ_REFS    8
#define OBJ_DATA    12   /* the buffer's memory: ours, or the game's (SetBufferData) */
#define OBJ_BYTES   16
#define OBJ_OWN     20   /* memory we allocated for it, freed with it */
#define OBJ_SIZE    32

static uint32_t the_dsound;

/* 3D state of DSBCAPS_CTRL3D buffers, by voice id (see "3D sound"). */
#define DS3DMODE_HEADRELATIVE 1
#define DS3DMODE_DISABLE      2
#define MAX_3D                513     /* voice ids are 1..512 */

static struct {
    float pos[3], front[3], top[3], rolloff, distance_factor;
} listener = { {0, 0, 0}, {0, 0, 1}, {0, 1, 0}, 1.0f, 1.0f };

static struct {
    bool  used;
    float pos[3], min_dist, max_dist;
    uint32_t mode;
    /* Set but not in effect yet (DS3D_DEFERRED): see commit_voice. */
    bool  pos_held, i3dl2_held;
    float held_pos[3];
    int32_t held_direct, held_room;
} src3d[MAX_3D];

static int trace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MDR_DSOUND_TRACE");
        on = v && *v && *v != '0' ? SDL_atoi(v) > 1 ? 2 : 1 : 0;
    }
    return on;
}

#define TRACE(...) do { if (trace_on()) SDL_Log("dsound: " __VA_ARGS__); } while (0)
/* Polls (GetStatus, GetCurrentPosition), millions a minute: MDR_DSOUND_TRACE=2. */
#define TRACE_POLL(...) do { if (trace_on() > 1) SDL_Log("dsound: " __VA_ARGS__); } while (0)

static void note_once(const char *what)
{
    /* Each unimplemented feature is reported the first time it is used. */
    static const char *seen[64];
    for (int i = 0; i < 64; i++) {
        if (seen[i] == what)
            return;
        if (!seen[i]) {
            seen[i] = what;
            SDL_Log("dsound: %s used by the game (accepted, not implemented yet)", what);
            return;
        }
    }
}

static int voice_of(uint32_t obj)
{
    if (!obj || MEM32(obj + OBJ_TAG) != TAG_BUFFER)
        return 0;
    return (int)MEM32(obj + OBJ_VOICE);
}

static uint32_t guest_alloc(uint32_t bytes)
{
    uint32_t va = xbox_HeapAlloc(bytes ? bytes : 4, 32);
    if (va)
        memset((void *)((uintptr_t)va + g_xbox_mem_offset), 0, bytes);
    return va;
}

/* Mix bins from a 3936 mask: bit n is mix bin n (DSMIXBIN_FRONT_LEFT 0 ...
 * XTLK 6-9, I3DL2 10, FXSEND 11 on), each at 0 dB. As the library sets a
 * voice up (0x00283162): a DSBCAPS_CTRL3D voice always gets 0x7C0 (the
 * crosstalk bins and I3DL2), mask 0 the default for its channel count
 * from the table at 0x0028BF68 (mono 0x3F: all six speakers; stereo 0x3;
 * 3: 0x7; 4: 0x33; 5: 0x37; 6: 0x3F). */
static int bins_from_mask(uint32_t mask, bool positional, int channels, mdr_voice_bin *bins)
{
    static const uint32_t defaults[8] = { 0x0, 0x3F, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x0 };
    int n = 0;

    if (positional)
        mask = 0x7C0;
    else if (!mask)
        mask = defaults[channels & 7];
    for (int bin = 0; bin < 32 && n < MDR_MAX_VOICE_BINS; bin++)
        if (mask & (1u << bin)) {
            bins[n].bin = (uint32_t)bin;
            bins[n].volume = 0;
            n++;
        }
    return n;
}

/* ── IDirectSound ─────────────────────────────────────────────────────── */

/* DirectSoundCreate(pguid, ppDS, pUnkOuter) */
void sub_00284671(void)
{
    uint32_t pp = ARG(1);

    if (!the_dsound) {
        mdr_mixer_init();
        the_dsound = guest_alloc(OBJ_SIZE);
        if (!the_dsound)
            RETURN(12, DSERR_OUTOFMEMORY);
        MEM32(the_dsound + OBJ_TAG) = TAG_DSOUND;
    }
    MEM32(the_dsound + OBJ_REFS) += 1;
    if (pp)
        MEM32(pp) = the_dsound;
    TRACE("DirectSoundCreate -> 0x%08x", the_dsound);
    RETURN(12, DS_OK);
}

/* IDirectSound_Release(pDS). The device lives for the whole run. */
void sub_00282F63(void)
{
    uint32_t ds = ARG(0), refs = 0;
    if (ds && MEM32(ds + OBJ_REFS))
        refs = (MEM32(ds + OBJ_REFS) -= 1);
    RETURN(4, refs);
}

/* IDirectSound_CreateSoundBuffer(pDS, pdsbd, ppBuffer, pUnkOuter) */
void sub_0028451D(void)
{
    uint32_t desc = ARG(1), pp = ARG(2);
    uint32_t flags, bytes, wfx, mixbins, obj, data = 0;
    mdr_voice_desc vd;
    int id;

    if (!desc || !pp)
        RETURN(16, DSERR_INVALIDCALL);
    flags = MEM32(desc + 4);
    bytes = MEM32(desc + 8);
    wfx = MEM32(desc + 12);
    mixbins = MEM32(desc + 16);         /* dwMixBinMask (3936) */

    memset(&vd, 0, sizeof vd);
    vd.format = MDR_FMT_PCM16;
    vd.channels = 1;
    vd.sample_rate = 48000;
    vd.positional = (flags & 0x10) != 0;    /* DSBCAPS_CTRL3D */
    if (wfx) {
        uint16_t tag = MEM16(wfx), bits = MEM16(wfx + 14);
        vd.channels = MEM16(wfx + 2) == 2 ? 2 : 1;
        vd.sample_rate = MEM32(wfx + 4);
        if (tag == 0x0069) {
            vd.format = MDR_FMT_XADPCM;
            vd.samples_per_block = MEM16(wfx + 16) >= 2 ? MEM16(wfx + 18) : 64;
        } else {
            vd.format = bits == 8 ? MDR_FMT_PCM8 : MDR_FMT_PCM16;
            if (tag != 1)
                SDL_Log("dsound: unknown wave format 0x%04x, treating as PCM", tag);
        }
    }

    vd.bin_count = bins_from_mask(mixbins, vd.positional, wfx ? MEM16(wfx + 2) : 1, vd.bins);

    if (bytes) {
        data = guest_alloc(bytes);
        if (!data)
            RETURN(16, DSERR_OUTOFMEMORY);
        vd.data = data;
        vd.bytes = bytes;
    }

    id = mdr_voice_create(&vd);
    obj = id ? guest_alloc(OBJ_SIZE) : 0;
    if (!obj) {
        if (id)
            mdr_voice_destroy(id);
        RETURN(16, DSERR_OUTOFMEMORY);
    }
    /* DirectSound's default headroom (0x00283AF3, from the buffer and
     * stream set-up alike): 0 for a 3D voice (0x10) or flags 0x82000,
     * else 600 mB, 6 dB under the voice's volume until the game sets its
     * own (SetHeadroom). The same rule as GunValkyrie's 4134. */
    if (!(flags & 0x82000) && !(flags & 0x10))
        mdr_voice_set_headroom(id, 600);
    MEM32(obj + OBJ_TAG) = TAG_BUFFER;
    if (id < MAX_3D) {
        memset(&src3d[id], 0, sizeof src3d[id]);
        src3d[id].used = vd.positional;
    }
    MEM32(obj + OBJ_VOICE) = (uint32_t)id;
    MEM32(obj + OBJ_REFS) = 1;
    MEM32(obj + OBJ_DATA) = data;
    MEM32(obj + OBJ_BYTES) = bytes;
    MEM32(obj + OBJ_OWN) = data;
    MEM32(pp) = obj;

    TRACE("CreateSoundBuffer voice %d, flags 0x%x, %u bytes, %s %u ch %u Hz, %d bins -> 0x%08x",
          id, flags, bytes, vd.format == MDR_FMT_XADPCM ? "adpcm" : vd.format == MDR_FMT_PCM8 ? "pcm8" : "pcm16",
          vd.channels, vd.sample_rate, vd.bin_count, obj);
    for (int i = 0; i < vd.bin_count; i++)
        TRACE("  0x%08x bin %u volume %d", obj, vd.bins[i].bin, vd.bins[i].volume);
    RETURN(16, DS_OK);
}

/* DirectSoundUseLightHRTF() (called once during sound init): selects the
 * light HRTF tables, which apply_3d reads itself (hrtf_filters). Nothing
 * to set up; takes no arguments. */
void sub_00282F94(void)
{
    g_esp += 4;
}

/* DirectSoundDoWork(): the mixer runs on its own thread. (It commits no
 * deferred 3D settings: 0x00285579 only services the voices.) */
void sub_00283A21(void)
{
    g_esp += 4;
}

/* ── DSP effects image ─────────────────────────────────────────────────
 * The title loads a DSP program (reverb and the like) and then reads and
 * writes its parameters by effect index. We return a descriptor whose state
 * segments are plain memory, so parameter traffic works, and record it.
 * Effect 0 is the Xbox's I3DL2 reverb, which src/audio/reverb.c runs on
 * its own state words (below); the rest of the chain is the mixer's
 * chain(). */

#define FX_COUNT       32
#define FX_STATE_BYTES 4096
static uint32_t fx_desc;

/* Effect 0's state words, as the DSP's first frame leaves them (the
 * part DirectSound's conversion reads: words 0-0x45), or none. */
static uint32_t fx0_state[MDR_REVERB_STATE_WORDS];
static bool fx0_loaded;

/* The reverb's state from the image: plain words in the file (only the
 * code is scrambled). Layout: 0x804 the code's size in words, 0x80C the
 * states', code from 0x818 and the states after it, then the effect table
 * (a count, a word, 32 bytes an effect: code offset and size, state offset
 * and size, in bytes). Mad Dash's effect 0 is the same reverb as
 * GunValkyrie's (XDK 4134): 1211 code words, 554 state words. */
static void load_reverb(uint32_t image, uint32_t bytes)
{
    uint32_t code_w, state_w, tab, off, size;

    if (!image || bytes < 0x818)
        return;
    code_w = MEM32(image + 0x804);
    state_w = MEM32(image + 0x80C);
    if (code_w > bytes / 4 || state_w > bytes / 4)
        return;
    tab = 0x818 + (code_w + state_w) * 4;
    if (tab + 8 + 32 > bytes || MEM32(image + tab) == 0)
        return;
    off = MEM32(image + tab + 8 + 8);
    size = MEM32(image + tab + 8 + 12);
    if (size != sizeof fx0_state || off > bytes || size > bytes - off)
        return;
    for (int i = 0; i < MDR_REVERB_STATE_WORDS; i++)
        fx0_state[i] = MEM32(image + off + 4 * (uint32_t)i);
    if (!mdr_reverb_image_ok(fx0_state, MDR_REVERB_STATE_WORDS)) {
        SDL_Log("dsound: the DSP image's effect 0 is not the reverb this build knows: no reverb");
        return;
    }
    mdr_mixer_reverb_image(fx0_state);
    /* What the effect's first frame writes before DirectSound reads it
     * back: its 31 buffer addresses (0x10 apart) and its 14 delay lines'
     * scratch bases, each after the last (checked against Mad Dash's
     * image run in tools/dsp56k_sim.py; it also sets bit 0 of word 4,
     * which the conversion does not read). */
    for (int i = 1; i < 31; i++)
        fx0_state[0x0b + i] = fx0_state[0x0b] + 0x10 * (uint32_t)i;
    fx0_state[0x2a] = fx0_state[0];
    for (int i = 1; i < 14; i++)
        fx0_state[0x2a + 2 * i] = fx0_state[0x28 + 2 * i] + fx0_state[0x29 + 2 * i] + 1;
    fx0_state[4] |= 1;
    fx0_loaded = true;
    SDL_Log("dsound: the Xbox reverb loaded from the game's DSP image");
}

/* IDirectSound_DownloadEffectsImage(pDS, pvImage, dwSize, pImageLoc, ppDesc) */
void sub_0028382B(void)
{
    uint32_t pp = ARG(4);

    TRACE("DownloadEffectsImage %u bytes at 0x%08x, image loc 0x%08x", ARG(2), ARG(1), ARG(3));
    if (!fx0_loaded)
        load_reverb(ARG(1), ARG(2));
    if (!fx_desc) {
        fx_desc = guest_alloc(8 + FX_COUNT * 32);
        if (!fx_desc)
            RETURN(20, DSERR_OUTOFMEMORY);
        MEM32(fx_desc) = FX_COUNT;
        for (int i = 0; i < FX_COUNT; i++) {
            uint32_t map = fx_desc + 8 + (uint32_t)i * 32;
            MEM32(map + 8) = guest_alloc(FX_STATE_BYTES);    /* lpvStateSegment */
            MEM32(map + 12) = FX_STATE_BYTES;
        }
    }
    if (pp)
        MEM32(pp) = fx_desc;
    RETURN(20, DS_OK);
}

/* The reverb's words for a listener, by DirectSound's own conversion run
 * as 3936's commit runs it (CMcpxAPU_Commit3dSettings, 0x00284D94): it
 * reads the effect's state words 0-0x45 from the DSP into a buffer, calls
 * 0x002882F5(listener, buffer) (__stdcall, `ret 8`; the listener is the
 * DSI3DL2LISTENER as the game passed it, copied by 0x002854FF) once, and
 * writes the buffer's words 0x46 on (66 of them) back. One conversion,
 * where GunValkyrie's 4134 converts its delay lengths twice. */
static uint32_t conv_buf;   /* guest memory for it: a warm reboot forgets it */

static bool convert_i3dl2(uint32_t params, uint32_t *conv)
{
    uint32_t buf;
    recomp_func_t fn;

    if (!fx0_loaded)
        return false;
    fn = recomp_lookup_manual(0x002882F5u);
    if (!fn)
        fn = recomp_lookup(0x002882F5u);
    if (!fn)
        return false;
    if (!conv_buf && !(conv_buf = guest_alloc(sizeof fx0_state)))
        return false;
    buf = conv_buf;
    for (int i = 0; i < MDR_REVERB_STATE_WORDS; i++)
        MEM32(buf + 4 * (uint32_t)i) = fx0_state[i];
    g_esp -= 4;
    MEM32(g_esp) = buf;
    g_esp -= 4;
    MEM32(g_esp) = params;
    g_esp -= 4;
    MEM32(g_esp) = 0;   /* return address; the callee pops it and both arguments */
    fn();
    for (int i = 0; i < MDR_REVERB_CONV_WORDS; i++)
        conv[i] = MEM32(buf + 4 * (uint32_t)(MDR_REVERB_CONV_FIRST + i)) & 0xffffff;
    return true;
}

/* ── 3D sound ─────────────────────────────────────────────────────────
 * DSBCAPS_CTRL3D buffers and streams, placed as Mad Dash's DirectSound
 * (XDK 3936) does. The game calls DirectSoundUseLightHRTF (0x00282F94) at
 * sound start-up, so the voice's commit (0x002877E7, then 0x00286B02)
 * runs:
 *  - 0x00286466: the source's position less the listener's (a
 *    head-relative one's as it is), normalised; its length the distance;
 *  - 0x002864BD: on the listener's axes (ahead f, right x = top x front,
 *    up u; computed in 0x00284D94), the azimuth: 45 |x| / |f| degrees when
 *    |f| > |x|, else 90 - 45 |f| / |x|, 180 less that behind, negative to
 *    the left; the elevation the same way from |u| against sqrt(f^2 +
 *    x^2), negative below; both 0 at distance 0;
 *  - 0x002866AF: the volume by distance, rolloff the listener's: 0 dB
 *    within the minimum distance, -2000 log10 (d / min x rolloff) below
 *    the maximum, -2000 log10 ((max / min - 1) rolloff + 1) from it on,
 *    truncated, held to -10000..0;
 *  - 0x0028689C: with a surround or AC-3 speaker setting, the back pair's
 *    share (below); otherwise all front;
 *  - 0x00286A36: Doppler, from the source's velocity less the listener's
 *    (342 units/s): Mad Dash sets the listener once with velocity 0
 *    (SetAllParameters, 0x00153EB0) and links no velocity setter, so it is
 *    1 and left out. No cones either (none linked);
 *  - 0x0028812E: the I3DL2 source levels; with Mad Dash's settings (only
 *    lRoom; the listener's room rolloff 0) the direct level is 0 and the
 *    reverb send lRoom, which the mixer applies with the distance;
 *  - 0x00286B02: the light HRTF pair for the azimuth (hrtf_filters).
 * The listener's distance factor scales only the near-field rule below.
 * Sound > 3D sound Off keeps the distance and pans instead (equal power;
 * on Headphones a model head, on 5.1 and 7.1 around the four corners).
 *
 * Deferred settings: Mad Dash passes dwApply 1 (DS3D_DEFERRED) to every
 * SetPosition, SetI3DL2Source and SetI3DL2Listener, then calls
 * CommitDeferredSettings once each sound update (0x00153DA0), so they all
 * change together. A held setting takes effect at that commit (0x00284D94:
 * the listener, then every voice), with the voice's next immediate one
 * (0x00287B47 and 0x00287B6F commit all it holds, 0x002878C5), or when the
 * voice starts (0x00287959). */

static float fget(uint32_t va)
{
    uint32_t v = MEM32(va);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static float fval(uint32_t v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

/* DirectSound's volumes are whole hundredths of a dB. */
static float mb_gain(int mb)
{
    return mb <= -10000 ? 0.0f : powf(10.0f, (float)mb / 2000.0f);
}

/* 0x00285DDC: a float to whole hundredths of a dB, as 3936 does it:
 * x - 0.5 rounded to nearest, then one up if negative. */
static int mb_round(float x)
{
    int r = (int)rintf(x - 0.5f);
    return r < 0 ? r + 1 : r;
}

/* 0x0028689C: a power share (0..1) as a volume, 1000 log10 (share). */
static float share_gain(float share)
{
    int mb;

    if (share <= 0.0f)
        return 0.0f;
    if (share >= 1.0f)
        return 1.0f;
    mb = mb_round(1000.0f * log10f(share));
    return mb_gain(mb < -10000 ? -10000 : mb > 0 ? 0 : mb);
}

/* Sound > 3D sound On (the default): mono 3D voices go through the light
 * HRTF filters, as the APU placed them. CSensaura3d_GetLiteHRTFFilterPair
 * (0x00287BF5): |az| + 1.5 truncated, down to a multiple of 3 (out of
 * 0..180: 0); with a surround or AC-3 speaker setting a sound behind is
 * folded onto the front (the speaker pairs place it); the pair
 * (180 - a) / 3 of 64 bytes at 0x0028C118, its first entry the ear away
 * from the sound (sent first for a source on the right, second on the
 * left). An entry is 31 taps, newest sample first; the first entry's byte
 * 31 is the delay in 48 kHz samples. The elevation is passed but not
 * used. 0x00286B02 writes the pair's bytes to the APU as they are
 * (methods 0x400-0x438 two taps of each ear a word, 0x43C tap 30 and the
 * delay << 25, negated for a source on the left), so they are the chip's
 * own format: a minifloat, sign 0x80, 3 bits of exponent and 4 of
 * mantissa, m or (16 + m) << (e - 1) in 2048ths (measured on retail
 * hardware; GunValkyrie Recomp's facts). The level is the format's own,
 * / 2048: Mad Dash's effects chain takes the 3D bins to their corner
 * speakers at unity (chain()). MDR_HRTF=n divides by n instead,
 * MDR_HRTF=0 turns the filters off. */
static float hrtf_scale(void)
{
    static float scale = -1.0f;
    if (scale < 0.0f) {
        const char *e = getenv("MDR_HRTF");
        scale = e ? (float)(atoi(e) > 0 ? atoi(e) : 0) : 2048.0f;
        if (e)
            SDL_Log("dsound: MDR_HRTF: %s %g", scale > 0.0f ? "HRTF taps /" : "off,", scale);
    }
    return scale;
}

#define LITE_HRTF_PAIRS 0x0028C118u

/* Sound > Head size (from Concept of Love's toolkit; not the Xbox's): the
 * filters for a head that much larger. Their peaks and notches move down by
 * as much, so the response is read at another speed: tap n is the sinc sum
 * of the taps around n / size, band limited for a smaller head and as loud
 * at the bottom. */
static void resize_ears(int percent, float h[2][MDR_HRTF_TAPS], float delay[2])
{
    static float weight[MDR_HRTF_TAPS][MDR_HRTF_TAPS];
    static int made;
    float size = (float)percent / 100.0f;

    if (made != percent) {
        float band = size < 1.0f ? size : 1.0f;
        for (int n = 0; n < MDR_HRTF_TAPS; n++)
            for (int k = 0; k < MDR_HRTF_TAPS; k++) {
                float x = 3.14159265f * band * ((float)n / size - (float)k);
                weight[n][k] = (fabsf(x) < 1e-4f ? 1.0f : sinf(x) / x) * band / size;
            }
        made = percent;
    }
    for (int ear = 0; ear < 2; ear++) {
        float from[MDR_HRTF_TAPS];
        memcpy(from, h[ear], sizeof from);
        for (int n = 0; n < MDR_HRTF_TAPS; n++) {
            float sum = 0.0f;
            for (int k = 0; k < MDR_HRTF_TAPS; k++)
                sum += from[k] * weight[n][k];
            h[ear][n] = sum;
        }
        delay[ear] = rintf(delay[ear] * size);
        if (delay[ear] > MDR_EAR_DELAY_MAX)
            delay[ear] = MDR_EAR_DELAY_MAX;
    }
}

/* az: degrees, positive to the right. */
static void hrtf_filters(float az, float scale, bool surround, float h[2][MDR_HRTF_TAPS], float delay[2])
{
    int a = (int)(fabsf(az) + 1.5f) / 3 * 3;
    uint32_t pair;

    if (a < 0 || a > 180)
        a = 0;
    if (surround && a > 90)
        a = 180 - a;
    pair = LITE_HRTF_PAIRS + (uint32_t)((180 - a) / 3) * 64u;
    for (int k = 0; k < 2; k++) {
        /* k 0: the far ear (the first entry), 1: the near ear */
        int ear = (az >= 0.0f) == (k == 0) ? 0 : 1;
        uint32_t ent = pair + 32u * (uint32_t)k;
        for (int i = 0; i < MDR_HRTF_TAPS; i++) {
            uint8_t b = MEM8(ent + (uint32_t)i);
            int e = (b >> 4) & 7, m = b & 15;
            float v = (float)(e ? (16 + m) << (e - 1) : m) / scale;
            h[ear][i] = b & 0x80 ? -v : v;
        }
        delay[ear] = k == 0 ? (float)(MEM8(pair + 31u) & 0x7F) : 0.0f;
    }
}

/* 0x0028689C, with a surround or AC-3 speaker setting: the back pair's
 * share of the power, (|az| / 90 - 1) (1 - |el| / 90) + 0.5, held to
 * 0..1: all front within 45 degrees of ahead, all back within 45 of
 * behind, pulled to even by the elevation. A source nearer than half a
 * unit (its distance times the listener's distance factor) is drawn
 * towards even by half its distance. Each share then becomes a volume,
 * 1000 log10 (share). (3936's per-bin volumes, 0x002860C0, give the front
 * share to a 3D voice's first and third 3D bins and the back share to the
 * second and fourth, where 4134 gives it to the front pair 6-7 and the
 * back pair 8-9; with the DSP image taking 6-9 to FL, FR, BL, BR that
 * would leave a console set to stereo without its right side, so the
 * APU's HRTF must route those slots in a way not known here. We keep the
 * front share on the front pair: maddash-facts.md.) */
static float back_share(float az, float el, float d)
{
    float v = (fabsf(az) / 90.0f - 1.0f) * (1.0f - fabsf(el) / 90.0f) + 0.5f;
    v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    if (d < 0.5f)
        v = 0.5f + (v - 0.5f) * d * 0.5f;
    return v;
}

/* 0x002864BD's angle from a distance along an axis (a) and across it (b):
 * 45 b / a when a > b, else 90 - 45 a / b, 0 when both are 0. */
static float angle_of(float a, float b)
{
    a = fabsf(a);
    b = fabsf(b);
    if (a > b)
        return 45.0f * b / a;
    return b != 0.0f ? 90.0f - 45.0f * a / b : 0.0f;
}

static void apply_3d(int id)
{
    float rel[3], right[3], d, g = 1.0f, x = 0.0f, fz = 0.0f, u = 0.0f, az = 0.0f, el = 0.0f;
    const float *f = listener.front, *t = listener.top;

    if (id <= 0 || id >= MAX_3D || !src3d[id].used)
        return;
    if (src3d[id].mode == DS3DMODE_DISABLE) {
        mdr_voice_set_3d_distance(id, 1.0f);
        mdr_voice_set_3d(id, 1.0f, 1.0f);
        return;
    }
    for (int k = 0; k < 3; k++)
        rel[k] = src3d[id].pos[k] - (src3d[id].mode == DS3DMODE_HEADRELATIVE ? 0.0f : listener.pos[k]);
    d = sqrtf(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
    if (d > 0.0f)
        for (int k = 0; k < 3; k++)
            rel[k] /= d;
    {
        float mn = src3d[id].min_dist > 0 ? src3d[id].min_dist : 1.0f;
        float mx = src3d[id].max_dist > 0 ? src3d[id].max_dist : 1e9f;
        float ro = listener.rolloff;
        if (mn < d && ro > 0.0f) {
            float v = mx > d ? d / mn * ro : (mx / mn - 1.0f) * ro + 1.0f;
            int mb = (int)(-2000.0f * log10f(v));
            g = mb > 0 ? 1.0f : mb_gain(mb < -10000 ? -10000 : mb);
        }
    }
    mdr_voice_set_3d_distance(id, g);
    /* The listener's axes as 3936 keeps them (not normalised): right =
     * top x front (D3D is left-handed), for head-relative sources too. */
    right[0] = t[1] * f[2] - t[2] * f[1];
    right[1] = t[2] * f[0] - t[0] * f[2];
    right[2] = t[0] * f[1] - t[1] * f[0];
    x = rel[0] * right[0] + rel[1] * right[1] + rel[2] * right[2];
    fz = rel[0] * f[0] + rel[1] * f[1] + rel[2] * f[2];
    u = rel[0] * t[0] + rel[1] * t[1] + rel[2] * t[2];
    if (d > 0.0f) {
        az = angle_of(fz, x);
        if (fz < 0.0f)
            az = 180.0f - az;
        if (x < 0.0f)
            az = -az;
        el = angle_of(sqrtf(fz * fz + x * x), u);
        if (u < 0.0f)
            el = -el;
    }
    if (mdr_settings_get()->hrtf && hrtf_scale() > 0.0f) {
        bool surround = mdr_settings_get()->audio_out >= MDR_AUDIO_SURROUND;
        float h[2][MDR_HRTF_TAPS], delay[2];
        float back = surround ? back_share(az, el, d * listener.distance_factor) : 0.0f;

        hrtf_filters(az, hrtf_scale(), surround, h, delay);
        if (mdr_settings_get()->head_size != 100)
            resize_ears(mdr_settings_get()->head_size, h, delay);
        /* 7.1: what the two pairs share to sound from the side has speakers
         * of its own as well (the mixer drops it on the other outputs) */
        mdr_voice_set_3d_hrtf(id, g, h, delay, share_gain(1.0f - back), share_gain(back),
                              surround ? sqrtf(1.0f - fabsf(2.0f * back - 1.0f)) : 0.0f);
        return;
    }
    /* 3D sound Off: Headphones (a model head) and 5.1 (around four
     * speakers) place it ahead or behind as well; else an equal-power pan. */
    if (mdr_settings_get()->audio_out == MDR_AUDIO_HEADPHONES) {
        mdr_voice_set_3d_ears(id, g, x, fz);
        return;
    }
    if (mdr_settings_get()->audio_out >= MDR_AUDIO_SURROUND) {
        mdr_voice_set_3d_surround(id, g, x, fz);
        return;
    }
    /* Equal-power pan: a source straight ahead is -3 dB in each ear. */
    x = x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x;
    mdr_voice_set_3d(id, g * sqrtf(0.5f * (1.0f - x)), g * sqrtf(0.5f * (1.0f + x)));
}

static void apply_3d_all(void)
{
    for (int id = 1; id < MAX_3D; id++)
        if (src3d[id].used)
            apply_3d(id);
}

/* What a voice holds takes effect. */
static void commit_voice(int id)
{
    if (id <= 0 || id >= MAX_3D || !src3d[id].used)
        return;
    if (src3d[id].i3dl2_held) {
        src3d[id].i3dl2_held = false;
        mdr_voice_set_i3dl2(id, src3d[id].held_direct, src3d[id].held_room);
    }
    if (src3d[id].pos_held) {
        src3d[id].pos_held = false;
        memcpy(src3d[id].pos, src3d[id].held_pos, sizeof src3d[id].pos);
        apply_3d(id);
    }
}

/* SetPosition's x, y, z, apply from argument 1 on. */
static void set_position(int id)
{
    for (int k = 0; k < 3; k++)
        src3d[id].held_pos[k] = fval(ARG(1 + k));
    src3d[id].pos_held = true;
    if (!(ARG(4) & 1))
        commit_voice(id);
}

/* SetI3DL2Source's pds3db, apply: argument 1 not NULL. */
static void set_i3dl2_source(int id)
{
    src3d[id].held_direct = (int32_t)MEM32(ARG(1));
    src3d[id].held_room = (int32_t)MEM32(ARG(1) + 8);
    src3d[id].i3dl2_held = true;
    if (!(ARG(2) & 1))
        commit_voice(id);
}

/* IDirectSound_SetAllParameters(pDS, pds3dl, dwApply). DS3DLISTENER:
 * dwSize, vPosition, vVelocity, vOrientFront, vOrientTop,
 * flDistanceFactor, flRolloffFactor, flDopplerFactor. Mad Dash calls it
 * once (0x00153EB0): at the origin, ahead +x, up -z, still, each factor 1;
 * it places its sounds relative to the camera itself. Applied at once
 * whatever dwApply: no sound plays yet. */
void sub_00283852(void)
{
    uint32_t l = ARG(1);
    if (l) {
        for (int k = 0; k < 3; k++) {
            listener.pos[k] = fget(l + 4 + 4 * k);
            listener.front[k] = fget(l + 28 + 4 * k);
            listener.top[k] = fget(l + 40 + 4 * k);
        }
        listener.distance_factor = fget(l + 52);
        listener.rolloff = fget(l + 56);
        TRACE("listener pos %g %g %g velocity %g %g %g front %g %g %g top %g %g %g "
              "distance %g rolloff %g doppler %g", listener.pos[0], listener.pos[1], listener.pos[2],
              fget(l + 16), fget(l + 20), fget(l + 24), listener.front[0], listener.front[1],
              listener.front[2], listener.top[0], listener.top[1], listener.top[2],
              listener.distance_factor, listener.rolloff, fget(l + 60));
        if (fget(l + 16) != 0.0f || fget(l + 20) != 0.0f || fget(l + 24) != 0.0f)
            note_once("a moving listener (Doppler)");
        apply_3d_all();
    }
    RETURN(12, DS_OK);
}

/* IDirectSound_SetI3DL2Listener(pDS, pds3dl, dwApply). DSI3DL2LISTENER:
 * lRoom, lRoomHF, flRoomRolloffFactor, flDecayTime, flDecayHFRatio,
 * lReflections, flReflectionsDelay, lReverb, flReverbDelay, flDiffusion,
 * flDensity, flHFReference. The hook is below: this is what it does once
 * in effect. */
static void apply_i3dl2_listener(uint32_t p)
{
    mdr_i3dl2 env = {
        .room = (int32_t)MEM32(p), .room_hf = (int32_t)MEM32(p + 4),
        .room_rolloff = fval(MEM32(p + 8)), .decay_time = fval(MEM32(p + 12)),
        .decay_hf_ratio = fval(MEM32(p + 16)), .reflections = (int32_t)MEM32(p + 20),
        .reflections_delay = fval(MEM32(p + 24)), .reverb = (int32_t)MEM32(p + 28),
        .reverb_delay = fval(MEM32(p + 32)), .diffusion = fval(MEM32(p + 36)),
        .density = fval(MEM32(p + 40)), .hf_reference = fval(MEM32(p + 44)),
    };
    static mdr_i3dl2 last;
    uint32_t conv[MDR_REVERB_CONV_WORDS];
    if (memcmp(&env, &last, sizeof env) != 0)   /* rare: once per environment */
        SDL_Log("dsound: reverb room %d hf %d rolloff %.2f decay %.2f s hf ratio %.2f "
                "reflections %d delay %.3f reverb %d delay %.3f diffusion %.0f density %.0f",
                env.room, env.room_hf, env.room_rolloff, env.decay_time, env.decay_hf_ratio,
                env.reflections, env.reflections_delay, env.reverb, env.reverb_delay,
                env.diffusion, env.density);
    last = env;
    if (convert_i3dl2(p, conv)) {
        if (trace_on()) {
            char line[66 * 7 + 1];
            for (int i = 0; i < MDR_REVERB_CONV_WORDS; i++)
                snprintf(line + 7 * i, sizeof line - 7 * (size_t)i, " %06x", conv[i]);
            TRACE("I3DL2 conversion, words 0x46 on:%s", line);
        }
        mdr_mixer_set_i3dl2(&env, conv);
    } else
        mdr_mixer_set_i3dl2(&env, NULL);
}

static uint32_t held_env;       /* guest memory for a held DSI3DL2LISTENER: a warm reboot forgets it */
static bool env_held;

/* IDirectSound_SetI3DL2Listener */
void sub_0028388A(void)
{
    uint32_t p = ARG(1);

    if (p) {
        if (!held_env)
            held_env = guest_alloc(48);
        env_held = (ARG(2) & 1) && held_env;
        if (env_held)
            for (uint32_t i = 0; i < 48; i += 4)
                MEM32(held_env + i) = MEM32(p + i);
        else
            apply_i3dl2_listener(p);
    }
    RETURN(12, DS_OK);
}

/* IDirectSound_CommitDeferredSettings(pDS): everything held takes effect,
 * the voices' all between two of the mixer's blocks. */
void sub_00283872(void)
{
    if (env_held) {             /* not under the hold: it runs guest code */
        env_held = false;
        apply_i3dl2_listener(held_env);
    }
    mdr_mixer_hold(true);
    for (int id = 1; id < MAX_3D; id++)
        commit_voice(id);
    mdr_mixer_hold(false);
    RETURN(4, DS_OK);
}

/* ── IDirectSoundBuffer ───────────────────────────────────────────────── */

/* IDirectSoundBuffer_Release(pBuf) */
void sub_00282F7E(void)
{
    uint32_t b = ARG(0), refs = 0;
    int id = voice_of(b);

    if (id && MEM32(b + OBJ_REFS)) {
        refs = (MEM32(b + OBJ_REFS) -= 1);
        if (!refs) {
            if (id < MAX_3D)
                src3d[id].used = false;
            mdr_voice_destroy(id);
            MEM32(b + OBJ_TAG) = 0;
            if (MEM32(b + OBJ_OWN))
                xbox_HeapFree(MEM32(b + OBJ_OWN));
            xbox_HeapFree(b);
        }
    }
    TRACE("Release 0x%08x (voice %d) -> %u", b, id, refs);
    RETURN(4, refs);
}

/* IDirectSoundBuffer_SetBufferData(pBuf, pvData, dwBytes): play the game's
 * own memory, which Lock then hands out. Bink creates its buffer with no
 * bytes, gives it its own memory here and Locks it to fill: Lock refused a
 * buffer that had memory only in the mixer, and the logo movies stalled
 * before their first frame. */
void sub_0028404A(void)
{
    int id = voice_of(ARG(0));
    if (!id)
        RETURN(12, DSERR_INVALIDCALL);
    mdr_voice_set_data(id, ARG(1), ARG(2));
    MEM32(ARG(0) + OBJ_DATA) = ARG(1);
    MEM32(ARG(0) + OBJ_BYTES) = ARG(2);
    TRACE("SetBufferData 0x%08x: 0x%08x, %u bytes", ARG(0), ARG(1), ARG(2));
    RETURN(12, DS_OK);
}

/* IDirectSoundBuffer_Lock(pBuf, offset, bytes, ppv1, pdw1, ppv2, pdw2, flags) */
void sub_0028398F(void)
{
    uint32_t b = ARG(0), off = ARG(1), n = ARG(2), flags = ARG(7);
    int id = voice_of(b);
    uint32_t data = id ? MEM32(b + OBJ_DATA) : 0, size = id ? MEM32(b + OBJ_BYTES) : 0;
    uint32_t n1, n2;

    if (!id || !data || !size) {
        TRACE("Lock 0x%08x refused: voice %d, data 0x%08x, %u bytes", b, id, data, size);
        RETURN(32, DSERR_INVALIDCALL);
    }
    if (flags & 2)              /* DSBLOCK_ENTIREBUFFER */
        off = 0, n = size;
    else if (flags & 1)         /* DSBLOCK_FROMWRITECURSOR */
        off = mdr_voice_position(id);
    off %= size;
    if (n > size)
        n = size;
    n1 = size - off < n ? size - off : n;
    n2 = n - n1;
    TRACE("Lock 0x%08x offset %u, %u bytes, flags 0x%x", b, off, n, flags);
    if (ARG(3)) MEM32(ARG(3)) = data + off;
    if (ARG(4)) MEM32(ARG(4)) = n1;
    if (ARG(5)) MEM32(ARG(5)) = n2 ? data : 0;
    if (ARG(6)) MEM32(ARG(6)) = n2;
    RETURN(32, DS_OK);
}

/* IDirectSoundBuffer_Unlock(pBuf, pv1, dw1, pv2, dw2): the voice reads the
 * memory. */
void sub_00282F79(void)
{
    RETURN(20, DS_OK);
}

/* IDirectSoundBuffer_Play(pBuf, reserved1, reserved2, flags) */
void sub_0028400E(void)
{
    int id = voice_of(ARG(0));
    if (!id)
        RETURN(16, DSERR_INVALIDCALL);
    if (!mdr_voice_playing(id, NULL))
        commit_voice(id);
    if (ARG(3) & 2)             /* DSBPLAY_FROMSTART */
        mdr_voice_set_position(id, 0);
    mdr_voice_play(id, (ARG(3) & 1) != 0);
    TRACE("Play 0x%08x flags 0x%x", ARG(0), ARG(3));
    RETURN(16, DS_OK);
}

/* IDirectSoundBuffer_Stop(pBuf) */
void sub_00284032(void)
{
    int id = voice_of(ARG(0));
    if (id)
        mdr_voice_stop(id);
    TRACE("Stop 0x%08x", ARG(0));
    RETURN(4, DS_OK);
}

/* IDirectSoundBuffer_GetStatus(pBuf, pdwStatus) */
void sub_00283937(void)
{
    int id = voice_of(ARG(0));
    bool looping = false, playing = id && mdr_voice_playing(id, &looping);
    if (ARG(1))
        MEM32(ARG(1)) = (playing ? 1u : 0u) | (playing && looping ? 4u : 0u);
    TRACE_POLL("GetStatus 0x%08x -> %s", ARG(0), playing ? "playing" : "stopped");
    RETURN(8, id ? DS_OK : DSERR_INVALIDCALL);
}

/* IDirectSoundBuffer_GetCurrentPosition(pBuf, pdwPlay, pdwWrite) */
void sub_00283953(void)
{
    int id = voice_of(ARG(0));
    uint32_t pos = id ? mdr_voice_position(id) : 0;
    TRACE_POLL("GetCurrentPosition 0x%08x -> %u", ARG(0), pos);
    if (ARG(1)) MEM32(ARG(1)) = pos;
    if (ARG(2)) MEM32(ARG(2)) = pos;
    RETURN(12, id ? DS_OK : DSERR_INVALIDCALL);
}

/* IDirectSoundBuffer_SetCurrentPosition(pBuf, dwOffset) */
void sub_00283973(void)
{
    int id = voice_of(ARG(0));
    if (id)
        mdr_voice_set_position(id, ARG(1));
    RETURN(8, DS_OK);
}

/* IDirectSoundBuffer_SetLoopRegion(pBuf, dwStart, dwLength) */
void sub_00283917(void)
{
    int id = voice_of(ARG(0));
    if (id)
        mdr_voice_set_loop_region(id, ARG(1), ARG(2));
    TRACE("SetLoopRegion 0x%08x %u, %u bytes", ARG(0), ARG(1), ARG(2));
    RETURN(12, DS_OK);
}

/* IDirectSoundBuffer_SetVolume(pBuf, lVolume) */
void sub_002838AA(void)
{
    int id = voice_of(ARG(0));
    if (id)
        mdr_voice_set_volume(id, (int32_t)ARG(1));
    TRACE("SetVolume 0x%08x %d", ARG(0), (int32_t)ARG(1));
    RETURN(8, DS_OK);
}

/* IDirectSoundBuffer_SetHeadroom(pBuf, dwHeadroom) */
void sub_002838C6(void)
{
    int id = voice_of(ARG(0));
    if (id)
        mdr_voice_set_headroom(id, ARG(1));
    TRACE("SetHeadroom 0x%08x %u", ARG(0), ARG(1));
    RETURN(8, DS_OK);
}

/* IDirectSoundBuffer_SetFrequency(pBuf, dwFrequency) */
void sub_00283FD6(void)
{
    int id = voice_of(ARG(0));
    TRACE("SetFrequency 0x%08x %u Hz", ARG(0), ARG(1));
    if (id)
        mdr_voice_set_frequency(id, ARG(1));
    RETURN(8, DS_OK);
}

/* IDirectSoundBuffer_SetMixBins(pBuf, dwMixBinMask): 3936 takes a mask
 * (CDirectSoundVoice_SetMixBins 0x00283C2F), then resets the bins' volumes
 * to 0 dB; a 3D voice keeps its 3D bins. */
void sub_00283FF2(void)
{
    int id = voice_of(ARG(0));
    mdr_voice_bin bins[MDR_MAX_VOICE_BINS];
    int n;

    if (id) {
        bool positional = id < MAX_3D && src3d[id].used;
        n = bins_from_mask(ARG(1), positional, 2, bins);
        if (ARG(1) || positional)
            mdr_voice_set_bins(id, bins, n);
        TRACE("SetMixBins 0x%08x mask 0x%x, %d bins", ARG(0), ARG(1), n);
    }
    RETURN(8, DS_OK);
}

/* Per-buffer 3D state (see "3D sound" above). */
static int src_of(uint32_t buf)
{
    int id = voice_of(buf);
    return id > 0 && id < MAX_3D && src3d[id].used ? id : 0;
}

/* IDirectSoundBuffer_SetPosition(pBuf, x, y, z, apply) */
void sub_002838E2(void)
{
    int id = src_of(ARG(0));
    if (id) {
        TRACE("3D 0x%08x SetPosition %g %g %g apply %u", ARG(0), fval(ARG(1)), fval(ARG(2)), fval(ARG(3)),
              ARG(4));
        set_position(id);
    }
    RETURN(20, DS_OK);
}
/* SetI3DL2Source(pBuf, pds3db, dwApply). DSI3DL2BUFFER: lDirect, lDirectHF,
 * lRoom, lRoomHF, flRoomRolloffFactor, Obstruction {lHFLevel, flLFRatio},
 * Occlusion {lHFLevel, flLFRatio}. */
/* Only a 3D voice's levels are used (0x0028812E runs in its 3D commit;
 * 0x002860C0 adds them to its bins only with DSBCAPS_CTRL3D). Mad Dash
 * sets only lRoom; the first call that sets any other field is logged. */
static void trace_i3dl2_source(const char *what, uint32_t obj, uint32_t p)
{
    static bool told;

    if (p && !told)
        for (uint32_t k = 0; k < 9; k++)
            if (k != 2 && MEM32(p + 4 * k)) {
                told = true;
                SDL_Log("dsound: %s 0x%08x sets more than lRoom: direct %d hf %d room %d hf %d "
                        "rolloff %.2f obstruction %d %.2f occlusion %d %.2f (only lRoom is used)",
                        what, obj, (int32_t)MEM32(p), (int32_t)MEM32(p + 4), (int32_t)MEM32(p + 8),
                        (int32_t)MEM32(p + 12), fval(MEM32(p + 16)), (int32_t)MEM32(p + 20),
                        fval(MEM32(p + 24)), (int32_t)MEM32(p + 28), fval(MEM32(p + 32)));
                break;
            }
    if (p)
        TRACE("%s 0x%08x direct %d hf %d room %d hf %d rolloff %.2f obstruction %d %.2f "
              "occlusion %d %.2f", what, obj, (int32_t)MEM32(p), (int32_t)MEM32(p + 4),
              (int32_t)MEM32(p + 8), (int32_t)MEM32(p + 12), fval(MEM32(p + 16)),
              (int32_t)MEM32(p + 20), fval(MEM32(p + 24)), (int32_t)MEM32(p + 28),
              fval(MEM32(p + 32)));
}
/* IDirectSoundBuffer_SetI3DL2Source */
void sub_002839BF(void)
{
    trace_i3dl2_source("buffer SetI3DL2Source", ARG(0), ARG(1));
    if (ARG(1) && src_of(ARG(0)))
        set_i3dl2_source(src_of(ARG(0)));
    RETURN(12, DS_OK);
}

/* ── IDirectSoundStream ───────────────────────────────────────────────────
 * A stream is an XMediaObject: the game hands it packets with Process and
 * polls their status. Our stream objects carry the library's own vtable
 * (CDirectSoundStream, 0x002BE5A8), whose methods are replaced below, so
 * calls through the vtable and through the C wrappers both land here.
 *
 * Packets play back to back on a mixer voice (mdr_voice_queue). The
 * descriptor the game passes may be on its stack, so each packet's
 * pdwCompletedSize, pdwStatus and completion event are copied when it is
 * queued, and written from the mixer thread when it has played. */

#define TAG_STREAM          0x53524450u     /* "PDRS" */
#define STREAM_VTABLE       0x002BE5A8u   /* CDirectSoundStream (its constructor, 0x002842BC) */

#define STR_VTBL    0
#define STR_TAG     4
#define STR_VOICE   8
#define STR_REFS    12
#define STR_INDEX   16
#define STR_SIZE    32

#define XMEDIAPACKET_STATUS_SUCCESS 0x00000000u
#define XMEDIAPACKET_STATUS_PENDING 0x8000000Au
#define XMEDIAPACKET_STATUS_FLUSHED 0x80004004u
#define XMO_STATUSF_ACCEPT_INPUT_DATA 0x00000001u

#define MAX_STREAMS     32
#define STREAM_PACKETS  64

typedef struct stream_packet {
    uint32_t completed_size, status, event, bytes;
} stream_packet;

typedef struct stream {
    uint32_t      obj;
    int           voice;
    uint32_t      max_packets;
    uint32_t      callback, context;
    uint32_t      block_align;
    uint32_t      next;                 /* next packet slot */
    stream_packet packets[STREAM_PACKETS];
} stream;

static stream streams[MAX_STREAMS];

static stream *stream_of(uint32_t obj)
{
    uint32_t i;

    if (!obj || MEM32(obj + STR_TAG) != TAG_STREAM)
        return NULL;
    i = MEM32(obj + STR_INDEX);
    return i < MAX_STREAMS && streams[i].obj == obj ? &streams[i] : NULL;
}

/* Mixer thread: a packet has been played, or flushed. */
static void packet_done(void *user, uint32_t tag, bool flushed)
{
    stream *s = user;
    stream_packet *p = &s->packets[tag % STREAM_PACKETS];

    if (p->completed_size)
        MEM32(p->completed_size) = flushed ? 0 : p->bytes;
    if (p->status)
        MEM32(p->status) = flushed ? XMEDIAPACKET_STATUS_FLUSHED : XMEDIAPACKET_STATUS_SUCCESS;
}

/* DirectSoundCreateStream(pdssd, ppStream). DSSTREAMDESC: dwFlags,
 * dwMaxAttachedPackets, lpwfxFormat, lpfnCallback, lpvContext,
 * dwMixBinMask (3936; a DSMIXBINS pointer in 4928). */
void sub_0028470F(void)
{
    uint32_t desc = ARG(0), pp = ARG(1), wfx, mixbins, obj;
    mdr_voice_desc vd;
    stream *s = NULL;
    int i;

    if (!desc || !pp)
        RETURN(8, DSERR_INVALIDCALL);
    for (i = 0; i < MAX_STREAMS && !s; i++)
        if (!streams[i].obj)
            s = &streams[i];
    if (!s)
        RETURN(8, DSERR_OUTOFMEMORY);
    if (!the_dsound)
        mdr_mixer_init();

    wfx = MEM32(desc + 8);
    mixbins = MEM32(desc + 20);
    memset(&vd, 0, sizeof vd);
    vd.format = MDR_FMT_PCM16;
    vd.channels = 2;
    vd.sample_rate = 48000;
    if (wfx) {
        uint16_t tag = MEM16(wfx), bits = MEM16(wfx + 14);
        vd.channels = MEM16(wfx + 2) == 1 ? 1 : 2;
        vd.sample_rate = MEM32(wfx + 4);
        if (tag == 0x0069) {
            vd.format = MDR_FMT_XADPCM;
            vd.samples_per_block = MEM16(wfx + 16) >= 2 ? MEM16(wfx + 18) : 64;
        } else {
            vd.format = bits == 8 ? MDR_FMT_PCM8 : MDR_FMT_PCM16;
            if (tag != 1)
                SDL_Log("dsound: stream format 0x%04x, treating as PCM", tag);
        }
    }
    vd.positional = (MEM32(desc) & 0x10) != 0;          /* DSSTREAMCAPS_CTRL3D */
    vd.bin_count = bins_from_mask(mixbins, vd.positional, vd.channels, vd.bins);

    memset(s, 0, sizeof *s);
    s->voice = mdr_voice_create(&vd);
    obj = s->voice ? guest_alloc(STR_SIZE) : 0;
    if (!obj) {
        if (s->voice)
            mdr_voice_destroy(s->voice);
        s->voice = 0;
        RETURN(8, DSERR_OUTOFMEMORY);
    }
    s->obj = obj;
    /* the default headroom, by the stream's flags (as a buffer's, above) */
    if (!(MEM32(desc) & 0x82000) && !(MEM32(desc) & 0x10))
        mdr_voice_set_headroom(s->voice, 600);
    s->max_packets = MEM32(desc + 4) ? MEM32(desc + 4) : 1;
    if (s->max_packets > STREAM_PACKETS)
        s->max_packets = STREAM_PACKETS;
    s->callback = MEM32(desc + 12);
    s->context = MEM32(desc + 16);
    s->block_align = mdr_voice_block_align(s->voice);
    MEM32(obj + STR_VTBL) = STREAM_VTABLE;
    MEM32(obj + STR_TAG) = TAG_STREAM;
    MEM32(obj + STR_VOICE) = (uint32_t)s->voice;
    MEM32(obj + STR_REFS) = 1;
    MEM32(obj + STR_INDEX) = (uint32_t)(s - streams);
    mdr_voice_set_packet_done(s->voice, packet_done, s);
    if (s->voice < MAX_3D) {
        /* A 3D stream is placed like a 3D buffer (src3d by voice id). */
        memset(&src3d[s->voice], 0, sizeof src3d[s->voice]);
        src3d[s->voice].used = vd.positional;
        apply_3d(s->voice);
    }
    mdr_voice_play(s->voice, false);    /* plays packets as they arrive */
    if (s->callback)
        note_once("stream packet callbacks");
    MEM32(pp) = obj;
    SDL_Log("dsound: stream 0x%08x: %s %u ch %u Hz, %u packets", obj,
            vd.format == MDR_FMT_XADPCM ? "adpcm" : vd.format == MDR_FMT_PCM8 ? "pcm8" : "pcm16",
            vd.channels, vd.sample_rate, s->max_packets);
    RETURN(8, DS_OK);
}

/* CDirectSoundStream::AddRef(this) */
void sub_00283F52(void)
{
    uint32_t o = ARG(0);
    RETURN(4, stream_of(o) ? (MEM32(o + STR_REFS) += 1) : 0);
}

/* CDirectSoundStream::Release(this) */
void sub_00283F62(void)
{
    uint32_t o = ARG(0), refs = 0;
    stream *s = stream_of(o);

    if (s && MEM32(o + STR_REFS)) {
        refs = (MEM32(o + STR_REFS) -= 1);
        if (!refs) {
            mdr_voice_flush(s->voice);
            if (s->voice < MAX_3D)
                src3d[s->voice].used = false;
            mdr_voice_destroy(s->voice);
            MEM32(o + STR_TAG) = 0;
            s->obj = 0;
            xbox_HeapFree(o);
        }
    }
    RETURN(4, refs);
}

/* CDirectSoundStream::GetInfo(this, pInfo): XMEDIAINFO { dwFlags,
 * dwInputSize, dwOutputSize, dwMaxLookahead }. */
void sub_002835ED(void)
{
    stream *s = stream_of(ARG(0));
    uint32_t info = ARG(1);

    if (!s || !info)
        RETURN(8, DSERR_INVALIDCALL);
    MEM32(info + 0) = 0x00000005u;      /* XMO_STREAMF_FIXED_SAMPLE_SIZE | INPUT_ASYNC */
    MEM32(info + 4) = s->block_align;
    MEM32(info + 8) = 0;
    MEM32(info + 12) = 0;
    RETURN(8, DS_OK);
}

/* CDirectSoundStream::GetStatus(this, pdwStatus) */
void sub_00283692(void)
{
    stream *s = stream_of(ARG(0));

    if (!s)
        RETURN(8, DSERR_INVALIDCALL);
    if (ARG(1))
        MEM32(ARG(1)) = (uint32_t)mdr_voice_queued(s->voice) < s->max_packets
                      ? XMO_STATUSF_ACCEPT_INPUT_DATA : 0;
    RETURN(8, DS_OK);
}

/* CDirectSoundStream::Process(this, pInputPacket, pOutputPacket).
 * XMEDIAPACKET: pvBuffer, dwMaxSize, pdwCompletedSize, pdwStatus,
 * hCompletionEvent (pContext with a callback), prtTimestamp. */
void sub_002836C7(void)
{
    stream *s = stream_of(ARG(0));
    uint32_t in = ARG(1), slot;
    stream_packet *p;

    if (!s || !in)
        RETURN(12, DSERR_INVALIDCALL);
    if ((uint32_t)mdr_voice_queued(s->voice) >= s->max_packets)
        RETURN(12, DSERR_INVALIDCALL);
    if (!mdr_voice_queued(s->voice))
        commit_voice(s->voice);
    slot = s->next++ % STREAM_PACKETS;
    p = &s->packets[slot];
    p->bytes = MEM32(in + 4);
    p->completed_size = MEM32(in + 8);
    p->status = MEM32(in + 12);
    p->event = MEM32(in + 16);
    if (p->event && !s->callback)
        note_once("stream packet completion events");
    if (p->completed_size)
        MEM32(p->completed_size) = 0;
    if (p->status)
        MEM32(p->status) = XMEDIAPACKET_STATUS_PENDING;
    if (!mdr_voice_queue(s->voice, MEM32(in), p->bytes, slot)) {
        if (p->status)
            MEM32(p->status) = XMEDIAPACKET_STATUS_FLUSHED;
        RETURN(12, DSERR_INVALIDCALL);
    }
    TRACE("stream 0x%08x Process 0x%08x, %u bytes", ARG(0), MEM32(in), p->bytes);
    RETURN(12, DS_OK);
}

/* CDirectSoundStream::Discontinuity(this): the end of the data for now;
 * what is queued still plays. */
void sub_00283638(void)
{
    RETURN(4, stream_of(ARG(0)) ? DS_OK : DSERR_INVALIDCALL);
}

/* CDirectSoundStream::Flush(this) */
void sub_00283665(void)
{
    stream *s = stream_of(ARG(0));
    if (s)
        mdr_voice_flush(s->voice);
    RETURN(4, s ? DS_OK : DSERR_INVALIDCALL);
}

static int stream_voice(uint32_t obj)
{
    stream *s = stream_of(obj);
    return s ? s->voice : 0;
}

/* IDirectSoundStream_* setters, same arguments as the buffer ones. */
/* CDirectSoundStream_SetVolume(pStream, lVolume): `ret 8` */
void sub_002839DF(void)
{
    int id = stream_voice(ARG(0));
    if (id)
        mdr_voice_set_volume(id, (int32_t)ARG(1));
    TRACE("stream SetVolume 0x%08x %d", ARG(0), (int32_t)ARG(1));
    RETURN(8, DS_OK);
}

/* IDirectSoundStream_SetPosition(pStream, x, y, z, apply): `ret 0x14`.
 * Mad Dash's ambient sounds (the menus' water among them) and many of its
 * effects are mono 3D streams: unplaced, they all played at full level. */
void sub_002839F3(void)
{
    int id = stream_voice(ARG(0));
    if (id > 0 && id < MAX_3D && src3d[id].used) {
        TRACE("3D stream 0x%08x SetPosition %g %g %g apply %u", ARG(0), fval(ARG(1)), fval(ARG(2)), fval(ARG(3)),
              ARG(4));
        set_position(id);
    }
    RETURN(20, DS_OK);
}
/* IDirectSoundStream_SetI3DL2Source(pStream, pds3db, dwApply): a jump to
 * CDirectSoundStream_SetI3DL2Source (0x00283813, `ret 0xc`). */
void sub_00283A1C(void)
{
    trace_i3dl2_source("stream SetI3DL2Source", ARG(0), ARG(1));
    if (ARG(1) && stream_of(ARG(0)) && stream_of(ARG(0))->voice < MAX_3D &&
        src3d[stream_of(ARG(0))->voice].used)
        set_i3dl2_source(stream_of(ARG(0))->voice);
    RETURN(12, DS_OK);
}

/* ── Warm reboot (src/guest/guest.c) ──────────────────────────────────────
 * The title boots again in place: its voices stop (without reporting to
 * memory about to be reset) and every object of the old boot is forgotten. */
void mdr_dsound_reboot(void)
{
    mdr_mixer_drop_voices();
    the_dsound = 0;
    fx_desc = 0;
    conv_buf = 0;
    held_env = 0;
    env_held = false;
    memset(src3d, 0, sizeof src3d);
    memset(streams, 0, sizeof streams);
    listener.pos[0] = listener.pos[1] = listener.pos[2] = 0.0f;
    listener.front[0] = 0.0f; listener.front[1] = 0.0f; listener.front[2] = 1.0f;
    listener.top[0] = 0.0f; listener.top[1] = 1.0f; listener.top[2] = 0.0f;
    listener.rolloff = 1.0f;
    listener.distance_factor = 1.0f;
}
