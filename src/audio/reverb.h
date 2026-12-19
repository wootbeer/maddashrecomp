#ifndef MDR_REVERB_H
#define MDR_REVERB_H

#include <stdbool.h>
#include <stdint.h>

/*
 * The Xbox's I3DL2 reverb: effect 0 of the DSP effects image the game
 * downloads (soundBins/dsstdfx.bin), on the I3DL2 send (mixbin 10), into the
 * four corner channels (mixbins 6-9).
 *
 * Its structure is written here from the effect's DSP code; every number it
 * runs on comes from the player's own files at run time: the effect's state
 * words from the image (mdr_reverb_image), and the words DirectSound writes
 * into that state when the game sets a listener, computed by the game's own
 * recompiled conversion (src/hle/dsound_hle.c). See docs/maddash-facts.md.
 */

/* The I3DL2 listener, in its own units: levels in hundredths of a dB, times
 * in seconds, diffusion and density in percent. */
typedef struct mdr_i3dl2 {
    int   room, room_hf;            /* -10000..0 */
    float room_rolloff;
    float decay_time;               /* 0.1..20 s */
    float decay_hf_ratio;           /* 0.1..2 */
    int   reflections;              /* -10000..1000 */
    float reflections_delay;        /* 0..0.3 s */
    int   reverb;                   /* -10000..2000 */
    float reverb_delay;             /* 0..0.1 s */
    float diffusion, density;       /* 0..100 */
    float hf_reference;             /* 20..20000 Hz */
} mdr_i3dl2;

/* The effect's state words, as long as the image says (MDR_REVERB_STATE_WORDS),
 * and the part DirectSound rewrites for a listener. */
#define MDR_REVERB_STATE_WORDS 554
#define MDR_REVERB_CONV_FIRST  0x46
#define MDR_REVERB_CONV_WORDS  66

/* Whether `state` (words of the image's effect 0) is the reverb this code
 * was written from. */
bool mdr_reverb_image_ok(const uint32_t *state, int words);

/* Load the effect, as the DSP's first frame does. Until then the reverb is
 * silent. Not thread-safe on its own: the mixer calls these under its lock. */
void mdr_reverb_image(const uint32_t *state);

/* A new listener: `conv` holds state words MDR_REVERB_CONV_FIRST on, as
 * DirectSound's conversion left them (24 bits used; NULL: no change). The
 * conversion has already added the room level to the reflections' and the
 * reverb's levels. */
void mdr_reverb_set(const mdr_i3dl2 *p, const uint32_t *conv);

/* Run `frames` frames (48 kHz) of the send through the reverb and add the
 * four channels (front left, front right, back left, back right) to out4. */
void mdr_reverb_process(const float *send, float *out4, int frames);

#endif
