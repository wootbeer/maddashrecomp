#ifndef MDR_MIXER_H
#define MDR_MIXER_H

/*
 * Software voice mixer: what the Xbox APU did for DirectSound, on SDL3 audio.
 *
 * Voices read their sample data straight out of guest memory (the game owns
 * the buffers and may rewrite them while they play, as streamed music does).
 * Everything is mixed in float at 48 kHz into the Xbox's speaker mixbins and
 * then folded to the output layout, so channel routing follows what the game
 * asked for rather than what a stereo buffer "usually" means.
 */

#include "audio/reverb.h"

#include <stdbool.h>
#include <stdint.h>

#define MDR_MIX_RATE 48000

/* Xbox DSMIXBIN_* speaker bins. Higher bins are effect sends. */
enum {
    MDR_BIN_FRONT_LEFT = 0,
    MDR_BIN_FRONT_RIGHT = 1,
    MDR_BIN_FRONT_CENTER = 2,
    MDR_BIN_LOW_FREQUENCY = 3,
    MDR_BIN_BACK_LEFT = 4,
    MDR_BIN_BACK_RIGHT = 5,
    MDR_BIN_SPEAKERS = 6,
    /* The 3D bins (DSMIXBIN_3D_*), where DirectSound puts a 3D voice by
     * default and the reverb writes; the DSP's effects chain takes them to
     * the speakers (mixer.c, chain()). */
    MDR_BIN_3D_FRONT_LEFT = 6,
    MDR_BIN_3D_FRONT_RIGHT = 7,
    MDR_BIN_3D_BACK_LEFT = 8,
    MDR_BIN_3D_BACK_RIGHT = 9,
    MDR_BIN_I3DL2 = 10,         /* the I3DL2 reverb send */
};

typedef enum mdr_format {
    MDR_FMT_PCM8,
    MDR_FMT_PCM16,
    MDR_FMT_XADPCM,     /* WAVE_FORMAT_XBOX_ADPCM (0x0069) */
} mdr_format;

#define MDR_MAX_VOICE_BINS 8

typedef struct mdr_voice_bin {
    uint32_t bin;
    int32_t  volume;    /* hundredths of a dB, <= 0 */
} mdr_voice_bin;

typedef struct mdr_voice_desc {
    mdr_format format;
    int        channels;            /* 1 or 2 */
    uint32_t   sample_rate;
    uint32_t   samples_per_block;   /* ADPCM only */
    uint32_t   data;                /* guest address, 0 until known */
    uint32_t   bytes;
    int        bin_count;
    mdr_voice_bin bins[MDR_MAX_VOICE_BINS];
    bool       positional;          /* DSBCAPS_CTRL3D */
} mdr_voice_desc;

bool mdr_mixer_init(void);
void mdr_mixer_shutdown(void);
/* Hold every voice (silence, no cursor moves) while the options overlay is open. */
void mdr_mixer_set_paused(bool on);
/* The output setting changed (Stereo, Headphones, 5.1, 7.1): reopens the
 * device with two, six or eight channels as needed. */
void mdr_mixer_apply_output(void);
/* Once a frame, on the window's thread: opens the sound output once there
 * is a device, if there was none. */
void mdr_mixer_poll(void);
/* Hold the mixer between two blocks while several settings change, so they
 * are heard together (CommitDeferredSettings); then let it go on. */
void mdr_mixer_hold(bool on);

int  mdr_voice_create(const mdr_voice_desc *desc);  /* returns id > 0, or 0 */
void mdr_voice_destroy(int id);
void mdr_mixer_drop_voices(void);   /* every voice, none reporting (a warm reboot) */

/* All byte offsets and sizes are in the buffer's own format, as the game
 * sees them. */
void mdr_voice_set_data(int id, uint32_t guest_addr, uint32_t bytes);
void mdr_voice_play(int id, bool looping);
void mdr_voice_stop(int id);
/* Pause keeps the position; resume restarts only a voice paused this way
 * (a stopped or finished one stays stopped). */
void mdr_voice_pause(int id, bool pause);
bool mdr_voice_playing(int id, bool *looping);
void mdr_voice_set_position(int id, uint32_t byte_offset);
uint32_t mdr_voice_position(int id);
void mdr_voice_set_loop_region(int id, uint32_t start, uint32_t length);
void mdr_voice_set_volume(int id, int32_t hundredths_db);
void mdr_voice_set_headroom(int id, uint32_t hundredths_db);
void mdr_voice_set_frequency(int id, uint32_t hz);   /* 0 = the format's rate */
/* SetMixBins (3936: a mask): the voice's bins, each at the volume given. */
void mdr_voice_set_bins(int id, const mdr_voice_bin *bins, int count);
/* SetMixBinVolumes: new volumes for the bins the voice already feeds;
 * bins it does not feed are ignored, as DirectSound does. */
void mdr_voice_set_bin_volumes(int id, const mdr_voice_bin *bins, int count);
/* Extra gains from 3D positioning (DSBCAPS_CTRL3D voices), left and right;
 * 1, 1 means none. Applied on top of the mixbin volumes. */
void mdr_voice_set_3d(int id, float left, float right);
/* A 3D voice's distance gain alone (1 = none): DirectSound attenuates the
 * reverb send by distance too, not only the direct path. */
void mdr_voice_set_3d_distance(int id, float gain);
/* Headphones: a mono 3D voice heard through a model head instead -- the
 * distance gain, then where it is: lateral -1 (left) .. 1 (right), front
 * -1 (behind) .. 1 (ahead), both as cosines from the listener's axes. */
void mdr_voice_set_3d_ears(int id, float gain, float lateral, float front);
/* The Xbox's HRTF on a mono 3D voice: the distance gain, each ear's
 * 31-tap FIR at 48 kHz (index 0 the newest sample; 0 left, 1 right) and
 * each ear's delay in samples; front and back, the gains of the front and
 * back speaker pairs on 5.1 (each ear feeds its side of both; 1 and 0 on
 * stereo), and side, the side pair's on 7.1. Stereo voices are panned to the middle. */
#define MDR_HRTF_TAPS 31
#define MDR_EAR_DELAY_MAX 62       /* the delay line is 64 long and read at two places */
void mdr_voice_set_3d_hrtf(int id, float gain, float h[2][MDR_HRTF_TAPS], const float delay[2], float front,
                           float back, float side);
/* 5.1: a 3D voice panned between the two nearest of the four corner
 * speakers (front +-30, back +-110 degrees), as the Xbox's 3D mixing did
 * on surround; same arguments as the ears. */
void mdr_voice_set_3d_surround(int id, float gain, float lateral, float front);

/* I3DL2 source levels, hundredths of a dB (SetI3DL2Source): the direct
 * path's and the reverb send's. A 3D voice sends to the reverb at `room`
 * unless its mixbins say otherwise, as on the Xbox. */
void mdr_voice_set_i3dl2(int id, int32_t direct, int32_t room);
/* The reverb's state words from the game's DSP image (DownloadEffectsImage),
 * checked with mdr_reverb_image_ok. */
void mdr_mixer_reverb_image(const uint32_t *state);
/* The listener's environment (SetI3DL2Listener) and the reverb's words
 * DirectSound's conversion gave for it (NULL: no change). */
void mdr_mixer_set_i3dl2(const mdr_i3dl2 *env, const uint32_t *conv);

uint32_t mdr_voice_block_align(int id);

/* ── Packet queues (DirectSound streams) ─────────────────────────────────
 * A voice can instead play a queue of packets back to back, as an
 * IDirectSoundStream does: each is a span of guest memory in the voice's
 * format. When one has been played (or flushed), done() is called with its
 * tag, on the mixer thread with the mixer locked: it must not call back
 * into the mixer. A voice with an empty queue plays silence and picks up
 * the next packet as soon as it is queued. */
typedef void (*mdr_packet_done_fn)(void *user, uint32_t tag, bool flushed);

void mdr_voice_set_packet_done(int id, mdr_packet_done_fn done, void *user);
bool mdr_voice_queue(int id, uint32_t guest_addr, uint32_t bytes, uint32_t tag);
int  mdr_voice_queued(int id);          /* packets queued, the playing one included */
void mdr_voice_flush(int id);           /* drop every queued packet, reporting each */

#endif
