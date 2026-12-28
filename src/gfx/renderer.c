/* SDL3 GPU renderer for the Direct3D replacement. See renderer.h. */

#include "gfx/renderer.h"

#include "audio/mixer.h"
#include "config.h"
#include "app_icon.h"
#include "input_map.h"
#include "gfx/overlay.h"

#include "gfx/shaders_spv.h"
#include "gfx/vsh_spec.h"
#include "gfx/xtex.h"
#ifdef MDR_HAVE_LSFG
#include "gfx/lsfg_present.h"
#endif
#include "guest/program.h"
#include "guest/vsh.h"      /* mdr_parallel */

#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#include "android/android_gpu.h"
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#if defined(_MSC_VER)
#define MDR_TLS __declspec(thread)
#else
#define MDR_TLS _Thread_local
#endif

#define WINDOW_TITLE   "Mad Dash Recomp"
#define MAX_PIPELINES  4096
#define MAX_SAMPLERS   64
#define MAX_TEXTURES   4096

extern ptrdiff_t g_xbox_mem_offset;
extern void mdr_dump_threads(void);   /* src/guest/crash_report.c: F11 */
extern void mdr_input_script_keys(void);   /* src/hle/input_hle.c: MDR_INPUT_SCRIPT's menu keys */
extern void mdr_dump_guest_waits(void);  /* src/hle/wait_trace.c */

static SDL_GPUDevice *dev;
static SDL_Window *window;
static SDL_ThreadID window_thread;
static bool have_swapchain;
/* Lossless Scaling frame generation (lsfg_present.cpp): each game frame's
 * window pass is drawn into ls_tex, and the frames generated between it
 * and the last are shown before it. */
static bool lsfg_on;
static SDL_GPUTexture *ls_tex;
static Uint32 ls_w, ls_h;
static bool ls_draw;            /* present_to_window: into ls_tex, not the window */
static bool ls_drawn;           /* ... and it drew a picture there */
static SDL_GPUTexture *frame_color, *frame_depth, *white;
/* The other picture (no MSAA only): each picture is drawn into the one not
 * shown last, and one with draws left out while their pipelines are made
 * keeps the last complete one on screen (draw_frame_main). */
static SDL_GPUTexture *frame_alt;
static void make_frame_alt(void);
static SDL_GPUTextureFormat depth_format;
static int frame_w, frame_h;
static uint64_t frames;
static SDL_GPUShader *vs, *fs, *fs_ps, *vsh_vs, *fvf_vs, *vout_vs;

/* Overlay settings in force: every render target is rscale times the game's
 * size (viewports and copies scaled to match), drawn with nsamples samples
 * into a multisampled buffer (ms) that resolves into the texture the game
 * samples. A target whose resolved texture was written directly (a copy, a
 * new target) is stale: its multisampled buffer is seeded from it before the
 * next draw. */
static float rscale = 1.0f;         /* 1, 1.5, 2 .. 8 */
static int nsamples = 1;

/* A length in the game's pixels, in ours. */
static int sc(int v)
{
    return (int)lroundf((float)v * rscale);
}

/* Shadows (shadows=low in the settings): Low keeps shadow maps
 * (depth-only targets) at the game's size, lighter on the GPU at high
 * scales; High scales them with everything else, up to 4x. Read by
 * choose_quality. */
static bool shadow_native;

/* A shadow map's scale: the render scale, at most 4 (Mad Dash's 2048x1024
 * map at 6x was 12288x6144, ~300 MB: Jedi Starfighter Recomp's AMD driver
 * timed out on its own of that size); 1 with Shadows Low. The draws into
 * it take the target's own scale (vsx, vsy), so any scale lines up. */
static float shadow_scale(void)
{
    return shadow_native ? 1.0f : SDL_min(rscale, 4.0f);
}

/* A target's size in our pixels. */
static uint32_t target_px(uint32_t v, bool depth_only)
{
    return depth_only ? (uint32_t)lroundf((float)v * shadow_scale()) : (uint32_t)sc((int)v);
}
static SDL_GPUSampleCount sample_count = SDL_GPU_SAMPLECOUNT_1;
static SDL_GPUTexture *frame_ms;
static bool frame_stale;
/* Multisampling on a tiled GPU (phones): a pass resolves its samples and
 * keeps nothing else; the next one draws the resolved picture back in
 * (begin_pass's seed). Storing and loading every sample at each pass
 * moved four or eight times the picture through memory, what a tiler is
 * slowest at; the seed reads it once. Edges drawn in an earlier pass go on
 * as resolved there. Off: on the RP6 (Adreno 740, 2x, 4x MSAA) it made no
 * difference to the frame rate, and storing the samples is exact.
 * MDR_MSAA_RESOLVE_ONLY=1 (Android: debug.maddashrecomp.msaa_resolve_only). */
static bool msaa_resolve_only;
static void prof_start(void);         /* the GPU profile, if asked for */
static bool SDLCALL background_watch(void *unused, SDL_Event *ev);
static volatile bool paused;        /* the overlay menu, or the app in the background, holds the game */
/* The overlay's holds, for the vblank clock (d3d_hle.c) to stop with the
 * game: when the current one began (ms, | 1 so never 0; 0: none), and the
 * ones before, in all. */
/* Time the menu held the game, taken off the game's vblank clock. Read and
 * written under pause_lock, so a reader never sees a start that is after
 * its own "now" (once a -1 ms that wrapped to 49 days and sent the clock to
 * before vblank 0, which hung the game's Swap for good) nor a pause counted
 * twice, in the total and still as running. */
static SDL_SpinLock pause_lock;
static Uint64 pause_start_ns, paused_total_ns;
static SDL_AtomicInt pause_on;

/* Window pass: the frame (aspect, softening) and the overlay over it; and the
 * seed pass that copies a resolved target back into its multisampled one. */
static SDL_GPUGraphicsPipeline *screen_pipeline, *overlay_pipeline, *seed_pipeline;
/* the window pass with a lighter-of-the-two blend: a movie's caption over its picture */
static SDL_GPUGraphicsPipeline *caption_pipeline;
static SDL_GPUSampler *linear;
static SDL_GPUTexture *overlay_tex;

/* Present pass: frame -> gamma ramp -> output, then output -> window. */
static SDL_GPUTexture *output, *gamma_lut;
static SDL_GPUGraphicsPipeline *present_pipeline;
static SDL_GPUSampler *nearest;
static uint8_t gamma_rgba[256 * 4];
static bool gamma_dirty = true;

static const char *shot_dir;
static int shot_every = 1;
static uint64_t shot_from;     /* MDR_SCREENSHOT_FROM: the first frame saved */

/* F11 dumps every thread's stack (hangs). F12 (or MDR_CAPTURE=frame): log every command of the next frame
 * ("capture:" lines) and save it as capture_<frame>.bmp in the working
 * directory. */
static uint64_t capture_frame = UINT64_MAX;
/* MDR_CAPTURE_SEQ=n: MDR_CAPTURE_INTERP's pictures for n frames from the
 * capture frame on (none of them dropped), to see motion. */
static uint64_t capture_seq = 1;
static bool programs_switched;      /* match_frames: many draws on other programs (boost or brake end) */
static bool viewport_changed;       /* match_frames: the scene's render size changed (boost or brake end) */

/* ── Frame recording ──────────────────────────────────────────────────── */

enum { CMD_DRAW, CMD_CLEAR, CMD_TARGET, CMD_COPY };

typedef struct command {
    uint8_t  kind;
    /* target (surf), copy (surf to surf2, rect: x, y, w, h, dx, dy) */
    mdr_surface surf, surf2;
    int      rect[6];
    /* clear */
    uint32_t clear_flags, clear_color, clear_stencil;
    float    clear_z;
    /* draw */
    mdr_draw draw;
    uint32_t first_index, index_count;
    /* a vertex-program draw on the GPU (mdr_gfx_draw_vsh); has_cpu: the CPU
     * interpreter's vertices are recorded too, at first_index */
    bool     vsh, has_cpu;
    int32_t  fvf;               /* or a fixed-function one: its uniforms in fvf_us, else -1 */
    uint32_t vsh_first_index, vsh_index_count;
    struct vsh_uniforms {
        int32_t info[4];                /* program base, count, constant base, - */
        int32_t inputs[16][4];          /* byte base in the stream blob, stride, offset, type */
        float   scale[4], offset[4];
        /* frame interpolation (match_frames): see shaders/vsh.vert */
        int32_t interp[4];
        int32_t prev_in[16];
        float   blend_t[4];
        /* paired with a draw on another program (count 0: the same): its
         * program base and count. Then each runs as drawn -- the earlier
         * program on the earlier frame's constants, this one on this
         * frame's -- and what they output is blended (shaders/vsh.vert). */
        int32_t prev_prog[4];
        /* the paired draw's viewport transform (its scale, offset): the
         * game renders a boost's and a brake's end at another size (426x320
         * after 512x360 at 0,12), and the earlier frame's positions are in
         * its own pixels */
        float   prev_scale[4], prev_offset[4];
    } vu;
    /* What the draw drew from, to find it again in the next frame: the
     * host address of its (first) vertex data and its vertex count. */
    uintptr_t id_src;
    uint32_t id_nv;
    /* CPU-made vertices: where the draw's start in verts, and the paired
     * draw's in the previous frame (-1: none); unpaired: for the tint. */
    uint32_t vbase;
    int32_t prev_vbase;
    bool unpaired;
    /* A vertex-program draw left unpaired whose constants blend with a
     * draw of its program in the frame before (pair_constants). */
    bool consts_only;
    /* Fixed-function: how its matrices (wvp, then world) moved since its
     * partner in the frame before (has_mvel), to guess where it is next
     * (draw_distance). */
    bool has_mvel;
    float mvel[32];
    uint32_t pair_prev;     /* the paired draw in the frame before (match_frames) */
    uint8_t  consts_read[24]; /* vertex programs: a bit per c register read (mdr_gpu_vsh) */
    uint32_t in_bytes[16];    /* vertex programs: the size of the stream each v register reads */
    /* Its fragment setup's key and shader once known (fs_key_of): a frame
     * interpolated is drawn twice or more, the setup never changes. */
    uint64_t fkey;
    SDL_GPUShader *sfs;
    /* Its corners on screen (draw_corners) once worked out, for pairing:
     * 0 not yet, 1 known, 2 none. */
    uint8_t  corners_state;
    float    corners[8];
    /* Vertex programs: where the vertex pre-pass put its vertices' outputs
     * in the frame's gvout (-1: not made there), and how many (vout_prepass) */
    int32_t  vout_base;
    int32_t  vout_alt;        /* consts_only: its outputs on the frame before's constants (vout_prepass) */
    uint32_t vout_n;
    float    anchor[8];       /* vertex programs: oPos of the first and last vertex (mdr_gpu_vsh) */
    bool     anchored;
    bool strayed;           /* its vertices strayed over a fifth of its size from its partner's */
    bool no_partner;        /* match_frames: its group had none left for it (not a test's refusal) */
} command;

/* ── Threads ──────────────────────────────────────────────────────────────
 * The game runs on a thread of its own; this file's GPU work all happens on
 * the main thread, which owns the window. The game thread records a frame
 * into a frame_data and, at Swap, resolves its textures (while guest memory
 * still holds that frame's) and hands it over; the main thread uploads,
 * replays and presents it. Five frame_datas go round: the one being
 * recorded, the latest handed over, the two the main thread holds (the
 * newest it took, and the one before for frame interpolation), and a spare.
 * The game never waits for drawing: a frame handed over while the one
 * before was not taken yet replaces it. F is the one this thread works on. */

typedef struct gtex gtex;
typedef struct pending_upload pending_upload;

/* A draw's texture stage as resolved on the game thread: a texture, or a
 * render target (target_w not 0) that the main thread looks up by its
 * memory and size, where it lives. */
typedef struct tex_slot {
    SDL_GPUTexture *tex;
    uint32_t target_data, target_w, target_h;
} tex_slot;

typedef struct frame_data {
    uint64_t frame;
    command *cmds;
    uint32_t ncmds, cap_cmds;
    mdr_vertex *verts;
    uint32_t nverts, cap_verts;
    uint32_t *indices;
    uint32_t nindices, cap_indices;
    /* Vertex-program and fixed-function draws on the GPU: their stream
     * bytes, constant sets and uniforms. */
    uint8_t *blob;
    uint32_t nblob, cap_blob;
    float (*vconsts)[4];
    uint32_t nvconsts, cap_vconsts;
    int32_t last_consts;
    mdr_fvf_uniforms *fvf_us;
    uint32_t nfvf_us, cap_fvf_us;
    /* Resolved at Swap: four slots a command, texels to upload. */
    tex_slot *tex;
    uint32_t cap_tex;
    uint8_t *staging;
    uint32_t staging_len, staging_cap;
    pending_upload *ups;
    int nups;
    /* Every vertex program so far, when one was added since the last
     * frame handed over; the gamma ramp, when it changed. */
    uint32_t *progs;
    uint32_t nprogs, cap_progs;
    bool progs_new, gamma_new;
    uint8_t gamma[256 * 4];
    Uint64 stamp;           /* when it was handed over */
    bool movie;             /* mdr_gfx_mark_movie: the movie's picture, x0 y0 x1 y1 */
    float movie_rect[4];
    /* Main thread: the frame's own GPU copies, uploaded once (on_gpu) and
     * used for every frame shown from it. */
    SDL_GPUBuffer *gvb, *gib, *gblob, *gconst;
    Uint32 gvb_size, gib_size, gblob_size, gconst_size;
    SDL_GPUBuffer *gvout;       /* the vertex pre-pass's outputs (vout_prepass) */
    Uint32 gvout_size;
    SDL_GPUBuffer *gjob, *ggroup;   /* the pre-pass's draws and its workgroups' draws (vout_prepass) */
    Uint32 gjob_size, ggroup_size;
    bool vout_done;             /* the pre-pass ran for it (once, however often it is shown) */
    bool race;                  /* a race on screen (mdr_gfx_set_race): blended only then */
    bool on_gpu;
} frame_data;

static frame_data pool[10];  /* recording, handed over, taken, being paired, two waiting (MDR_PACE), the two drawn, spare */
/* F: the frame being recorded (rec_F) -- one for all the game's threads,
 * which take turns under the guest CPU lock: kept per thread, a second
 * game thread that draws went on with a slot of its own from long before,
 * one the main thread had drawn since, and that frame's texture uploads
 * were skipped as already done (the black dragon, the rainbow sky) -- or,
 * while the main thread draws (draw_frame, capture_interp), the frame it
 * draws (draw_F). */
static frame_data *rec_F, *draw_F;
static MDR_TLS bool tls_drawing;
#define F (*(tls_drawing ? &draw_F : &rec_F))

static SDL_Mutex *q_lock;
static SDL_Condition *q_cond;
static frame_data *ready;           /* handed over, not drawn yet */
static uint32_t frames_dropped;     /* replaced before they were drawn */
static uint32_t drops_total;        /* the same, never reset (main loop's check) */
static uint32_t frames_drawn;       /* by the main thread */

void mdr_gfx_take_frame_counts(uint32_t *drawn, uint32_t *dropped)
{
    SDL_LockMutex(q_lock);
    *drawn = frames_drawn;
    *dropped = frames_dropped;
    frames_drawn = frames_dropped = 0;
    SDL_UnlockMutex(q_lock);
}
static frame_data *held_cur;        /* the main thread's newest */
static frame_data *held_prev;       /* and the one before it */
static frame_data *held_next;       /* the newest, being paired with held_cur (pair_main) */
static frame_data *held_q[2];       /* MDR_PACE: paired, waiting for their turn, oldest first */
/* The frame the main thread took from ready, until it is held as one of
 * the above. Not held for that moment (it waits for the pairing thread
 * in between, long in busy scenes), the game thread took it for its next
 * frame and recorded over it while it was paired and drawn: crashes
 * reading its constants in the pairing, and the first level's flicker
 * near its huts. */
static frame_data *held_taken;
static int held_nq;
static bool game_done;              /* the game thread has ended */
static int init_w, init_h, init_state;  /* mdr_gfx_init asked of the main thread:
                                         * 1 asked, 2 done, 3 failed */
static SDL_ThreadID main_thread;

static bool on_main_thread(void)
{
    return !main_thread || SDL_GetCurrentThreadID() == main_thread;
}

static bool init_here(int width, int height);

/* Every program compiled so far (game thread). */
static uint32_t *progs;
static uint32_t nprogs, cap_progs;
static bool progs_dirty;
static bool cpu_vsh;        /* captures only: GPU-vertex draws drawn from the CPU's vertices */

static void *grow(void *p, uint32_t *cap, uint32_t need, size_t elem)
{
    if (need <= *cap)
        return p;
    while (*cap < need)
        *cap = *cap ? *cap * 2 : 1024;
    return SDL_realloc(p, (size_t)*cap * elem);
}

/* What the GPU can do. SDL's Vulkan device asks for depth clamping and
 * anisotropic filtering and turns down a GPU without them (some Mali
 * drivers lack depth clamping): such a GPU gets a device without them
 * (create_device), its pipelines clip depth instead of clamping it, and
 * its samplers do without anisotropy. */
static bool gpu_depth_clamp = true, gpu_anisotropy = true;
/* A pipeline with vsh.vert or fvf.vert failed to build: vertices of that
 * kind go to the CPU from then on (mdr_gfx_vertex_shader_failed). */
static bool gpu_vsh_failed, gpu_fvf_failed;

/* Pipelines are made under it for reading (any number at once), and the
 * driver's pipeline cache is read out for saving under it for writing:
 * Intel's Windows driver (HD 620) crashed in vkGetPipelineCacheData while
 * another thread made a pipeline into the same cache (issue 28). Made in
 * vkcache_load, before any pipeline; NULL (no locking) without a cache. */
static SDL_RWLock *vkcache_lock;

static SDL_GPUGraphicsPipeline *create_pipeline(SDL_GPUGraphicsPipelineCreateInfo *pi)
{
    SDL_GPUGraphicsPipeline *p;

    if (!gpu_depth_clamp)
        pi->rasterizer_state.enable_depth_clip = true;
    SDL_LockRWLockForReading(vkcache_lock);
    p = SDL_CreateGPUGraphicsPipeline(dev, pi);
    SDL_UnlockRWLock(vkcache_lock);
    return p;
}

/* The device: first with what SDL asks for except clip distances and
 * indirect draws' first instance, which nothing here uses (and some
 * phones lack); then, if no GPU takes that, without depth clamping and
 * anisotropy too. */
static SDL_GPUDevice *create_device(void)
{
    /* MDR_GPU_BASIC=1: straight to the second, to see on any GPU what a
     * phone without those features gets. */
    const char *basic = SDL_getenv("MDR_GPU_BASIC");

    for (int attempt = basic && *basic == '1'; attempt < 2; attempt++) {
        SDL_PropertiesID pr = SDL_CreateProperties();
        SDL_GPUDevice *d;

        SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
        SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false);
        SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
        SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
        if (attempt) {
            SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
            SDL_SetBooleanProperty(pr, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, false);
        }
        d = SDL_CreateGPUDeviceWithProperties(pr);
        SDL_DestroyProperties(pr);
        if (d) {
            if (attempt) {
                gpu_depth_clamp = gpu_anisotropy = false;
                SDL_Log("gfx: this GPU lacks depth clamping or anisotropic filtering: the device is made without both");
            }
            return d;
        }
        SDL_Log("gfx: no GPU device%s (%s)", attempt ? " without depth clamping and anisotropy either" : "",
                SDL_GetError());
    }
    return NULL;
}

/* Pipelines that failed to build, not tried again at every draw (a driver
 * that cannot link a shader fails each time, and slowly). */
static mdr_pipeline_state *failed_ps;
static uint32_t nfailed, cap_failed;

static bool pipeline_failed(const mdr_pipeline_state *ps)
{
    for (uint32_t i = 0; i < nfailed; i++)
        if (!memcmp(&failed_ps[i], ps, sizeof *ps))
            return true;
    return false;
}

static void note_failed(const mdr_pipeline_state *ps, bool spec)
{
    if (pipeline_failed(ps))
        return;
    failed_ps = grow(failed_ps, &cap_failed, nfailed + 1, sizeof *failed_ps);
    failed_ps[nfailed++] = *ps;
    if (nfailed <= 16)
        SDL_Log("gfx: a pipeline failed to build (%s; %u so far): its draws are %s", 
                spec ? "a vertex program's own shader" : ps->gpu_vsh == 1 ? "vertex programs on the GPU"
                : ps->gpu_vsh == 2 ? "fixed-function vertices on the GPU" : "vertices from the CPU", nfailed,
                spec ? "left to the interpreter" : ps->gpu_vsh ? "drawn from the CPU from now on" : "skipped");
    if (!spec && ps->gpu_vsh == 1)
        gpu_vsh_failed = true;
    else if (!spec && ps->gpu_vsh == 2)
        gpu_fvf_failed = true;
}

bool mdr_gfx_vertex_shader_failed(bool fixed_function)
{
    return fixed_function ? gpu_fvf_failed : gpu_vsh_failed;
}

/* Forget a frame's commands and what they recorded. */
static void reset_frame(frame_data *f)
{
    f->nverts = f->nindices = f->ncmds = 0;
    f->nblob = f->nvconsts = f->nfvf_us = 0;
    f->last_consts = -1;
    f->staging_len = 0;
    f->nups = 0;
    f->progs_new = f->gamma_new = false;
    f->on_gpu = false;
    f->vout_done = false;
    f->movie = false;
}

/* The game thread records into pool[0] first. */
#define RECORDING() do { if (!F) { F = &pool[0]; reset_frame(F); } } while (0)

static command *new_command(void)
{
    F->cmds = grow(F->cmds, &F->cap_cmds, F->ncmds + 1, sizeof *F->cmds);
    memset(&F->cmds[F->ncmds], 0, sizeof *F->cmds);
    F->cmds[F->ncmds].fvf = -1;
    return &F->cmds[F->ncmds++];
}

/* Bytes the vertex shaders read, 4-aligned with 8 bytes of slack past the
 * end for their word reads. Returns where they start. */
/* A vertex stream the frame already has, byte for byte, is drawn from
 * that copy: on the RP6 the frame's data was 5-12 MB a game frame, copied
 * twice (into the staging buffer, then to the GPU), and scenery drawn
 * again from the same buffer brought the same bytes each time. Looked up
 * by where the game keeps it and its length; used only if the bytes are
 * the same (an entry left from another frame, or a buffer the game
 * changed, is not). Game thread. */
#define SHARE_SLOTS 2048
static struct { const uint8_t *data; uint32_t n, at; } share[SHARE_SLOTS];
static Uint64 blob_bytes, blob_shared;     /* for the log (upload_frame's line) */

static uint32_t add_blob(const uint8_t *data, uint32_t n);
static uint32_t add_stream(const uint8_t *data, uint32_t n)
{
    uint32_t h = (uint32_t)(((uintptr_t)data >> 4) * 2654435761u ^ n * 40503u) % SHARE_SLOTS, at;

    blob_bytes += n;
    if (n >= 64 && share[h].data == data && share[h].n == n && (uint64_t)share[h].at + n <= F->nblob
        && !memcmp(F->blob + share[h].at, data, n)) {
        blob_shared += n;
        return share[h].at;
    }
    at = add_blob(data, n);
    share[h].data = data;
    share[h].n = n;
    share[h].at = at;
    return at;
}

static uint32_t add_blob(const uint8_t *data, uint32_t n)
{
    uint32_t at;

    F->nblob = (F->nblob + 3) & ~3u;
    F->blob = grow(F->blob, &F->cap_blob, F->nblob + n + 8, 1);
    memcpy(F->blob + F->nblob, data, n);
    at = F->nblob;
    F->nblob += n;
    memset(F->blob + F->nblob, 0, 8);
    return at;
}

void mdr_gfx_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
    RECORDING();
    command *c = new_command();
    c->kind = CMD_CLEAR;
    c->clear_flags = flags;
    c->clear_color = color;
    c->clear_z = z;
    c->clear_stencil = stencil;
}

static uintptr_t draw_src;     /* mdr_gfx_set_draw_source, for the next draw */

void mdr_gfx_draw(const mdr_draw *d, const mdr_vertex *v, uint32_t nv,
                  const uint32_t *idx, uint32_t ni)
{
    command *c;

    RECORDING();

    if (!nv || !ni)
        return;
    F->verts = grow(F->verts, &F->cap_verts, F->nverts + nv, sizeof *F->verts);
    F->indices = grow(F->indices, &F->cap_indices, F->nindices + ni, sizeof *F->indices);
    memcpy(F->verts + F->nverts, v, nv * sizeof *v);
    for (uint32_t i = 0; i < ni; i++)
        F->indices[F->nindices + i] = F->nverts + idx[i];

    {
        /* MDR_GFX_DEBUG=n: describe the draws of frame n. */
        static long debug_frame = -2;
        static long debug_every;
        if (debug_frame == -2) {
            /* MDR_GFX_DEBUG=n, or n/every to repeat every 'every' frames */
            const char *v = getenv("MDR_GFX_DEBUG");
            debug_frame = v ? atol(v) : -1;
            debug_every = v && strchr(v, '/') ? atol(strchr(v, '/') + 1) : 0;
        }
        if ((long)frames == debug_frame ||
            (debug_every > 0 && debug_frame >= 0 && (long)frames > debug_frame &&
             ((long)frames - debug_frame) % debug_every == 0)) {
            mdr_xtex_info ti;
            mdr_xtex_describe(d->tex[0].format_word, d->tex[0].size_word, &ti);
            SDL_Log("gfx draw @%llu: %u F->verts %u idx topo %u blend %u %x/%x z %u tex0 %08x %s %ux%u "
                    "cop0 %d/%x/%x aop0 %d/%x/%x vp %.0f,%.0f %.0fx%.0f",
                    (unsigned long long)frames, nv, ni, d->ps.topology, d->ps.blend_enable, d->ps.src_blend, d->ps.dst_blend,
                    d->ps.z_enable, d->tex[0].data, mdr_xtex_format_name(ti.format), ti.width, ti.height,
                    d->ff.color_op[0][0], d->ff.color_op[0][1], d->ff.color_op[0][2],
                    d->ff.alpha_op[0][0], d->ff.alpha_op[0][1], d->ff.alpha_op[0][2],
                    d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3]);
            for (uint32_t i = 0; i < nv && i < 4; i++)
                SDL_Log("gfx   v%u pos %.3f %.3f %.3f %.3f diffuse %08x tc0 %.3f %.3f", i,
                        v[i].pos[0], v[i].pos[1], v[i].pos[2], v[i].pos[3], v[i].diffuse,
                        v[i].tc[0][0], v[i].tc[0][1]);
        }
    }
    c = new_command();
    c->draw = *d;
    c->first_index = F->nindices;
    c->index_count = ni;
    c->vbase = F->nverts;
    c->id_src = draw_src;
    c->id_nv = nv;
    draw_src = 0;
    F->nverts += nv;
    F->nindices += ni;
}

void mdr_gfx_set_draw_source(const void *src)
{
    draw_src = (uintptr_t)src;
}

void mdr_gfx_mark_movie(float x0, float y0, float x1, float y1)
{
    F->movie = x1 > x0 && y1 > y0;
    F->movie_rect[0] = x0;
    F->movie_rect[1] = y0;
    F->movie_rect[2] = x1;
    F->movie_rect[3] = y1;
}

static bool is_3d(const frame_data *f, const command *c);

/* A screen-space draw's rectangle in frame pixels, over all its vertices
 * (a line of subtitles is one draw of many letters): pretransformed
 * fixed-function vertices are pixels already, the CPU's are clip space.
 * False for 3D and vertex-program draws. */
static bool screen_rect(const frame_data *f, const command *c, float r[4])
{
    uint32_t n = c->id_nv ? c->id_nv : 0;
    if (c->vsh || is_3d(f, c) || !n)
        return false;
    r[0] = r[1] = 1e9f;
    r[2] = r[3] = -1e9f;
    for (uint32_t i = 0; i < n; i++) {
        float p[4];
        if (c->fvf < 0) {       /* CPU-made: clip space to pixels */
            if (c->vbase + i >= f->nverts)
                return false;
            memcpy(p, f->verts[c->vbase + i].pos, 16);
            if (p[3] == 0.0f)
                return false;
            p[0] = (p[0] / p[3] + 1.0f) * 0.5f * (float)frame_w;
            p[1] = (1.0f - p[1] / p[3]) * 0.5f * (float)frame_h;
        } else {
            uint32_t at = (uint32_t)f->fvf_us[c->fvf].layout0[0] + i * (uint32_t)f->fvf_us[c->fvf].layout0[1];
            if (at + 8 > f->nblob)
                return false;
            memcpy(p, f->blob + at, 8);
        }
        r[0] = SDL_min(r[0], p[0]);
        r[1] = SDL_min(r[1], p[1]);
        r[2] = SDL_max(r[2], p[0]);
        r[3] = SDL_max(r[3], p[1]);
    }
    return true;
}

/* The movie picture of frame f, in frame pixels, if it is a movie frame
 * with nothing over it but fades (an untextured quad over the whole frame,
 * 0x0006A0A8 at a movie's start and end) and screen-space draws such as
 * subtitles. Those outside the picture make its caption (cap, false if
 * none): drawn over the bottom of the picture instead of being cut off.
 * Anything else (3D, a vertex program): the whole frame instead. */
static bool movie_only(const frame_data *f, float r[4], float cap[4], bool *has_cap)
{
    bool movie = false;
    *has_cap = false;
    if (!f || !f->movie)
        return false;
    r[0] = SDL_max(f->movie_rect[0], 0.0f);
    r[1] = SDL_max(f->movie_rect[1], 0.0f);
    r[2] = SDL_min(f->movie_rect[2], (float)frame_w);
    r[3] = SDL_min(f->movie_rect[3], (float)frame_h);
    for (uint32_t i = 0; i < f->ncmds; i++) {
        const command *c = &f->cmds[i];
        float d[4];
        if (c->kind != CMD_DRAW)
            continue;
        if (!movie) {           /* the first draw: the movie */
            movie = true;
            continue;
        }
        if (!screen_rect(f, c, d))
            return false;
        if (!c->draw.tex[0].data && d[0] <= 0.5f && d[1] <= 0.5f && d[2] >= (float)frame_w - 0.5f &&
            d[3] >= (float)frame_h - 0.5f)
            continue;           /* a fade */
        d[0] = SDL_max(d[0], 0.0f);
        d[1] = SDL_max(d[1], 0.0f);
        d[2] = SDL_min(d[2], (float)frame_w);
        d[3] = SDL_min(d[3], (float)frame_h);
        if (d[0] >= r[0] && d[1] >= r[1] && d[2] <= r[2] && d[3] <= r[3])
            continue;           /* on the picture: shown with it */
        if (!*has_cap) {
            memcpy(cap, d, sizeof d);
            *has_cap = true;
        } else {
            cap[0] = SDL_min(cap[0], d[0]);
            cap[1] = SDL_min(cap[1], d[1]);
            cap[2] = SDL_max(cap[2], d[2]);
            cap[3] = SDL_max(cap[3], d[3]);
        }
    }
    if (*has_cap && (cap[2] - cap[0] < 1.0f || cap[3] - cap[1] < 1.0f))
        *has_cap = false;
    return r[2] - r[0] >= 16.0f && r[3] - r[1] >= 16.0f;
}

/* The frame on the screen's movie picture and caption, worked out when it
 * was drawn: the window pass also runs under the options menu, after the
 * game has moved on to recording the next frame. */
static bool shown_movie, shown_cap;
static float shown_movie_rect[4], shown_cap_rect[4];

int32_t mdr_gfx_vsh_program(const uint32_t *code, uint32_t count)
{
    uint32_t base = nprogs / 4;     /* in uvec4 */

    if (!count || !vsh_vs)
        return -1;
    progs = grow(progs, &cap_progs, nprogs + count * 8, sizeof *progs);
    memcpy(progs + nprogs, code, (size_t)count * 32);
    nprogs += count * 8;
    progs_dirty = true;
    return (int32_t)base;
}

void mdr_gfx_draw_vsh(const mdr_draw *d, const mdr_gpu_vsh *g, uint32_t nv,
                      const uint32_t *idx, uint32_t ni, const mdr_vertex *cpu)
{
    uint32_t sbase[16] = { 0 };
    int32_t consts;
    command *c;

    RECORDING();

    if (!nv || !ni || g->program < 0)
        return;
    if (cpu) {
        mdr_gfx_draw(d, cpu, nv, idx, ni);
        c = &F->cmds[F->ncmds - 1];
        c->has_cpu = true;
    } else {
        c = new_command();
        c->draw = *d;
    }
    c->vsh = true;
    c->id_nv = nv;
    c->anchored = g->anchored;
    memcpy(c->anchor, g->anchor, sizeof c->anchor);
    if (g->consts_read)
        memcpy(c->consts_read, g->consts_read, sizeof c->consts_read);
    else
        memset(c->consts_read, 0xFF, sizeof c->consts_read);

    /* The streams, 4-aligned; 8 bytes of slack past the end for the
     * shader's word reads. */
    for (int k = 0; k < 16; k++)
        if (g->stream_bytes[k] && g->stream_data[k]) {
            sbase[k] = add_stream(g->stream_data[k], g->stream_bytes[k]);
            if (!c->id_src)
                c->id_src = (uintptr_t)g->stream_data[k];
        }

    /* The constants, shared with the draw before when they are the same. */
    if (F->last_consts >= 0 && !memcmp(F->vconsts[F->last_consts], g->constants, 192 * 16)) {
        consts = F->last_consts;
    } else {
        F->vconsts = grow(F->vconsts, &F->cap_vconsts, F->nvconsts + 192, sizeof *F->vconsts);
        memcpy(F->vconsts[F->nvconsts], g->constants, 192 * 16);
        consts = (int32_t)F->nvconsts;
        F->last_consts = consts;
        F->nvconsts += 192;
    }

    c->vu.info[0] = g->program;
    c->vu.info[1] = (int32_t)g->count;
    c->vu.info[2] = consts;
    for (int r = 0; r < 16; r++) {
        int32_t st = g->input[r][0];
        if (st < 0 || st > 15 || !g->input[r][3] || !g->stream_bytes[st]) {
            memset(c->vu.inputs[r], 0, sizeof c->vu.inputs[r]);
            continue;
        }
        c->vu.inputs[r][0] = (int32_t)sbase[st];
        c->in_bytes[r] = g->stream_bytes[st];
        c->vu.inputs[r][1] = g->input[r][1];
        c->vu.inputs[r][2] = g->input[r][2];
        c->vu.inputs[r][3] = g->input[r][3];
    }
    memcpy(c->vu.scale, g->vp_scale, sizeof c->vu.scale);
    memcpy(c->vu.offset, g->vp_offset, sizeof c->vu.offset);
    c->vu.blend_t[1] = (float)g->points;
    c->vout_base = -1;
    c->vout_alt = -1;
    c->vout_n = g->points ? nv / 4 : nv;
    if (g->points) {
        int32_t mx;
        memcpy(&mx, &g->point_max, sizeof mx);
        c->vu.blend_t[2] = g->point_vp[0];
        c->vu.blend_t[3] = g->point_vp[1];
        c->vu.scale[3] = g->point_min;
        c->vu.interp[3] = mx;
        c->draw.ps.cull = 0;            /* points have no facing */
    }

    F->indices = grow(F->indices, &F->cap_indices, F->nindices + ni, sizeof *F->indices);
    memcpy(F->indices + F->nindices, idx, ni * sizeof *idx);
    c->vsh_first_index = F->nindices;
    c->vsh_index_count = ni;
    F->nindices += ni;
}

bool mdr_gfx_draw_fvf(const mdr_draw *d, const mdr_gpu_fvf *g, uint32_t nv,
                      const uint32_t *idx, uint32_t ni, const mdr_vertex *cpu)
{
    command *c;

    RECORDING();

    if (!fvf_vs || !nv || !ni || !g->data)
        return false;
    if (cpu) {
        mdr_gfx_draw(d, cpu, nv, idx, ni);
        c = &F->cmds[F->ncmds - 1];
        c->has_cpu = true;
    } else {
        c = new_command();
        c->draw = *d;
    }
    F->fvf_us = grow(F->fvf_us, &F->cap_fvf_us, F->nfvf_us + 1, sizeof *F->fvf_us);
    /* An unlit draw's lights and material are never read: leave them. */
    memcpy(&F->fvf_us[F->nfvf_us], &g->u, (g->u.layout0[2] & MDR_FVF_LIT) ? sizeof g->u
                                    : offsetof(mdr_fvf_uniforms, material));
    F->fvf_us[F->nfvf_us].layout0[0] = (int32_t)add_blob(g->data, g->bytes);
    c->fvf = (int32_t)F->nfvf_us++;
    c->id_src = (uintptr_t)g->data;
    c->id_nv = nv;
    F->indices = grow(F->indices, &F->cap_indices, F->nindices + ni, sizeof *F->indices);
    memcpy(F->indices + F->nindices, idx, ni * sizeof *idx);
    c->vsh_first_index = F->nindices;
    c->vsh_index_count = ni;
    F->nindices += ni;
    return true;
}

bool mdr_gfx_capturing(void)
{
    return frames + 1 == capture_frame;
}

/* ── Pipelines and samplers ───────────────────────────────────────────── */

static SDL_GPUBlendFactor blend_factor(uint16_t gl)
{
    switch (gl) {
    case 0x000: return SDL_GPU_BLENDFACTOR_ZERO;
    case 0x001: return SDL_GPU_BLENDFACTOR_ONE;
    case 0x300: return SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 0x301: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 0x303: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case 0x305: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 0x307: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case 0x8002: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default:    return SDL_GPU_BLENDFACTOR_ONE;
    }
}

static SDL_GPUBlendOp blend_op(uint16_t gl)
{
    switch (gl) {
    case 0x800A: return SDL_GPU_BLENDOP_SUBTRACT;
    case 0x800B: return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
    case 0x8007: return SDL_GPU_BLENDOP_MIN;
    case 0x8008: return SDL_GPU_BLENDOP_MAX;
    default:     return SDL_GPU_BLENDOP_ADD;
    }
}

static SDL_GPUStencilOp stencil_op(uint16_t gl)
{
    switch (gl) {
    case 0x0000: return SDL_GPU_STENCILOP_ZERO;
    case 0x1E01: return SDL_GPU_STENCILOP_REPLACE;
    case 0x1E02: return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
    case 0x1E03: return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
    case 0x150A: return SDL_GPU_STENCILOP_INVERT;
    case 0x8507: return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
    case 0x8508: return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
    default:     return SDL_GPU_STENCILOP_KEEP;     /* 0x1E00 */
    }
}

static SDL_GPUCompareOp compare_op(uint16_t gl)
{
    switch (gl) {
    case 0x200: return SDL_GPU_COMPAREOP_NEVER;
    case 0x201: return SDL_GPU_COMPAREOP_LESS;
    case 0x202: return SDL_GPU_COMPAREOP_EQUAL;
    case 0x203: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    case 0x204: return SDL_GPU_COMPAREOP_GREATER;
    case 0x205: return SDL_GPU_COMPAREOP_NOT_EQUAL;
    case 0x206: return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    default:    return SDL_GPU_COMPAREOP_ALWAYS;
    }
}

static struct { mdr_pipeline_state key; SDL_GPUGraphicsPipeline *p; } pipelines[MAX_PIPELINES];
static int npipelines;
/* Looked up per draw: an index by the key's hash (place + 1; 0 empty). */
#define PIPE_SLOTS (MAX_PIPELINES * 2)
static uint16_t pipe_slot[PIPE_SLOTS];

static uint64_t hash_bytes(const uint8_t *p, size_t n);

/* A word at a time (hash_bytes): looked up several times a draw, a byte at
 * a time it was a measurable share of recording. In memory only. */
static uint32_t pipe_hash(const mdr_pipeline_state *ps)
{
    return (uint32_t)hash_bytes((const uint8_t *)ps, sizeof *ps);
}

static SDL_GPUGraphicsPipeline *find_pipeline(const mdr_pipeline_state *ps)
{
    for (uint32_t h = pipe_hash(ps) % PIPE_SLOTS;; h = (h + 1) % PIPE_SLOTS) {
        int i = pipe_slot[h] - 1;
        if (i < 0)
            return NULL;
        if (!memcmp(&pipelines[i].key, ps, sizeof *ps))
            return pipelines[i].p;
    }
}

static void index_pipeline(int i)
{
    uint32_t h = pipe_hash(&pipelines[i].key) % PIPE_SLOTS;
    while (pipe_slot[h])
        h = (h + 1) % PIPE_SLOTS;
    pipe_slot[h] = (uint16_t)(i + 1);
}

/* Vertex programs as their own shaders (vsh_spec.h): the shader per key,
 * and per program (its place in progs) its key once made. */
typedef struct { uint64_t key; SDL_GPUShader *s; } spec_shader;
static spec_shader *spec_shaders;
static uint32_t nspec_shaders, cap_spec_shaders;
typedef struct { int32_t base; uint32_t count; uint64_t key; int state; } spec_prog;
#define SPEC_PROG_SLOTS 4096u
static spec_prog spec_progs[SPEC_PROG_SLOTS];   /* by base; state 0 empty, 1 asked, 2 ready, -1 none */
static uint32_t spec_draws, interp_draws;       /* GPU program draws each way, for the log */
static uint32_t fs_spec_draws, fs_interp_draws; /* draws by their setup's own shader or ff.frag's interpreter */
static uint32_t cpu_stand_in_draws;             /* program draws from the CPU's vertices meanwhile */

/* Vertex programs (by their place in progs) whose draws all have their own
 * shader's pipeline ready. Until then the game thread makes their vertices
 * on the CPU as well (mdr_gfx_vsh_needs_cpu), and a draw whose pipeline is
 * not made yet is drawn from those, not by the interpreter (vsh.vert): on
 * phones that is many times slower, under Turnip ten times so (3-20 fps
 * while a new boss's pipelines were made), where the CPU's are the game's
 * own vertices, made in parallel. A slot holds one program; one that
 * collides only makes the other unsettled again. */
#define SETTLE_SLOTS 4096
static SDL_AtomicInt settled[SETTLE_SLOTS];     /* the program's place + 1 when settled */

static uint32_t unsettled, settle_clashes;    /* for the log: settled programs back on the CPU, and why */
static void settle(int32_t program, bool yes)
{
    SDL_AtomicInt *a = &settled[(uint32_t)program % SETTLE_SLOTS];
    if (yes) {
        if (SDL_GetAtomicInt(a) != program + 1 && SDL_GetAtomicInt(a))
            settle_clashes++;           /* another program's slot */
        SDL_SetAtomicInt(a, program + 1);
    } else if (SDL_GetAtomicInt(a) == program + 1) {
        SDL_SetAtomicInt(a, 0);
        unsettled++;                    /* one of its draws has no pipeline of its own */
    }
}

bool mdr_gfx_vsh_needs_cpu(int32_t program)
{
    if (program < 0 || !mdr_vsh_spec_enabled())
        return false;
    return SDL_GetAtomicInt(&settled[(uint32_t)program % SETTLE_SLOTS]) != program + 1;
}
static uint32_t bg_made;
static uint32_t in_place_draws;   /* fs_wait: draws on a target drawn once, their pipeline made in place */                        /* their pipelines made in the background (bg_ask) */
static Uint64 bg_ns;                            /* ... and the time that took, for the log */
/* Programs' own pipelines made in the background (bg_main, below). */
typedef struct { mdr_pipeline_state ps; SDL_GPUShader *vs, *fs; SDL_GPUGraphicsPipeline *p;
                 uint32_t gen; bool save, urgent, heavy; } bg_job;
static SDL_Mutex *bg_lock;
static SDL_Condition *bg_wake;
static SDL_Thread *bg_thread;               /* the first of the background makers */
/* Several makers: under Turnip one pipeline took 20 s, and the rest waited
 * behind it. One while the CPU has few cores. Only one makes a pipeline
 * with a program's own vertex shader at a time, the others the rest
 * (draws wait for the interpreters' ones: those first): Turnip compiling
 * several of those large shaders at once ran the RP6 out of memory (it
 * aborted in the driver). */
#define BG_MAX_THREADS 3       /* 4 ran Turnip out of memory on the RP6 (with the fragment
                                  interpreter's pipelines, since not made with a custom driver) */
#define BG_MAX_HEAVY 2         /* programs' own at once: 1 left ten slow seconds at a fresh start */
static uint32_t bg_programs_busy;             /* programs' pipelines being made (under bg_lock) */
/* Pipelines a draw needs and nothing has made yet: made in the background
 * too, ahead of the rest, the draw left out until then, rather than made
 * on this thread while the screen waits (a boost's end under Turnip froze
 * it 5 s). On from the start on Android; elsewhere once a pipeline made
 * here took over 50 ms. MDR_SYNC_PIPELINES=1 keeps them here, 0 makes them
 * in the background on any GPU. */
static bool pipelines_async;
static uint32_t async_skipped;
/* replay, for the log: this picture's draws, those left out with no
 * vertices and with no pipeline (pipelines building: async_skipped). */
static uint32_t pic_draws, pic_novert, pic_nopipe;
static bool pic_bad;        /* the picture left out half its draws or more (for the log) */
static uint32_t pic_building;   /* draws it left out while their pipelines are made */
/* The same, counted here: async_skipped is the log's, emptied by
 * mdr_gfx_take_vsh_counts at any time, which made this frame's count wrap
 * below 0 (the picture then held back as if building, a hitch). */
static uint32_t pic_skipped;
static bg_job *bg_todo, *bg_done;
static uint32_t bg_ntodo, bg_cap_todo, bg_ndone, bg_cap_done;
static uint32_t pipe_gen;                 /* the quality settings pipelines are made for */
static mdr_pipeline_state *bg_asked;      /* asked for and not yet back (render thread) */
static uint32_t bg_nasked, bg_cap_asked;
/* Each maker's pipeline: when it started (ms | 1; 0: none) and what it is
 * (bg_kind, for the log). A maker stuck for good (the Mali-G57's driver
 * never came back from the interpreters' pipelines, and the draws waiting
 * behind them, Orta Recomp's dragon, were never drawn) is noticed in bg_collect:
 * draws wait for their own setup's pipelines from then on (fs_wait), and
 * makers are added while every one is stuck. */
#define BG_MAX_EXTRA 3
static SDL_AtomicU32 bg_busy_ms[BG_MAX_THREADS + BG_MAX_EXTRA];
static const char *volatile bg_busy_kind[BG_MAX_THREADS + BG_MAX_EXTRA];
static int bg_nthreads;                   /* makers started (render thread) */
static uint32_t bg_slow_logs;

static SDL_GPUShader *make_shader_sb(const uint8_t *code, size_t len, SDL_GPUShaderStage stage,
                                     Uint32 samplers_n, Uint32 uniforms_n, Uint32 storage_n);

/* The shader of a key: made from its SPIR-V when made or on disk (pipelines
 * made up front ask before the program is met), else NULL. */
static SDL_GPUShader *spec_shader_of(uint64_t key)
{
    const uint32_t *spv;
    size_t bytes;
    SDL_GPUShader *sh;

    for (uint32_t i = 0; i < nspec_shaders; i++)
        if (spec_shaders[i].key == key)
            return spec_shaders[i].s;
    if (!mdr_vsh_spec_find(key, &spv, &bytes))
        return NULL;
    sh = make_shader_sb((const uint8_t *)spv, bytes, SDL_GPU_SHADERSTAGE_VERTEX, 0, 3, 5);
    if (!sh) {
        SDL_Log("gfx: vertex program %016llx: no shader (%s)", (unsigned long long)key, SDL_GetError());
        return NULL;
    }
    if (nspec_shaders == cap_spec_shaders) {
        uint32_t cap = cap_spec_shaders ? cap_spec_shaders * 2 : 64;
        spec_shader *n = SDL_realloc(spec_shaders, cap * sizeof *n);
        if (!n) {
            SDL_ReleaseGPUShader(dev, sh);
            return NULL;
        }
        spec_shaders = n;
        cap_spec_shaders = cap;
    }
    spec_shaders[nspec_shaders].key = key;
    spec_shaders[nspec_shaders].s = sh;
    nspec_shaders++;
    return sh;
}

/* Fragment setups' shaders (vsh_spec.h mdr_fs_spec_*), by key: ready (s),
 * being made (state 0), or not to be had (-1). Render thread. */
#define FS_SLOTS 4096
static struct { uint64_t key; SDL_GPUShader *s; int state; } fs_cache[FS_SLOTS];
static uint32_t fs_cached;

/* The shader of a fragment setup's key: made from its SPIR-V when made or
 * on disk (saved pipelines ask before the setup is met), else NULL. */
static SDL_GPUShader *fs_shader_of(uint64_t key, const int32_t *blob)
{
    uint32_t h = (uint32_t)(key ^ key >> 32) % FS_SLOTS;
    const uint32_t *spv;
    size_t bytes;
    int st;

    for (uint32_t n = 0; n < FS_SLOTS; n++, h = (h + 1) % FS_SLOTS) {
        if (fs_cache[h].key == key) {
            if (fs_cache[h].state != 0 || !blob)
                return fs_cache[h].s;
            break;
        }
        if (!fs_cache[h].key) {
            if (fs_cached >= FS_SLOTS * 3 / 4)
                return NULL;            /* full: the interpreter for the rest */
            fs_cache[h].key = key;
            fs_cache[h].state = 0;
            fs_cached++;
            break;
        }
    }
    if (blob) {
        st = mdr_fs_spec_get(key, blob, &spv, &bytes);
        if (st == 0)
            return NULL;
    } else {
        st = mdr_vsh_spec_find(key, &spv, &bytes) ? 1 : 0;
        if (!st)
            return NULL;
    }
    if (st == 1) {
        fs_cache[h].s = make_shader_sb((const uint8_t *)spv, bytes, SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 1, 0);
        if (!fs_cache[h].s)
            SDL_Log("gfx: fragment setup %016llx: no shader (%s)", (unsigned long long)key, SDL_GetError());
    }
    fs_cache[h].state = fs_cache[h].s ? 1 : -1;
    return fs_cache[h].s;
}

/* A draw's fragment setup: its key when its shader is ready (else 0, and
 * asked for the first time). */
/* fs_key_of: the setup's shader is still being made (it will come). */
static bool fs_pending;

/* A setup's shader: 1 made, -1 failed, 0 being made or not asked for. */
static int fs_shader_state(uint64_t key)
{
    uint32_t h = (uint32_t)(key ^ key >> 32) % FS_SLOTS;
    for (uint32_t n = 0; n < FS_SLOTS && fs_cache[h].key; n++, h = (h + 1) % FS_SLOTS)
        if (fs_cache[h].key == key)
            return fs_cache[h].state;
    return -1;                  /* not kept (the cache is full): it will not come */
}

/* Pipelines of the fragment interpreter (ff.frag as it is) are not made
 * for a draw whose setup has, or will soon have, its own shader: the draw
 * waits for its own pipeline instead. Turnip took up to 20 s and hundreds
 * of MB over each of them (it ran the RP6 out of memory twice with only two
 * being made), for a pipeline used for the half second its own takes. On
 * with a custom driver or a Mali GPU on Android, elsewhere from the first
 * pipeline that takes over 50 ms (AMD's Windows driver: 7 s over each of
 * the vertex interpreter's), and anywhere once a background pipeline is
 * not back after 3 s (bg_watch); MDR_FS_WAIT=1/0 (or
 * debug.maddashrecomp.fs_wait) to choose. */
static bool fs_wait;
static bool fs_wait_chosen;     /* MDR_FS_WAIT (or the property) given: kept as it says */
/* fs_wait: a draw on a target drawn once is left out too while its
 * pipeline is made in the background, not made in place on the render
 * thread. Mali's driver took seconds over each (Orta Recomp: the screen
 * stopped at 3 fps, then black, with the first one); elsewhere from the
 * first one made in place that takes over a second. */
static bool fs_no_in_place;
static bool slow_pipelines;     /* a driver known to make pipelines slowly (mdr_gfx_init) */

static uint64_t fs_key_of(const mdr_ff_uniforms *u, bool combiners, SDL_GPUShader **sh)
{
    int32_t blob[MDR_FS_SPEC_WORDS];
    uint64_t key;

    *sh = NULL;
    fs_pending = false;
    if (!mdr_fs_spec_enabled())
        return 0;
    mdr_fs_spec_blob(u, combiners, blob);
    key = mdr_fs_spec_key(blob);
    *sh = fs_shader_of(key, blob);
    fs_pending = !*sh && fs_shader_state(key) == 0;
    return *sh ? key : 0;
}

/* The draw runs one program: unpaired, or paired with a draw of the same
 * program (both frames' runs then fit its own shader; vsh.vert). */
static bool one_program(const command *c)
{
    return c->vu.prev_prog[1] == 0 || c->vu.prev_prog[0] == c->vu.info[0];
}

/* The key of the program at base (count instructions, its code in progs)
 * when its own shader is ready, else 0 (asked for the first time). */
static uint64_t spec_key_of(const uint32_t *progs, uint32_t nprogs, int32_t base, uint32_t count)
{
    spec_prog *e = NULL;
    const uint32_t *spv;
    size_t bytes;
    int st;

    if (base < 0 || !count)
        return 0;
    for (uint32_t h = (uint32_t)base * 2654435761u % SPEC_PROG_SLOTS, n = 0; n < SPEC_PROG_SLOTS;
         h = (h + 1) % SPEC_PROG_SLOTS, n++) {
        if (!spec_progs[h].state || (spec_progs[h].base == base && spec_progs[h].count == count)) {
            e = &spec_progs[h];
            break;
        }
    }
    if (!e || e->state < 0)
        return 0;
    if (e->state == 2)
        return e->key;
    /* The code itself, only to make the key or ask for the shader: a frame
     * recorded before the program arrived has an older copy of progs (its
     * own), without it. A program at a place never changes. */
    if ((uint64_t)base * 4 + (uint64_t)count * 8 > nprogs)
        return 0;
    if (!e->state) {
        e->base = base;
        e->count = count;
        e->key = mdr_vsh_spec_key(progs + (size_t)base * 4, count);
        e->state = 1;
    }
    st = mdr_vsh_spec_get(e->key, progs + (size_t)base * 4, count, &spv, &bytes);
    if (st < 0) {
        e->state = -1;
        return 0;
    }
    if (st == 0)
        return 0;
    if (!spec_shader_of(e->key)) {
        e->state = -1;
        return 0;
    }
    e->state = 2;
    return e->key;
}

/* Making a pipeline mid-frame can take the driver tens of milliseconds, a
 * visible hitch the first time an effect appears. Every state combination
 * met is appended to pipelines.bin in the data folder, and the next start
 * (or a change of anti-aliasing) makes them all up front. The file is
 * only a list of our own keys: a different build or a bad file is ignored. */
#define PIPELINE_FILE_MAGIC 0x4C505044u /* "DPPL" */
static bool warming;                     /* making the saved ones: do not save again */

static void pipeline_file(char *path, size_t n)
{
    snprintf(path, n, "%spipelines.bin", mdr_data_dir());
}

static void save_pipeline_key(const mdr_pipeline_state *ps)
{
    char path[MDR_PATH_MAX];
    SDL_PathInfo info;
    SDL_IOStream *io;

    pipeline_file(path, sizeof path);
    if (!SDL_GetPathInfo(path, &info) || info.size == 0) {
        uint32_t head[2] = { PIPELINE_FILE_MAGIC, (uint32_t)sizeof *ps };
        io = SDL_IOFromFile(path, "wb");
        if (!io)
            return;
        SDL_WriteIO(io, head, sizeof head);
    } else {
        io = SDL_IOFromFile(path, "ab");
        if (!io)
            return;
    }
    SDL_WriteIO(io, ps, sizeof *ps);
    SDL_CloseIO(io);
}

/* Reversed depth (depth_reversed in maddashrecomp.ini, read at start; Concept
 * of Love): the depth buffer holds 1 - z, so the far end keeps float
 * precision instead of crowding against 1. Float depth near z = 1 rounds
 * about as coarsely as one 24-bit step, and layers the game puts a step
 * apart lose their ties (JSRF: a menu icon's fill beat its picture, and
 * distant rails z-fought). Everything that makes or reads depth follows:
 * the shaders write the reversed value (computed without losing
 * precision), compares, clears, bias and the viewport's depth range are
 * mirrored, and shadow maps are read back un-reversed (ff.frag). */
static bool depth_rev;

/* Shaders or pipelines are being made for draws that are waiting for them
 * (left out, or on the CPU's vertices): the overlay says so. When it last
 * was (ms, 0 never). */
static SDL_AtomicU32 building_ms;

static void note_building(void)
{
    SDL_SetAtomicU32(&building_ms, (Uint32)SDL_GetTicks() | 1u);
}

bool mdr_gfx_building(void)
{
    Uint32 t = SDL_GetAtomicU32(&building_ms);
    return t && (Uint32)SDL_GetTicks() - t < 700;
}

bool mdr_gfx_depth_reversed(void)
{
    return depth_rev;
}

static SDL_GPUGraphicsPipeline *get_pipeline(const mdr_pipeline_state *ps);
static void bg_ask(const mdr_pipeline_state *ps, SDL_GPUShader *vs, SDL_GPUShader *fs, bool save);
static void bg_ask_front(const mdr_pipeline_state *ps, SDL_GPUShader *vs, SDL_GPUShader *fs);
static void bg_ask_urgent(const mdr_pipeline_state *ps);

static void warm_pipelines(void)
{
    char path[MDR_PATH_MAX];
    size_t size = 0;
    uint8_t *data;
    Uint64 t0 = SDL_GetTicksNS();
    int before = npipelines;

    pipeline_file(path, sizeof path);
    data = SDL_LoadFile(path, &size);
    if (!data)
        return;
    if (size >= 8 && ((uint32_t *)data)[0] == PIPELINE_FILE_MAGIC
            && ((uint32_t *)data)[1] == sizeof(mdr_pipeline_state)) {
        warming = true;
        for (size_t o = 8; o + sizeof(mdr_pipeline_state) <= size && npipelines < MAX_PIPELINES;
             o += sizeof(mdr_pipeline_state)) {
            mdr_pipeline_state ps;
            memcpy(&ps, data + o, sizeof ps);
            if ((ps.gpu_vsh == 1 && (ps.vsh_spec[0] || ps.vsh_spec[1])) || ps.fs_spec[0] || ps.fs_spec[1]) {
                /* a program's or a setup's own shader: in the background, as in play */
                SDL_GPUShader *sv = NULL, *sf = NULL;
                bool vk = ps.gpu_vsh == 1 && (ps.vsh_spec[0] || ps.vsh_spec[1]);
                bool fk = ps.fs_spec[0] || ps.fs_spec[1];
                if (vk)
                    sv = spec_shader_of((uint64_t)ps.vsh_spec[1] << 32 | ps.vsh_spec[0]);
                if (fk)
                    sf = fs_shader_of((uint64_t)ps.fs_spec[1] << 32 | ps.fs_spec[0], NULL);
                if (fs_wait && ps.gpu_vsh == 1 && !vk)
                    continue;   /* the vertex interpreter's: see the CPU stand-in in replay */
                if ((!vk || sv) && (!fk || sf))
                    bg_ask(&ps, sv, sf, false);
                continue;
            }
            if (fs_wait)
                continue;   /* the fragment interpreter's: with a custom driver only made when a
                               draw needs one (saved under the phone's own driver, Turnip took
                               10-20 s and much memory over each, 158 at once, and the app was
                               killed) */
            if (pipelines_async)
                bg_ask(&ps, NULL, NULL, false);     /* the game starts meanwhile */
            else
                get_pipeline(&ps);
        }
        warming = false;
        SDL_Log("gfx: made %d saved pipelines in %.0f ms%s", npipelines - before,
                (double)(SDL_GetTicksNS() - t0) / 1e6, pipelines_async ? "; the rest in the background" : "");
    } else {
        SDL_Log("gfx: %s is from another build; starting it again", path);
        SDL_RemovePath(path);
    }
    SDL_free(data);
}

/* Per-frame GPU work counts for the timing log: render passes begun,
 * multisample seeds (the resolved image drawn back into the samples),
 * snapshots (copies of the target for draws that sample it), copies. */
static uint32_t n_passes, n_seeds, n_snapshots, n_copies;

void mdr_gfx_take_pass_counts(uint32_t out[4])
{
    out[0] = n_passes; out[1] = n_seeds; out[2] = n_snapshots; out[3] = n_copies;
    n_passes = n_seeds = n_snapshots = n_copies = 0;
}

static SDL_AtomicU32 pair_us;            /* pairing (run_match), on whichever thread: the main loop's log */
static Uint64 main_wait_ns, main_record_ns, main_match_ns;   /* the main loop's log: waiting, recording, pairing */

/* The main thread's recording by part, for the log: deciding each draw's
 * pipeline (setups' keys, lookups) and setting it and drawing (SDL). */
static Uint64 rec_decide_ns, rec_sdl_ns;
static uint32_t rec_draws;
/* Of those draws: how many changed the pipeline, the textures and
 * samplers, the fragment setup's constants, the viewport or scissor --
 * each a new binding for the driver (replay). */
static uint32_t rec_pipes, rec_texsets, rec_ffs, rec_vps;
/* The rest of replay: the frame's uploads, the vertex pre-pass, the
 * profile's own submits (GPU profile on), and the whole of it. */
static Uint64 rec_upload_ns, rec_prepass_ns, rec_prof_ns, rec_replay_ns;
/* Of the uploads: getting the staging memory, copying into it, and how
 * much, over how many frames. */
static Uint64 rec_up_map_ns, rec_up_copy_ns, rec_up_bytes;
static uint32_t rec_up_frames;

#define VOUT_BYTES 96           /* vout.vert's VOut: the vertex pre-pass's outputs, a vertex */
static uint32_t vout_draws, vout_verts, vout_frames, vout_dispatches;   /* the vertex pre-pass, for the log */

void mdr_gfx_take_vsh_counts(uint32_t *own, uint32_t *interpreted, uint32_t *bg_pipelines, double *bg_ms)
{
    *own = spec_draws;
    *interpreted = interp_draws;
    spec_draws = interp_draws = 0;
    {
        static Uint64 last;
        Uint64 now = SDL_GetTicksNS();
        if (fs_spec_draws + fs_interp_draws && now - last > 4500000000ull) {
            uint32_t made, failed, pending;
            double ms;
            mdr_vsh_spec_counts(&made, &failed, &pending, &ms);
            SDL_Log("gfx: draws by their fragment setup's own shader %u, by the interpreter %u "
                    "(shaders made %u, failed %u, to come %u); program draws from the CPU's vertices while "
                    "their pipeline is made %u; draws left out until theirs is made %u, "
                    "on a target drawn once with theirs made in place %u; programs back on the CPU %u "
                    "(slots shared %u); program draws from the vertex pre-pass %u, %u vertices made there "
                    "(%.1f MB of outputs a game frame, %.1f dispatches a game frame)", fs_spec_draws,
                    fs_interp_draws, made, failed, pending, cpu_stand_in_draws, async_skipped, in_place_draws,
                    unsettled, settle_clashes, vout_draws, vout_verts,
                    vout_frames ? (double)vout_verts * VOUT_BYTES / vout_frames / 1e6 : 0.0,
                    vout_frames ? (double)vout_dispatches / vout_frames : 0.0);
            cpu_stand_in_draws = async_skipped = in_place_draws = unsettled = settle_clashes = 0;
            vout_draws = vout_verts = vout_frames = vout_dispatches = 0;
            SDL_Log("gfx: recording in %.1f s: %u draws, %.0f ms deciding them (%.1f us each), %.0f ms setting "
                    "and drawing them (%.1f us each); of the draws %u changed the pipeline, %u the textures, "
                    "%u the fragment constants, %u the viewport or scissor", (double)(now - last) / 1e9, rec_draws,
                    rec_decide_ns / 1e6, rec_draws ? rec_decide_ns / 1e3 / rec_draws : 0.0, rec_sdl_ns / 1e6,
                    rec_draws ? rec_sdl_ns / 1e3 / rec_draws : 0.0, rec_pipes, rec_texsets, rec_ffs, rec_vps);
            SDL_Log("gfx: of the recording %.0f ms replaying frames: %.0f ms uploading their data, %.0f ms the "
                    "vertex pre-pass, %.0f ms the GPU profile's submits, %.0f ms the rest (passes, targets, "
                    "copies, textures looked up, bloom)", rec_replay_ns / 1e6, rec_upload_ns / 1e6,
                    rec_prepass_ns / 1e6, rec_prof_ns / 1e6,
                    (double)(Sint64)(rec_replay_ns - rec_upload_ns - rec_prepass_ns - rec_prof_ns - rec_decide_ns
                                     - rec_sdl_ns) / 1e6);
            SDL_Log("gfx: the uploads: %u frames, %.1f MB a frame; %.0f ms getting the staging memory, %.0f ms "
                    "copying into it, %.0f ms the copy pass; vertex streams %.1f MB a frame, %.1f MB of them "
                    "drawn from a copy already there", rec_up_frames,
                    rec_up_frames ? (double)rec_up_bytes / rec_up_frames / 1e6 : 0.0, rec_up_map_ns / 1e6,
                    rec_up_copy_ns / 1e6,
                    (double)(Sint64)(rec_upload_ns - rec_up_map_ns - rec_up_copy_ns) / 1e6,
                    rec_up_frames ? (double)blob_bytes / rec_up_frames / 1e6 : 0.0,
                    rec_up_frames ? (double)blob_shared / rec_up_frames / 1e6 : 0.0);
            blob_bytes = blob_shared = 0;
            rec_up_map_ns = rec_up_copy_ns = rec_up_bytes = 0;
            rec_up_frames = 0;
            rec_decide_ns = rec_sdl_ns = 0;
            rec_upload_ns = rec_prepass_ns = rec_prof_ns = rec_replay_ns = 0;
            rec_draws = rec_pipes = rec_texsets = rec_ffs = rec_vps = 0;
            last = now;
        }
        fs_spec_draws = fs_interp_draws = 0;
    }
    *bg_pipelines = bg_made;
    *bg_ms = (double)bg_ns / 1e6;
    bg_made = 0;
    bg_ns = 0;
    if (bg_thread) {
        Uint32 since = 0, now = (Uint32)(SDL_GetTicksNS() / 1000000);
        const char *kind = "";
        int busy = 0;
        uint32_t waiting;
        for (int t = 0; t < bg_nthreads; t++) {
            Uint32 b = SDL_GetAtomicU32(&bg_busy_ms[t]);
            if (b) {
                busy++;
                if (!since || b < since) {
                    since = b;
                    kind = bg_busy_kind[t];
                }
            }
        }
        SDL_LockMutex(bg_lock);
        waiting = bg_ntodo;
        SDL_UnlockMutex(bg_lock);
        if (since)
            SDL_Log("gfx: background pipelines: %u waiting, %u asked for, %d of %d makers busy, the longest "
                    "for %.1f s (%s)", waiting, bg_nasked, busy, bg_nthreads, (double)(now - since) / 1000.0,
                    kind ? kind : "?");
        else if (waiting)
            SDL_Log("gfx: background pipelines: %u waiting, %u asked for", waiting, bg_nasked);
    }
}

static SDL_GPUGraphicsPipeline *make_pipeline(const mdr_pipeline_state *ps, SDL_GPUShader *spec_vs,
                                             SDL_GPUShader *spec_fs);
static void add_pipeline(const mdr_pipeline_state *ps, SDL_GPUGraphicsPipeline *p, bool save);

static SDL_GPUGraphicsPipeline *get_pipeline(const mdr_pipeline_state *ps)
{
    SDL_GPUGraphicsPipeline *p;
    SDL_GPUShader *spec_vs = NULL, *spec_fs = NULL;
    Uint64 t0;

    p = find_pipeline(ps);
    if (p)
        return p;
    if (pipeline_failed(ps))
        return NULL;
    if (npipelines == MAX_PIPELINES)
        return pipelines[0].p;
    t0 = SDL_GetTicksNS();
    if (ps->gpu_vsh == 1 && (ps->vsh_spec[0] || ps->vsh_spec[1])) {
        spec_vs = spec_shader_of((uint64_t)ps->vsh_spec[1] << 32 | ps->vsh_spec[0]);
        if (!spec_vs)
            return NULL;
    }
    if (ps->fs_spec[0] || ps->fs_spec[1]) {
        spec_fs = fs_shader_of((uint64_t)ps->fs_spec[1] << 32 | ps->fs_spec[0], NULL);
        if (!spec_fs)
            return NULL;
    }
    p = make_pipeline(ps, spec_vs, spec_fs);
    if (!p) {
        note_failed(ps, spec_vs != NULL || spec_fs != NULL);
        return NULL;
    }
    add_pipeline(ps, p, !warming);
    if (!warming) {
        Uint64 dt = SDL_GetTicksNS() - t0;
        if (dt > 50000000ull && !pipelines_async && !SDL_getenv("MDR_SYNC_PIPELINES")) {
            pipelines_async = true;
            SDL_Log("gfx: a pipeline took %.0f ms to make here: the ones draws need are made in the "
                    "background from now on, the draw left out until then", (double)dt / 1e6);
        }
        /* A driver this slow is slower still over the interpreters'
         * pipelines (AMD's on Windows: 7 s over each of the vertex
         * interpreter's, the dragon's wings left out meanwhile; its
         * setups' own 0.3-0.6 s): as with a custom driver on Android, draws
         * wait for their own instead. Set once, before the pairing thread
         * reads it again. */
#ifndef __ANDROID__    /* there: chosen by the driver at start */
        if (dt > 50000000ull && !fs_wait && !fs_wait_chosen) {
            fs_wait = true;
            SDL_Log("gfx: draws wait for their fragment setup's own pipeline from now on (no "
                    "interpreter's in between: this driver makes pipelines slowly)");
        }
#endif
    }
    return p;
}

/* The pipeline for ps, made (not looked up or kept): get_pipeline's, and
 * the background maker's for programs' own shaders (spec_vs). Reads only
 * what changes with the quality settings (pipe_gen). */
static SDL_GPUGraphicsPipeline *make_pipeline(const mdr_pipeline_state *ps, SDL_GPUShader *spec_vs,
                                             SDL_GPUShader *spec_fs)
{
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUVertexBufferDescription vb[2];
    SDL_GPUVertexAttribute attrs[9];
    SDL_GPUColorTargetDescription ct;
    SDL_GPUGraphicsPipeline *p;
    uint32_t cw = ps->color_write;

    /* Slot 1: the previous game frame's vertices, for interpolation. */
    SDL_zero(vb);
    for (int i = 0; i < 2; i++) {
        vb[i].slot = (Uint32)i;
        vb[i].pitch = sizeof(mdr_vertex);
        vb[i].input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    }
    for (int i = 0; i < 8; i++) {
        attrs[i].location = (Uint32)i;
        attrs[i].buffer_slot = 0;
    }
    attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
    attrs[0].offset = offsetof(mdr_vertex, pos);
    attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[1].offset = offsetof(mdr_vertex, diffuse);
    attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    attrs[2].offset = offsetof(mdr_vertex, specular);
    for (int i = 0; i < 4; i++) {
        attrs[3 + i].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[3 + i].offset = (Uint32)(offsetof(mdr_vertex, tc) + (size_t)i * 16);
    }
    attrs[7].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
    attrs[7].offset = offsetof(mdr_vertex, fog);
    attrs[8].location = 8;
    attrs[8].buffer_slot = 1;
    attrs[8].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
    attrs[8].offset = offsetof(mdr_vertex, pos);

    SDL_zero(ct);
    ct.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ct.blend_state.enable_blend = ps->blend_enable != 0;
    ct.blend_state.src_color_blendfactor = blend_factor(ps->src_blend);
    ct.blend_state.dst_color_blendfactor = blend_factor(ps->dst_blend);
    ct.blend_state.color_blend_op = blend_op(ps->blend_op);
    ct.blend_state.src_alpha_blendfactor = blend_factor(ps->src_blend);
    ct.blend_state.dst_alpha_blendfactor = blend_factor(ps->dst_blend);
    ct.blend_state.alpha_blend_op = blend_op(ps->blend_op);
    ct.blend_state.enable_color_write_mask = true;
    /* Xbox D3DCOLORWRITEENABLE: red bit 16, green 8, blue 0, alpha 24. */
    ct.blend_state.color_write_mask = (SDL_GPUColorComponentFlags)(
        ((cw & 0x00FF0000u) ? SDL_GPU_COLORCOMPONENT_R : 0) |
        ((cw & 0x0000FF00u) ? SDL_GPU_COLORCOMPONENT_G : 0) |
        ((cw & 0x000000FFu) ? SDL_GPU_COLORCOMPONENT_B : 0) |
        ((cw & 0xFF000000u) ? SDL_GPU_COLORCOMPONENT_A : 0));

    SDL_zero(pi);
    pi.vertex_shader = ps->gpu_vsh == 1 ? (spec_vs ? spec_vs : vsh_vs) : ps->gpu_vsh == 2 ? fvf_vs
                     : ps->gpu_vsh == 3 ? vout_vs : vs;
    pi.fragment_shader = spec_fs ? spec_fs : ps->combiners && fs_ps ? fs_ps : fs;
    if (!ps->gpu_vsh) {         /* vsh.vert reads its streams from storage buffers */
        pi.vertex_input_state.vertex_buffer_descriptions = vb;
        pi.vertex_input_state.num_vertex_buffers = 2;
        pi.vertex_input_state.vertex_attributes = attrs;
        pi.vertex_input_state.num_vertex_attributes = 9;
    }
    pi.primitive_type = ps->topology == 1 ? SDL_GPU_PRIMITIVETYPE_LINELIST
                      : ps->topology == 2 ? SDL_GPU_PRIMITIVETYPE_POINTLIST
                      : ps->topology == 3 ? SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP
                      : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    /* D3D culls by screen-space winding, which ours matches: clip space is
     * D3D's (y up) and SDL presents it the same way up. JSRF's outlines are
     * the mesh drawn again, inflated, in one color, with the other side
     * culled; without culling that shell covers the whole character. */
    pi.rasterizer_state.cull_mode = ps->cull ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE;
    pi.rasterizer_state.front_face = ps->cull == 1 ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE
                                                   : SDL_GPU_FRONTFACE_CLOCKWISE;
    if (ps->depth_bias != 0.0f || ps->depth_slope != 0.0f) {
        pi.rasterizer_state.enable_depth_bias = true;
        pi.rasterizer_state.depth_bias_constant_factor = depth_rev ? -ps->depth_bias : ps->depth_bias;
        pi.rasterizer_state.depth_bias_slope_factor = depth_rev ? -ps->depth_slope : ps->depth_slope;
    }
    pi.depth_stencil_state.enable_depth_test = ps->z_enable != 0;
    pi.depth_stencil_state.enable_depth_write = ps->z_enable && ps->z_write;
    {   /* Reversed depth: the comparison mirrored (LESS reads GREATER). */
        uint16_t f = ps->z_func;
        static const uint16_t mirror[8] = { 0x200, 0x204, 0x202, 0x206, 0x201, 0x205, 0x203, 0x207 };
        if (depth_rev && f >= 0x200 && f <= 0x207)
            f = mirror[f - 0x200];
        pi.depth_stencil_state.compare_op = compare_op(f);
    }
    if (ps->stencil_enable) {
        SDL_GPUStencilOpState so;
        so.fail_op = stencil_op(ps->stencil_fail);
        so.depth_fail_op = stencil_op(ps->stencil_zfail);
        so.pass_op = stencil_op(ps->stencil_pass);
        so.compare_op = compare_op(ps->stencil_func);
        pi.depth_stencil_state.enable_stencil_test = true;
        pi.depth_stencil_state.front_stencil_state = so;
        pi.depth_stencil_state.back_stencil_state = so;
        pi.depth_stencil_state.compare_mask = ps->stencil_mask;
        pi.depth_stencil_state.write_mask = ps->stencil_write_mask;
    }
    pi.target_info.color_target_descriptions = &ct;
    pi.target_info.num_color_targets = 1;
    pi.target_info.depth_stencil_format = depth_format;
    pi.target_info.has_depth_stencil_target = true;
    pi.multisample_state.sample_count = ps->single_sample ? SDL_GPU_SAMPLECOUNT_1 : sample_count;

    p = create_pipeline(&pi);
    if (!p) {
        SDL_Log("gfx: pipeline creation failed (%s)", SDL_GetError());
        return NULL;
    }
    return p;
}

/* ── The driver's own pipeline cache (Vulkan) ────────────────────────────
 * pipelines.bin lists which pipelines to make at start; making one is
 * still a full compile by the driver (120 ms on Adreno, up to a second or
 * more on an AMD card with a program's own shader), at every start. A
 * Vulkan pipeline cache keeps the driver's compiled result:
 * pipelines.vkcache in the data folder, handed to SDL's device before any
 * pipeline is made (patches/SDL/0002), saved again a few seconds after
 * new pipelines stop coming, on a thread of its own. The driver checks the
 * file's header and ignores one from another GPU or driver version. */
bool MDR_SetGPUVulkanPipelineCache(SDL_GPUDevice *device, const void *data, size_t size);
size_t MDR_GetGPUVulkanPipelineCacheData(SDL_GPUDevice *device, void *data, size_t size);

static bool vkcache_on;
static uint32_t vkcache_adds, vkcache_saved_adds;  /* pipelines kept, and at the last save */
static Uint64 vkcache_last_add_ns;
static SDL_AtomicInt vkcache_saving;

static void vkcache_file(char *path, size_t n)
{
    snprintf(path, n, "%spipelines.vkcache", mdr_data_dir());
}

static void vkcache_load(void)
{
    char path[MDR_PATH_MAX];
    size_t size = 0;
    void *data;

    if (vkcache_on || !dev || SDL_strcmp(SDL_GetGPUDeviceDriver(dev), "vulkan") != 0)
        return;
    vkcache_file(path, sizeof path);
    data = SDL_LoadFile(path, &size);
    vkcache_on = MDR_SetGPUVulkanPipelineCache(dev, data, data ? size : 0);
    if (vkcache_on && !vkcache_lock)
        vkcache_lock = SDL_CreateRWLock();
    if (vkcache_on)
        SDL_Log("gfx: driver pipeline cache: %s (%zu KB)", data ? "loaded" : "new", size / 1024);
    SDL_free(data);
}

static int SDLCALL vkcache_save_main(void *unused)
{
    char path[MDR_PATH_MAX], tmp[MDR_PATH_MAX + 8];
    size_t n;
    void *buf;

    (void)unused;
    SDL_LockRWLockForWriting(vkcache_lock);     /* no pipeline being made meanwhile */
    n = MDR_GetGPUVulkanPipelineCacheData(dev, NULL, 0);
    buf = n ? SDL_malloc(n) : NULL;
    if (buf)
        n = MDR_GetGPUVulkanPipelineCacheData(dev, buf, n);
    SDL_UnlockRWLock(vkcache_lock);
    if (buf) {
        vkcache_file(path, sizeof path);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        if (n && SDL_SaveFile(tmp, buf, n) && SDL_RenamePath(tmp, path))
            SDL_Log("gfx: driver pipeline cache saved (%zu KB)", n / 1024);
        else
            SDL_RemovePath(tmp);
        SDL_free(buf);
    }
    SDL_SetAtomicInt(&vkcache_saving, 0);
    return 0;
}

/* Render thread, once a frame: saves when pipelines were added and none
 * for three seconds. */
static void vkcache_maybe_save(void)
{
    SDL_Thread *t;

    if (!vkcache_on || vkcache_adds == vkcache_saved_adds
            || SDL_GetTicksNS() - vkcache_last_add_ns < 3 * SDL_NS_PER_SECOND
            || !SDL_CompareAndSwapAtomicInt(&vkcache_saving, 0, 1))
        return;
    vkcache_saved_adds = vkcache_adds;
    t = SDL_CreateThread(vkcache_save_main, "vkcache", NULL);
    if (t)
        SDL_DetachThread(t);
    else
        SDL_SetAtomicInt(&vkcache_saving, 0);
}

/* Keeps a made pipeline (and the key in pipelines.bin when save). */
static void add_pipeline(const mdr_pipeline_state *ps, SDL_GPUGraphicsPipeline *p, bool save)
{
    if (npipelines == MAX_PIPELINES) {
        SDL_ReleaseGPUGraphicsPipeline(dev, p);
        return;
    }
    pipelines[npipelines].key = *ps;
    pipelines[npipelines].p = p;
    index_pipeline(npipelines);
    npipelines++;
    vkcache_adds++;
    vkcache_last_add_ns = SDL_GetTicksNS();
    if (save)
        save_pipeline_key(ps);
}

/* ── Programs' own pipelines, made in the background ─────────────────────
 * A driver takes a long time over a pipeline with a long vertex shader
 * (hundreds of milliseconds on an AMD card, 120 on Adreno), and every
 * program brings several, one per render state it is drawn with. Made where
 * the frame is recorded, they stalled it (4 fps starting episode 1). So
 * they are made on a thread of their own (SDL's Vulkan pipeline creation
 * takes its own locks), handed back at the next frame's recording, and
 * until then the draw uses the interpreter's pipeline. Made for one set of
 * quality settings (pipe_gen): one made for an earlier set is dropped. */

/* What a job makes, for the log. */
static const char *bg_kind(const bg_job *j)
{
    bool vi = j->ps.gpu_vsh == 1 && !j->ps.vsh_spec[0] && !j->ps.vsh_spec[1];
    bool fi = !j->ps.fs_spec[0] && !j->ps.fs_spec[1];
    if (j->heavy)
        return fi ? "a program's own, fragment interpreter" : "a program's own";
    if (vi)
        return fi ? "vertex and fragment interpreters" : "vertex interpreter";
    return fi ? "fragment interpreter" : "a fragment setup's own";
}

static int SDLCALL bg_main(void *arg)
{
    int me = (int)(intptr_t)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);  /* the game's and the render thread's cores first */
    SDL_LockMutex(bg_lock);
    for (;;) {
        bg_job j;
        Uint64 t0;
        uint32_t k;
        for (;;) {      /* in order (urgent ones are first), a program's only if none is being made */
            for (k = 0; k < bg_ntodo && bg_todo[k].heavy && bg_programs_busy >= BG_MAX_HEAVY; k++)
                ;
            if (k < bg_ntodo)
                break;
            SDL_WaitCondition(bg_wake, bg_lock);
        }
        j = bg_todo[k];
        memmove(bg_todo + k, bg_todo + k + 1, (--bg_ntodo - k) * sizeof *bg_todo);
        if (j.heavy)
            bg_programs_busy++;
        SDL_UnlockMutex(bg_lock);
        t0 = SDL_GetTicksNS();
        bg_busy_kind[me] = bg_kind(&j);
        SDL_SetAtomicU32(&bg_busy_ms[me], (Uint32)(t0 / 1000000) | 1u);
        j.p = make_pipeline(&j.ps, j.vs, j.fs);
        SDL_SetAtomicU32(&bg_busy_ms[me], 0);
        SDL_LockMutex(bg_lock);
        if (j.heavy) {
            bg_programs_busy--;
            SDL_BroadcastCondition(bg_wake);    /* the next program's may start */
        }
        bg_ns += SDL_GetTicksNS() - t0;
        if (SDL_GetTicksNS() - t0 > 250000000ull && bg_slow_logs++ < 300)
            SDL_Log("gfx: a %s pipeline%s took %.0f ms to make%s (%u more waiting)",
                    j.urgent ? "needed" : j.heavy ? "program's" : "fragment setup's",
                    j.ps.gpu_vsh == 1 && !j.ps.vsh_spec[0] && !j.ps.vsh_spec[1] ? " (vertex interpreter)"
                    : !j.ps.fs_spec[0] && !j.ps.fs_spec[1] ? " (fragment interpreter)" : "",
                    (double)(SDL_GetTicksNS() - t0) / 1e6,
                    j.p ? "" : ", and failed", bg_ntodo);
        bg_done = grow(bg_done, &bg_cap_done, bg_ndone + 1, sizeof *bg_done);
        bg_done[bg_ndone++] = j;
    }
    return 0;
}

static bool bg_front;   /* bg_ask_front: the next job goes first */

/* Asks for ps's pipeline (ps names a program's own shader, vs). */
static void bg_ask(const mdr_pipeline_state *ps, SDL_GPUShader *vs, SDL_GPUShader *fs, bool save)
{
    bg_job j;

    for (uint32_t i = 0; i < bg_nasked; i++)
        if (!memcmp(&bg_asked[i], ps, sizeof *ps))
            return;
    if (!bg_thread) {
        int n = SDL_GetNumLogicalCPUCores() >= 6 ? BG_MAX_THREADS : 1;
        bg_lock = SDL_CreateMutex();
        bg_wake = SDL_CreateCondition();
        if (bg_lock && bg_wake)
            bg_thread = SDL_CreateThread(bg_main, "pipelines", (void *)(intptr_t)0);
        if (!bg_thread)
            return;
        bg_nthreads = 1;
        for (int i = 1; i < n; i++) {
            if (!SDL_CreateThread(bg_main, "pipelines", (void *)(intptr_t)i))
                break;
            bg_nthreads++;
        }
    }
    bg_asked = grow(bg_asked, &bg_cap_asked, bg_nasked + 1, sizeof *bg_asked);
    bg_asked[bg_nasked++] = *ps;
    SDL_zero(j);
    j.ps = *ps;
    j.vs = vs;
    j.fs = fs;
    j.gen = pipe_gen;
    j.save = save;
    j.urgent = (!vs && !fs) || bg_front;
    j.heavy = vs != NULL;     /* a program's own vertex shader: the large ones */
    SDL_LockMutex(bg_lock);
    bg_todo = grow(bg_todo, &bg_cap_todo, bg_ntodo + 1, sizeof *bg_todo);
    if (j.urgent) {         /* a draw waits for it: ahead of the programs' own */
        memmove(bg_todo + 1, bg_todo, bg_ntodo * sizeof *bg_todo);
        bg_todo[0] = j;
        bg_ntodo++;
    } else {
        bg_todo[bg_ntodo++] = j;
    }
    SDL_SignalCondition(bg_wake);
    SDL_UnlockMutex(bg_lock);
}

/* A pipeline with a setup's own shader that a draw waits for (fs_wait):
 * ahead of the programs' own, as an interpreter's would be. */
static void bg_ask_front(const mdr_pipeline_state *ps, SDL_GPUShader *vs, SDL_GPUShader *fs)
{
    bg_front = true;
    bg_ask(ps, vs, fs, true);
    bg_front = false;
}

/* A pipeline of the interpreters' (no shader of its own) a draw needs. */
static void bg_ask_urgent(const mdr_pipeline_state *ps)
{
    bg_ask(ps, NULL, NULL, true);
}

/* A pipeline not back after 3 s: this driver is too slow over the
 * interpreters' (or stuck in one), so draws wait for their own setup's
 * pipelines from now on, as with fs_wait from the start, and none of the
 * interpreters' are asked for again. While draws wait so (fs_wait, however
 * it came) and every maker has been on one for 5 s, another is started (up to BG_MAX_EXTRA more), so that the ones
 * draws now wait for are made: a stuck one never returns. Render thread,
 * each frame. Not when fs_wait was chosen (MDR_FS_WAIT, the property). */
static void bg_watch(void)
{
    Uint32 now = (Uint32)(SDL_GetTicksNS() / 1000000), oldest = 0;
    int stuck = 0;

    for (int t = 0; t < bg_nthreads; t++) {
        Uint32 b = SDL_GetAtomicU32(&bg_busy_ms[t]);
        if (b && (!oldest || (Sint32)(b - oldest) < 0))
            oldest = b;
        /* signed: a maker can set its start after `now` was read (or a
         * millisecond ahead of it), which unsigned is ~49 days ago */
        if (b && (Sint32)(now - b) > 5000)
            stuck++;
    }
    if (oldest && (Sint32)(now - oldest) > 3000 && !fs_wait && !fs_wait_chosen) {
        fs_wait = true;
        uint32_t dropped = 0;
        /* the vertex interpreter's still waiting are not made: draws now
         * wait for their program's own (or take the CPU's vertices) */
        SDL_LockMutex(bg_lock);
        for (uint32_t k = 0; k < bg_ntodo;) {
            const mdr_pipeline_state *ps = &bg_todo[k].ps;
            if (ps->gpu_vsh == 1 && !ps->vsh_spec[0] && !ps->vsh_spec[1]) {
                for (uint32_t a = 0; a < bg_nasked; a++)
                    if (!memcmp(&bg_asked[a], ps, sizeof *ps)) {
                        bg_asked[a] = bg_asked[--bg_nasked];
                        break;
                    }
                memmove(bg_todo + k, bg_todo + k + 1, (--bg_ntodo - k) * sizeof *bg_todo);
                dropped++;
            } else {
                k++;
            }
        }
        SDL_UnlockMutex(bg_lock);
        SDL_Log("gfx: a background pipeline is not back after 3 s: draws wait for their fragment setup's own "
                "pipeline from now on (no interpreter's: this driver makes them too slowly); %u of the vertex "
                "interpreter's not made", dropped);
    }
    if (fs_wait && stuck == bg_nthreads && bg_nthreads < BG_MAX_THREADS + BG_MAX_EXTRA) {
        if (SDL_CreateThread(bg_main, "pipelines", (void *)(intptr_t)bg_nthreads)) {
            bg_nthreads++;
            SDL_Log("gfx: every background pipeline maker has been busy for over 5 s: one more (%d)", bg_nthreads);
        }
    }
}

/* Keeps what the background made since the last call (render thread). */
static void bg_collect(void)
{
    if (!bg_thread)
        return;
    SDL_LockMutex(bg_lock);
    for (uint32_t i = 0; i < bg_ndone; i++) {
        bg_job *j = &bg_done[i];
        for (uint32_t k = 0; k < bg_nasked; k++)
            if (!memcmp(&bg_asked[k], &j->ps, sizeof j->ps)) {
                bg_asked[k] = bg_asked[--bg_nasked];
                break;
            }
        if (!j->p) {
            if (j->gen == pipe_gen)
                note_failed(&j->ps, true);
            continue;
        }
        if (j->gen != pipe_gen || find_pipeline(&j->ps)) {
            SDL_ReleaseGPUGraphicsPipeline(dev, j->p);
            continue;
        }
        add_pipeline(&j->ps, j->p, j->save);
        bg_made++;
    }
    bg_ndone = 0;
    SDL_UnlockMutex(bg_lock);
    bg_watch();
}

static struct { uint32_t key; SDL_GPUSampler *s; } samplers[MAX_SAMPLERS];
static int nsamplers;

static SDL_GPUSamplerAddressMode address_mode(uint8_t a)
{
    switch (a) {
    case 2:  return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
    case 3: case 4: case 5: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    default: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    }
}

static SDL_GPUSampler *get_sampler(const mdr_tex_ref *t)
{
    /* The player's anisotropic filtering (Display > Texture filter), for
     * textures the game filters smoothly; point-filtered ones (menus, text)
     * stay as they are. Its level is part of the key: a change takes effect
     * with the next sampler looked up. */
    int aniso = t->min_filter >= 2 && gpu_anisotropy ? mdr_settings_get()->anisotropy : 1;
    uint32_t alevel = aniso >= 16 ? 4 : aniso >= 8 ? 3 : aniso >= 4 ? 2 : aniso >= 2 ? 1 : 0;
    uint32_t key = (uint32_t)t->min_filter | (uint32_t)t->mag_filter << 8 |
                   (uint32_t)t->address_u << 16 | (uint32_t)(t->address_v & 7) << 24 | alevel << 27 |
                   (uint32_t)(t->mip_filter & 3) << 30;
    SDL_GPUSamplerCreateInfo si;

    for (int i = 0; i < nsamplers; i++)
        if (samplers[i].key == key)
            return samplers[i].s;
    if (nsamplers == MAX_SAMPLERS)
        return samplers[0].s;
    SDL_zero(si);
    si.min_filter = t->min_filter >= 2 ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    si.mag_filter = t->mag_filter >= 2 ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    /* D3DTSS_MIPFILTER: 0 none (level 0 only), 1 point, 2+ linear. */
    si.mipmap_mode = t->mip_filter >= 2 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.min_lod = 0.0f;
    si.max_lod = t->mip_filter ? 1000.0f : 0.0f;
    si.address_mode_u = address_mode(t->address_u);
    si.address_mode_v = address_mode(t->address_v);
    si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    if (alevel) {
        si.enable_anisotropy = true;
        si.max_anisotropy = (float)(1 << alevel);
    }
    samplers[nsamplers].key = key;
    samplers[nsamplers].s = SDL_CreateGPUSampler(dev, &si);
    return samplers[nsamplers++].s;
}

/* ── Texture cache ────────────────────────────────────────────────────────
 * Keyed by the guest data address and descriptor, validated by a hash of
 * the texel data each frame it is used, so a game that rewrites a texture
 * in place is seen. */

typedef struct gtex {
    uint32_t data, format_word, size_word;
    uint64_t hash;
    bool     uploaded;      /* the GPU copy holds data with that hash */
    uint64_t staged_in;     /* hand_over: number of the frame with an upload of it
                               (a number: frame_datas are reused, addresses repeat) */
    uint64_t last_used;
    uint32_t stable;        /* check_textures: frames its full hash has not changed */
    uint64_t sample;        /* ... and the hash of a few samples of it, the last frame */
    uint32_t w, h;
    int      bc;            /* 1-3: DXT1/3/5 kept as BC1-BC3 on the GPU, not decoded (bc_textures) */
    SDL_GPUTexture *tex;
} gtex;

static gtex textures[MAX_TEXTURES];
static int ntextures;
/* DXT1/3/5 textures go to the GPU as they are, as BC1-BC3, when it reads
 * those (desktop GPUs, and the RP6's Adreno): decoded to RGBA they were
 * four to eight times the bytes for every texel the GPU reads, on phones
 * the 3D scene's largest cost, and the decoding was CPU time. The GPU's
 * BC decoding is DXT's (S3TC), within a step of rounding in the blends.
 * MDR_BC_TEXTURES=0 decodes them on the CPU as before. */
static bool bc_textures;

/* A texture's bytes, to notice when the game rewrites them: it runs over
 * every texture in use every frame, so it has to be fast more than strong.
 * Four independent 64-bit lanes take 32 bytes a step (byte-at-a-time
 * FNV-1a cost about 300 ms a second). */
static uint64_t rotl64(uint64_t x, int r)
{
    return (x << r) | (x >> (64 - r));
}

static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    const uint64_t k = 0x9E3779B97F4A7C15ull;
    uint64_t a = k, b = k ^ 0x5bd1e995u, c = ~k, d = rotl64(k, 17), h;
    size_t i = 0;

    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        a = rotl64((a ^ w[0]) * k, 31);
        b = rotl64((b ^ w[1]) * k, 31);
        c = rotl64((c ^ w[2]) * k, 31);
        d = rotl64((d ^ w[3]) * k, 31);
    }
    h = rotl64(a, 1) ^ rotl64(b, 7) ^ rotl64(c, 12) ^ rotl64(d, 18) ^ (uint64_t)n;
    for (; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ull;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

/* ── Render targets ───────────────────────────────────────────────────────
 * A surface the game draws into (SetRenderTarget) or copies into
 * (CopyRects) lives on the GPU, keyed by its guest data address. A texture
 * over the same memory samples it from there: JSRF draws its save-menu and
 * map backgrounds and its boost blur this way. Guest memory is not written
 * back; nothing we know of reads it on the CPU. */

#define MAX_TARGETS 64

typedef struct rtarget {
    uint32_t data;            /* guest data address, 0x80000000 masked off */
    uint32_t w, h;            /* the game's size */
    uint32_t pw, ph;          /* ours: times rscale */
    SDL_GPUTexture *color, *depth, *ms;
    bool stale;
    bool depth_only;          /* a shadow map: keyed by its depth surface,
                                 single-sampled, depth readable by shaders */
    uint64_t drawn_cur, drawn_prev;     /* the last two frames (replay_frames) it was drawn to */
} rtarget;

static uint64_t replay_frames;          /* frames recorded (replay) */

/* Notes that t is drawn to in this frame. */
static void target_drawn(rtarget *t)
{
    if (t && t->drawn_cur != replay_frames) {
        t->drawn_prev = t->drawn_cur;
        t->drawn_cur = replay_frames;
    }
}

/* t (NULL: the screen) was drawn to in one of the last few frames before
 * this one, so it is drawn again soon: a draw on it can be left out while
 * its pipeline is made. One drawn first, or once (a picture made at a
 * scene's start, a line of text), would keep the hole: its pipeline is made
 * in place (HakuX does the same, facts only). */
static bool target_redrawn(const rtarget *t)
{
    return !t || (t->drawn_prev && replay_frames - t->drawn_prev <= 3);
}

static rtarget targets[MAX_TARGETS];
static int ntargets;
static bool no_shadows;     /* captures only: shadow maps read as lit */
static Uint64 texture_ns;   /* time resolving textures, for the timing log */

uint64_t mdr_gfx_take_texture_ns(void)
{
    Uint64 t = texture_ns;
    texture_ns = 0;
    return t;
}

static uint32_t phys(uint32_t data)
{
    return data & 0x7FFFFFFFu;
}

void mdr_gfx_surface_size(const mdr_surface *s, int *w, int *h)
{
    mdr_xtex_info info;

    if (!s->data) {
        *w = frame_w;
        *h = frame_h;
        return;
    }
    mdr_xtex_describe(s->format_word, s->size_word, &info);
    *w = (int)info.width;
    *h = (int)info.height;
}

static rtarget *find_target(uint32_t data, uint32_t w, uint32_t h)
{
    for (int i = 0; i < ntargets; i++)
        if (targets[i].data == phys(data) && targets[i].w == w && targets[i].h == h)
            return &targets[i];
    return NULL;
}

/* A target's textures at our size: the sampled color, depth, and with
 * multisampling the multisampled color (depth is multisampled then too). */
static bool make_target_as(Uint32 w, Uint32 h, SDL_GPUTexture **color, SDL_GPUTexture **depth,
                           SDL_GPUTexture **ms, bool depth_only)
{
    SDL_GPUTextureCreateInfo ti;
    int n = depth_only ? 1 : nsamples;

    SDL_zero(ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = w;
    ti.height = h;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    *color = SDL_CreateGPUTexture(dev, &ti);
    *ms = NULL;
    if (n > 1) {
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        ti.sample_count = sample_count;
        *ms = SDL_CreateGPUTexture(dev, &ti);
    }
    ti.format = depth_format;
    ti.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    if (depth_only)
        ti.usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.sample_count = n > 1 ? sample_count : SDL_GPU_SAMPLECOUNT_1;
    *depth = SDL_CreateGPUTexture(dev, &ti);
    if (*color && *depth && (n == 1 || *ms))
        return true;
    SDL_ReleaseGPUTexture(dev, *color);
    SDL_ReleaseGPUTexture(dev, *depth);
    SDL_ReleaseGPUTexture(dev, *ms);
    *color = *depth = *ms = NULL;
    return false;
}

static bool make_target(Uint32 w, Uint32 h, SDL_GPUTexture **color, SDL_GPUTexture **depth,
                        SDL_GPUTexture **ms)
{
    return make_target_as(w, h, color, depth, ms, false);
}

static uint32_t held_pictures;  /* pictures that kept the last complete one (the log) */
static void clear_texture(SDL_GPUTexture *t, SDL_GPUTexture *ms);

/* frame_alt at frame_color's size (MSAA off), or none. */
static void make_frame_alt(void)
{
    SDL_GPUTexture *d = NULL, *m = NULL;
    if (frame_alt)
        SDL_ReleaseGPUTexture(dev, frame_alt);
    frame_alt = NULL;
    if (!frame_color || frame_ms)
        return;
    if (!make_target((Uint32)sc(frame_w), (Uint32)sc(frame_h), &frame_alt, &d, &m))
        frame_alt = NULL;
    if (d)
        SDL_ReleaseGPUTexture(dev, d);
    if (m)
        SDL_ReleaseGPUTexture(dev, m);
    if (frame_alt)
        clear_texture(frame_alt, NULL);
}

/* Clear a new target to black, its multisampled buffer too. */
static void clear_texture(SDL_GPUTexture *t, SDL_GPUTexture *ms)
{
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUColorTargetInfo ct;

    if (!c)
        return;
    SDL_zero(ct);
    ct.texture = ms ? ms : t;
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = ms ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    ct.resolve_texture = ms ? t : NULL;
    ct.clear_color.a = 1.0f;
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(c, &ct, 1, NULL));
    SDL_SubmitGPUCommandBuffer(c);
}

/* The GPU target for a guest surface, created on first use. */
/* A color surface without memory (data 0, with a format and size): the
 * game draws depth only into it, e.g. a shadow map whose depth buffer is a
 * texture. Its color goes to a scratch target of that size, not the frame
 * (data 0 with no format is the back buffer). */
#define NO_COLOR_DATA 0x7FFFF000u

static rtarget *target_for_surface_as(const mdr_surface *s, bool depth_only);

static rtarget *target_for_surface(const mdr_surface *s)
{
    return target_for_surface_as(s, false);
}

/* With a depth surface (z data not 0), a depth-only pass gets a target of
 * its own, keyed by that surface's memory: two shadow maps of one size
 * stay apart, and a texture over the depth surface finds it. */
static rtarget *target_of(const mdr_surface *s, const mdr_surface *z)
{
    mdr_surface scratch;

    if (s->data)
        return target_for_surface(s);
    if (!s->format_word)
        return NULL;
    scratch = *s;
    if (z && z->data) {
        scratch.data = z->data;
        return target_for_surface_as(&scratch, true);
    }
    scratch.data = NO_COLOR_DATA;
    return target_for_surface(&scratch);
}

static rtarget *target_for_surface_as(const mdr_surface *s, bool depth_only)
{
    rtarget *r;
    int w, h;

    mdr_gfx_surface_size(s, &w, &h);
    if (!dev || !s->data || w <= 0 || h <= 0 || w > 4096 || h > 4096)
        return NULL;
    r = find_target(s->data, (uint32_t)w, (uint32_t)h);
    if (r)
        return r;
    /* Same memory, other size: the old surface is gone. */
    for (int i = 0; i < ntargets; i++)
        if (targets[i].data == phys(s->data)) {
            SDL_ReleaseGPUTexture(dev, targets[i].color);
            SDL_ReleaseGPUTexture(dev, targets[i].depth);
            SDL_ReleaseGPUTexture(dev, targets[i].ms);
            targets[i] = targets[--ntargets];
            break;
        }
    if (ntargets == MAX_TARGETS) {
        static bool warned;
        if (!warned) {
            warned = true;
            SDL_Log("gfx: more than %d render targets", MAX_TARGETS);
        }
        return NULL;
    }
    r = &targets[ntargets];
    memset(r, 0, sizeof *r);
    r->data = phys(s->data);
    r->w = (uint32_t)w;
    r->h = (uint32_t)h;
    r->pw = target_px(r->w, depth_only);
    r->ph = target_px(r->h, depth_only);
    r->depth_only = depth_only;
    if (!make_target_as(r->pw, r->ph, &r->color, &r->depth, &r->ms, depth_only)) {
        SDL_Log("gfx: cannot create a %ux%u render target (%s)", r->pw, r->ph, SDL_GetError());
        return NULL;
    }
    clear_texture(r->color, r->ms);
    SDL_Log("gfx: render target %ux%u at 0x%08x (%s)%s, drawn at %ux%u", r->w, r->h, r->data,
            mdr_xtex_format_name((s->format_word >> 8) & 0xFF),
            depth_only ? ", depth only: a shadow map" : "", r->pw, r->ph);
    ntargets++;
    return r;
}

/* The game thread's list of the render targets above, by key only, kept
 * the same way as they are made (target_for_surface_as, target_of): which
 * textures are targets has to be known at Swap, on the game thread, while
 * the targets themselves are made on the main thread as it replays. */
static struct { uint32_t data, w, h; bool depth_only; } tkeys[MAX_TARGETS];
static int ntkeys;

static int target_index(uint32_t data, uint32_t w, uint32_t h)
{
    for (int i = 0; i < ntkeys; i++)
        if (tkeys[i].data == phys(data) && tkeys[i].w == w && tkeys[i].h == h)
            return i;
    return -1;
}

static bool target_known(uint32_t data, uint32_t w, uint32_t h)
{
    return target_index(data, w, h) >= 0;
}

static void note_target(const mdr_surface *s, bool depth_only)
{
    int w, h, i;

    mdr_gfx_surface_size(s, &w, &h);
    if (!s->data || w <= 0 || h <= 0 || w > 4096 || h > 4096)
        return;
    i = target_index(s->data, (uint32_t)w, (uint32_t)h);
    if (i >= 0) {
        tkeys[i].depth_only = depth_only;       /* drawn now with color, or not */
        return;
    }
    for (i = 0; i < ntkeys; i++)        /* same memory, other size: the old one is gone */
        if (tkeys[i].data == phys(s->data)) {
            tkeys[i] = tkeys[--ntkeys];
            break;
        }
    if (ntkeys == MAX_TARGETS)
        return;
    tkeys[ntkeys].data = phys(s->data);
    tkeys[ntkeys].w = (uint32_t)w;
    tkeys[ntkeys].h = (uint32_t)h;
    tkeys[ntkeys].depth_only = depth_only;
    ntkeys++;
}

static void note_target_of(const mdr_surface *s, const mdr_surface *z)
{
    mdr_surface scratch;

    if (s->data) {
        note_target(s, false);
        return;
    }
    if (!s->format_word)
        return;
    scratch = *s;
    scratch.data = z && z->data ? z->data : NO_COLOR_DATA;
    note_target(&scratch, true);
}

static mdr_surface cur_depth_surface;

void mdr_gfx_set_depth(const mdr_surface *depth)
{
    cur_depth_surface = *depth;
}

void mdr_gfx_set_target(const mdr_surface *color)
{
    command *c;

    RECORDING();
    c = new_command();
    c->kind = CMD_TARGET;
    c->surf = *color;
    c->surf2 = cur_depth_surface;
    note_target_of(color, &cur_depth_surface);
}

void mdr_gfx_copy_rect(const mdr_surface *src, const mdr_surface *dst,
                       int x, int y, int w, int h, int dx, int dy)
{
    command *c;

    RECORDING();
    c = new_command();
    c->kind = CMD_COPY;
    c->surf = *src;
    c->surf2 = *dst;
    c->rect[0] = x; c->rect[1] = y; c->rect[2] = w; c->rect[3] = h;
    c->rect[4] = dx; c->rect[5] = dy;
    if (dst->data)
        note_target(dst, false);
}

typedef struct pending_upload {
    gtex    *t;
    uint32_t offset;   /* in the frame's texture transfer buffer (16-byte aligned for BC) */
    uint32_t level, w, h;
    uint32_t bytes;
} pending_upload;

#define MAX_UPLOADS 2048

/* A texture used this frame, to hash and maybe upload (check_textures). */
static struct tex_check {
    gtex          *g;
    const uint8_t *src;
    mdr_xtex_info  info;
    uint32_t       levels, bytes;
    uint64_t       hash;
    uint64_t       sample;  /* a few samples' hash (check_textures) */
    bool           skip;    /* not hashed in full this frame: stable, samples as before */
} *checks;
static uint32_t nchecks, cap_checks;

/* Find or create the GPU texture for t, and queue it for check_textures
 * the first time it is used in a frame. */
/* Tests for wrong textures (MDR_TEX_ALWAYS=1: decode and upload every
 * texture every frame, never trusting the hash; MDR_TEX_LEVEL0=1: the
 * first mip level only, as before they were all uploaded). */
static bool tex_always, tex_level0;

static tex_slot texture_for(const mdr_tex_ref *t)
{
    mdr_xtex_info info;
    const uint8_t *src;
    gtex *g = NULL;
    uint32_t levels;
    tex_slot slot = { white, 0, 0, 0 };

    if (!t->data)
        return slot;    /* white: untextured MODULATE quads show their color (menu highlights) */
    mdr_xtex_describe(t->format_word, t->size_word, &info);
    if (!info.width || !info.height || info.width > 4096 || info.height > 4096)
        return slot;
    /* A depth-only target (a shadow map) sampled as a color texture: the
     * game has put a texture in that memory since -- the title screen's
     * menu bands sit where a shadow map was, and drew as solid red, the
     * shadow map's depth read as color. The texture is in memory. */
    if (target_known(t->data, info.width, info.height) &&
        !(tkeys[target_index(t->data, info.width, info.height)].depth_only &&
          !(info.format >= 0x2A && info.format <= 0x31))) {
        slot.tex = NULL;
        slot.target_data = t->data;
        slot.target_w = info.width;
        slot.target_h = info.height;
        return slot;
    }
    if (info.format >= 0x2A && info.format <= 0x31) {
        /* Depth textures (D24S8, F24S8, D16, F16, swizzled and linear) are
         * shadow maps, compared in the shader (ff.frag, shadow_stage). One
         * that no depth-only pass drew reads as fully lit. */
        static bool noted;
        if (!noted) {
            noted = true;
            SDL_Log("gfx: depth texture (format 0x%02x) at 0x%08x sampled before any pass drew it: lit",
                    info.format, t->data);
        }
        return slot;
    }
    if (!info.known) {
        static uint32_t warned[256];
        if (!warned[info.format]++)
            SDL_Log("gfx: texture format 0x%02x not decoded yet", info.format);
    }

    for (int i = 0; i < ntextures; i++) {
        if (textures[i].data == t->data && textures[i].format_word == t->format_word &&
            textures[i].size_word == t->size_word) {
            g = &textures[i];
            break;
        }
    }
    if (g && g->last_used == frames)
        { slot.tex = g->tex; return slot; }      /* already checked this frame */
    /* The CPU view of a resource is Data | 0x80000000, as D3D computes it. */
    src = (const uint8_t *)((uintptr_t)(t->data | 0x80000000u) + g_xbox_mem_offset);
    levels = info.known && !tex_level0 ? mdr_xtex_level_count(&info) : 1;
    if (!g) {
        SDL_GPUTextureCreateInfo ti;
        if (ntextures == MAX_TEXTURES) {
            /* Full (a long session, each level's textures at addresses the
             * last level's had): the one unused longest takes this one's
             * place, if no frame still on its way to the screen uses it. */
            gtex *old = &textures[0];
            for (int i = 1; i < ntextures; i++)
                if (textures[i].last_used < old->last_used)
                    old = &textures[i];
            if (old->last_used + 8 >= frames)
                return slot;
            if (old->tex)
                SDL_ReleaseGPUTexture(dev, old->tex);
            g = old;
        } else {
            g = &textures[ntextures++];
        }
        memset(g, 0, sizeof *g);
        g->data = t->data;
        g->format_word = t->format_word;
        g->size_word = t->size_word;
        g->w = info.width;
        g->h = info.height;
        SDL_zero(ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        if (bc_textures && info.known && (g->bc = mdr_xtex_bc(&info)) != 0)
            ti.format = g->bc == 1 ? SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM : g->bc == 2
                        ? SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM : SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = info.width;
        ti.height = info.height;
        ti.layer_count_or_depth = 1;
        ti.num_levels = levels;
        g->tex = SDL_CreateGPUTexture(dev, &ti);
        if (g->bc) {
            static uint32_t n_bc;
            if (n_bc++ < 4)
                SDL_Log("gfx: texture %08x %ux%u (%u levels) kept as BC%d", t->data, info.width, info.height,
                        levels, g->bc);
        }
    }
    g->last_used = frames;
    /* Hashed with the rest of the frame's textures, on the worker threads
     * (check_textures); decoded after, if it changed. */
    checks = grow(checks, &cap_checks, nchecks + 1, sizeof *checks);
    checks[nchecks].g = g;
    checks[nchecks].src = src;
    checks[nchecks].info = info;
    checks[nchecks].levels = levels;
    {   /* the whole mip chain, so a rewrite of any level is seen */
        mdr_xtex_info last;
        uint32_t off;
        mdr_xtex_level(&info, levels - 1, &last, &off);
        checks[nchecks].bytes = info.bytes ? off + last.bytes : 0;
    }
    nchecks++;
    slot.tex = g->tex;
    return slot;
}

/* Hashed in blocks, so one large texture spreads over the workers too. */
#define HASH_BLOCK (256u * 1024u)
static struct { uint32_t check, offset, bytes; uint64_t hash; } *blocks;
static uint32_t nblocks, cap_blocks;

static void hash_blocks(void *ctx, uint32_t first, uint32_t end)
{
    (void)ctx;
    for (uint32_t i = first; i < end; i++)
        blocks[i].hash = hash_bytes(checks[blocks[i].check].src + blocks[i].offset, blocks[i].bytes);
}

/* Hash this frame's textures (in parallel: on the game thread it was a
 * large share of the frame), then decode the ones that changed into
 * *staging and note their uploads. */
/* Four samples of 1 KB across a texture's bytes (its start, thirds, end). */
static uint64_t sample_hash(const uint8_t *p, uint32_t n)
{
    uint32_t k = n < 1024 ? n : 1024;
    uint64_t h = hash_bytes(p, k);
    if (n > 4096) {
        h = rotl64(h, 23) ^ hash_bytes(p + (n / 3 & ~15u), k);
        h = rotl64(h, 23) ^ hash_bytes(p + (2 * (n / 3) & ~15u), k);
        h = rotl64(h, 23) ^ hash_bytes(p + n - k, k);
    }
    return h;
}

/* A texture whose full hash has not changed for STABLE_FRAMES frames is
 * hashed in full one frame in four (its own, staggered), and every frame
 * only four samples of it: when they change it is hashed in full at once.
 * A texture loaded over another rewrites the samples; a small change
 * inside a long-stable texture is seen within four frames. Every texture
 * every frame was hundreds of MB of the game's memory read a second
 * (the battery, on a phone). MDR_TEX_ALWAYS=1 still checks everything. */
#define STABLE_FRAMES 120

static void check_textures(uint8_t **staging, uint32_t *staging_len, uint32_t *staging_cap,
                           pending_upload *ups, int *nups)
{
    static uint32_t round;

    round++;
    nblocks = 0;
    for (uint32_t i = 0; i < nchecks; i++) {
        gtex *g = checks[i].g;
        checks[i].sample = checks[i].bytes ? sample_hash(checks[i].src, checks[i].bytes) : 0;
        checks[i].skip = g->uploaded && !tex_always && g->stable >= STABLE_FRAMES
                         && checks[i].sample == g->sample && ((round + (uint32_t)(g - textures)) & 3u) != 0;
    }
    for (uint32_t i = 0; i < nchecks; i++)
        for (uint32_t o = 0; o < checks[i].bytes && !checks[i].skip; o += HASH_BLOCK) {
            blocks = grow(blocks, &cap_blocks, nblocks + 1, sizeof *blocks);
            blocks[nblocks].check = i;
            blocks[nblocks].offset = o;
            blocks[nblocks].bytes = checks[i].bytes - o < HASH_BLOCK ? checks[i].bytes - o : HASH_BLOCK;
            nblocks++;
        }
    mdr_parallel(nblocks, 1, 4, hash_blocks, NULL);
    for (uint32_t i = 0; i < nchecks; i++)
        checks[i].hash = 0;
    for (uint32_t b = 0; b < nblocks; b++) {     /* in order, per texture */
        uint64_t *h = &checks[blocks[b].check].hash;
        *h = rotl64(*h, 23) * 0x9E3779B97F4A7C15ull ^ blocks[b].hash;
    }
    for (uint32_t i = 0; i < nchecks; i++) {
        gtex *g = checks[i].g;
        if (checks[i].skip)
            checks[i].hash = g->hash;           /* as it was */
        else if (g->uploaded && checks[i].hash == g->hash)
            g->stable += g->stable < STABLE_FRAMES;
        else
            g->stable = 0;
        g->sample = checks[i].sample;
    }
    for (uint32_t i = 0; i < nchecks; i++) {
        gtex *g = checks[i].g;
        const uint8_t *src = checks[i].src;
        mdr_xtex_info info = checks[i].info;
        uint32_t levels = checks[i].levels;
        uint64_t h = checks[i].hash;

        if ((g->uploaded && g->hash == h && !tex_always) || *nups + (int)levels > MAX_UPLOADS)
            continue;
        /* Every mip level: sampled with only level 0, distant textures
         * shimmered and looked grainy. */
        for (uint32_t l = 0; l < levels; l++) {
            mdr_xtex_info li;
            uint32_t off, need;
            mdr_xtex_level(&info, l, &li, &off);
            need = g->bc ? mdr_xtex_bc_bytes(&li) : li.width * li.height * 4;
            if (g->bc)
                *staging_len = (*staging_len + 15) & ~15u;     /* a buffer-to-image copy's alignment */
            if (*staging_len + need > *staging_cap) {
                *staging_cap = (*staging_len + need) * 2;
                *staging = SDL_realloc(*staging, *staging_cap);
            }
            if (g->bc)
                memcpy(*staging + *staging_len, src + off, need);
            else
                mdr_xtex_decode(&li, src + off, *staging + *staging_len);
            ups[*nups].t = g;
            ups[*nups].offset = *staging_len;
            ups[*nups].level = l;
            ups[*nups].w = li.width;
            ups[*nups].h = li.height;
            ups[*nups].bytes = need;
            (*nups)++;
            *staging_len += need;
        }
        g->hash = h;
        g->uploaded = true;
    }
    nchecks = 0;
}

/* ── Init ─────────────────────────────────────────────────────────────── */

static SDL_GPUShader *make_shader_sb(const uint8_t *code, size_t len, SDL_GPUShaderStage stage,
                                     Uint32 samplers_n, Uint32 uniforms_n, Uint32 storage_n)
{
    SDL_GPUShaderCreateInfo si;
    SDL_zero(si);
    si.code = code;
    si.code_size = len;
    si.entrypoint = "main";
    si.format = SDL_GPU_SHADERFORMAT_SPIRV;
    si.stage = stage;
    si.num_samplers = samplers_n;
    si.num_uniform_buffers = uniforms_n;
    si.num_storage_buffers = storage_n;
    return SDL_CreateGPUShader(dev, &si);
}

static SDL_GPUShader *make_shader(const uint8_t *code, size_t len, SDL_GPUShaderStage stage,
                                  Uint32 samplers_n, Uint32 uniforms_n)
{
    return make_shader_sb(code, len, stage, samplers_n, uniforms_n, 0);
}

static SDL_GPUShader *screen_vs, *screen_fs;

/* Render scale and samples from the settings, the samples as many as both
 * the color and the depth format take. */
static void choose_quality(void)
{
    static const SDL_GPUSampleCount counts[] = { SDL_GPU_SAMPLECOUNT_1, SDL_GPU_SAMPLECOUNT_2,
                                                 SDL_GPU_SAMPLECOUNT_4, SDL_GPU_SAMPLECOUNT_8 };
    const mdr_settings *st = mdr_settings_get();
    int want = st->msaa >= 8 ? 3 : st->msaa >= 4 ? 2 : st->msaa >= 2 ? 1 : 0;

    while (want > 0 && !(SDL_GPUTextureSupportsSampleCount(dev, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, counts[want])
                         && SDL_GPUTextureSupportsSampleCount(dev, depth_format, counts[want])))
        want--;
    rscale = (float)SDL_clamp(st->render_scale2, 2, 16) / 2.0f;
    shadow_native = st->shadow_original;
    nsamples = 1 << want;
    sample_count = counts[want];
}

/* VSync (Options > Display): the swapchain's present mode, whenever the
 * setting changes. Off falls back to Fast, Fast to On, if the display
 * cannot; benchmarks and Lossless Scaling keep their own. */
static void apply_vsync(void)
{
    static int applied = -1;
    int want = mdr_settings_get()->vsync;
#ifdef __ANDROID__
    /* A phone's compositor shows a frame per refresh at most: Fast or Off
     * only made frames never seen (interpolating, 400-650 a second on the
     * RP6's 120 Hz screen, its GPU and battery spent on them). */
    want = 0;
#endif
    static const SDL_GPUPresentMode modes[] = { SDL_GPU_PRESENTMODE_VSYNC, SDL_GPU_PRESENTMODE_MAILBOX,
                                                SDL_GPU_PRESENTMODE_IMMEDIATE };
    static const char *names[] = { "on", "fast (mailbox)", "off (immediate)" };

    if (want == applied || !have_swapchain || lsfg_on || getenv("MDR_BENCHMARK"))
        return;
    applied = want;
    for (int m = SDL_clamp(want, 0, 2); m >= 0; m--)
        if (m == 0 || SDL_WindowSupportsGPUPresentMode(dev, window, modes[m])) {
            if (SDL_SetGPUSwapchainParameters(dev, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, modes[m])) {
                SDL_Log("gfx: vsync %s", names[m]);
                return;
            }
        }
    SDL_Log("gfx: vsync stays as it was (%s)", SDL_GetError());
}

/* The frame after the gamma ramp, at our size. */
static SDL_GPUTexture *make_output(void)
{
    SDL_GPUTextureCreateInfo ti;

    SDL_zero(ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = (Uint32)sc(frame_w);
    ti.height = (Uint32)sc(frame_h);
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    return SDL_CreateGPUTexture(dev, &ti);
}

/* Draws a resolved target into its multisampled buffer: inside a target's
 * pass, so with its depth buffer and sample count, depth left alone. */
static void make_seed_pipeline(void)
{
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUColorTargetDescription ct;

    if (seed_pipeline)
        SDL_ReleaseGPUGraphicsPipeline(dev, seed_pipeline);
    seed_pipeline = NULL;
    if (nsamples == 1 || !screen_vs || !screen_fs)
        return;
    SDL_zero(ct);
    ct.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    SDL_zero(pi);
    pi.vertex_shader = screen_vs;
    pi.fragment_shader = screen_fs;
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pi.target_info.color_target_descriptions = &ct;
    pi.target_info.num_color_targets = 1;
    pi.target_info.depth_stencil_format = depth_format;
    pi.target_info.has_depth_stencil_target = true;
    pi.multisample_state.sample_count = sample_count;
    seed_pipeline = create_pipeline(&pi);
    if (!seed_pipeline)
        SDL_Log("gfx: cannot create the multisample seed pass (%s)", SDL_GetError());
}

/* The overlay changed the render scale or anti-aliasing: every target is
 * made again at the new size (their contents go; the game redraws them),
 * and the pipelines for the new sample count. */
static void apply_quality(void)
{
    float old_scale = rscale;
    int old_samples = nsamples;
    bool old_shadow = shadow_native;

    choose_quality();
    if (rscale == old_scale && nsamples == old_samples && shadow_native == old_shadow)
        return;
    SDL_WaitForGPUIdle(dev);
    for (int i = 0; i < npipelines; i++)
        SDL_ReleaseGPUGraphicsPipeline(dev, pipelines[i].p);
    npipelines = 0;
    memset(pipe_slot, 0, sizeof pipe_slot);
    pipe_gen++;                 /* the background's pipelines in the making are for the old settings */
    bg_nasked = 0;
    SDL_ReleaseGPUTexture(dev, frame_color);
    SDL_ReleaseGPUTexture(dev, frame_depth);
    SDL_ReleaseGPUTexture(dev, frame_ms);
    SDL_ReleaseGPUTexture(dev, output);
    if (!make_target((Uint32)sc(frame_w), (Uint32)sc(frame_h), &frame_color, &frame_depth,
                     &frame_ms)) {
        SDL_Log("gfx: cannot render at %gx with %d samples (%s); back to 1x, no anti-aliasing",
                (double)rscale, nsamples, SDL_GetError());
        rscale = 1.0f;
        nsamples = 1;
        sample_count = SDL_GPU_SAMPLECOUNT_1;
        make_target((Uint32)frame_w, (Uint32)frame_h, &frame_color, &frame_depth, &frame_ms);
    }
    clear_texture(frame_color, frame_ms);
    frame_stale = false;
    make_frame_alt();
    /* Each target again at the new size, kept in the list so this frame's
     * draws still find them as targets, not as textures in guest memory. */
    for (int i = 0; i < ntargets; i++) {
        rtarget *r = &targets[i];
        SDL_ReleaseGPUTexture(dev, r->color);
        SDL_ReleaseGPUTexture(dev, r->depth);
        SDL_ReleaseGPUTexture(dev, r->ms);
        r->pw = target_px(r->w, r->depth_only);
        r->ph = target_px(r->h, r->depth_only);
        r->stale = false;
        if (!make_target_as(r->pw, r->ph, &r->color, &r->depth, &r->ms, r->depth_only)) {
            targets[i--] = targets[--ntargets];
            continue;
        }
        clear_texture(r->color, r->ms);
    }
    output = make_output();
    make_seed_pipeline();
    warm_pipelines();
    SDL_Log("gfx: rendering at %gx (%dx%d), %d sample%s", (double)rscale, sc(frame_w), sc(frame_h),
            nsamples, nsamples > 1 ? "s" : "");
}

static bool init_present(void)
{
    SDL_GPUTextureCreateInfo ti;
    SDL_GPUSamplerCreateInfo si;
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUColorTargetDescription ct;
    SDL_GPUShader *pvs, *pfs;

    output = make_output();
    SDL_zero(ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = MDR_OVERLAY_W;
    ti.height = MDR_OVERLAY_H;
    overlay_tex = SDL_CreateGPUTexture(dev, &ti);
    ti.width = 256;
    ti.height = 1;
    gamma_lut = SDL_CreateGPUTexture(dev, &ti);

    SDL_zero(si);
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_NEAREST;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    nearest = SDL_CreateGPUSampler(dev, &si);
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_LINEAR;
    linear = SDL_CreateGPUSampler(dev, &si);

    pvs = make_shader(present_vert_spv, sizeof present_vert_spv, SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
    pfs = make_shader(present_frag_spv, sizeof present_frag_spv, SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
    SDL_zero(ct);
    ct.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    SDL_zero(pi);
    pi.vertex_shader = pvs;
    pi.fragment_shader = pfs;
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pi.target_info.color_target_descriptions = &ct;
    pi.target_info.num_color_targets = 1;
    present_pipeline = pvs && pfs ? create_pipeline(&pi) : NULL;
    SDL_ReleaseGPUShader(dev, pfs);
    screen_fs = make_shader(screen_frag_spv, sizeof screen_frag_spv, SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
    screen_vs = pvs;
    if (have_swapchain && screen_fs) {
        ct.format = SDL_GetGPUSwapchainTextureFormat(dev, window);
        pi.fragment_shader = screen_fs;
        screen_pipeline = create_pipeline(&pi);
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        overlay_pipeline = create_pipeline(&pi);
        /* max(caption, picture): white words show, their black goes */
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_MAX;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_MAX;
        caption_pipeline = create_pipeline(&pi);
        if (!screen_pipeline || !overlay_pipeline)
            SDL_Log("gfx: cannot create the window pass (%s)", SDL_GetError());
    }
    make_seed_pipeline();

    for (int i = 0; i < 256; i++) {     /* identity until the game sets one */
        gamma_rgba[i * 4 + 0] = gamma_rgba[i * 4 + 1] = gamma_rgba[i * 4 + 2] = (uint8_t)i;
        gamma_rgba[i * 4 + 3] = 255;
    }
    if (!output || !gamma_lut || !nearest || !present_pipeline) {
        SDL_Log("gfx: cannot create the present pass (%s)", SDL_GetError());
        return false;
    }
    return true;
}

/* The ramp as the game last set it (game thread); it goes over with the
 * next frame. */
static uint8_t game_gamma[256 * 4];
static bool game_gamma_dirty;

void mdr_gfx_set_gamma(const uint8_t ramp[768])
{
    if (getenv("MDR_GAMMA_TRACE"))
        SDL_Log("gfx: frame %llu gamma r[64]=%u r[128]=%u r[255]=%u g[128]=%u b[128]=%u",
                (unsigned long long)frames, ramp[64], ramp[128], ramp[255], ramp[256 + 128], ramp[512 + 128]);
    for (int i = 0; i < 256; i++) {
        game_gamma[i * 4 + 0] = ramp[i];
        game_gamma[i * 4 + 1] = ramp[256 + i];
        game_gamma[i * 4 + 2] = ramp[512 + i];
        game_gamma[i * 4 + 3] = 255;
    }
    game_gamma_dirty = true;
}

/* frame -> (gamma) -> output. */
static void present_pass(SDL_GPUCommandBuffer *cmd)
{
    SDL_GPUColorTargetInfo ct;
    SDL_GPUTextureSamplerBinding tsb[2];
    SDL_GPURenderPass *pass;

    if (gamma_dirty) {
        SDL_GPUTransferBufferCreateInfo tbi = { SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, sizeof gamma_rgba, 0 };
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
        SDL_GPUTextureTransferInfo src;
        SDL_GPUTextureRegion dst;
        SDL_GPUCopyPass *copy;

        memcpy(SDL_MapGPUTransferBuffer(dev, tb, false), gamma_rgba, sizeof gamma_rgba);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        copy = SDL_BeginGPUCopyPass(cmd);
        SDL_zero(src);
        src.transfer_buffer = tb;
        SDL_zero(dst);
        dst.texture = gamma_lut;
        dst.w = 256;
        dst.h = dst.d = 1;
        SDL_UploadToGPUTexture(copy, &src, &dst, true);
        SDL_EndGPUCopyPass(copy);
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        gamma_dirty = false;
    }

    SDL_zero(ct);
    ct.texture = output;
    ct.load_op = SDL_GPU_LOADOP_DONT_CARE;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    pass = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!pass)
        return;
    SDL_BindGPUGraphicsPipeline(pass, present_pipeline);
    tsb[0].texture = frame_color;
    tsb[0].sampler = nearest;
    tsb[1].texture = gamma_lut;
    tsb[1].sampler = nearest;
    SDL_BindGPUFragmentSamplers(pass, 0, tsb, 2);
    {   /* the player's picture settings (present.frag) */
        const mdr_settings *s = mdr_settings_get();
        float pic[8] = { s->picture_crt ? 1.0f : 0.0f, (float)s->pic_brightness / 100.0f,
                         (float)s->pic_contrast / 100.0f, 100.0f / (float)SDL_max(s->pic_gamma, 1),
                         (float)s->pic_saturation / 100.0f, 0.0f, 0.0f, 0.0f };
        SDL_PushGPUFragmentUniformData(cmd, 0, pic, sizeof pic);
    }
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

/* A hang where the game thread never comes back to pump window events
 * ignores F11, so a watchdog takes the thread dump itself once no frame has
 * come for 3 s, and again at 15 s (players close a frozen game quickly; a
 * long load also gets a report, which does no harm). */
static int SDLCALL watchdog(void *unused)
{
    uint64_t seen = 0;
    int still = 0;

    (void)unused;
    for (;;) {
        uint64_t now = *(volatile uint64_t *)&frames;
        SDL_Delay(1000);
        if (now != seen || paused) {
            seen = now;
            still = 0;
        } else if ((++still == 3 || still == 15) && seen > 0) {
            SDL_Log("watchdog: no frame for %d s (frame %llu), dumping threads", still,
                    (unsigned long long)seen);
            mdr_dump_threads();
            mdr_dump_guest_waits();
        }
    }
    return 0;
}

/* The game thread asks (Direct3D_CreateDevice); the main thread, which
 * owns the window, does it in mdr_gfx_main_loop. */
bool mdr_gfx_init(int width, int height)
{
    bool ok;

    if (on_main_thread())
        return init_here(width, height);
    if (dev)
        return true;
    SDL_LockMutex(q_lock);
    init_w = width;
    init_h = height;
    init_state = 1;
    SDL_BroadcastCondition(q_cond);
    while (init_state == 1)
        SDL_WaitCondition(q_cond, q_lock);
    ok = init_state == 2;
    SDL_UnlockMutex(q_lock);
    return ok;
}

static bool init_here(int width, int height)
{
    SDL_GPUTextureCreateInfo ti;
    const char *every;

    if (dev)
        return true;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        SDL_Log("gfx: no video (%s)", SDL_GetError());
        return false;
    }
#ifdef __ANDROID__
    /* a custom driver's guard, until frames are shown: before any device
     * is made (frame generation's too), so a crash there falls back */
    mdr_android_gpu_driver_device();
#endif
#ifdef MDR_HAVE_LSFG
    /* Frame generation's shaders need two Vulkan features SDL does not ask
     * for by itself; a GPU without them gets the usual device. */
    if (mdr_settings_get()->lsfg_multiplier >= 2 && !getenv("MDR_BENCHMARK"))
        dev = mdr_lsfg_create_device();
#endif
    if (!dev)
        dev = create_device();
    if (!dev) {
        SDL_Log("gfx: no GPU device (%s)", SDL_GetError());
        return false;
    }
    {
        /* Which GPU and driver: performance reports name a laptop, not its
         * graphics. */
        SDL_PropertiesID pr = SDL_GetGPUDeviceProperties(dev);
        /* AMD's proprietary driver makes the vertex interpreter's pipelines
         * very slowly (7 s each on a Radeon RX 5700 XT under Windows: a
         * 7.5 s stop in a race, 4.3 s during the logos), which get_pipeline
         * only noticed after the first: from the start there. */
        slow_pipelines = SDL_strstr(SDL_GetStringProperty(pr, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, ""),
                                    "AMD proprietary") != NULL;
        /* main.c's build time changes only when main.c is compiled again:
         * the renderer's own, for a build that changed only it */
        SDL_Log("gfx: renderer built %s %s", __DATE__, __TIME__);
        SDL_Log("gfx: GPU driver %s: %s (%s %s)", SDL_GetGPUDeviceDriver(dev),
                SDL_GetStringProperty(pr, SDL_PROP_GPU_DEVICE_NAME_STRING, "unknown GPU"),
                SDL_GetStringProperty(pr, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, "driver"),
                SDL_GetStringProperty(pr, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, "?"));
        /* Whether the GPU reads the Xbox's compressed formats itself (they are
         * decoded on the CPU into RGBA, four to eight times the bytes). */
        {
            const char *e = SDL_getenv("MDR_BC_TEXTURES");
            bc_textures = !(e && e[0] == '0');
            for (int f = 0; f < 3 && bc_textures; f++)
                bc_textures = SDL_GPUTextureSupportsFormat(dev, f == 0 ? SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM
                                                           : f == 1 ? SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM
                                                           : SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM,
                                                           SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
            SDL_Log("gfx: DXT textures %s", bc_textures ? "kept compressed on the GPU (BC1-BC3)"
                    : "decoded on the CPU");
        }
        SDL_Log("gfx: compressed textures on this GPU: BC1 %s, BC2 %s, BC3 %s",
                SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER) ? "yes" : "no",
                SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER) ? "yes" : "no",
                SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER) ? "yes" : "no");
    }
    {
        const char *e = SDL_getenv("MDR_MSAA_RESOLVE_ONLY");
#ifdef __ANDROID__
        /* adb shell setprop debug.maddashrecomp.msaa_resolve_only 0 (or 1) to
         * compare, as an app has no environment of its own to set. */
        char prop[PROP_VALUE_MAX] = "";
        __system_property_get("debug.maddashrecomp.msaa_resolve_only", prop);
        if (!e || !*e)
            e = prop;
#endif
        if (e && *e)
            msaa_resolve_only = *e == '1';
        if (msaa_resolve_only)
            SDL_Log("gfx: multisampling resolves each pass and keeps no samples (tiled GPU)");
    }
    prof_start();
    {
        const char *e = SDL_getenv("MDR_SYNC_PIPELINES");
#ifdef __ANDROID__
        pipelines_async = true;
#endif
        if (slow_pipelines)
            pipelines_async = true;
        if (e && *e)
            pipelines_async = *e == '0';    /* 0: in the background anywhere, 1: here */
    }
    {
        const char *e = SDL_getenv("MDR_FS_WAIT");
#ifdef __ANDROID__
        static char prop[PROP_VALUE_MAX];
        __system_property_get("debug.maddashrecomp.fs_wait", prop);
        if (!e || !*e)
            e = prop;
        fs_wait = mdr_android_gpu_driver_custom();
        {   /* Mali's driver never came back from the interpreters' pipelines
             * (Orta Recomp, a Mali-G57: a model left out for good), and made
             * each program's compute pipeline in 0.4-1.1 s */
            const char *gpu = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(dev),
                                                    SDL_PROP_GPU_DEVICE_NAME_STRING, "");
            if (SDL_strcasestr(gpu, "mali"))
                fs_wait = fs_no_in_place = true;
        }
#endif
        if (slow_pipelines)
            fs_wait = true;
        if (e && *e) {
            fs_wait = *e == '1';
            fs_wait_chosen = true;
        }
        if (fs_wait)
            SDL_Log("gfx: draws wait for their fragment setup's own pipeline (no interpreter's in between)%s",
                    slow_pipelines && !fs_wait_chosen ? ": this driver makes pipelines slowly" : "");
    }
    vkcache_load();             /* before any pipeline is made */

    window_thread = SDL_GetCurrentThreadID();
    SDL_AddEventWatch(background_watch, NULL);
    {   /* Where the window was last time (mdr_gfx_pump_events), if it fits
         * on a display still: else twice the game's size, centred. */
        const mdr_settings *st = mdr_settings_get();
        SDL_PropertiesID wp = SDL_CreateProperties();
        int w = st->win_w >= 320 ? st->win_w : width * 2, h = st->win_h >= 240 ? st->win_h : height * 2;
        bool placed = false;
        if (st->win_w >= 320) {
            SDL_Point c = { st->win_x + w / 2, st->win_y + h / 2 };
            SDL_DisplayID d = SDL_GetDisplayForPoint(&c);
            SDL_Rect r;
            placed = d && SDL_GetDisplayUsableBounds(d, &r) && SDL_PointInRect(&c, &r);
        }
        SDL_SetStringProperty(wp, SDL_PROP_WINDOW_CREATE_TITLE_STRING, WINDOW_TITLE);
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_X_NUMBER, placed ? st->win_x : (int)SDL_WINDOWPOS_CENTERED);
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_Y_NUMBER, placed ? st->win_y : (int)SDL_WINDOWPOS_CENTERED);
        SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
        SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, st->win_maximized);
#ifdef __ANDROID__
        SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);   /* the whole screen */
#else
        SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, st->fullscreen);
#endif
        window = SDL_CreateWindowWithProperties(wp);
        SDL_DestroyProperties(wp);
        /* In front and with the focus: a run started by the program before
         * it (src/guest/relaunch.c) came up behind or unfocused on Windows,
         * and SDL hands gamepads only to the focused window. */
        if (window) {
            mdr_set_window_icon(window);
            SDL_RaiseWindow(window);
        }
    }
    if (window && SDL_ClaimWindowForGPUDevice(dev, window))
        have_swapchain = true;
    else
        SDL_Log("gfx: rendering without a window (%s)", SDL_GetError());
#ifdef MDR_HAVE_LSFG
    if (have_swapchain && mdr_settings_get()->lsfg_multiplier >= 2 && !getenv("MDR_BENCHMARK")) {
        const mdr_settings *st = mdr_settings_get();
        char dll[MDR_PATH_MAX], cache[MDR_PATH_MAX];
        if (st->lsfg_dll[0])
            SDL_strlcpy(dll, st->lsfg_dll, sizeof dll);
        else if (!mdr_lsfg_find_dll(mdr_data_dir(), dll, sizeof dll))
            dll[0] = 0;
        snprintf(cache, sizeof cache, "%slossless_scaling/shaders.bin", mdr_data_dir());
        mdr_lsfg_configure(st->lsfg_multiplier, st->lsfg_performance);
        lsfg_on = mdr_lsfg_start(dev, dll, cache);
        SDL_Log("gfx: Lossless Scaling frame generation %s", lsfg_on ? "on" : "off, it cannot run here");
        /* Frame generation shows two to four pictures a game frame: with
         * SDL's two frames in flight they queued up ahead of the screen and
         * the mouse felt late. One is enough: each game frame already waits
         * for its generation (lsfg_show). */
        if (lsfg_on && !SDL_SetGPUAllowedFramesInFlight(dev, 1))
            SDL_Log("gfx: frames in flight stay at SDL's default (%s)", SDL_GetError());
    }
#endif
    if (have_swapchain && getenv("MDR_BENCHMARK") && atoi(getenv("MDR_BENCHMARK"))) {
        /* Not tied to the monitor's refresh, so the frame rate is the PC's. */
        SDL_GPUPresentMode m = SDL_WindowSupportsGPUPresentMode(dev, window, SDL_GPU_PRESENTMODE_IMMEDIATE)
                               ? SDL_GPU_PRESENTMODE_IMMEDIATE : SDL_GPU_PRESENTMODE_MAILBOX;
        if (SDL_WindowSupportsGPUPresentMode(dev, window, m)
                && SDL_SetGPUSwapchainParameters(dev, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, m))
            SDL_Log("gfx: benchmark: presenting %s", m == SDL_GPU_PRESENTMODE_IMMEDIATE ? "immediately" : "by mailbox");
        else
            SDL_Log("gfx: benchmark: presentation stays synchronised to the display");
    }

    vs = make_shader(ff_vert_spv, sizeof ff_vert_spv, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    fs = make_shader(ff_frag_spv, sizeof ff_frag_spv, SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 1);
    fs_ps = make_shader(ff_ps_frag_spv, sizeof ff_ps_frag_spv, SDL_GPU_SHADERSTAGE_FRAGMENT, 4, 1);
    vsh_vs = make_shader_sb(vsh_vert_spv, sizeof vsh_vert_spv, SDL_GPU_SHADERSTAGE_VERTEX, 0, 3, 5);
    if (!vsh_vs)
        SDL_Log("gfx: no GPU vertex programs (%s); they run on the CPU", SDL_GetError());
    vout_vs = make_shader_sb(vout_vert_spv, sizeof vout_vert_spv, SDL_GPU_SHADERSTAGE_VERTEX, 0, 0, 3);
    fvf_vs = make_shader_sb(fvf_vert_spv, sizeof fvf_vert_spv, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1, 2);
    if (!fvf_vs)
        SDL_Log("gfx: no GPU fixed-function vertices (%s); they run on the CPU", SDL_GetError());
    if (!vs || !fs) {
        SDL_Log("gfx: shader creation failed (%s)", SDL_GetError());
        return false;
    }

    frame_w = width;
    frame_h = height;
    /* Reversed depth wants a float buffer (its precision gathers at 0, where
     * the far end now is); otherwise the 24-bit one. */
    depth_rev = mdr_settings_get()->depth_reversed;
    {
        bool d32 = SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, SDL_GPU_TEXTURETYPE_2D,
                                                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        bool d24 = SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, SDL_GPU_TEXTURETYPE_2D,
                                                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        depth_format = (depth_rev && d32) || !d24 ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT
                                                  : SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
        if (depth_rev && !d32)
            depth_rev = false;      /* no float depth: reversing gains nothing */
        SDL_Log("gfx: depth %s, %s", depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT ? "32-bit float" : "24-bit",
                depth_rev ? "reversed" : "as the game writes it");
    }
    choose_quality();
    if (!make_target((Uint32)sc(width), (Uint32)sc(height), &frame_color, &frame_depth, &frame_ms))
        frame_color = NULL;
    make_frame_alt();

    SDL_zero(ti);
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = ti.height = 1;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    white = SDL_CreateGPUTexture(dev, &ti);
    tex_always = getenv("MDR_TEX_ALWAYS") && atoi(getenv("MDR_TEX_ALWAYS"));
    tex_level0 = getenv("MDR_TEX_LEVEL0") && atoi(getenv("MDR_TEX_LEVEL0"));
    if (tex_always || tex_level0)
        SDL_Log("gfx: texture test:%s%s", tex_always ? " every texture uploaded every frame" : "",
                tex_level0 ? " first mip level only" : "");
    if (!frame_color || !frame_depth || !white) {
        SDL_Log("gfx: cannot create the frame targets (%s)", SDL_GetError());
        return false;
    }
    {
        /* Fill the 1x1 stand-in for an unbound stage: white, so untextured
         * MODULATE quads show their color (Orta's menu highlights). */
        static const uint8_t px[4] = { 255, 255, 255, 255 };
        SDL_GPUTransferBufferCreateInfo tbi = { SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 4, 0 };
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
        SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
        SDL_GPUTextureTransferInfo src;
        SDL_GPUTextureRegion dst;
        SDL_GPUCopyPass *copy;

        memcpy(SDL_MapGPUTransferBuffer(dev, tb, false), px, 4);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        copy = SDL_BeginGPUCopyPass(c);
        SDL_zero(src);
        src.transfer_buffer = tb;
        SDL_zero(dst);
        dst.texture = white;
        dst.w = dst.h = dst.d = 1;
        SDL_UploadToGPUTexture(copy, &src, &dst, false);
        SDL_EndGPUCopyPass(copy);
        SDL_SubmitGPUCommandBuffer(c);
        SDL_ReleaseGPUTransferBuffer(dev, tb);
    }

    if (!init_present())
        return false;
    SDL_Log("gfx: rendering at %gx (%dx%d), %d sample%s", (double)rscale, sc(frame_w), sc(frame_h),
            nsamples, nsamples == 1 ? "" : "s");
    warm_pipelines();

    if (getenv("MDR_CAPTURE_SEQ") && atoi(getenv("MDR_CAPTURE_SEQ")) > 0)
        capture_seq = (uint64_t)atoi(getenv("MDR_CAPTURE_SEQ"));
    if (getenv("MDR_CAPTURE"))      /* same as F12 at that frame */
        capture_frame = (uint64_t)atoll(getenv("MDR_CAPTURE"));
    SDL_DetachThread(SDL_CreateThread(watchdog, "watchdog", NULL));
    shot_dir = getenv("MDR_SCREENSHOT");
    every = getenv("MDR_SCREENSHOT_EVERY");
    if (every && atoi(every) > 0)
        shot_every = atoi(every);
    if (getenv("MDR_SCREENSHOT_FROM"))
        shot_from = (uint64_t)atoll(getenv("MDR_SCREENSHOT_FROM"));
    return true;
}

uint64_t mdr_gfx_frame_count(void)
{
    return frames;
}

/* ── Replay ───────────────────────────────────────────────────────────── */

static SDL_GPUBuffer *prog_buf;
static Uint32 prog_buf_size;

/* A draw's vertices: the vertex buffer, or for a vertex program on the GPU
 * its streams, programs and constants. */
/* Frame interpolation (main thread): the previous game frame, when the
 * frame shown blends towards F from it, and how far (1: F as it is). */
static frame_data *P;
static bool consts_pushed;      /* push_consts: what it pushed last is bound still (no pass begun since) */
/* What replay's draws last bound and pushed in the pass begun last
 * (begin_pass clears it): a draw sets only what differs from the one
 * before. Draws in a row mostly share their pipeline, viewport, textures
 * and fragment setup; setting them all again for each was much of the main
 * thread's recording (200-500 ms a second on the RP6). */
static struct {
    SDL_GPUGraphicsPipeline *p;
    int gpu;                    /* the geometry bound (bind_geometry), -1 none */
    bool vp_set, tsb_set, ff_set, sc_set;
    SDL_GPUViewport vp;
    SDL_Rect sc;
    SDL_GPUTextureSamplerBinding tsb[4];
    mdr_ff_uniforms ff;
} rec;
static float blend;
static SDL_GPUBuffer *vout_rec_buf;   /* vout.vert's records (vout_recs_up) */
static Uint32 vout_rec_size;
static bool vout_recs_ok;       /* this picture's records went up: its draws may read them */
static bool interp_tint;    /* MDR_INTERP_TINT=1: unpaired draws magenta when blending */

static void bind_geometry(SDL_GPURenderPass *pass, int gpu, const command *c)
{
    SDL_GPUBufferBinding ib = { F->gib, 0 };
    SDL_GPUBuffer *pblob = P && P->gblob ? P->gblob : F->gblob;
    SDL_GPUBuffer *pconst = P && P->gconst ? P->gconst : F->gconst;

    if (gpu == 1) {
        SDL_GPUBuffer *sb[5] = { F->gblob, prog_buf, F->gconst, pblob, pconst };
        SDL_BindGPUVertexStorageBuffers(pass, 0, sb, 5);
    } else if (gpu == 2) {
        SDL_GPUBuffer *sb[2] = { F->gblob, pblob };
        SDL_BindGPUVertexStorageBuffers(pass, 0, sb, 2);
    } else if (gpu == 3) {      /* the vertex pre-pass's outputs, and the frame before's; the records */
        SDL_GPUBuffer *sb[3] = { F->gvout, P && P->gvout ? P->gvout : F->gvout, vout_rec_buf };
        SDL_BindGPUVertexStorageBuffers(pass, 0, sb, 3);
    } else if (gpu == 4) {      /* the pre-pass's outputs, both from this frame (vout_alt) */
        SDL_GPUBuffer *sb[3] = { F->gvout, F->gvout, vout_rec_buf };
        SDL_BindGPUVertexStorageBuffers(pass, 0, sb, 3);
    } else {
        /* From the draw's first vertex (drawn with a vertex offset taking
         * it back off the indices); slot 1 the paired draw's, or its own. */
        bool paired = P && P->gvb && c->prev_vbase >= 0;
        SDL_GPUBufferBinding vb[2] = {
            { F->gvb, c->vbase * (Uint32)sizeof(mdr_vertex) },
            { paired ? P->gvb : F->gvb, (paired ? (Uint32)c->prev_vbase : c->vbase) * (Uint32)sizeof(mdr_vertex) },
        };
        SDL_BindGPUVertexBuffers(pass, 0, vb, 2);
    }
    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
}

static SDL_GPUBuffer *ensure_buffer(SDL_GPUBuffer *b, Uint32 *size, Uint32 need, SDL_GPUBufferUsageFlags usage)
{
    SDL_GPUBufferCreateInfo bi;
    if (b && *size >= need)
        return b;
    if (b)
        SDL_ReleaseGPUBuffer(dev, b);
    *size = need * 2;
    SDL_zero(bi);
    bi.usage = usage;
    bi.size = *size;
    return SDL_CreateGPUBuffer(dev, &bi);
}

/* The target being replayed into: NULL is the frame. */
static rtarget *cur_target;

static SDL_GPUTexture *cur_color(void)
{
    return cur_target ? cur_target->color : frame_color;
}

static void cur_size(Uint32 *w, Uint32 *h)
{
    *w = cur_target ? cur_target->pw : (Uint32)sc(frame_w);
    *h = cur_target ? cur_target->ph : (Uint32)sc(frame_h);
}

static SDL_GPUTexture *snapshot(SDL_GPUCommandBuffer *cmd);

static SDL_GPURenderPass *begin_pass(SDL_GPUCommandBuffer *cmd, const command *clear)
{
    SDL_GPUColorTargetInfo ct;
    SDL_GPUDepthStencilTargetInfo dt;
    SDL_GPURenderPass *pass;
    SDL_GPUTexture *ms = cur_target ? cur_target->ms : frame_ms, *seed = NULL;
    bool *stale = cur_target ? &cur_target->stale : &frame_stale;

    consts_pushed = false;
    rec.p = NULL;
    rec.gpu = -1;
    rec.vp_set = rec.tsb_set = rec.ff_set = rec.sc_set = false;

    /* The resolved texture holds what the multisampled buffer does not:
     * draw it in first, unless this pass clears the color anyway. */
    if (ms && *stale && !(clear && (clear->clear_flags & 0xF0)))
        seed = snapshot(cmd);
    *stale = ms && msaa_resolve_only;   /* resolve-only: the samples are gone after this pass */

    SDL_zero(ct);
    ct.texture = ms ? ms : cur_color();
    ct.load_op = SDL_GPU_LOADOP_LOAD;
    ct.store_op = !ms ? SDL_GPU_STOREOP_STORE : msaa_resolve_only ? SDL_GPU_STOREOP_RESOLVE
                : SDL_GPU_STOREOP_RESOLVE_AND_STORE;
    ct.resolve_texture = ms ? cur_color() : NULL;
    if (seed && msaa_resolve_only)
        ct.load_op = SDL_GPU_LOADOP_DONT_CARE;  /* the seed covers it all */
    SDL_zero(dt);
    dt.texture = cur_target ? cur_target->depth : frame_depth;
    dt.load_op = SDL_GPU_LOADOP_LOAD;
    dt.store_op = SDL_GPU_STOREOP_STORE;
    dt.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    dt.stencil_store_op = SDL_GPU_STOREOP_STORE;
    if (clear) {
        uint32_t c = clear->clear_color;
        if (clear->clear_flags & 0xF0) {
            ct.load_op = SDL_GPU_LOADOP_CLEAR;
            ct.clear_color.r = (float)((c >> 16) & 0xFF) / 255.0f;
            ct.clear_color.g = (float)((c >> 8) & 0xFF) / 255.0f;
            ct.clear_color.b = (float)(c & 0xFF) / 255.0f;
            ct.clear_color.a = (float)(c >> 24) / 255.0f;
        }
        if (clear->clear_flags & 1) {
            dt.load_op = SDL_GPU_LOADOP_CLEAR;
            dt.clear_depth = depth_rev ? 1.0f - clear->clear_z : clear->clear_z;
        }
        if (clear->clear_flags & 2) {
            dt.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
            dt.clear_stencil = (Uint8)clear->clear_stencil;
        }
    }
    pass = SDL_BeginGPURenderPass(cmd, &ct, 1, &dt);
    n_passes++;
    n_seeds += seed != NULL;
    if (pass && seed && seed_pipeline) {
        SDL_GPUTextureSamplerBinding tsb = { seed, nearest };
        float params[4] = { 0, 0, 0, 0 };
        SDL_BindGPUGraphicsPipeline(pass, seed_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0, &tsb, 1);
        SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof params);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    }
    return pass;
}

static bool is_3d(const frame_data *f, const command *c);
static bool draw_corners(const frame_data *f, const command *c, float out[8]);

/* ── Bloom ────────────────────────────────────────────────────────────────
 * Picture > Bloom (Low, High): the bright parts of the scene, blurred and
 * added back, run right after the frame's last 3D draw on the target it
 * went to. Orta draws its scene into a target of its own and copies that
 * onto the screen before the HUD, so the HUD, menus, text and our overlay
 * come after it and stay as they are. Off, nothing here is made or run:
 * the textures, shader and pipelines appear the first time it is used. */
static SDL_GPUShader *bloom_fs;
static SDL_GPUGraphicsPipeline *bloom_pipe;          /* modes 0 and 1: into a bloom texture */
static SDL_GPUGraphicsPipeline *bloom_add[4];        /* mode 2, by log2 of the target's samples */
static SDL_GPUTexture *bloom_tex[2];
static Uint32 bloom_w, bloom_h;
static bool bloom_failed;

static SDL_GPUGraphicsPipeline *bloom_pipeline(int samples_log2, bool add)
{
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUColorTargetDescription ct;

    SDL_zero(ct);
    ct.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    if (add) {
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        ct.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    }
    SDL_zero(pi);
    pi.vertex_shader = screen_vs;
    pi.fragment_shader = bloom_fs;
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pi.target_info.color_target_descriptions = &ct;
    pi.target_info.num_color_targets = 1;
    pi.multisample_state.sample_count = (SDL_GPUSampleCount)samples_log2;
    return create_pipeline(&pi);
}

/* One full-screen draw of the bloom shader into dst. */
static void bloom_draw(SDL_GPUCommandBuffer *cmd, SDL_GPUGraphicsPipeline *p, SDL_GPUTexture *dst,
                       SDL_GPUTexture *resolve, SDL_GPUTexture *src, const float params[4], bool load)
{
    SDL_GPUColorTargetInfo ct;
    SDL_GPUTextureSamplerBinding tsb = { src, linear };
    SDL_GPURenderPass *pass;

    SDL_zero(ct);
    ct.texture = dst;
    ct.load_op = load ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE;
    ct.store_op = resolve ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    ct.resolve_texture = resolve;
    pass = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!pass)
        return;
    SDL_BindGPUGraphicsPipeline(pass, p);
    SDL_BindGPUFragmentSamplers(pass, 0, &tsb, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, params, 4 * sizeof(float));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

/* On the current target, between passes. */
static void bloom_pass(SDL_GPUCommandBuffer *cmd, int level)
{
    SDL_GPUTexture *color = cur_color(), *ms = cur_target ? cur_target->ms : frame_ms;
    Uint32 w, h, bw, bh;
    if (msaa_resolve_only)
        ms = NULL;      /* the samples are not kept: added into the resolved picture, which seeds the next pass */
    int samples_log2 = ms ? (nsamples >= 8 ? 3 : nsamples >= 4 ? 2 : nsamples >= 2 ? 1 : 0) : 0;
    /* The same glow at two strengths, around the bright lights (Orta's
     * picture is dark: half of an episode 1 frame is under 20 of 255).
     * High 0.4, Low 0.2, by the player's eye. */
    float threshold = 0.60f, strength = level >= 2 ? 0.4f : 0.2f;
    int rounds = 1;

    if (bloom_failed || !color || !screen_vs || (cur_target && cur_target->depth_only))
        return;
    if (!bloom_fs) {
        bloom_fs = make_shader(bloom_frag_spv, sizeof bloom_frag_spv, SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
        bloom_pipe = bloom_fs ? bloom_pipeline(0, false) : NULL;
        if (!bloom_pipe) {
            SDL_Log("gfx: no bloom (%s)", SDL_GetError());
            bloom_failed = true;
            return;
        }
    }
    if (!bloom_add[samples_log2] && !(bloom_add[samples_log2] = bloom_pipeline(samples_log2, true))) {
        SDL_Log("gfx: no bloom at %d samples (%s)", 1 << samples_log2, SDL_GetError());
        bloom_failed = true;
        return;
    }
    cur_size(&w, &h);
    bw = SDL_max(w / 4, 1u);
    bh = SDL_max(h / 4, 1u);
    if (!bloom_tex[0] || bloom_w != bw || bloom_h != bh) {
        SDL_GPUTextureCreateInfo ti;
        SDL_zero(ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = bw;
        ti.height = bh;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        for (int i = 0; i < 2; i++) {
            if (bloom_tex[i])
                SDL_ReleaseGPUTexture(dev, bloom_tex[i]);
            bloom_tex[i] = SDL_CreateGPUTexture(dev, &ti);
        }
        bloom_w = bw;
        bloom_h = bh;
        if (!bloom_tex[0] || !bloom_tex[1])
            return;
    }
    {
        float bright[4] = { 0.0f, threshold, 0.0f, 0.0f };
        float across[4] = { 1.0f, 0.0f, 1.0f / (float)bw, 0.0f };
        float down[4] = { 1.0f, 0.0f, 0.0f, 1.0f / (float)bh };
        float add[4] = { 2.0f, strength, 0.0f, 0.0f };

        bloom_draw(cmd, bloom_pipe, bloom_tex[0], NULL, color, bright, false);
        for (int r = 0; r < rounds; r++) {
            if (r) {        /* wider: the second round takes every other texel */
                across[2] *= 2.0f;
                down[3] *= 2.0f;
            }
            bloom_draw(cmd, bloom_pipe, bloom_tex[1], NULL, bloom_tex[0], across, false);
            bloom_draw(cmd, bloom_pipe, bloom_tex[0], NULL, bloom_tex[1], down, false);
        }
        /* Added into what the game's next draws there continue on: the
         * multisampled buffer (resolved again here), else the target. */
        bloom_draw(cmd, bloom_add[samples_log2], ms ? ms : color, ms ? color : NULL, bloom_tex[0], add, true);
    }
}

static void log_command(uint32_t i, const command *c, SDL_GPUTexture *const *tex)
{
    const mdr_draw *d = &c->draw;

    if (c->kind == CMD_CLEAR) {
        SDL_Log("capture: %u clear flags %x color %08x", i, c->clear_flags, c->clear_color);
        return;
    }
    if (c->kind == CMD_TARGET) {
        SDL_Log("capture: %u target data %08x format %08x size %08x", i, c->surf.data,
                c->surf.format_word, c->surf.size_word);
        return;
    }
    if (c->kind == CMD_COPY) {
        SDL_Log("capture: %u copy %08x -> %08x (%d,%d %dx%d) at %d,%d", i, c->surf.data, c->surf2.data,
                c->rect[0], c->rect[1], c->rect[2], c->rect[3], c->rect[4], c->rect[5]);
        return;
    }
    SDL_Log("capture: %u draw %u idx topo %u blend %u %x/%x op %x z %u/%u/%x cull %u bias %g "
            "vp %.0f,%.0f %.0fx%.0f ps %d final %08x %08x atest %d/%x/%d spec %d fog %d/%d %g-%g/%g %.2f,%.2f,%.2f",
            i, c->index_count, d->ps.topology, d->ps.blend_enable, d->ps.src_blend, d->ps.dst_blend,
            d->ps.blend_op, d->ps.z_enable, d->ps.z_write, d->ps.z_func, d->ps.cull, d->ps.depth_bias,
            d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3],
            d->ff.ps_final[2] & 0xFF, d->ff.ps_final[0], d->ff.ps_final[1],
            d->ff.alpha_test[0], d->ff.alpha_test[1], d->ff.alpha_test[2], d->ff.alpha_test[3],
            d->ff.fog_mode[0], d->ff.fog_mode[1], d->ff.fog_params[0], d->ff.fog_params[1], d->ff.fog_params[2],
            d->ff.fog_color[0], d->ff.fog_color[1], d->ff.fog_color[2]);
    SDL_Log("capture:     drawn from 0x%08x, 0x%08x, 0x%08x; color write %08x", d->caller[0], d->caller[1],
            d->caller[2], d->ps.color_write);
    if (c->fvf >= 0) {  /* its matrices: world, and world * view * projection */
        const mdr_fvf_uniforms *u = &F->fvf_us[c->fvf];
        SDL_Log("capture:     world %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f",
                u->world[0], u->world[1], u->world[2], u->world[3], u->world[4], u->world[5], u->world[6],
                u->world[7], u->world[8], u->world[9], u->world[10], u->world[11], u->world[12], u->world[13],
                u->world[14], u->world[15]);
        SDL_Log("capture:     wvp %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f",
                u->wvp[0], u->wvp[1], u->wvp[2], u->wvp[3], u->wvp[4], u->wvp[5], u->wvp[6], u->wvp[7], u->wvp[8],
                u->wvp[9], u->wvp[10], u->wvp[11], u->wvp[12], u->wvp[13], u->wvp[14], u->wvp[15]);
    }
    {   /* how it interpolates: kind, vertices, paired with which of the frame before, its corners */
        float b4[8];
        bool corners = draw_corners(F, c, b4);
        char prog[48] = "";
        if (c->vsh)     /* its program, and the paired one's when another */
            snprintf(prog, sizeof prog, " program %x%s", (unsigned)c->vu.info[0],
                     !c->unpaired && P && c->pair_prev < P->ncmds && P->cmds[c->pair_prev].vsh &&
                     P->cmds[c->pair_prev].vu.info[0] != c->vu.info[0] ? " (was another)" : "");
        SDL_Log("capture:     interp %s%s nv %u %s %s %u, tex0 %08x%s, corners %.1f,%.1f,%.1f,%.1f - %.1f,%.1f,%.1f,%.1f",
                c->vsh ? "vsh" : c->fvf >= 0 ? "fvf" : "cpu", prog, c->id_nv, is_3d(F, c) ? "3d" : "2d",
                c->unpaired ? "unpaired" : "paired with", c->unpaired ? 0u : c->pair_prev, (unsigned)d->tex[0].data,
                F->tex[i * 4].target_data ? " (a render target)" : "",
                corners ? b4[0] : 0.0f, corners ? b4[1] : 0.0f, corners ? b4[2] : 0.0f, corners ? b4[3] : 0.0f,
                corners ? b4[4] : 0.0f, corners ? b4[5] : 0.0f, corners ? b4[6] : 0.0f, corners ? b4[7] : 0.0f);
    }
    SDL_Log("capture:     vs %08x lighting %u colorvertex %u sources %04x ambient %08x "
            "material %08x/%08x/%08x lights %u", d->vertex_info[0], d->vertex_info[1], d->vertex_info[2] & 0xFF,
            d->vertex_info[3], d->vertex_info[4], d->vertex_info[5], d->vertex_info[6], d->vertex_info[7],
            d->vertex_info[2] >> 8);
    if (d->ff.ps_final[2] & 0xFF) {
        /* The pixel shader in full: texture modes, then each combiner stage's
         * RGB and alpha inputs and outputs with its two constants. */
        SDL_Log("capture:     ps modes %08x flags %08x fc0 %.2f,%.2f,%.2f,%.2f fc1 %.2f,%.2f,%.2f,%.2f",
                d->ff.ps_final[3], d->ff.ps_final[2], d->ff.ps_fc0[0], d->ff.ps_fc0[1], d->ff.ps_fc0[2],
                d->ff.ps_fc0[3], d->ff.ps_fc1[0], d->ff.ps_fc1[1], d->ff.ps_fc1[2], d->ff.ps_fc1[3]);
        for (int k = 0; k < (d->ff.ps_final[2] & 0xFF) && k < 8; k++)
            SDL_Log("capture:     ps %d rgb %08x>%08x a %08x>%08x c0 %.2f,%.2f,%.2f,%.2f c1 %.2f,%.2f,%.2f,%.2f",
                    k, d->ff.ps_rgb_in[k], d->ff.ps_rgb_out[k], d->ff.ps_a_in[k], d->ff.ps_a_out[k],
                    d->ff.ps_c0[k][0], d->ff.ps_c0[k][1], d->ff.ps_c0[k][2], d->ff.ps_c0[k][3],
                    d->ff.ps_c1[k][0], d->ff.ps_c1[k][1], d->ff.ps_c1[k][2], d->ff.ps_c1[k][3]);
    }
    if (d->ps.stencil_enable)
        SDL_Log("capture:     stencil func %x ref %u mask %x/%x ops %x %x %x", d->ps.stencil_func, d->stencil_ref,
                d->ps.stencil_mask, d->ps.stencil_write_mask, d->ps.stencil_fail, d->ps.stencil_zfail,
                d->ps.stencil_pass);
    for (int s = 0; s < 4; s++) {
        const mdr_tex_ref *t = &d->tex[s];
        mdr_xtex_info ti;
        const char *what = "";

        if (!t->data && d->ff.color_op[s][0] <= 1)
            continue;
        mdr_xtex_describe(t->format_word, t->size_word, &ti);
        if (tex[s] == white)
            what = t->data ? " (WHITE: no usable texture)" : " (none)";
        else if (find_target(t->data, ti.width, ti.height))
            what = " (render target)";
        SDL_Log("capture:     stage %d cop %d %x %x %x aop %d %x %x %x tex %08x fmt %08x size %08x %s %ux%u%s",
                s, d->ff.color_op[s][0], d->ff.color_op[s][1], d->ff.color_op[s][2], d->ff.color_op[s][3],
                d->ff.alpha_op[s][0], d->ff.alpha_op[s][1], d->ff.alpha_op[s][2], d->ff.alpha_op[s][3],
                t->data, t->format_word, t->size_word, mdr_xtex_format_name(ti.format), ti.width, ti.height,
                what);
    }
    if (c->vsh)
        SDL_Log("capture:     vertex program on the GPU: %d instructions at %d, constants at %d%s",
                c->vu.info[1], c->vu.info[0], c->vu.info[2], c->has_cpu ? "; the CPU's vertices:" : "");
    if (c->fvf >= 0) {
        const mdr_fvf_uniforms *u = &F->fvf_us[c->fvf];
        SDL_Log("capture:     fixed-function vertices on the GPU: flags %x, %d lights%s",
                u->layout0[2], u->light_info[0], c->has_cpu ? "; the CPU's vertices:" : "");
        /* The first vertex as the game wrote it: position, colors. */
        if ((uint32_t)u->layout0[0] + (uint32_t)u->layout0[1] <= F->nblob && u->layout0[1] >= 16) {
            const uint8_t *v = F->blob + u->layout0[0];
            float p[4];
            uint32_t dif = 0, spe = 0;
            memcpy(p, v, 16);
            if (u->layout0[2] & MDR_FVF_DIFFUSE)
                memcpy(&dif, v + u->offs[1], 4);
            if (u->layout0[2] & MDR_FVF_SPECULAR)
                memcpy(&spe, v + u->offs[2], 4);
            SDL_Log("capture:     v0 raw %.3f %.3f %.3f %.3f diffuse %08x specular %08x, %u vertices",
                    p[0], p[1], p[2], p[3], dif, spe, c->id_nv);
        }
    }
    for (uint32_t k = 0; k < 3 && k < c->index_count && ((!c->vsh && c->fvf < 0) || c->has_cpu); k++) {
        const mdr_vertex *v = &F->verts[F->indices[c->first_index + k]];
        SDL_Log("capture:     v pos %.3f %.3f %.3f %.3f d %08x s %08x t0 %.3f %.3f %.3f %.3f "
                "t1 %.3f %.3f %.3f %.3f fog %.2f",
                v->pos[0], v->pos[1], v->pos[2], v->pos[3], v->diffuse, v->specular, v->tc[0][0], v->tc[0][1],
                v->tc[0][2], v->tc[0][3], v->tc[1][0], v->tc[1][1], v->tc[1][2], v->tc[1][3], v->fog);
    }
    /* Each distinct guest texture once, as decoded. */
    for (int s = 0; s < 4; s++) {
        static uint32_t dumped[512];
        static int ndumped;
        const mdr_tex_ref *t = &d->tex[s];
        mdr_xtex_info ti;
        uint8_t *rgba;
        int k;

        if (!t->data || tex[s] == white)
            continue;
        for (k = 0; k < ndumped && dumped[k] != t->data; k++)
            ;
        if (k < ndumped || ndumped == 512)
            continue;
        dumped[ndumped++] = t->data;
        mdr_xtex_describe(t->format_word, t->size_word, &ti);
        if (find_target(t->data, ti.width, ti.height) || !ti.known)
            continue;
        rgba = SDL_malloc((size_t)ti.width * ti.height * 4);
        if (rgba) {
            char path[64];
            SDL_Surface *sf;
            mdr_xtex_decode(&ti, (const uint8_t *)((uintptr_t)(t->data | 0x80000000u) + g_xbox_mem_offset), rgba);
            sf = SDL_CreateSurfaceFrom((int)ti.width, (int)ti.height, SDL_PIXELFORMAT_ABGR8888, rgba,
                                       (int)ti.width * 4);
            snprintf(path, sizeof path, "capture_tex_%08x.bmp", t->data);
            if (sf) {
                SDL_SaveBMP(sf, path);
                SDL_DestroySurface(sf);
            }
            SDL_free(rgba);
        }
    }
}

/* A copy of the current target, for draws that sample it. */
static SDL_GPUTexture *snapshot(SDL_GPUCommandBuffer *cmd)
{
    static SDL_GPUTexture *tex;
    static Uint32 tw, th;
    SDL_GPUTextureLocation src, dst;
    SDL_GPUCopyPass *copy;
    Uint32 w, h;

    cur_size(&w, &h);
    if (!tex || tw != w || th != h) {
        SDL_GPUTextureCreateInfo ti;
        if (tex)
            SDL_ReleaseGPUTexture(dev, tex);
        SDL_zero(ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = w;
        ti.height = h;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        tex = SDL_CreateGPUTexture(dev, &ti);
        tw = w;
        th = h;
    }
    if (!tex)
        return white;
    n_snapshots++;
    SDL_zero(src);
    src.texture = cur_color();
    SDL_zero(dst);
    dst.texture = tex;
    copy = SDL_BeginGPUCopyPass(cmd);
    SDL_CopyGPUTextureToTexture(copy, &src, &dst, w, h, 1, false);
    SDL_EndGPUCopyPass(copy);
    return tex;
}

/* CopyRects: a rectangle from one surface to another, clipped to both. */
static void copy_rect(SDL_GPUCommandBuffer *cmd, const command *c)
{
    rtarget *rs = c->surf.data ? target_for_surface(&c->surf) : NULL;
    rtarget *rd = c->surf2.data ? target_for_surface(&c->surf2) : NULL;
    SDL_GPUTexture *ts = rs ? rs->color : frame_color, *td = rd ? rd->color : frame_color;
    int sw = rs ? (int)rs->pw : sc(frame_w), sh = rs ? (int)rs->ph : sc(frame_h);
    int dw = rd ? (int)rd->pw : sc(frame_w), dh = rd ? (int)rd->ph : sc(frame_h);
    /* Both edges scaled and rounded, so neighbouring copies still meet at
     * a fractional scale; each side by its own target's scale (a shadow map
     * may be at the game's size). */
    float ssx = rs ? (float)rs->pw / (float)rs->w : rscale, ssy = rs ? (float)rs->ph / (float)rs->h : rscale;
    float dsx = rd ? (float)rd->pw / (float)rd->w : rscale, dsy = rd ? (float)rd->ph / (float)rd->h : rscale;
    int x = (int)lroundf(c->rect[0] * ssx), y = (int)lroundf(c->rect[1] * ssy);
    int w = (int)lroundf((c->rect[0] + c->rect[2]) * ssx) - x, h = (int)lroundf((c->rect[1] + c->rect[3]) * ssy) - y;
    int dx = (int)lroundf(c->rect[4] * dsx), dy = (int)lroundf(c->rect[5] * dsy);
    SDL_GPUTextureLocation src, dst;
    SDL_GPUCopyPass *copy;

    if ((c->surf.data && !rs) || (c->surf2.data && !rd) || ts == td)
        return;
    if (x < 0) { dx -= x; w += x; x = 0; }
    if (y < 0) { dy -= y; h += y; y = 0; }
    if (dx < 0) { x -= dx; w += dx; dx = 0; }
    if (dy < 0) { y -= dy; h += dy; dy = 0; }
    w = SDL_min(w, SDL_min(sw - x, dw - dx));
    h = SDL_min(h, SDL_min(sh - y, dh - dy));
    if (w <= 0 || h <= 0)
        return;
    SDL_zero(src);
    src.texture = ts;
    src.x = (Uint32)x;
    src.y = (Uint32)y;
    SDL_zero(dst);
    dst.texture = td;
    dst.x = (Uint32)dx;
    dst.y = (Uint32)dy;
    copy = SDL_BeginGPUCopyPass(cmd);
    SDL_CopyGPUTextureToTexture(copy, &src, &dst, (Uint32)w, (Uint32)h, 1, false);
    SDL_EndGPUCopyPass(copy);
    n_copies++;
    if (rd)
        rd->stale = rd->ms != NULL;
    else
        frame_stale = frame_ms != NULL;
}

/* MDR_CAPTURE_STEP=n: at the capture frame, also save the target being
 * drawn to after every n commands (capture_<frame>_<count>.bmp), to find the
 * draw that goes wrong. The frame is replayed once per image. */
static uint32_t replay_limit = UINT32_MAX;

/* A stage's texture, as the game thread resolved it: render targets are
 * looked up here, where they are made. */
static SDL_GPUTexture *slot_texture(const tex_slot *t)
{
    rtarget *r;

    if (t->tex || !t->target_w)
        return t->tex ? t->tex : white;
    r = find_target(t->target_data, t->target_w, t->target_h);
    if (!r)
        return white;
    return r->depth_only ? (no_shadows ? white : r->depth) : r->color;
}

/* The frame's vertices, indices, streams, constants (and any new programs
 * and changed texels) to the GPU, once. */
/* ── The vertex pre-pass ─────────────────────────────────────────────────
 * Each vertex-program draw's vertices run through its program once a game
 * frame, on a compute shader of the program's own (vsh.vert built with
 * MDR_VSH_COMPUTE), the outputs written to the frame's gvout; the draws
 * then only read them (vout.vert) -- the frame shown, and each frame
 * interpolated between it and the next (with its partner's outputs). Before,
 * every frame shown ran every program again, and blending ran it on both
 * frames' inputs: on the RP6 interpolating at 120 Hz the scene's vertex
 * work was most of an 8.3 ms frame. One compute pipeline a program (not a
 * graphics pipeline a program and render state), made on a thread of its
 * own; until a program's is made its draws go as before. One dispatch a
 * program, not a draw: each draw's record (vout_job) and each workgroup's
 * draw go up once a frame, and the constants are read from the frame's
 * own buffer (gconst) -- a dispatch a draw, each pushing its 3 KiB of
 * constants, cost the RP6 3-4 ms a game frame in Tiki Village's busy
 * stretches (1100 draws). MDR_VOUT=0
 * (Android: setprop debug.maddashrecomp.vout 0, read again every 5 s) turns
 * it off. */
#define COMP_SLOTS 1024
typedef struct { uint64_t vkey; int state; SDL_GPUComputePipeline *p; const uint32_t *spv; size_t bytes; }
        comp_prog;              /* state: 0 asked, 1 to make, 2 made, -1 none */
static comp_prog comps[COMP_SLOTS];
static SDL_Mutex *comp_lock;
static SDL_Condition *comp_wake;
static SDL_Thread *comp_thread;

static bool vout_on(void)
{
    static bool on = true;
    static Uint64 next;
    Uint64 now = SDL_GetTicksNS();
    if (now >= next) {
        const char *e = SDL_getenv("MDR_VOUT");
        bool was = on;
#ifdef __ANDROID__
        static char prop[PROP_VALUE_MAX];
        prop[0] = 0;
        __system_property_get("debug.maddashrecomp.vout", prop);
        if (!e || !*e)
            e = prop;
#endif
        on = !(e && *e == '0');
        next = now + 5000000000ull;
        if (on != was)
            SDL_Log("gfx: vertex pre-pass %s", on ? "on" : "off (MDR_VOUT=0)");
    }
    return on && vout_vs;
}

static int SDLCALL comp_main(void *unused)
{
    (void)unused;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    SDL_LockMutex(comp_lock);
    for (;;) {
        comp_prog *c = NULL;
        SDL_GPUComputePipelineCreateInfo ci;
        SDL_GPUComputePipeline *p;
        Uint64 t0;
        for (uint32_t i = 0; i < COMP_SLOTS && !c; i++)
            if (comps[i].state == 1)
                c = &comps[i];
        if (!c) {
            SDL_WaitCondition(comp_wake, comp_lock);
            continue;
        }
        SDL_zero(ci);
        ci.code = (const Uint8 *)c->spv;
        ci.code_size = c->bytes;
        ci.entrypoint = "main";
        ci.format = SDL_GPU_SHADERFORMAT_SPIRV;
        ci.num_readonly_storage_buffers = 5;   /* streams, draws, workgroups, constants, the frame before's */
        ci.num_readwrite_storage_buffers = 1;
        ci.num_uniform_buffers = 1;
        ci.threadcount_x = 64;
        ci.threadcount_y = 1;
        ci.threadcount_z = 1;
        SDL_UnlockMutex(comp_lock);
        t0 = SDL_GetTicksNS();
        SDL_LockRWLockForReading(vkcache_lock);    /* see create_pipeline */
        p = SDL_CreateGPUComputePipeline(dev, &ci);
        SDL_UnlockRWLock(vkcache_lock);
        if (p) {                /* into the driver's cache too: saved when none for a while */
            vkcache_adds++;
            vkcache_last_add_ns = SDL_GetTicksNS();
        }
        if (!p)
            SDL_Log("gfx: vertex program %016llx: no compute pipeline (%s)", (unsigned long long)c->vkey,
                    SDL_GetError());
        else if (SDL_GetTicksNS() - t0 > 250000000ull)
            SDL_Log("gfx: a program's compute pipeline took %.0f ms to make", (double)(SDL_GetTicksNS() - t0) / 1e6);
        SDL_LockMutex(comp_lock);
        c->p = p;
        c->state = p ? 2 : -1;
    }
    return 0;
}

/* The program's compute pipeline (render thread), asked for the first time
 * it is wanted: NULL until made. *state: as comp_prog's. */
static SDL_GPUComputePipeline *comp_of(uint64_t vkey, const uint32_t *code, uint32_t count, int *state)
{
    uint32_t h = (uint32_t)(vkey ^ vkey >> 32) % COMP_SLOTS;
    comp_prog *c = NULL;
    SDL_GPUComputePipeline *p = NULL;

    *state = -1;
    if (!comp_thread) {
        static bool tried;
        if (tried)
            return NULL;
        tried = true;
        comp_lock = SDL_CreateMutex();
        comp_wake = SDL_CreateCondition();
        if (comp_lock && comp_wake)
            comp_thread = SDL_CreateThread(comp_main, "vout", NULL);
        if (!comp_thread)
            return NULL;
    }
    SDL_LockMutex(comp_lock);
    for (uint32_t n = 0; n < COMP_SLOTS; n++, h = (h + 1) % COMP_SLOTS)
        if (comps[h].vkey == vkey || !comps[h].vkey) {
            c = &comps[h];
            break;
        }
    if (c && !c->vkey) {
        c->vkey = vkey;
        c->state = 0;
    }
    if (c && c->state == 0 && code) {
        const uint32_t *spv;
        size_t bytes;
        int st = mdr_vsh_comp_get(vkey, code, count, &spv, &bytes);
        if (st == 1) {
            c->spv = spv;
            c->bytes = bytes;
            c->state = 1;
            SDL_SignalCondition(comp_wake);
        } else if (st < 0) {
            c->state = -1;
        }
    }
    if (c) {
        *state = c->state;
        p = c->state == 2 ? c->p : NULL;
    }
    SDL_UnlockMutex(comp_lock);
    return p;
}

/* One draw for the pre-pass (vsh.vert's Job, std430: 320 bytes). */
typedef struct {
    int32_t info[4];            /* constant base, 1: the frame before's constants, first workgroup, reversed depth */
    int32_t inputs[16][4];
    float   scale[4], offset[4];
    int32_t interp[4];          /* vertex count, where its outputs start, 0, 0 */
} vout_job;

static int vout_job_order(const void *a, const void *b)
{
    const struct vout_sort { uintptr_t p; uint32_t k; } *x = a, *y = b;
    if (x->p != y->p)
        return x->p < y->p ? -1 : 1;
    return x->k < y->k ? -1 : x->k > y->k;
}

static void vout_prepass(SDL_GPUCommandBuffer *cmd)
{
    static struct { uint32_t cmd; SDL_GPUComputePipeline *p; bool alt; } *jobs;
    static struct vout_sort { uintptr_t p; uint32_t k; } *order;
    static vout_job *recs;
    static uint32_t *groups;
    static uint32_t cap_jobs, cap_order, cap_recs, cap_groups;
    uint32_t njobs = 0, total = 0, ngroups = 0;
    SDL_GPUComputePass *pass;

    if (!vout_on() || !F->gblob || !F->gconst)
        return;
    for (uint32_t i = 0; i < F->ncmds; i++) {
        command *c = &F->cmds[i];
        uint64_t vkey;
        SDL_GPUComputePipeline *p;
        int st;
        if (c->kind != CMD_DRAW || !c->vsh || !c->vout_n || c->vu.info[0] < 0 || c->vu.info[2] < 0
            || (uint32_t)c->vu.info[2] + 192 > F->nvconsts)
            continue;
        vkey = spec_key_of(F->progs, F->nprogs, c->vu.info[0], (uint32_t)c->vu.info[1]);
        if (!vkey)
            continue;
        /* The code only to ask for its compute shader: this frame's copy
         * of the programs can be older than the program (spec_key_of). */
        p = comp_of(vkey, (uint64_t)c->vu.info[0] * 4 + (uint64_t)c->vu.info[1] * 8 <= F->nprogs
                          ? F->progs + (size_t)c->vu.info[0] * 4 : NULL, (uint32_t)c->vu.info[1], &st);
        if (!p)
            continue;
        jobs = grow(jobs, &cap_jobs, njobs + 2, sizeof *jobs);
        jobs[njobs].cmd = i;
        jobs[njobs].p = p;
        jobs[njobs].alt = false;
        njobs++;
        c->vout_base = (int32_t)total;
        total += c->vout_n;
        /* Blended by its constants alone (pair_constants): again on the
         * frame before's constants and viewport, the two outputs blended
         * vertex by vertex where it is drawn (its own vertices both
         * times). Not for the frame blended from made late (F is P). */
        if (c->consts_only && P && P != F && P->gconst && c->vu.interp[0] >= 0
            && (uint32_t)c->vu.interp[0] + 192 <= P->nvconsts) {
            jobs[njobs].cmd = i;
            jobs[njobs].p = p;
            jobs[njobs].alt = true;
            njobs++;
            c->vout_alt = (int32_t)total;
            total += c->vout_n;
        }
    }
    if (!njobs)
        return;

    /* The draws by program (each program's in their order), each 64
     * vertices a workgroup: one dispatch a program. Where each draw's
     * outputs go was settled above, in the frame's order. */
    order = grow(order, &cap_order, njobs, sizeof *order);
    recs = grow(recs, &cap_recs, njobs, sizeof *recs);
    for (uint32_t k = 0; k < njobs; k++) {
        order[k].p = (uintptr_t)jobs[k].p;
        order[k].k = k;
    }
    qsort(order, njobs, sizeof *order, vout_job_order);
    for (uint32_t n = 0; n < njobs; n++) {
        uint32_t k = order[n].k, wg;
        const command *c = &F->cmds[jobs[k].cmd];
        vout_job *r = &recs[n];
        r->info[0] = jobs[k].alt ? c->vu.interp[0] : c->vu.info[2];
        r->info[1] = jobs[k].alt;
        r->info[2] = (int32_t)ngroups;
        r->info[3] = depth_rev;
        memcpy(r->inputs, c->vu.inputs, sizeof r->inputs);
        memcpy(r->scale, jobs[k].alt ? c->vu.prev_scale : c->vu.scale, sizeof r->scale);
        memcpy(r->offset, jobs[k].alt ? c->vu.prev_offset : c->vu.offset, sizeof r->offset);
        r->interp[0] = (int32_t)c->vout_n;
        r->interp[1] = jobs[k].alt ? c->vout_alt : c->vout_base;
        r->interp[2] = r->interp[3] = 0;
        wg = (c->vout_n + 63) / 64;
        groups = grow(groups, &cap_groups, ngroups + wg, sizeof *groups);
        for (uint32_t g = 0; g < wg; g++)
            groups[ngroups + g] = n;
        ngroups += wg;
    }

    F->gvout = ensure_buffer(F->gvout, &F->gvout_size, total * VOUT_BYTES,
                             SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    F->gjob = ensure_buffer(F->gjob, &F->gjob_size, njobs * (Uint32)sizeof *recs,
                            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    F->ggroup = ensure_buffer(F->ggroup, &F->ggroup_size, ngroups * 4, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    if (!F->gvout || !F->gjob || !F->ggroup) {
        for (uint32_t k = 0; k < njobs; k++)
            F->cmds[jobs[k].cmd].vout_base = F->cmds[jobs[k].cmd].vout_alt = -1;
        return;
    }
    {   /* the draws and the workgroups' draws up */
        Uint32 jb = njobs * (Uint32)sizeof *recs, gb = ngroups * 4;
        SDL_GPUTransferBufferCreateInfo tbi;
        SDL_GPUTransferBuffer *tb;
        SDL_GPUCopyPass *copy;
        uint8_t *map;
        /* kept and cycled, as upload_frame's */
        static SDL_GPUTransferBuffer *job_tb;
        static Uint32 job_tb_size;
        if (!job_tb || job_tb_size < jb + gb) {
            if (job_tb)
                SDL_ReleaseGPUTransferBuffer(dev, job_tb);
            SDL_zero(tbi);
            tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            tbi.size = (jb + gb) * 2;
            job_tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
            job_tb_size = job_tb ? tbi.size : 0;
        }
        tb = job_tb;
        map = tb ? SDL_MapGPUTransferBuffer(dev, tb, true) : NULL;
        if (!map) {
            for (uint32_t k = 0; k < njobs; k++)
                F->cmds[jobs[k].cmd].vout_base = F->cmds[jobs[k].cmd].vout_alt = -1;
            return;
        }
        memcpy(map, recs, jb);
        memcpy(map + jb, groups, gb);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        copy = SDL_BeginGPUCopyPass(cmd);
        {
            SDL_GPUTransferBufferLocation src = { tb, 0 };
            SDL_GPUBufferRegion dst = { F->gjob, 0, jb };
            SDL_UploadToGPUBuffer(copy, &src, &dst, true);
            src.offset = jb;
            dst.buffer = F->ggroup;
            dst.size = gb;
            SDL_UploadToGPUBuffer(copy, &src, &dst, true);
        }
        SDL_EndGPUCopyPass(copy);
    }
    {
        SDL_GPUStorageBufferReadWriteBinding rw;
        SDL_zero(rw);
        rw.buffer = F->gvout;
        pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &rw, 1);
    }
    {
        SDL_GPUBuffer *ro[5] = { F->gblob, F->gjob, F->ggroup, F->gconst,
                                 P && P != F && P->gconst ? P->gconst : F->gconst };
        uint32_t n = 0;
        while (n < njobs) {
            uint32_t m = n, first = (uint32_t)recs[n].info[2];
            int32_t batch[4] = { (int32_t)first, 0, 0, 0 };
            while (m < njobs && order[m].p == order[n].p)
                m++;
            uint32_t end = m < njobs ? (uint32_t)recs[m].info[2] : ngroups;
            SDL_BindGPUComputePipeline(pass, jobs[order[n].k].p);
            SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 5);
            SDL_PushGPUComputeUniformData(cmd, 0, batch, sizeof batch);
            SDL_DispatchGPUCompute(pass, end - first, 1, 1);
            vout_dispatches++;
            n = m;
        }
    }
    SDL_EndGPUComputePass(pass);
    vout_verts += total;
    vout_frames++;
}

static void upload_frame(SDL_GPUCommandBuffer *cmd)
{
    uint8_t *staging = F->staging;
    pending_upload *ups = F->ups;
    int nups = F->nups;
    uint32_t staging_len = F->staging_len;
    Uint32 vbytes = F->nverts * (Uint32)sizeof *F->verts, ibytes = F->nindices * 4;
    Uint32 bbytes = F->nblob ? (F->nblob + 8 + 3) & ~3u : 0, cbytes = F->nvconsts * 16, pbytes;

    if (F->on_gpu)
        return;
    F->on_gpu = true;
    /* All the programs again when one was added. */
    pbytes = F->progs_new ? F->nprogs * 4 : 0;
    if (vbytes || ibytes || staging_len || bbytes || cbytes || pbytes) {
        SDL_GPUTransferBufferCreateInfo tbi;
        SDL_GPUTransferBuffer *tb;
        SDL_GPUCopyPass *copy;
        uint8_t *map;
        Uint32 boff = vbytes + ibytes, coff = boff + bbytes, poff = coff + cbytes;
        Uint32 tex_off = (poff + pbytes + 15) & ~15u;     /* BC copies need 16-byte offsets */

        if (vbytes)
            F->gvb = ensure_buffer(F->gvb, &F->gvb_size, vbytes, SDL_GPU_BUFFERUSAGE_VERTEX);
        if (ibytes)
            F->gib = ensure_buffer(F->gib, &F->gib_size, ibytes, SDL_GPU_BUFFERUSAGE_INDEX);
        if (bbytes)
            F->gblob = ensure_buffer(F->gblob, &F->gblob_size, bbytes,
                                     SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
        if (cbytes)
            F->gconst = ensure_buffer(F->gconst, &F->gconst_size, cbytes,
                                      SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
        if (pbytes)
            prog_buf = ensure_buffer(prog_buf, &prog_buf_size, pbytes, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
        /* One staging buffer kept from frame to frame, cycled (SDL hands
         * back one the GPU is done with), grown when a frame needs more.
         * A new one a frame (several MB) cost the RP6 about 5 ms of each
         * game frame in Tiki Village's busy stretches: most of the
         * recording, which held interpolation back. */
        static SDL_GPUTransferBuffer *up_tb;
        static Uint32 up_tb_size;
        Uint32 need = tex_off + staging_len;
        Uint64 m0 = SDL_GetTicksNS(), m1;
        if (!up_tb || up_tb_size < need) {
            if (up_tb)
                SDL_ReleaseGPUTransferBuffer(dev, up_tb);
            SDL_zero(tbi);
            tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            tbi.size = (need + need / 4 + 0xFFFFF) & ~0xFFFFFu;     /* room to grow, whole MB */
            up_tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
            up_tb_size = up_tb ? tbi.size : 0;
        }
        tb = up_tb;
        map = tb ? SDL_MapGPUTransferBuffer(dev, tb, true) : NULL;
        m1 = SDL_GetTicksNS();
        rec_up_map_ns += m1 - m0;
        if (!map)
            return;
        rec_up_bytes += need;
        rec_up_frames++;
        memcpy(map, F->verts, vbytes);
        memcpy(map + vbytes, F->indices, ibytes);
        memcpy(map + boff, F->blob, F->nblob + 8 < bbytes ? F->nblob + 8 : bbytes);
        memcpy(map + coff, F->vconsts, cbytes);
        memcpy(map + poff, F->progs, pbytes);
        memcpy(map + tex_off, staging, staging_len);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        rec_up_copy_ns += SDL_GetTicksNS() - m1;

        copy = SDL_BeginGPUCopyPass(cmd);
        {
            struct { SDL_GPUBuffer *b; Uint32 off, n; } up[5] = {
                { F->gvb, 0, vbytes }, { F->gib, vbytes, ibytes }, { F->gblob, boff, bbytes },
                { F->gconst, coff, cbytes }, { prog_buf, poff, pbytes },
            };
            for (int k = 0; k < 5; k++)
                if (up[k].n && up[k].b) {
                    SDL_GPUTransferBufferLocation src = { tb, up[k].off };
                    SDL_GPUBufferRegion dst = { up[k].b, 0, up[k].n };
                    SDL_UploadToGPUBuffer(copy, &src, &dst, true);
                }
        }
        for (int i = 0; i < nups; i++) {
            SDL_GPUTextureTransferInfo src;
            SDL_GPUTextureRegion dst;
            SDL_zero(src);
            src.transfer_buffer = tb;
            src.offset = tex_off + ups[i].offset;
            SDL_zero(dst);
            dst.texture = ups[i].t->tex;
            dst.mip_level = ups[i].level;
            dst.w = ups[i].w;
            dst.h = ups[i].h;
            dst.d = 1;
            SDL_UploadToGPUTexture(copy, &src, &dst, false);
        }
        SDL_EndGPUCopyPass(copy);
    }
}

/* ── GPU profile ──────────────────────────────────────────────────────────
 * MDR_GPU_PROFILE=1 (Android: adb shell setprop debug.maddashrecomp.gpu_profile
 * 1): each render pass of a frame goes to the GPU on its own with a fence,
 * a thread notes when each fence signals, and every 5 s the log has the
 * GPU time of each pass by its place in the frame, with its target's size,
 * samples and draws. Submitting a pass at a time costs a little itself:
 * for finding where the time goes, not for playing. */
typedef struct prof_seg {
    SDL_GPUFence *fence;
    Uint64 submitted;
    uint32_t key;           /* place in frame << 24 | kind */
    uint32_t w, h, samples, draws;
    uint32_t d3, d2, dfull, dblend;     /* of the draws: 3D, screen-space, those over half the screen, blended */
} prof_seg;
#define PROF_KEYS 32
static bool prof_on;
static SDL_Mutex *prof_lock;
static SDL_Condition *prof_cond;
static prof_seg prof_q[256];
static uint32_t prof_head, prof_tail;           /* the thread takes at head */
static struct { uint32_t key, w, h, samples; double ms, draws, d3, d2, dfull, dblend; uint32_t n; } prof_acc[PROF_KEYS];
static int prof_nacc;
static Uint64 prof_last_end, prof_window;
static uint32_t prof_frames;
static uint32_t prof_place, prof_draws;         /* this frame's pass count, draws in the pass */
static uint32_t prof_d3, prof_d2, prof_dfull, prof_dblend;
/* debug.maddashrecomp.gpu_profile 2: also leave out the screen-space draws,
 * 3: the 3D ones (what they cost: the profile with and without); 4: every
 * draw cut to one pixel (scissor), what is left being the vertices and
 * the draws themselves; 5: every draw cut to its first triangle, what is
 * left being each draw's own cost (its state, bindings, constants); 6: the
 * pre-pass's draws not blended with their partner in the frame before
 * (what reading both frames' outputs costs). 5 and 6 draw wrong pictures:
 * for measuring only. */
static int prof_skip;
static const char *prof_skip_name(int skip)
{
    return skip == 1 ? "screen-space draws left out" : skip == 2 ? "3D draws left out"
         : skip == 3 ? "every draw cut to one pixel" : skip == 4 ? "every draw cut to its first triangle"
         : skip == 5 ? "pre-pass draws not blended" : "everything drawn";
}

/* The profile's setting: MDR_GPU_PROFILE, else (Android) the property. */
static int prof_setting(void)
{
    const char *e = SDL_getenv("MDR_GPU_PROFILE");
#ifdef __ANDROID__
    static char prop[PROP_VALUE_MAX];
    prop[0] = 0;
    __system_property_get("debug.maddashrecomp.gpu_profile", prop);
    if (!e || !*e)
        e = prop;
#endif
    return e ? SDL_atoi(e) : 0;
}
static SDL_GPUCommandBuffer *prof_cmd_out;      /* replay's last command buffer, for its caller */
static bool prof_frame;                          /* this replay is profiled (draw_frame_main) */

static int SDLCALL prof_main(void *unused)
{
    (void)unused;
    for (;;) {
        prof_seg sg;
        SDL_LockMutex(prof_lock);
        while (prof_head == prof_tail)
            SDL_WaitCondition(prof_cond, prof_lock);
        sg = prof_q[prof_head % SDL_arraysize(prof_q)];
        SDL_UnlockMutex(prof_lock);
        SDL_WaitForGPUFences(dev, true, &sg.fence, 1);
        Uint64 end = SDL_GetTicksNS();
        SDL_ReleaseGPUFence(dev, sg.fence);
        Uint64 start = sg.submitted > prof_last_end ? sg.submitted : prof_last_end;
        prof_last_end = end;
        SDL_LockMutex(prof_lock);
        prof_head++;
        {
            int i;
            for (i = 0; i < prof_nacc; i++)
                if (prof_acc[i].key == sg.key && prof_acc[i].w == sg.w && prof_acc[i].h == sg.h)
                    break;
            if (i == prof_nacc && prof_nacc < PROF_KEYS) {
                prof_nacc++;
                SDL_zero(prof_acc[i]);
                prof_acc[i].key = sg.key;
                prof_acc[i].w = sg.w;
                prof_acc[i].h = sg.h;
                prof_acc[i].samples = sg.samples;
            }
            if (i < prof_nacc) {
                prof_acc[i].ms += (double)(end > start ? end - start : 0) / 1e6;
                prof_acc[i].draws += sg.draws;
                prof_acc[i].d3 += sg.d3;
                prof_acc[i].d2 += sg.d2;
                prof_acc[i].dfull += sg.dfull;
                prof_acc[i].dblend += sg.dblend;
                prof_acc[i].n++;
            }
        }
        SDL_UnlockMutex(prof_lock);
    }
    return 0;
}

static void prof_push(prof_seg *sg);

/* The work recorded since the last cut goes to the GPU now, as segment
 * kind (0 a pass, 1 a copy, 2 the frame's presentation); recording goes
 * on in a new command buffer. */
static void prof_cut(SDL_GPUCommandBuffer **cmdp, int kind)
{
    prof_seg sg;
    Uint32 w, h;
    SDL_GPUTexture *ms = cur_target ? cur_target->ms : frame_ms;

    Uint64 pt0;

    if (!prof_on || !prof_frame || !*cmdp)
        return;
    pt0 = SDL_GetTicksNS();
    cur_size(&w, &h);
    SDL_zero(sg);
    sg.key = prof_place++ << 24 | (uint32_t)kind;
    sg.w = kind >= 2 ? 0 : w;
    sg.h = kind >= 2 ? 0 : h;
    sg.samples = ms ? (uint32_t)nsamples : 1;
    sg.draws = prof_draws;
    sg.d3 = prof_d3;
    sg.d2 = prof_d2;
    sg.dfull = prof_dfull;
    sg.dblend = prof_dblend;
    prof_draws = prof_d3 = prof_d2 = prof_dfull = prof_dblend = 0;
    sg.fence = SDL_SubmitGPUCommandBufferAndAcquireFence(*cmdp);
    sg.submitted = SDL_GetTicksNS();
    *cmdp = SDL_AcquireGPUCommandBuffer(dev);
    prof_push(&sg);
    rec_prof_ns += SDL_GetTicksNS() - pt0;
}

/* The frame's own submit (the window pass, after the profile's cuts):
 * timed too, so that its work is not put on the next frame's first pass.
 * Takes the fence. */
static void prof_window_fence(SDL_GPUFence *fence, Uint64 submitted)
{
    prof_seg sg;

    SDL_zero(sg);
    sg.key = prof_place++ << 24 | 3u;
    sg.fence = fence;
    sg.submitted = submitted;
    prof_push(&sg);
}

static void prof_push(prof_seg *sg_in)
{
    prof_seg sg = *sg_in;

    if (!sg.fence)
        return;
    SDL_LockMutex(prof_lock);
    if (prof_tail - prof_head < SDL_arraysize(prof_q))
        prof_q[prof_tail++ % SDL_arraysize(prof_q)] = sg;
    else
        SDL_ReleaseGPUFence(dev, sg.fence);
    SDL_SignalCondition(prof_cond);
    SDL_UnlockMutex(prof_lock);
}

/* Once a frame: the averages every 5 s. */
static void prof_report(void)
{
    Uint64 now = SDL_GetTicksNS();

    if (!prof_on)
        return;
    prof_frames++;
    prof_place = 0;
    if (!prof_window)
        prof_window = now;
    if (now - prof_window < 5000000000ull)
        return;
    SDL_LockMutex(prof_lock);
    {
        double total = 0;
        for (int i = 0; i < prof_nacc; i++)
            total += prof_acc[i].ms;
        SDL_Log("gpuprof: %u frames, %.2f ms a frame in all (#0 is texture uploads plus any wait before "
                "the frame; the window pass waits for the display's image):", prof_frames, total / prof_frames);
        for (int i = 0; i < prof_nacc; i++) {
            uint32_t kind = prof_acc[i].key & 0xFF;
            if (!prof_acc[i].n)
                continue;
            SDL_Log("gpuprof:   #%u %s %ux%u%s: %.2f ms a frame (%.2f each, in %u of the frames), %.0f draws "
                    "(3D %.0f, screen-space %.0f of them %.1f over half the screen; blended %.0f)",
                    prof_acc[i].key >> 24, kind == 5 ? "vertex pre-pass" : kind == 4 ? "uploads and wait before" : kind == 3 ? "window" : kind == 2 ? "presentation" : kind == 1 ? "copy" : "pass",
                    prof_acc[i].w, prof_acc[i].h, prof_acc[i].samples > 1 ? " multisampled" : "",
                    prof_acc[i].ms / prof_frames, prof_acc[i].ms / prof_acc[i].n, prof_acc[i].n,
                    prof_acc[i].draws / prof_acc[i].n, prof_acc[i].d3 / prof_acc[i].n, prof_acc[i].d2 / prof_acc[i].n,
                    prof_acc[i].dfull / prof_acc[i].n, prof_acc[i].dblend / prof_acc[i].n);
        }
        prof_nacc = 0;
        prof_frames = 0;
        prof_window = now;
        {   /* the mode (1-6) can change while the game runs: adb shell setprop ... */
            int v = prof_setting(), skip = v >= 2 ? v - 1 : 0;
            if (v >= 1 && skip != prof_skip) {
                prof_skip = skip;
                SDL_Log("gpuprof: now %s", prof_skip_name(skip));
            }
        }
    }
    SDL_UnlockMutex(prof_lock);
}

static void prof_start(void)
{
    {
        int v = prof_setting();
        prof_on = v >= 1;
        prof_skip = v >= 2 ? v - 1 : 0;     /* 1 screen-space out, 2 3D out, 3 one pixel, 4 one triangle, 5 unblended */
    }
    if (!prof_on)
        return;
    prof_lock = SDL_CreateMutex();
    prof_cond = SDL_CreateCondition();
    if (!prof_lock || !prof_cond || !SDL_CreateThread(prof_main, "gpuprof", NULL)) {
        prof_on = false;
        return;
    }
    SDL_Log("gfx: GPU profile on: each pass submitted on its own and timed (gpuprof: lines every 5 s)%s%s",
            prof_skip ? "; " : "", prof_skip ? prof_skip_name(prof_skip) : "");
}

/* Interpolating, a blended vertex-program draw runs its program once on
 * both frames' constants and streams blended, instead of once for each
 * frame with the outputs blended (shaders/vsh.vert, prev_prog.z): half the
 * vertex work. On the RP6 (Turnip, 2x, 120 Hz) the two runs made the scene
 * pass 6.3 ms of 8.3, and 1.5x did not help; once, 4.2-5.6 ms, and a boost's
 * end looked right. On by default; MDR_INTERP_ONCE=0 (Android: setprop
 * debug.maddashrecomp.interp_once 0, read again every 5 s) for the two runs. */
static bool interp_once(void)
{
    static bool on;
    static Uint64 next;
    Uint64 now = SDL_GetTicksNS();
    if (now >= next) {
        const char *e = SDL_getenv("MDR_INTERP_ONCE");
        static bool logged;
        bool was = on;
#ifdef __ANDROID__
        static char prop[PROP_VALUE_MAX];
        prop[0] = 0;
        __system_property_get("debug.maddashrecomp.interp_once", prop);
        if (!e || !*e)
            e = prop;
#endif
        on = !(e && *e == '0');
        next = now + 5000000000ull;
        if (on != was || !logged)
            SDL_Log("interp: vertex programs run %s", on ? "once on both frames blended" : "for each frame, outputs blended");
        logged = true;
    }
    return on;
}

/* A vertex-program draw's constants, and its partner's in the frame
 * before when it blends, into the shader's uniform block (vsh.vert,
 * Consts): read there at fixed places, not from the storage buffer. Pushed
 * only when they change: draws in a row share them (mdr_gfx_draw_vsh). */
static int32_t consts_cur, consts_prev;
static const frame_data *consts_f, *consts_p;

static void push_consts(SDL_GPUCommandBuffer *cmd, const command *c, float t)
{
    static float k[192][4], kp[192][4];
    int32_t cur = c->vu.info[2], prev = P && t < 1.0f ? c->vu.interp[0] : -1;

    if (cur < 0 || (uint32_t)cur + 192 > F->nvconsts)
        return;
    if (prev >= 0 && (uint32_t)prev + 192 > P->nvconsts)
        prev = -1;
    if (consts_pushed && cur == consts_cur && prev == consts_prev && consts_f == F
        && consts_p == (prev >= 0 ? P : NULL))
        return;
    /* Two pushes of 3 KiB: SDL binds 4 KiB of a uniform block. */
    memcpy(k, F->vconsts[cur], sizeof k);
    memcpy(kp, prev >= 0 ? P->vconsts[prev] : F->vconsts[cur], sizeof kp);
    SDL_PushGPUVertexUniformData(cmd, 1, k, sizeof k);
    SDL_PushGPUVertexUniformData(cmd, 2, kp, sizeof kp);
    consts_pushed = true;
    consts_cur = cur;
    consts_prev = prev;
    consts_f = F;
    consts_p = prev >= 0 ? P : NULL;
}

/* vout.vert's records, one a command (read by the draws from the vertex
 * pre-pass as instance firstInstance, the command's place): the outputs,
 * and its partner's in the frame before when it blends (made there too).
 * Put up once a picture shown, before its passes. Pushed as uniforms a
 * draw, SDL bound every descriptor set again for each draw: on the RP6
 * (Tiki Village's busy stretches, 1100 draws) each draw's own cost was
 * over half the main pass (GPU profile 5: one triangle a draw, 2.7-3.3
 * of 5 ms). */
typedef struct { int32_t base[4]; float t[4], pt[4]; } vout_rec;
static SDL_GPUTransferBuffer *vout_rec_tb;
static Uint32 vout_rec_tb_size;

static void vout_recs_up(SDL_GPUCommandBuffer *cmd)
{
    Uint32 bytes = F->ncmds * (Uint32)sizeof(vout_rec);
    vout_rec *r;
    float t = P ? blend : 1.0f;

    vout_recs_ok = false;
    if (!bytes || !F->gvout)
        return;
    if (!vout_rec_buf || vout_rec_size < bytes) {
        SDL_GPUBufferCreateInfo bi;
        if (vout_rec_buf)
            SDL_ReleaseGPUBuffer(dev, vout_rec_buf);
        SDL_zero(bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        bi.size = bytes * 2;
        vout_rec_buf = SDL_CreateGPUBuffer(dev, &bi);
        vout_rec_size = vout_rec_buf ? bi.size : 0;
    }
    if (!vout_rec_tb || vout_rec_tb_size < bytes) {
        SDL_GPUTransferBufferCreateInfo tbi;
        if (vout_rec_tb)
            SDL_ReleaseGPUTransferBuffer(dev, vout_rec_tb);
        SDL_zero(tbi);
        tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tbi.size = bytes * 2;
        vout_rec_tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
        vout_rec_tb_size = vout_rec_tb ? tbi.size : 0;
    }
    if (!vout_rec_buf || !vout_rec_tb)
        return;
    r = SDL_MapGPUTransferBuffer(dev, vout_rec_tb, true);
    if (!r)
        return;
    for (uint32_t i = 0; i < F->ncmds; i++) {
        const command *c = &F->cmds[i];
        vout_rec *u = &r[i];
        if (c->kind != CMD_DRAW || !c->vsh || c->vout_base < 0) {
            SDL_memset(u, 0, sizeof *u);
            continue;
        }
        /* drawn as 4 (replay's bind): its outputs on the frame before's constants */
        bool alt = c->consts_only && c->vout_alt >= 0 && P && blend < 1.0f;
        const command *pc = P && t < 1.0f && !c->unpaired && c->vu.interp[0] >= 0
                            && c->pair_prev < P->ncmds && P->gvout ? &P->cmds[c->pair_prev] : NULL;
        u->base[0] = c->vout_base;
        u->base[1] = pc && pc->vsh && pc->vout_base >= 0 ? pc->vout_base : -1;
        u->base[2] = u->base[1] >= 0 ? (int32_t)pc->vout_n : 0;
        if (alt) {
            u->base[1] = c->vout_alt;
            u->base[2] = (int32_t)c->vout_n;
        }
        if (prof_frame && prof_skip == 5)
            u->base[1] = -1;     /* measuring: the partner's outputs not read */
        u->base[3] = P && interp_tint && c->unpaired && !c->consts_only;   /* replay's tint, for gpu 3 */
        u->t[0] = t;
        u->t[1] = c->vu.blend_t[1];
        u->t[2] = c->vu.blend_t[2];
        u->t[3] = c->vu.blend_t[3];
        u->pt[0] = c->vu.scale[3];
        memcpy(&u->pt[1], &c->vu.interp[3], sizeof u->pt[1]);
        u->pt[2] = u->pt[3] = 0.0f;
    }
    SDL_UnmapGPUTransferBuffer(dev, vout_rec_tb);
    {
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTransferBufferLocation src = { vout_rec_tb, 0 };
        SDL_GPUBufferRegion dst = { vout_rec_buf, 0, bytes };
        SDL_UploadToGPUBuffer(copy, &src, &dst, true);
        SDL_EndGPUCopyPass(copy);
    }
    vout_recs_ok = true;
}

static void replay(SDL_GPUCommandBuffer *cmd)
{
    Uint64 rt0 = 0, rt1 = 0;
    SDL_GPURenderPass *pass = NULL;
    int bloom = mdr_settings_get()->bloom;
    uint32_t bloom_at = UINT32_MAX;     /* the command after the frame's last 3D draw */
    int once = interp_once();
    Uint64 replay_t0 = SDL_GetTicksNS(), ut;

    if (P && P != F && (!P->on_gpu || !P->vout_done)) {
        /* The frame blended from was never shown on its own (the game
         * made two frames between two pictures, or the window waited):
         * on the GPU now, and its programs' outputs made, before this
         * frame's (whose programs, the newer copy, then go up last).
         * Without, its draws blended from what an older frame had left
         * in its buffers -- or, from the vertex pre-pass, did not blend
         * (Mad Dash's characters, running). */
        frame_data *f = F;
        F = P;
        ut = SDL_GetTicksNS();
        upload_frame(cmd);
        rec_upload_ns += SDL_GetTicksNS() - ut;
        if (!F->vout_done) {
            F->vout_done = true;
            ut = SDL_GetTicksNS();
            vout_prepass(cmd);
            rec_prepass_ns += SDL_GetTicksNS() - ut;
        }
        F = f;
    }
    pic_draws = pic_novert = pic_nopipe = pic_skipped = 0;
    for (uint32_t k = 0; k < F->ncmds; k++)
        pic_draws += F->cmds[k].kind == CMD_DRAW;
    ut = SDL_GetTicksNS();
    upload_frame(cmd);
    rec_upload_ns += SDL_GetTicksNS() - ut;
    prof_cut(&cmd, 4);      /* the uploads, and any wait the queue had before this frame */
    if (!F->vout_done) {    /* once a frame: its programs' vertices, for every time it is shown */
        F->vout_done = true;
        ut = SDL_GetTicksNS();
        vout_prepass(cmd);
        rec_prepass_ns += SDL_GetTicksNS() - ut;
        prof_cut(&cmd, 5);
    }
    /* after the pre-pass: it places each draw's outputs (vout_base) */
    ut = SDL_GetTicksNS();
    vout_recs_up(cmd);
    rec_upload_ns += SDL_GetTicksNS() - ut;
    cur_target = NULL;
    replay_frames++;
    bg_collect();
    vkcache_maybe_save();
    if (bloom)
        for (uint32_t i = F->ncmds; i-- > 0;)
            if (F->cmds[i].kind == CMD_DRAW && is_3d(F, &F->cmds[i])) {
                bloom_at = i + 1;
                break;
            }
    for (uint32_t i = 0; i < F->ncmds; i++) {
        if (i == bloom_at && i < replay_limit) {
            if (pass)
                SDL_EndGPURenderPass(pass);
            pass = NULL;
            bloom_pass(cmd, bloom);
        }
        command *c = &F->cmds[i];
        SDL_GPUGraphicsPipeline *p;
        SDL_GPUTextureSamplerBinding tsb[4];
        SDL_GPUViewport vp;
        int gpu, bind;

        if (i >= replay_limit)
            break;
        SDL_GPUTexture *tex[4];

        if (c->kind == CMD_DRAW)
            for (int s = 0; s < 4; s++)
                tex[s] = slot_texture(&F->tex[i * 4 + s]);
        if (F->frame == capture_frame && replay_limit == UINT32_MAX)
            log_command(i, c, tex);

        if (c->kind == CMD_CLEAR) {
            if (pass) {
                SDL_EndGPURenderPass(pass);
                prof_cut(&cmd, 0);
            }
            pass = begin_pass(cmd, c);
            continue;
        }
        if (c->kind == CMD_TARGET) {
            if (pass) {
                SDL_EndGPURenderPass(pass);
                prof_cut(&cmd, 0);
            }
            pass = NULL;
            cur_target = target_of(&c->surf, &c->surf2);
            target_drawn(cur_target);
            continue;
        }
        if (c->kind == CMD_COPY) {
            if (pass) {
                SDL_EndGPURenderPass(pass);
                prof_cut(&cmd, 0);
            }
            pass = NULL;
            copy_rect(cmd, c);
            prof_cut(&cmd, 1);
            continue;
        }
        rt0 = SDL_GetTicksNS();
        gpu = 0;
        if (c->vsh && !(cpu_vsh && c->has_cpu) && vsh_vs && prog_buf && F->gblob && F->gconst)
            gpu = 1;
        else if (c->fvf >= 0 && !(cpu_vsh && c->has_cpu) && fvf_vs && F->gblob)
            gpu = 2;
        if (gpu == 1 && c->vout_base >= 0 && F->gvout && vout_recs_ok)
            gpu = 3;                /* its vertices from the vertex pre-pass */
        if ((c->vsh || c->fvf >= 0) && !gpu && !c->has_cpu) {
            pic_novert++;
            continue;           /* no vertices to draw it with */
        }
        if (prof_frame) {
            bool d3 = is_3d(F, c);
            float r[4];
            if ((prof_skip == 1 || prof_skip == 2) && d3 == (prof_skip == 2))
                continue;
            prof_d3 += d3;
            prof_d2 += !d3;
            prof_dblend += c->draw.ps.blend_enable != 0;
            if (!d3 && screen_rect(F, c, r) && (r[2] - r[0]) * (r[3] - r[1]) >= 0.5f * (float)frame_w * (float)frame_h)
                prof_dfull++;
        }
        if (!pass)
            pass = begin_pass(cmd, NULL);
        {
            mdr_pipeline_state ps = c->draw.ps;
            bool own_fs = false;    /* its setup has or will have its own shader (fs_wait) */
            bool in_place = false;  /* fs_wait, a target drawn once: its pipeline made here */
            ps.single_sample = cur_target && cur_target->depth_only;
            ps.gpu_vsh = gpu;
            ps.combiners = (c->draw.ff.ps_final[2] & 0xFF) != 0;
            ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
            ps.fs_spec[0] = ps.fs_spec[1] = 0;
            /* The program's own shader when made, unless the draw is
             * paired with another program (only the interpreter runs two),
             * and the fragment setup's own shader when made. Pipelines
             * with them are made in the background (bg_ask): until one
             * is, the interpreters'. */
            {
                uint64_t vkey = 0, fkey;
                bool stand_in;
                SDL_GPUShader *svs = NULL, *sfs;
                if (gpu == 1 && one_program(c)) {
                    vkey = spec_key_of(F->progs, F->nprogs, c->vu.info[0], (uint32_t)c->vu.info[1]);
                    if (vkey)
                        svs = spec_shader_of(vkey);
                    if (!svs)
                        vkey = 0;
                    if (vkey && vout_on()) {
                        /* Its compute pipeline is coming (the pre-pass):
                         * no graphics pipeline of the program's own
                         * meanwhile (the slow ones), the CPU's vertices. */
                        int st;
                        comp_of(vkey, NULL, 0, &st);
                        if (st >= 0) {
                            vkey = 0;
                            svs = NULL;
                        }
                    }
                }
                if (c->fkey) {
                    fkey = c->fkey;
                    sfs = c->sfs;
                    fs_pending = false;
                } else {
                    fkey = fs_key_of(&c->draw.ff, ps.combiners, &sfs);
                    c->fkey = fkey;
                    c->sfs = sfs;
                }
                own_fs = fkey || fs_pending;
                ps.vsh_spec[0] = (uint32_t)vkey;
                ps.vsh_spec[1] = (uint32_t)(vkey >> 32);
                ps.fs_spec[0] = (uint32_t)fkey;
                ps.fs_spec[1] = (uint32_t)(fkey >> 32);
                /* A program without its own shader yet is drawn from the
                 * CPU's vertices below: no pipeline of the vertex interpreter
                 * with the setup's own shader (Turnip took 27 s over one). */
                stand_in = gpu == 1 && one_program(c) && !vkey && c->has_cpu
                           && mdr_vsh_spec_enabled();
                if ((vkey || fkey) && !find_pipeline(&ps) && !(fs_wait && (stand_in || (gpu == 1 && !vkey)))) {
                    if (!pipeline_failed(&ps)) {
                        if (fs_wait && !svs)
                            bg_ask_front(&ps, NULL, sfs);
                        else
                            bg_ask(&ps, svs, sfs, true);
                    }
                    else if (fkey && !vkey)
                        own_fs = false;     /* its own will not come: the interpreter's */
                    /* meanwhile: the program's shader alone if its pipeline is there */
                    ps.fs_spec[0] = ps.fs_spec[1] = 0;
                    if (vkey && fkey && !find_pipeline(&ps))
                        ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
                    else if (!fkey)
                        ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
                }
                if (gpu == 1 && one_program(c)) {
                    if (ps.vsh_spec[0] || ps.vsh_spec[1]) {
                        settle(c->vu.info[0], true);
                    } else {
                        settle(c->vu.info[0], false);
                        if (c->has_cpu && mdr_vsh_spec_enabled()) {
                            /* its own pipeline is not made yet: the CPU's vertices meanwhile */
                            gpu = 0;
                            ps.gpu_vsh = 0;
                            if (fkey) {     /* the setup's own shader with them, when its pipeline is made */
                                ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
                                ps.fs_spec[0] = (uint32_t)fkey;
                                ps.fs_spec[1] = (uint32_t)(fkey >> 32);
                                if (!find_pipeline(&ps)) {
                                    if (fs_wait && !pipeline_failed(&ps))
                                        bg_ask_front(&ps, NULL, sfs);   /* the one this draw waits for */
                                    else
                                        own_fs = false;
                                    ps.fs_spec[0] = ps.fs_spec[1] = 0;
                                }
                            }
                            cpu_stand_in_draws++;
                            note_building();
                        }
                    }
                }
                if (gpu == 3) {
                    settle(c->vu.info[0], true);   /* the CPU need not make its vertices */
                    vout_draws++;
                }
                if (gpu == 1) {
                    if (ps.vsh_spec[0] || ps.vsh_spec[1])
                        spec_draws++;
                    else
                        interp_draws++;
                }
                if (ps.fs_spec[0] || ps.fs_spec[1])
                    fs_spec_draws++;
                else
                    fs_interp_draws++;
            }
            if (fs_wait && gpu == 1 && !ps.vsh_spec[0] && !ps.vsh_spec[1] && !find_pipeline(&ps)) {
                /* No pipeline of the vertex interpreter's with a custom
                 * driver (Turnip took 20 s and hundreds of MB over each;
                 * a particle effect's ran the RP6 out of memory): a draw
                 * without the CPU's vertices waits for its program's own. */
                async_skipped++;
                pic_skipped++;
                note_building();
                continue;
            }
            if (fs_wait && own_fs && !ps.fs_spec[0] && !ps.fs_spec[1] && !find_pipeline(&ps)) {
                uint64_t fk = 0;
                SDL_GPUShader *sf = NULL;
                if (target_redrawn(cur_target) || fs_no_in_place) {
                    async_skipped++;
                    pic_skipped++;
                    note_building();
                    continue;               /* until its own setup's pipeline is made */
                }
                /* drawn once: its own setup's pipeline here, now */
                fk = fs_key_of(&c->draw.ff, ps.combiners, &sf);
                if (!fk) {
                    /* its shader is still being made: left out, not drawn
                     * with the interpreter's pipeline (Mali: 2-4 s over
                     * each, the makers full of them and the screen black) */
                    async_skipped++;
                    pic_skipped++;
                    note_building();
                    continue;
                }
                ps.fs_spec[0] = (uint32_t)fk;
                ps.fs_spec[1] = (uint32_t)(fk >> 32);
                in_place_draws++;
                in_place = true;
            }
            if (pipelines_async && !in_place && !find_pipeline(&ps)) {
                ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
                ps.fs_spec[0] = ps.fs_spec[1] = 0;
                if (!find_pipeline(&ps)) {
                    if (!pipeline_failed(&ps))
                        bg_ask_urgent(&ps);
                    async_skipped++;
                    pic_skipped++;
                    note_building();
                    continue;               /* left out until its pipeline is made */
                }
            }
            {
                Uint64 t0 = in_place ? SDL_GetTicksNS() : 0;
                p = get_pipeline(&ps);
                if (in_place && !fs_no_in_place && SDL_GetTicksNS() - t0 > 1000000000ull) {
                    fs_no_in_place = true;
                    SDL_Log("gfx: a pipeline made in place took %.0f ms: draws on a target drawn once wait "
                            "for theirs from the background from now on",
                            (double)(SDL_GetTicksNS() - t0) / 1e6);
                }
            }
            if (!p && (ps.vsh_spec[0] || ps.vsh_spec[1] || ps.fs_spec[0] || ps.fs_spec[1])) {
                ps.vsh_spec[0] = ps.vsh_spec[1] = 0;
                ps.fs_spec[0] = ps.fs_spec[1] = 0;
                p = get_pipeline(&ps);
            }
        }
        if (!p) {
            pic_nopipe++;
            continue;
        }
        rt1 = SDL_GetTicksNS();
        rec_decide_ns += rt1 - rt0;
        if (rec.p != p) {
            SDL_BindGPUGraphicsPipeline(pass, p);
            rec.p = p;
            rec_pipes++;
        }
        /* The target's own scale: a shadow map may be at the game's size
         * (Shadows: Low) while the rest is scaled. */
        float vsx = cur_target ? (float)cur_target->pw / (float)cur_target->w : rscale;
        float vsy = cur_target ? (float)cur_target->ph / (float)cur_target->h : rscale;
        vp.x = c->draw.viewport[0] * vsx;
        vp.y = c->draw.viewport[1] * vsy;
        vp.w = c->draw.viewport[2] * vsx;
        vp.h = c->draw.viewport[3] * vsy;
        vp.min_depth = depth_rev ? 1.0f - c->draw.viewport[5] : c->draw.viewport[4];
        vp.max_depth = depth_rev ? 1.0f - c->draw.viewport[4] : c->draw.viewport[5];
        if (!rec.vp_set || memcmp(&rec.vp, &vp, sizeof vp)) {
            SDL_SetGPUViewport(pass, &vp);
            rec.vp = vp;
            rec.vp_set = true;
            rec_vps++;
        }
        /* A pre-pass draw blended by its constants alone: both outputs in
         * this frame's buffer (bound as 4, drawn as 3). */
        bind = gpu == 3 && c->consts_only && c->vout_alt >= 0 && P && blend < 1.0f ? 4 : gpu;
        if (gpu == 0 || rec.gpu != bind) {     /* the CPU's vertices: at the draw's own place */
            bind_geometry(pass, bind, c);
            rec.gpu = bind;
        }
        for (int s = 0; s < 4; s++) {
            tsb[s].texture = tex[s];
            tsb[s].sampler = get_sampler(&c->draw.tex[s]);
            if (tsb[s].texture == cur_color()) {
                /* Sampling the target being drawn to (feedback effects):
                 * the console reads what is there before the draw, so draw
                 * from a copy taken now. */
                SDL_EndGPURenderPass(pass);
                tsb[s].texture = snapshot(cmd);
                pass = begin_pass(cmd, NULL);
                SDL_BindGPUGraphicsPipeline(pass, p);
                SDL_SetGPUViewport(pass, &vp);
                bind_geometry(pass, bind, c);
                rec.p = p;
                rec.vp = vp;
                rec.vp_set = true;
                rec.gpu = bind;
            }
        }
        {   /* The game's scissor (the window clip), scaled as the viewport;
             * the whole target without one. */
            SDL_Rect sc;
            const int16_t *s = c->draw.scissor;
            if (s[2] > s[0] && s[3] > s[1]) {
                sc.x = (int)SDL_floorf(s[0] * vsx);
                sc.y = (int)SDL_floorf(s[1] * vsy);
                sc.w = (int)SDL_ceilf(s[2] * vsx) - sc.x;
                sc.h = (int)SDL_ceilf(s[3] * vsy) - sc.y;
            } else {
                sc.x = sc.y = 0;
                sc.w = cur_target ? (int)cur_target->pw : (int)SDL_ceilf(frame_w * rscale);
                sc.h = cur_target ? (int)cur_target->ph : (int)SDL_ceilf(frame_h * rscale);
            }
            if (!rec.sc_set || memcmp(&rec.sc, &sc, sizeof sc)) {
                SDL_SetGPUScissor(pass, &sc);
                rec.sc = sc;
                rec.sc_set = true;
                rec_vps++;
            }
        }
        for (int k = 0; k < 4; k++) {
            /* Never a null texture (nor sampler, below): a render target not made (or
             * lost), or a copy of the target that failed, crashed SDL's
             * Vulkan binding (the owner, the first level, interpolating). */
            if (!tsb[k].texture) {
                static int said;
                if (said < 3 && ++said)
                    SDL_Log("gfx: a draw's texture %d was missing (cmd %u): drawn white", k, i);
                tsb[k].texture = white;
            }
        }
        if (!tsb[0].sampler || !tsb[1].sampler || !tsb[2].sampler || !tsb[3].sampler)
            continue;           /* no sampler could be made: the draw is skipped */
        if (!rec.tsb_set || memcmp(rec.tsb, tsb, sizeof rec.tsb)) {
            SDL_BindGPUFragmentSamplers(pass, 0, tsb, 4);
            memcpy(rec.tsb, tsb, sizeof rec.tsb);
            rec.tsb_set = true;
            rec_texsets++;
        }
        if (!rec.ff_set || memcmp(&rec.ff, &c->draw.ff, sizeof rec.ff)) {
            SDL_PushGPUFragmentUniformData(cmd, 0, &c->draw.ff, sizeof c->draw.ff);
            rec.ff = c->draw.ff;
            rec.ff_set = true;
            rec_ffs++;
        }
        if (prof_frame && prof_skip == 3) {
            SDL_Rect one = { 0, 0, 1, 1 };
            SDL_SetGPUScissor(pass, &one);
            rec.sc_set = false;
        }
        if (c->draw.ps.stencil_enable)
            SDL_SetGPUStencilReference(pass, c->draw.stencil_ref);
        if (gpu) {
            float t = P ? blend : 1.0f;
            /* Not screen-space draws (the HUD, full-screen passes): a
             * storm layer over the whole screen tinted everything. */
            int tint = P && interp_tint && c->unpaired && !c->consts_only &&   /* blended by constants: not */
                       !(gpu == 2 && (F->fvf_us[c->fvf].layout0[2] & MDR_FVF_PRE));
            if (gpu == 1) {
                c->vu.blend_t[0] = t;
                c->vu.interp[2] = tint;
                c->vu.prev_prog[2] = once;
                c->vu.info[3] = depth_rev;
                SDL_PushGPUVertexUniformData(cmd, 0, &c->vu, sizeof c->vu);
                push_consts(cmd, c, t);
            } else if (gpu == 3) {
                /* vout.vert's record: put up before the passes (vout_recs_up) */
            } else {
                F->fvf_us[c->fvf].blend_t[0] = t;
                F->fvf_us[c->fvf].blend_t[1] = depth_rev;
                F->fvf_us[c->fvf].interp[2] = tint;
                SDL_PushGPUVertexUniformData(cmd, 0, &F->fvf_us[c->fvf], sizeof F->fvf_us[0]);
            }
            SDL_DrawGPUIndexedPrimitives(pass, prof_frame && prof_skip == 4 && c->vsh_index_count > 3 ? 3
                                         : c->vsh_index_count, 1, c->vsh_first_index, 0, gpu == 3 ? i : 0);
            prof_draws++;
        } else {
            float b[4] = { P ? blend : 1.0f, P && c->prev_vbase >= 0 ? 1.0f : 0.0f,
                           0.0f, depth_rev ? 1.0f : 0.0f };   /* CPU-made: not tinted; w: reversed depth */
            SDL_PushGPUVertexUniformData(cmd, 0, b, sizeof b);
            SDL_DrawGPUIndexedPrimitives(pass, prof_frame && prof_skip == 4 && c->index_count > 3 ? 3
                                         : c->index_count, 1, c->first_index, -(Sint32)c->vbase, 0);
            prof_draws++;
        }
        rec_sdl_ns += SDL_GetTicksNS() - rt1;
        rec_draws++;
    }
    if (pass) {
        SDL_EndGPURenderPass(pass);
        prof_cut(&cmd, 0);
    }
    {   /* A picture that left out much of its frame (the owner's flashes:
         * a cyan frame, the scene as flat shapes, interpolating only):
         * how many draws, and why. */
        uint32_t building = pic_skipped, out = building + pic_novert + pic_nopipe;
        pic_building = building;
        static uint64_t win;
        static uint32_t logs;
        if (F->frame >= win + 600) {
            win = F->frame;
            logs = 0;
        }
        uint32_t nvsh = 0, nvout = 0;
        for (uint32_t k = 0; k < F->ncmds; k++)
            if (F->cmds[k].kind == CMD_DRAW && F->cmds[k].vsh) {
                nvsh++;
                nvout += F->cmds[k].vout_base >= 0;
            }
        pic_bad = pic_draws >= 20 && out * 2 >= pic_draws;
        if (pic_draws >= 20 && out * 4 >= pic_draws && logs++ < 10)
            SDL_Log("gfx: frame %llu %s left out %u of %u draws: %u pipelines building, %u no pipeline, %u no "
                    "vertices; pre-pass outputs for %u of %u program draws%s", (unsigned long long)F->frame,
                    P ? "(in between)" : "(as drawn)", out, pic_draws, building, pic_nopipe, pic_novert, nvout,
                    nvsh, "");
    }
    if (bloom_at == F->ncmds && replay_limit >= F->ncmds)     /* the last 3D draw was the frame's last command */
        bloom_pass(cmd, bloom);
    prof_cmd_out = cmd;
    rec_replay_ns += SDL_GetTicksNS() - replay_t0;
}

/* Read the frame target back and write it as a BMP. Slow; debugging only. */
static void save_texture(SDL_GPUCommandBuffer **cmdp, SDL_GPUTexture *tex, int w, int h, const char *path)
{
    SDL_GPUTransferBufferCreateInfo tbi;
    SDL_GPUTransferBuffer *tb;
    SDL_GPUTextureRegion src;
    SDL_GPUTextureTransferInfo dst;
    SDL_GPUCopyPass *copy;
    SDL_GPUFence *fence;
    void *pixels;

    SDL_zero(tbi);
    tbi.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tbi.size = (Uint32)(w * h * 4);
    tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
    if (!tb)
        return;
    copy = SDL_BeginGPUCopyPass(*cmdp);
    SDL_zero(src);
    src.texture = tex;
    src.w = (Uint32)w;
    src.h = (Uint32)h;
    src.d = 1;
    SDL_zero(dst);
    dst.transfer_buffer = tb;
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
    SDL_EndGPUCopyPass(copy);

    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(*cmdp);
    *cmdp = NULL;
    if (fence) {
        SDL_WaitForGPUFences(dev, true, &fence, 1);
        SDL_ReleaseGPUFence(dev, fence);
    }
    pixels = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (pixels) {
        SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ABGR8888, pixels, w * 4);
        if (s) {
            SDL_SaveBMP(s, path);
            SDL_DestroySurface(s);
        }
        SDL_UnmapGPUTransferBuffer(dev, tb);
    }
    SDL_ReleaseGPUTransferBuffer(dev, tb);
}

static void save_screenshot(SDL_GPUCommandBuffer **cmdp, const char *dir, const char *name)
{
    char path[1024];

    snprintf(path, sizeof path, "%s/%s_%05llu.bmp", dir, name, (unsigned long long)F->frame);
    save_texture(cmdp, output, sc(frame_w), sc(frame_h), path);
}

/* MDR_CAPTURE_NOSHADOW=1: at the capture frame, save the frame's last
 * target twice, with its shadow maps and with each read as lit
 * (capture_<frame>_shadow.bmp, capture_<frame>_noshadow.bmp). */
static void capture_shadows(void)
{
    const char *e = getenv("MDR_CAPTURE_NOSHADOW");

    if (!e || !atoi(e))
        return;
    for (int k = 0; k < 2; k++) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
        char path[64];
        Uint32 w, h;

        if (!cmd)
            break;
        no_shadows = k == 1;
        replay(cmd);
        cur_size(&w, &h);
        snprintf(path, sizeof path, "capture_%05llu_%s.bmp", (unsigned long long)F->frame,
                 k ? "noshadow" : "shadow");
        save_texture(&cmd, cur_color(), (int)w, (int)h, path);
        if (cmd)
            SDL_SubmitGPUCommandBuffer(cmd);
    }
    no_shadows = false;
}

/* MDR_CAPTURE_CPUVSH=1: at the capture frame, save the frame's last target
 * with its vertex programs run on the GPU and on the CPU
 * (capture_<frame>_gpuvsh.bmp, capture_<frame>_cpuvsh.bmp); d3d_hle records
 * both for that frame. */
static void capture_vsh(void)
{
    const char *e = getenv("MDR_CAPTURE_CPUVSH");

    if (!e || !atoi(e))
        return;
    for (int k = 0; k < 2; k++) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
        char path[64];
        Uint32 w, h;

        if (!cmd)
            break;
        cpu_vsh = k == 1;
        replay(cmd);
        cur_size(&w, &h);
        snprintf(path, sizeof path, "capture_%05llu_%s.bmp", (unsigned long long)F->frame,
                 k ? "cpuvsh" : "gpuvsh");
        save_texture(&cmd, cur_color(), (int)w, (int)h, path);
        if (cmd)
            SDL_SubmitGPUCommandBuffer(cmd);
    }
    cpu_vsh = false;
}

/* The across-models search's index (match_frames): a frame's vertex-program
 * draws by what a candidate must share, sorted by key, then by place. */
typedef struct { uint64_t key; uint32_t q; } lod_key;

static uint64_t lod_hash(uint64_t target, int32_t w0, int32_t w1, uint64_t tex)
{
    uint64_t h = 1469598103934665603ull;
    uint64_t v[4] = { target, (uint32_t)w0, (uint32_t)w1, tex };
    for (int i = 0; i < 4; i++) {
        h ^= v[i];
        h *= 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
}

static int lod_key_cmp(const void *x, const void *y)
{
    const lod_key *a = x, *b = y;
    if (a->key != b->key)
        return a->key < b->key ? -1 : 1;
    return a->q < b->q ? -1 : a->q > b->q;
}

/* MDR_CAPTURE_INTERP=1: at the capture frame, save the frame between the
 * one before and it at t 0, 0.5 and 1 (capture_<frame>_t000.bmp, _t050,
 * _t100): matched draws should sit halfway in the middle one. */
static void match_frames(frame_data *prev, frame_data *cur);
static bool dbg_groups;
static bool is_3d(const frame_data *f, const command *c);
static bool draw_corners(const frame_data *f, const command *c, float out[8]);

static void capture_interp_main(frame_data *prev, frame_data *cur)
{
    dbg_groups = getenv("MDR_DBG_GROUPS") != NULL;
    const char *e = getenv("MDR_CAPTURE_INTERP");
    static const float ts[3] = { 0.0f, 0.5f, 1.0f };

    if (!e || !atoi(e))
        return;
    match_frames(prev, cur);
    dbg_groups = false;
    if (getenv("MDR_DBG_GROUPS"))
        for (uint32_t i = 0; i < cur->ncmds; i++) {
            const command *c = &cur->cmds[i];
            float b4[8], pa[8];
            if (c->kind != CMD_DRAW || c->unpaired || !draw_corners(cur, c, b4))
                continue;
            if (c->fvf >= 0 && !(cur->fvf_us[c->fvf].layout0[2] & MDR_FVF_PRE)) {
                const mdr_fvf_uniforms *u = &cur->fvf_us[c->fvf];
                float x0 = u->prev_wvp[12] / u->prev_wvp[15], y0 = u->prev_wvp[13] / u->prev_wvp[15];
                float x1 = u->wvp[12] / u->wvp[15], y1 = u->wvp[13] / u->wvp[15];
                if (SDL_fabsf(x1 - x0) + SDL_fabsf(y1 - y0) > 0.1f)
                    SDL_Log("moved: cmd %u kind 2 nv %u tex %08x ndc %.2f,%.2f -> %.2f,%.2f", i, c->id_nv,
                            (unsigned)c->draw.tex[0].data, x0, y0, x1, y1);
            } else if (!c->vsh && c->fvf < 0 && c->prev_vbase >= 0) {
                memcpy(pa, prev->verts[c->prev_vbase].pos, 16);
                if (SDL_fabsf(pa[0] / pa[3] - b4[0] / b4[3]) + SDL_fabsf(pa[1] / pa[3] - b4[1] / b4[3]) > 0.1f)
                    SDL_Log("moved: cmd %u kind 3 nv %u tex %08x clip %.2f,%.2f -> %.2f,%.2f", i, c->id_nv,
                            (unsigned)c->draw.tex[0].data, pa[0] / pa[3], pa[1] / pa[3], b4[0] / b4[3], b4[1] / b4[3]);
            }
        }
    if (getenv("MDR_DBG_GROUPS"))     /* paired 3D fixed-function draws whose texturing moved */
        for (uint32_t i = 0; i < cur->ncmds; i++) {
            const command *c = &cur->cmds[i];
            const mdr_fvf_uniforms *u, *pu;
            float dm = 0.0f, duv[2] = { 0.0f, 0.0f };
            int tts = 0;
            if (c->kind != CMD_DRAW || c->unpaired || c->fvf < 0 || !is_3d(cur, c))
                continue;
            u = &cur->fvf_us[c->fvf];
            pu = &prev->fvf_us[prev->cmds[c->pair_prev].fvf];
            for (int st = 0; st < 4; st++)
                if (u->stage_tt[st] & 0xFF) {
                    tts |= 1 << st;
                    for (int m = 0; m < 16; m++)
                        dm = SDL_max(dm, SDL_fabsf(u->tex[st][m] - pu->tex[st][m]));
                }
            if (u->layout0[3] > 0 && pu->layout0[3] > 0) {
                float a[2], b[2];
                uint32_t oa = (uint32_t)u->layout0[0] + (uint32_t)u->tc_off[0];
                uint32_t ob = (uint32_t)pu->layout0[0] + (uint32_t)pu->tc_off[0];
                if (oa + 8 <= cur->nblob && ob + 8 <= prev->nblob) {
                    memcpy(a, cur->blob + oa, 8);
                    memcpy(b, prev->blob + ob, 8);
                    duv[0] = a[0] - b[0];
                    duv[1] = a[1] - b[1];
                }
            }
            if (dm > 1e-5f || SDL_fabsf(duv[0]) > 1e-5f || SDL_fabsf(duv[1]) > 1e-5f)
                SDL_Log("uvmove: cmd %u nv %u tex %08x tt stages %x matrix moved %g; uv0 moved %g,%g", i, c->id_nv,
                        (unsigned)c->draw.tex[0].data, tts, dm, duv[0], duv[1]);
        }
    if (getenv("MDR_DBG_GROUPS"))
        for (uint32_t i = 0; i < cur->ncmds; i++) {
            const command *c = &cur->cmds[i];
            float a4[8];
            if (c->kind != CMD_DRAW || !c->unpaired)
                continue;
            if (!draw_corners(cur, c, a4))
                memset(a4, 0, sizeof a4);
            SDL_Log("unp: cmd %u kind %d pre %d src %d nv %u idx %u tex %08x blend %d v0 %.1f %.1f %.1f %.1f",
                    i, c->vsh ? 1 : c->fvf >= 0 ? 2 : 3,
                    c->fvf >= 0 ? !!(cur->fvf_us[c->fvf].layout0[2] & MDR_FVF_PRE) : 0, c->id_src != 0, c->id_nv,
                    c->vsh || c->fvf >= 0 ? c->vsh_index_count : c->index_count, (unsigned)c->draw.tex[0].data,
                    c->draw.ps.blend_enable, a4[0], a4[1], a4[2], a4[3]);
        }
    for (int k = 0; k < 3; k++) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
        char path[64];
        Uint32 w, h;

        if (!cmd)
            break;
        F = prev;           /* prev on the GPU first, as when interpolating */
        upload_frame(cmd);
        F = cur;
        P = prev;
        blend = ts[k];
        replay(cmd);
        cur_target = NULL;
        cur_size(&w, &h);
        snprintf(path, sizeof path, "capture_%05llu_t%03d.bmp", (unsigned long long)cur->frame,
                 (int)(ts[k] * 100));
        save_texture(&cmd, cur_color(), (int)w, (int)h, path);
        if (cmd)
            SDL_SubmitGPUCommandBuffer(cmd);
    }
    {   /* and the frame before as it is: t 0 should match it */
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
        char path[64];
        Uint32 w, h;
        if (cmd) {
            F = prev;
            P = NULL;
            blend = 1.0f;
            replay(cmd);
            cur_target = NULL;
            cur_size(&w, &h);
            snprintf(path, sizeof path, "capture_%05llu_prev.bmp", (unsigned long long)cur->frame);
            save_texture(&cmd, cur_color(), (int)w, (int)h, path);
            if (cmd)
                SDL_SubmitGPUCommandBuffer(cmd);
            F = cur;
        }
    }
    P = NULL;
    blend = 1.0f;
}

static void capture_interp(frame_data *prev, frame_data *cur)
{
    tls_drawing = true;
    capture_interp_main(prev, cur);
    tls_drawing = false;
}

/* At the capture frame: each texture's GPU copy, every mip level, against
 * what its guest memory decodes to now. A level that differs while its
 * texture is marked uploaded with the same hash lost an upload. */
static void capture_check_textures(void)
{
    uint32_t bad = 0, checked = 0;

    SDL_WaitForGPUIdle(dev);
    for (int i = 0; i < ntextures; i++) {
        gtex *g = &textures[i];
        mdr_xtex_info info;
        uint32_t levels;
        const uint8_t *src;

        if (!g->uploaded || g->last_used + 2 < F->frame || g->bc)     /* BC: the blocks as they are */
            continue;
        mdr_xtex_describe(g->format_word, g->size_word, &info);
        if (!info.known)
            continue;
        levels = tex_level0 ? 1 : mdr_xtex_level_count(&info);
        src = (const uint8_t *)((uintptr_t)(g->data | 0x80000000u) + g_xbox_mem_offset);
        for (uint32_t l = 0; l < levels; l++) {
            mdr_xtex_info li;
            uint32_t off, need, diff = 0;
            uint8_t *want;
            SDL_GPUTransferBufferCreateInfo tbi = { SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 0, 0 };
            SDL_GPUTransferBuffer *tb;
            SDL_GPUCommandBuffer *cmd;
            SDL_GPUCopyPass *copy;
            SDL_GPUTextureRegion r;
            SDL_GPUTextureTransferInfo dst;
            SDL_GPUFence *fence;
            const uint8_t *got;

            mdr_xtex_level(&info, l, &li, &off);
            need = li.width * li.height * 4;
            want = SDL_malloc(need);
            mdr_xtex_decode(&li, src + off, want);
            tbi.size = need;
            tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
            cmd = SDL_AcquireGPUCommandBuffer(dev);
            copy = SDL_BeginGPUCopyPass(cmd);
            SDL_zero(r);
            r.texture = g->tex;
            r.mip_level = l;
            r.w = li.width;
            r.h = li.height;
            r.d = 1;
            SDL_zero(dst);
            dst.transfer_buffer = tb;
            SDL_DownloadFromGPUTexture(copy, &r, &dst);
            SDL_EndGPUCopyPass(copy);
            fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
            SDL_WaitForGPUFences(dev, true, &fence, 1);
            SDL_ReleaseGPUFence(dev, fence);
            got = SDL_MapGPUTransferBuffer(dev, tb, false);
            for (uint32_t k = 0; k < need; k++)
                diff += got[k] != want[k];
            SDL_UnmapGPUTransferBuffer(dev, tb);
            SDL_ReleaseGPUTransferBuffer(dev, tb);
            SDL_free(want);
            checked++;
            if (diff) {
                mdr_xtex_info last;
                uint32_t lo;
                mdr_xtex_level(&info, levels - 1, &last, &lo);
                bad++;
                SDL_Log("capture: texture %08x fmt %08x level %u (%ux%u of %u levels): %u of %u bytes differ on the GPU"
                        " (hash kept %016llx, now %016llx, last used %llu, staged in %llu, frame %llu)",
                        g->data, g->format_word, l, li.width, li.height, levels, diff, need,
                        (unsigned long long)g->hash, (unsigned long long)hash_bytes(src, lo + last.bytes),
                        (unsigned long long)g->last_used, (unsigned long long)g->staged_in,
                        (unsigned long long)F->frame);
            }
        }
    }
    SDL_Log("capture: %u texture levels checked against guest memory, %u differ", checked, bad);
}

static void capture_steps(void)
{
    const char *e = getenv("MDR_CAPTURE_STEP");
    uint32_t step = e ? (uint32_t)atol(e) : 0, total = F->ncmds;

    if (!step)
        return;
    for (uint32_t lim = step; lim < total; lim += step) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(dev);
        char path[64];
        Uint32 w, h;

        if (!cmd)
            break;
        replay_limit = lim;
        replay(cmd);
        cur_size(&w, &h);
        snprintf(path, sizeof path, "capture_%05llu_%04u.bmp", (unsigned long long)F->frame, lim);
        save_texture(&cmd, cur_color(), (int)w, (int)h, path);
        if (cmd)
            SDL_SubmitGPUCommandBuffer(cmd);
    }
    replay_limit = UINT32_MAX;
}

/* Handles window and key events. Only the thread that made the window may
 * (Windows sends its messages there); elsewhere this does nothing. */
/* Escape gave the mouse back to the desktop (mdr_gfx_pump_events). */
static bool mouse_released;

/* Mouse motion only, the rest left queued: while frame generation spaces
 * its pictures (lsfg_show) the main loop is not pumping, and the game would
 * read the mouse up to a game frame late. */
static void take_mouse_motion(void)
{
    SDL_Event ev[16];
    int n;

    SDL_PumpEvents();
    while ((n = SDL_PeepEvents(ev, 16, SDL_GETEVENT, SDL_EVENT_MOUSE_MOTION, SDL_EVENT_MOUSE_MOTION)) > 0)
        for (int i = 0; i < n; i++)
            if (window && SDL_GetWindowRelativeMouseMode(window))
                mdr_mouse_add(ev[i].motion.xrel, ev[i].motion.yrel);
}

bool mdr_gfx_pump_events(void)
{
    SDL_Event ev;
    bool keep_going = true;

    if (window_thread && SDL_GetCurrentThreadID() != window_thread)
        return true;
    mdr_input_script_keys();
    mdr_mixer_poll();
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_QUIT)
            keep_going = false;
        if (ev.type == SDL_EVENT_MOUSE_MOTION && window && SDL_GetWindowRelativeMouseMode(window))
            mdr_mouse_add(ev.motion.xrel, ev.motion.yrel);
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE && !mdr_overlay_open())
            mouse_released = true;      /* Escape gives the mouse back */
        if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_WINDOW_FOCUS_LOST)
            mouse_released = false;     /* a click (or coming back) takes it again */
        /* Remember the window (saved when the game closes, see note_quit):
         * its place and size when neither fullscreen nor maximized. */
        if ((ev.type == SDL_EVENT_WINDOW_MOVED || ev.type == SDL_EVENT_WINDOW_RESIZED ||
             ev.type == SDL_EVENT_WINDOW_MAXIMIZED || ev.type == SDL_EVENT_WINDOW_RESTORED) && window) {
            mdr_settings *st = mdr_settings_get();
            SDL_WindowFlags fl = SDL_GetWindowFlags(window);
            if (!(fl & SDL_WINDOW_FULLSCREEN)) {
                st->win_maximized = (fl & SDL_WINDOW_MAXIMIZED) != 0;
                if (!st->win_maximized) {
                    SDL_GetWindowPosition(window, &st->win_x, &st->win_y);
                    SDL_GetWindowSize(window, &st->win_w, &st->win_h);
                }
            }
        }
        if (mdr_overlay_event(&ev))
            continue;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F11 && !ev.key.repeat) {
            mdr_dump_threads();
            mdr_dump_guest_waits();
        }
        /* Alt+Enter: borderless fullscreen (the desktop's mode) or back. */
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT) &&
            !ev.key.repeat && window) {
            mdr_settings *st = mdr_settings_get();
            st->fullscreen = !st->fullscreen;
            SDL_SetWindowFullscreen(window, st->fullscreen);
            mdr_settings_save();
            continue;
        }
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F12 && !ev.key.repeat) {
            /* The next whole frame: frames + 1 is often being recorded
             * already, and draws recorded before the key missed what a
             * capture records (the CPU's vertices beside GPU vertex-program
             * draws: MDR_CAPTURE_CPUVSH drew a frame twice the same way). */
            capture_frame = frames + 2;
            SDL_Log("capture: frame %llu", (unsigned long long)capture_frame);
        }
    }
    if (window) {
        /* The game has the mouse (hidden, held in the window) for mouse
         * aim while it is the window in front and the options are shut. */
        bool want = mdr_settings_get()->mouse_aim && !mouse_released && !mdr_overlay_open() &&
                    (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
        if (want != SDL_GetWindowRelativeMouseMode(window))
            SDL_SetWindowRelativeMouseMode(window, want);
        mdr_mouse_set_captured(want);
    }
    return keep_going;
}

/* The finished frame onto the window, 4:3, 16:9 (the game's widescreen
 * mode) or stretched, softened if asked,
 * with the overlay over it. */
/* The window's image, taken before the frame was drawn (draw_frame_main,
 * interpolating): present_to_window then uses it. */
static SDL_GPUTexture *pre_swap;
static Uint32 pre_sw, pre_sh;

static SDL_GPUTexture *lsfg_target(Uint32 *w, Uint32 *h);

static void present_to_window(SDL_GPUCommandBuffer *cmd)
{
    const mdr_settings *st = mdr_settings_get();
    SDL_GPUTexture *swap = NULL;
    Uint32 sw = 0, sh = 0;
    SDL_Surface *img;
    bool changed;
    SDL_GPUColorTargetInfo ct;
    SDL_GPURenderPass *pass;
    SDL_GPUViewport vp, fitv, cvp;
    SDL_Rect csc;
    bool cap_draw = false;

    if (!have_swapchain || !screen_pipeline)
        return;
    img = mdr_overlay_image(&changed);
    if (img && changed && overlay_tex) {
        Uint32 bytes = MDR_OVERLAY_W * MDR_OVERLAY_H * 4;
        SDL_GPUTransferBufferCreateInfo tbi = { SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0 };
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tbi);
        if (tb) {
            uint8_t *map = SDL_MapGPUTransferBuffer(dev, tb, false);
            SDL_GPUTextureTransferInfo src;
            SDL_GPUTextureRegion dst;
            SDL_GPUCopyPass *copy;

            for (int y = 0; y < MDR_OVERLAY_H; y++)
                memcpy(map + (size_t)y * MDR_OVERLAY_W * 4, (uint8_t *)img->pixels + (size_t)y * img->pitch,
                       MDR_OVERLAY_W * 4);
            SDL_UnmapGPUTransferBuffer(dev, tb);
            copy = SDL_BeginGPUCopyPass(cmd);
            SDL_zero(src);
            src.transfer_buffer = tb;
            SDL_zero(dst);
            dst.texture = overlay_tex;
            dst.w = MDR_OVERLAY_W;
            dst.h = MDR_OVERLAY_H;
            dst.d = 1;
            SDL_UploadToGPUTexture(copy, &src, &dst, false);
            SDL_EndGPUCopyPass(copy);
            SDL_ReleaseGPUTransferBuffer(dev, tb);
        }
    }
    {   /* Blocks while the GPU still has the frames in flight: GPU-bound time. */
        Uint64 t0 = SDL_GetTicksNS();
        bool ok = pre_swap || ls_draw ? true : SDL_WaitAndAcquireGPUSwapchainTexture(cmd, window, &swap, &sw, &sh);
        if (ls_draw)
            swap = lsfg_target(&sw, &sh);
        if (pre_swap) {
            swap = pre_swap;
            sw = pre_sw;
            sh = pre_sh;
            pre_swap = NULL;
        }
        main_wait_ns += SDL_GetTicksNS() - t0;
        if (!ok || !swap)
            return;
#ifdef __ANDROID__
        if (!ls_draw) {     /* the picture's size against the window's, for shared logs (patches/SDL/0005) */
            static Uint32 was_w, was_h;
            static int was_ww, was_wh;
            int ww = 0, wh = 0;
            SDL_GetWindowSizeInPixels(window, &ww, &wh);
            if (sw != was_w || sh != was_h || ww != was_ww || wh != was_wh) {
                SDL_Log("gfx: pictures %ux%u, window %dx%d%s", sw, sh, ww, wh,
                        (int)sw == ww && (int)sh == wh ? "" : ": they differ");
                was_w = sw;
                was_h = sh;
                was_ww = ww;
                was_wh = wh;
            }
        }
#endif
    }
    {   /* The picture: the game's 4:3, or 16:9 in its widescreen mode. fit:
         * all of it, bars elsewhere -- also where the overlay goes, so it is
         * whole in every mode; zoomed to fill, the overflow cut off;
         * stretched to the window. */
        float aw = mdr_widescreen_active() ? frame_h * mdr_widescreen_ratio() : (float)frame_w;
        float kf = SDL_min((float)sw / aw, (float)sh / frame_h);
        float kz = SDL_max((float)sw / aw, (float)sh / frame_h);
        /* Zoom only for the main program (Mad Dash's): Orta Recomp's
         * second one, pd1, was 4:3 only, and zoomed to a 21:9 window it
         * lost 40% of its height. A second program keeps bars. */
        float k = st->fit == MDR_FIT_ZOOM && mdr_program_active() == MDR_PROGRAM_MAIN ? kz : kf;
        float mr[4];
        SDL_zero(fitv);
        fitv.w = SDL_floorf(aw * kf);
        fitv.h = SDL_floorf(frame_h * kf);
        fitv.x = SDL_floorf((sw - fitv.w) / 2);
        fitv.y = SDL_floorf((sh - fitv.h) / 2);
        fitv.max_depth = 1.0f;
        mdr_overlay_set_rect(fitv.x, fitv.y, fitv.w, fitv.h);    /* the menu's clicks and taps */
        SDL_zero(vp);
        if (shown_movie && st->movie_fit != MDR_MOVIE_ORIGINAL) {
            memcpy(mr, shown_movie_rect, sizeof mr);
            /* A movie: its picture (square pixels in the 4:3 frame, in
             * either aspect mode) placed by the Movies setting, the frame
             * around it -- its black bars -- off the window or black. */
            float rw = mr[2] - mr[0], rh = mr[3] - mr[1];
            float kx = SDL_min((float)sw / rw, (float)sh / rh), ky;
            if (st->movie_fit == MDR_MOVIE_ZOOM)
                kx = SDL_max((float)sw / rw, (float)sh / rh);
            ky = kx;
            if (st->movie_fit == MDR_MOVIE_STRETCH) {
                kx = (float)sw / rw;
                ky = (float)sh / rh;
            }
            vp.w = SDL_floorf(frame_w * kx);
            vp.h = SDL_floorf(frame_h * ky);
            vp.x = SDL_floorf(((float)sw - rw * kx) / 2 - mr[0] * kx);
            vp.y = SDL_floorf(((float)sh - rh * ky) / 2 - mr[1] * ky);
            if (shown_cap && caption_pipeline) {
                /* The caption (subtitles outside the picture) over the
                 * picture's bottom, at the picture's scale or smaller to
                 * fit the window's width, centred, a little above the
                 * bottom of the picture or of the window. */
                const float *cr = shown_cap_rect;
                float cw = cr[2] - cr[0], ch = cr[3] - cr[1];
                float kc = SDL_min(SDL_min(kx, ky), (float)sw / cw);
                float bottom = SDL_min((float)sh, ((float)sh + rh * ky) / 2) - 0.03f * (float)sh;
                float tx = SDL_floorf(((float)sw - cw * kc) / 2), ty = SDL_floorf(bottom - ch * kc);
                SDL_zero(cvp);
                cvp.w = SDL_floorf(frame_w * kc);
                cvp.h = SDL_floorf(frame_h * kc);
                cvp.x = tx - SDL_floorf(cr[0] * kc);
                cvp.y = ty - SDL_floorf(cr[1] * kc);
                cvp.max_depth = 1.0f;
                csc.x = (int)tx;
                csc.y = (int)SDL_max(ty, 0.0f);
                csc.w = (int)SDL_ceilf(cw * kc);
                csc.h = (int)SDL_ceilf(ch * kc);
                cap_draw = csc.w > 0 && csc.h > 0;
            }
            {
                static Uint32 told_w, told_h;
                static float told_r[4];
                if (told_w != sw || told_h != sh || memcmp(told_r, mr, sizeof mr) != 0) {
                    told_w = sw;
                    told_h = sh;
                    memcpy(told_r, mr, sizeof mr);
                    SDL_Log("gfx: a movie: its %gx%g picture at %g,%g alone, %gx%g in the %ux%u window", rw, rh,
                            mr[0], mr[1], SDL_floorf(rw * kx), SDL_floorf(rh * ky), sw, sh);
                }
            }
        } else if (st->fit == MDR_FIT_STRETCH) {
            vp.w = (float)sw;
            vp.h = (float)sh;
        } else {
            vp.w = SDL_floorf(aw * k);
            vp.h = SDL_floorf(frame_h * k);
            vp.x = SDL_floorf((sw - vp.w) / 2);
            vp.y = SDL_floorf((sh - vp.h) / 2);
        }
        vp.max_depth = 1.0f;
    }
    SDL_zero(ct);
    ct.texture = swap;
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    ct.clear_color.a = 1.0f;
    pass = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!pass)
        return;
    {
        SDL_GPUTextureSamplerBinding tsb = { output, linear };
        float params[4] = { st->soft_filter ? 1.0f : 0.0f, 1.0f / (float)frame_h, st->fxaa && st->msaa == 1 ? 1.0f : 0.0f, 0 };
        SDL_SetGPUViewport(pass, &vp);
        SDL_BindGPUGraphicsPipeline(pass, screen_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0, &tsb, 1);
        SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof params);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        if (cap_draw) {
            SDL_Rect all = { 0, 0, (int)sw, (int)sh };
            SDL_SetGPUViewport(pass, &cvp);
            SDL_SetGPUScissor(pass, &csc);
            SDL_BindGPUGraphicsPipeline(pass, caption_pipeline);
            SDL_BindGPUFragmentSamplers(pass, 0, &tsb, 1);
            SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof params);
            SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            SDL_SetGPUScissor(pass, &all);
        }
    }
    if (img && overlay_tex && overlay_pipeline) {
        SDL_GPUTextureSamplerBinding tsb = { overlay_tex, linear };
        float params[4] = { 0, 0, 0, 0 };
        SDL_SetGPUViewport(pass, &fitv);
        SDL_BindGPUGraphicsPipeline(pass, overlay_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0, &tsb, 1);
        SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof params);
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    }
    SDL_EndGPURenderPass(pass);
    ls_drawn = ls_draw;
}

/* Frame generation's picture of the window: the window's size and format. */
static SDL_GPUTexture *lsfg_target(Uint32 *w, Uint32 *h)
{
    int ww = 0, wh = 0;

    SDL_GetWindowSizeInPixels(window, &ww, &wh);
    if (ww <= 0 || wh <= 0 || (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED))
        return NULL;
    if (!ls_tex || ls_w != (Uint32)ww || ls_h != (Uint32)wh) {
        SDL_GPUTextureCreateInfo ti;
        if (ls_tex) {
            SDL_WaitForGPUIdle(dev);
            SDL_ReleaseGPUTexture(dev, ls_tex);
        }
        SDL_zero(ti);
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = SDL_GetGPUSwapchainTextureFormat(dev, window);
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;     /* kept as a color target between passes */
        ti.width = (Uint32)ww;
        ti.height = (Uint32)wh;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        ls_tex = SDL_CreateGPUTexture(dev, &ti);
        ls_w = ls_tex ? (Uint32)ww : 0;
        ls_h = ls_tex ? (Uint32)wh : 0;
    }
    *w = ls_w;
    *h = ls_h;
    return ls_tex;
}

/* The game frame in ls_tex once the GPU has done the generating: the
 * frames generated before it, spaced over the time between game frames,
 * then the frame itself, each into a swap chain image of its own. A cut to
 * another scene shows the frame alone. The number of pictures shown. */
static int lsfg_show(uint32_t generated)
{
    int shown = 0;
#ifdef MDR_HAVE_LSFG
    Uint64 spacing, first = 0;

    if (mdr_lsfg_scene_cut())
        generated = 0;
    spacing = mdr_lsfg_spacing(generated + 1);
    for (uint32_t f = 0; f <= generated; f++) {
        SDL_GPUCommandBuffer *c;
        SDL_GPUTexture *swap = NULL;
        Uint32 sw = 0, sh = 0;
        Uint64 t0;

        if (f > 0 && spacing) {
            Uint64 due = first + spacing * f, now;
            take_mouse_motion();
            now = SDL_GetTicksNS();
            if (due > now)
                SDL_DelayPrecise(due - now);
        }
        c = SDL_AcquireGPUCommandBuffer(dev);
        if (!c)
            break;
        t0 = SDL_GetTicksNS();
        if (!SDL_WaitAndAcquireGPUSwapchainTexture(c, window, &swap, &sw, &sh))
            swap = NULL;
        main_wait_ns += SDL_GetTicksNS() - t0;
        if (swap)
            mdr_lsfg_record_output(c, f < generated ? (int)f : -1, ls_tex, ls_w, ls_h, swap, sw, sh);
        SDL_SubmitGPUCommandBuffer(c);
        if (!swap)
            break;
        if (f == 0)
            first = SDL_GetTicksNS();
        shown++;
    }
#else
    (void)generated;
#endif
    return shown;
}

bool mdr_gfx_lsfg_active(void)
{
    return lsfg_on;
}

/* ── Frame interpolation ─────────────────────────────────────────────────
 * The game runs at 60; frames between two of its frames are drawn by
 * blending each draw of the newer frame with the same draw in the frame
 * before. "The same draw" is a guess from what the draw drew from: the kind
 * of draw, its program (or fixed-function layout), the host address of its
 * vertex data, vertex and index counts and first texture. Draws alike in
 * all of that (a flock of one enemy) pair up nearest first: by how little
 * their matrices, or their program constants, differ between the frames.
 * The game's draw order is no guide -- it sorts see-through things by
 * depth, and pairing in order swapped them as they flew. A group whose
 * size changed (a pack losing and gaining members) still pairs as far as
 * it goes: refusing the whole group made it jump between the blended past
 * and the unblended newer frame as members came and went. A draw whose
 * partner is far beyond its own nearest is not blended either. A
 * fixed-function draw whose position on screen jumps (a teleport, a new
 * object recycling a buffer) is not blended either, and when over half of
 * those on screen do, the camera cut and nothing is. Unblended draws show
 * the newer frame. */

typedef struct draw_key {
    uint64_t h;
    uint32_t cmd;
} draw_key;

/* A screen-space draw's place in its texture: the first vertex's stage-0
 * coordinates. Glyphs and icons cut from one atlas are
 * alike in every other way, and games draw them from the same buffer slots
 * whichever they are: JSRF's custom-graffiti keyboard's "3" paired with the
 * "4" beside it when the selection moved and showed between them for a
 * frame. 0 for 3D draws and vertex programs (their texture coordinates move
 * with animation, and Orta's world draws have no view of their own, so a
 * "no view" UI plane cannot be told from them) and when unknown. */
static uint64_t uv_sig(const frame_data *f, const command *c)
{
    float uv[2];

    if (c->vsh)
        return 0;
    if (c->fvf >= 0) {
        const mdr_fvf_uniforms *u = &f->fvf_us[c->fvf];
        int set = u->stage_set[0];
        if (!(u->layout0[2] & MDR_FVF_PRE) || set < 0 || set >= u->layout0[3] || set >= 4 || u->tc_n[set] < 2)
            return 0;
        if ((uint32_t)u->layout0[0] + (uint32_t)u->tc_off[set] + 8u > f->nblob)
            return 0;
        memcpy(uv, f->blob + u->layout0[0] + u->tc_off[set], 8);
    } else {
        if (!c->index_count || c->first_index >= f->nindices || f->indices[c->first_index] >= f->nverts)
            return 0;
        memcpy(uv, f->verts[f->indices[c->first_index]].tc[0], 8);
    }
    if (!(SDL_fabsf(uv[0]) < 1e6f && SDL_fabsf(uv[1]) < 1e6f))
        return 0;                       /* NaN or huge: unknown */
    /* to 1/4096: the same place in the atlas, whatever float noise */
    return ((uint64_t)(uint32_t)(int32_t)lroundf(uv[0] * 4096.0f) << 32) | (uint32_t)(int32_t)lroundf(uv[1] * 4096.0f);
}

/* any_src: whatever vertex data it drew from (match_frames' second pass). */
static uint64_t key_of(const frame_data *f, const command *c, bool any_src, bool any_prog)
{
    uint64_t h = 1469598103934665603ull;
    uint64_t v[8];

    v[0] = c->vsh ? 1 : c->fvf >= 0 ? 2 : 3;
    /* Vertex programs: their program, but for any_prog (match_frames' third
     * pass). Episode 4's battleships draw each part twice in one place, a
     * pass per program: keyed without it, the passes of alike ships paired
     * with each other's and the ships swapped. As a boost or a brake ends the
     * game puts every model on other programs (0x9E -> 0x20E for an enemy's
     * body): those find no partner by program and pair in the third pass. */
    v[1] = c->vsh ? (any_prog ? 0 : (uint64_t)(uint32_t)c->vu.info[0])
         : c->fvf >= 0 ? ((uint64_t)(uint32_t)f->fvf_us[c->fvf].layout0[2] << 32) | (uint32_t)f->fvf_us[c->fvf].layout0[1]
         : c->draw.ps.topology;
    v[2] = any_src ? 0 : c->id_src;
    v[3] = c->id_nv;
    v[4] = c->vsh || c->fvf >= 0 ? c->vsh_index_count : c->index_count;
    v[5] = c->draw.tex[0].data;
    v[6] = c->vsh && !any_prog ? (uint64_t)(uint32_t)c->vu.info[1] : 0;
    v[7] = uv_sig(f, c);    /* screen space: the atlas cell */
    for (int i = 0; i < 8; i++)
        h = (h ^ v[i]) * 1099511628211ull;
    return h;
}

static int cmp_key(const void *a, const void *b)
{
    const draw_key *x = a, *y = b;
    if (x->h != y->h)
        return x->h < y->h ? -1 : 1;
    return x->cmd < y->cmd ? -1 : x->cmd > y->cmd;
}

/* Draws on the GPU from the game's bytes, or from CPU-made vertices with
 * their source known (mdr_gfx_set_draw_source). */
static bool blendable(const command *c)
{
    /* Not a point list (particles): never blended as the CPU made them,
     * and paired on the GPU, many alike made pairing take 17-23 ms. */
    return c->kind == CMD_DRAW && c->id_src && !(c->vsh && c->vu.blend_t[1] != 0.0f);
}

/* A 3D draw: by a vertex program, or fixed-function not pretransformed --
 * not one placed on the screen by its vertices (HUD, menus, CPU-made). */
static bool is_3d(const frame_data *f, const command *c)
{
    return c->vsh || (c->fvf >= 0 && !(f->fvf_us[c->fvf].layout0[2] & MDR_FVF_PRE));
}

/* any_src: only the 3D draws skip[] does not mark, keyed without their
 * data. Screen-space ones stay out: menu words drawn alike (EASY, NORMAL,
 * HARD) each looked like the lone partner of another and jittered. */
/* The render target a draw goes to, for its key: its memory and its size
 * word (the back buffer and Orta's 512x512 target both read data 0). */
static uint64_t target_key(const command *c)
{
    return ((uint64_t)c->surf.size_word << 32) | c->surf.data;
}

static uint32_t keys_of(const frame_data *f, draw_key **keys, uint32_t *cap, bool any_src, bool any_prog,
                        const uint8_t *skip)
{
    uint32_t n = 0;
    uint64_t target = 0;
    for (uint32_t i = 0; i < f->ncmds; i++) {
        /* Draws pair only within the same render target (Concept of
         * Love: JSRF's boost draws the scene into two copies on alternate
         * frames, and paired across them the copies went out of step).
         * Orta draws its scene into a 512x384 target and some of it into a
         * 512x512 one too. */
        if (f->cmds[i].kind == CMD_TARGET)
            target = target_key(&f->cmds[i]);
        if (blendable(&f->cmds[i]) && !(any_src && (skip[i] || !is_3d(f, &f->cmds[i]))) &&
            !(any_prog && !f->cmds[i].vsh)) {
            *keys = grow(*keys, cap, n + 1, sizeof **keys);
            /* 3D draws always without their data's address: the game hands
             * vertex buffers out from a pool, so the same buffer is not
             * the same object (fighters in a pack warped between each
             * other's places); they pair by where they are. Screen-space
             * ones (menu words drawn alike) keep it. */
            (*keys)[n].h = (key_of(f, &f->cmds[i], any_src || is_3d(f, &f->cmds[i]), any_prog) ^ target) *
                           1099511628211ull;
            (*keys)[n].cmd = i;
            n++;
        }
    }
    qsort(*keys, n, sizeof **keys, cmp_key);
    return n;
}

/* Where a fixed-function draw's origin lands on screen (NDC), and whether
 * it is in front of the eye. */
static bool origin_ndc(const float *wvp, float *x, float *y)
{
    float w = wvp[15];
    if (w <= 1e-4f)
        return false;
    *x = wvp[12] / w;
    *y = wvp[13] / w;
    return true;
}

/* Where a draw's first and last vertices are, as the raw floats of its
 * position (fixed-function), or of its first float input (programs):
 * screen pixels for pretransformed sprites, so that HUD pieces drawn alike
 * (one shared vertex area, four vertices) tell apart. False: none read. */
static bool draw_corners(const frame_data *f, const command *c, float out[8])
{
    uint32_t base, stride, n = c->id_nv ? c->id_nv : 1;

    if (!c->vsh && c->fvf < 0) {           /* CPU-made: clip-space positions */
        if (c->vbase + n > f->nverts)
            return false;
        memcpy(out, f->verts[c->vbase].pos, 16);
        memcpy(out + 4, f->verts[c->vbase + n - 1].pos, 16);
        return true;
    }
    if (c->vsh) {
        int r;
        for (r = 0; r < 16; r++)
            if ((c->vu.inputs[r][3] & 15) == 2 && (c->vu.inputs[r][3] >> 4) >= 3)
                break;
        if (r == 16)
            return false;
        base = (uint32_t)c->vu.inputs[r][0] + (uint32_t)c->vu.inputs[r][2];
        stride = (uint32_t)c->vu.inputs[r][1];
    } else {
        base = (uint32_t)f->fvf_us[c->fvf].layout0[0];
        stride = (uint32_t)f->fvf_us[c->fvf].layout0[1];
    }
    for (int k = 0; k < 2; k++) {
        uint32_t at = base + (k ? (n - 1) * stride : 0);
        if (at + 16 > f->nblob)
            return false;
        memcpy(out + k * 4, f->blob + at, 16);
    }
    return true;
}

/* Where two alike draws are, cheaply: the screen and world translation of
 * a fixed-function draw, a program draw's anchors, else its corners. To
 * pick a big group's few nearest before the full distance. */
static bool corners_of(const frame_data *f, const command *c, float out[8]);

/* The same piece, by its first and last vertices' raw positions alike in
 * both frames. Terrain is hundreds of alike four-vertex pieces written into
 * one shared buffer, each with its own place in the level: by where they
 * land on screen alone, a piece near the camera moved further than to its
 * neighbour's place, the neighbour was taken as its nearest, and pieces
 * left without a partner opened seams (the King's fortress, by the lava).
 * A thousandth of the distance, not none: a pack of one model has the same
 * raw positions for every member, which still tell apart by where they are. */
static bool same_corners(const frame_data *pf, const command *pc, const frame_data *cf, const command *c)
{
    float a4[8], b4[8];
    return corners_of(pf, pc, a4) && corners_of(cf, c, b4) && memcmp(a4, b4, sizeof a4) == 0;
}

/* draw_corners, worked out once a draw: pairing compares each draw of a
 * group of alike ones with every other (a group of n, n times n). The
 * cache is the draw's own (written only on the pairing thread). */
static bool corners_of(const frame_data *f, const command *c, float out[8])
{
    command *m = (command *)c;
    if (!m->corners_state)
        m->corners_state = draw_corners(f, c, m->corners) ? 1 : 2;
    if (m->corners_state != 1)
        return false;
    memcpy(out, m->corners, sizeof m->corners);
    return true;
}

/* near_fast's inputs for one draw, read once: a big group's shortlist
 * compares every draw with every other (211 x 209 embers by the King's
 * lava: 44,000 distances a frame, most of pairing's 17-19 ms there). */
typedef struct {
    float fvf[7];       /* fixed-function: its wvp's last row, its world's translation */
    float anchor[4];    /* program: its anchors' x, y */
    float corners[8];
    bool is_fvf, is_vsh, anchored, has_corners;
} near_pos;

static void near_pos_of(const frame_data *f, const command *c, near_pos *p)
{
    p->is_fvf = c->fvf >= 0;
    p->is_vsh = c->vsh != 0;
    p->anchored = c->anchored;
    if (p->is_fvf) {
        const mdr_fvf_uniforms *u = &f->fvf_us[c->fvf];
        for (int i = 0; i < 4; i++)
            p->fvf[i] = u->wvp[12 + i];
        for (int i = 0; i < 3; i++)
            p->fvf[4 + i] = u->world[12 + i];
    }
    p->anchor[0] = c->anchor[0];
    p->anchor[1] = c->anchor[1];
    p->anchor[2] = c->anchor[4];
    p->anchor[3] = c->anchor[5];
    p->has_corners = corners_of(f, c, p->corners);
}

/* A big group's frame-before draws by their raw corners' hash. */
typedef struct { uint64_t h; uint16_t a; } corner_key;

static int corner_key_cmp(const void *x, const void *y)
{
    const corner_key *p = x, *q = y;
    if (p->h != q->h)
        return p->h < q->h ? -1 : 1;
    return p->a < q->a ? -1 : p->a > q->a;
}

/* How far apart two alike draws are, from both draws' near_pos (a: the
 * frame before's): where their vertices or matrices are, a thousandth of
 * that for the same raw corners (same_corners). */
static float near_fast(const near_pos *a, const near_pos *b)
{
    float d = 0.0f;
    bool same = a->has_corners && b->has_corners && memcmp(a->corners, b->corners, sizeof a->corners) == 0;
    if (b->is_fvf && a->is_fvf) {
        for (int i = 0; i < 7; i++)
            d += SDL_fabsf(b->fvf[i] - a->fvf[i]);
    } else if (b->is_vsh && b->anchored && a->anchored) {
        for (int i = 0; i < 4; i++)
            d += SDL_fabsf(b->anchor[i] - a->anchor[i]);
    } else if (a->has_corners && b->has_corners) {
        for (int i = 0; i < 8; i++)
            if (a->corners[i] == a->corners[i] && b->corners[i] == b->corners[i])
                d += SDL_fabsf(a->corners[i] - b->corners[i]);
    }
    if (same)
        d *= 1e-3f;
    return d == d ? d : 3.4e38f;
}

/* The constants' floats a program reads (its consts_read bits), in order:
 * draw_distance summed over all 768 testing each bit, for every pair of a
 * group of alike draws (most of pairing's time on the RP6). Programs are
 * few; their lists are kept (pairing thread). */
static const uint16_t *read_list(const uint8_t m[24], uint16_t *n)
{
    enum { SLOTS = 64 };
    static struct { bool used; uint8_t key[24]; uint16_t n; uint16_t idx[768]; } cache[SLOTS];
    uint32_t h = (uint32_t)hash_bytes(m, 24) % SLOTS, s = h;

    for (uint32_t k = 0; k < SLOTS; k++, s = (s + 1) % SLOTS) {
        if (cache[s].used && !memcmp(cache[s].key, m, 24)) {
            *n = cache[s].n;
            return cache[s].idx;
        }
        if (!cache[s].used)
            break;
    }
    if (cache[s].used)      /* full: this one's place is taken over */
        s = h;
    cache[s].used = true;
    memcpy(cache[s].key, m, 24);
    cache[s].n = 0;
    for (int i = 0; i < 192 * 4; i++)
        if (m[i >> 5] >> ((i >> 2) & 7) & 1)
            cache[s].idx[cache[s].n++] = (uint16_t)i;
    *n = cache[s].n;
    return cache[s].idx;
}

static uint32_t dd_calls;       /* draw_distance this pairing, for the slow-pairing log */

static float draw_distance(const frame_data *pf, const command *pc, const frame_data *cf, const command *c)
{
    dd_calls++;
    float d = pc->id_src == c->id_src ? 0.0f : 1e-3f, a4[8], b4[8];   /* the same data: only a tie-break */

    if (corners_of(pf, pc, a4) && corners_of(cf, c, b4))
        for (int i = 0; i < 8; i++)
            if (a4[i] == a4[i] && b4[i] == b4[i])     /* not NaN */
                d += SDL_fabsf(a4[i] - b4[i]);

    if (!c->vsh && c->fvf < 0)
        return d;                           /* CPU-made: positions only */
    /* Another vertex program (key_of): only a tie-break, as the data. */
    float vsh_other = c->vsh && pc->vsh && (pc->vu.info[0] != c->vu.info[0] || pc->vu.info[1] != c->vu.info[1])
        ? 1e-3f : 0.0f;
    d += vsh_other;
    if (c->vsh && c->anchored && pc->anchored) {
        /* Where the draw is: its first and last vertex through the program
         * (d3d_hle.c). Constants told episode 4's alike battleships apart
         * no better than chance (all 192 read, through a0). */
        /* oPos ends in screen pixels (the program's own viewport transform,
         * which shaders/vsh.vert undoes); z and w are depth, and summed in
         * they swamped the position (a ship's own move measured 396 against
         * 453 for another ship, and packs swapped). x, y only. */
        float e = 0.0f;
        for (int k = 0; k < 2; k++) {
            const float *a = pc->anchor + 4 * k, *b = c->anchor + 4 * k;
            float dx = a[0] - b[0], dy = a[1] - b[1];
            if (dx == dx && dy == dy)       /* not NaN */
                e += SDL_fabsf(dx) + SDL_fabsf(dy);
        }
        if (same_corners(pf, pc, cf, c))    /* the same piece */
            e *= 1e-3f;
        return e + (pc->id_src == c->id_src ? 0.0f : 1e-3f) + vsh_other;
    }
    if (c->vsh && (c->vu.info[2] < 0 || (uint32_t)c->vu.info[2] + 192 > cf->nvconsts ||
                   pc->vu.info[2] < 0 || (uint32_t)pc->vu.info[2] + 192 > pf->nvconsts))
        return 3.4e38f;     /* constants outside the frame's: never near */
    if (c->vsh) {
        /* Only the registers the program reads: the file is shared, and the
         * rest hold whatever the draws before left (episode 4's four alike
         * battleships paired worse with their own last frame than with
         * another, and their constants "jumped"). */
        const float *a = pf->vconsts[pc->vu.info[2]], *b = cf->vconsts[c->vu.info[2]];
        uint16_t n;
        const uint16_t *idx = read_list(c->consts_read, &n);
        for (uint16_t k = 0; k < n; k++) {
            int i = idx[k];
            if (SDL_fabsf(a[i]) < 1e6f && SDL_fabsf(b[i]) < 1e6f)     /* not stale, huge or NaN registers */
                d += SDL_fabsf(a[i] - b[i]);
        }
    } else {
        /* From where it was, or from where it was going (moved on by how it
         * moved the frame before), whichever is nearer: in a pack flying in
         * formation a fighter moves about as far in a frame as the gap to
         * the next, and nearest from where it was paired fighters with
         * their neighbours now and then -- they warped between each
         * other's places. Something that stopped is still found where it
         * was. */
        const float *a = pf->fvf_us[pc->fvf].wvp, *b = cf->fvf_us[c->fvf].wvp;
        const float *aw = pf->fvf_us[pc->fvf].world, *bw = cf->fvf_us[c->fvf].world;
        float ds = 0.0f, dp = 0.0f;
        for (int i = 0; i < 16; i++)
            ds += SDL_fabsf(a[i] - b[i]) + SDL_fabsf(aw[i] - bw[i]);
        if (pc->has_mvel) {
            for (int i = 0; i < 16; i++)
                dp += SDL_fabsf(a[i] + pc->mvel[i] - b[i]) + SDL_fabsf(aw[i] + pc->mvel[16 + i] - bw[i]);
            if (dp < ds)
                ds = dp;
        }
        d += ds;
    }
    return d;
}

/* How far a draw's vertices strayed from their average move since the
 * frame before (a draw carried along whole blends well), as a share of
 * the draw's own size (0: together). The ring of arcs round the
 * glide wing's reticle is one draw rebuilt each frame in another order --
 * a vertex moved 7.6 in a draw 9.8 across -- and blended vertex by vertex
 * its arcs scattered over the screen. Positions: the first three floats
 * of each vertex, stride apart; ncur, nprev: bytes there to read. */
/* Pairing's own time by part, for the slow-pairing log: the stray tests
 * (those over vertices that changed apart), the keys. */
static Uint64 mf_stray_ns, mf_keys_ns;
static Uint64 mf_near_ns, mf_cand_ns, mf_sort_ns, mf_tests_ns;   /* parts of a pass (the slow-pairing log) */
static uint32_t mf_stray_full, mf_stray_verts;

static float stray_n_(const uint8_t *cur, const uint8_t *prev, uint32_t stride, uint32_t nv, uint32_t ncur,
                      uint32_t nprev, int nc);

static float stray_n(const uint8_t *cur, const uint8_t *prev, uint32_t stride, uint32_t nv, uint32_t ncur,
                     uint32_t nprev, int nc)
{
    Uint64 t0 = SDL_GetTicksNS();
    float v = stray_n_(cur, prev, stride, nv, ncur, nprev, nc);
    mf_stray_ns += SDL_GetTicksNS() - t0;
    return v;
}

static float stray_n_(const uint8_t *cur, const uint8_t *prev, uint32_t stride, uint32_t nv, uint32_t ncur,
                      uint32_t nprev, int nc)
{
    float lo[3] = { 3e38f, 3e38f, 3e38f }, hi[3] = { -3e38f, -3e38f, -3e38f }, dmax = 0.0f, size = 0.0f;
    float mean[3] = { 0.0f, 0.0f, 0.0f };
    uint32_t bytes = 4u * (uint32_t)nc;

    if (!nv || !stride || nc < 1 || nc > 3 || (uint64_t)(nv - 1) * stride + bytes > ncur ||
        (uint64_t)(nv - 1) * stride + bytes > nprev)
        return 0.0f;
    /* The same bytes as the frame before (a landscape, a model moved by its
     * constants): nothing strayed, 0 as the loops below would find. Going
     * over every vertex of every input of every paired draw, twice, was
     * most of pairing (8-17 ms a game frame on the RP6). */
    if (!memcmp(cur, prev, (size_t)(nv - 1) * stride + bytes))
        return 0.0f;
    mf_stray_full++;
    mf_stray_verts += nv;
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t v = 0; v < nv; v++) {
            float p1[3] = { 0.0f, 0.0f, 0.0f }, p0[3] = { 0.0f, 0.0f, 0.0f }, d = 0.0f;
            memcpy(p1, cur + (size_t)v * stride, bytes);
            memcpy(p0, prev + (size_t)v * stride, bytes);
            for (int k = 0; k < nc; k++) {
                if (pass == 0) {
                    lo[k] = SDL_min(lo[k], p1[k]);
                    hi[k] = SDL_max(hi[k], p1[k]);
                    mean[k] += (p1[k] - p0[k]) / (float)nv;
                } else {
                    d += SDL_fabsf(p1[k] - p0[k] - mean[k]);
                }
            }
            if (d > dmax)
                dmax = d;
        }
    for (int k = 0; k < nc; k++)
        size += hi[k] - lo[k];
    return dmax > 1e-3f && size > 0.0f ? dmax / size : 0.0f;  /* NaN: 0, coherent as before */
}

/* A particle system (see-through quads the game builds itself each frame,
 * four vertices a particle) whose particles changed places in the vertex
 * data: one quad moved by over its own size from where the rest moved
 * (their median). Smoke is re-sorted back to front as it drifts, and fire
 * respawns particles in freed slots; blended vertex by vertex, a particle
 * slid toward another one's place, and flames and puffs flashed, swapped
 * and vanished for an in-between picture (episode 8). stray() measures
 * against the whole cloud, so a swap of neighbours passed it. */
static bool quads_resorted(const uint8_t *cur, const uint8_t *prev, uint32_t stride, uint32_t nv, uint32_t ncur,
                           uint32_t nprev)
{
    static float mv[1024];
    uint32_t nq = nv / 4, n = 0;
    float med;

    if (nq < 2 || nq > 1024 || stride < 12 || (uint64_t)(nv - 1) * stride + 12 > ncur ||
        (uint64_t)(nv - 1) * stride + 12 > nprev)
        return false;
    if (!memcmp(cur, prev, (size_t)(nv - 1) * stride + 12))
        return false;   /* the same bytes: nothing moved, as the loops below would find */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t q = 0; q < nq; q++) {
            float c1[3] = { 0, 0, 0 }, c0[3] = { 0, 0, 0 }, lo[3], hi[3], size = 0.0f, d = 0.0f;
            for (int k = 0; k < 3; k++)
                lo[k] = 3.4e38f, hi[k] = -3.4e38f;
            for (uint32_t v = 4 * q; v < 4 * q + 4; v++) {
                float a[3], b[3];
                memcpy(a, cur + (size_t)v * stride, 12);
                memcpy(b, prev + (size_t)v * stride, 12);
                for (int k = 0; k < 3; k++) {
                    c1[k] += a[k] * 0.25f;
                    c0[k] += b[k] * 0.25f;
                    lo[k] = SDL_min(lo[k], a[k]);
                    hi[k] = SDL_max(hi[k], a[k]);
                }
            }
            for (int k = 0; k < 3; k++) {
                size = SDL_max(size, hi[k] - lo[k]);
                d += (c1[k] - c0[k]) * (c1[k] - c0[k]);
            }
            d = SDL_sqrtf(d);
            if (!(d == d) || !(size == size))
                return false;   /* NaN: not positions */
            if (pass == 0) {
                mv[n++] = d;
            } else if (size > 0.0f && d - med > size) {
                return true;
            }
        }
        if (pass == 0) {        /* the median move, by a partial selection */
            for (uint32_t i = 0; i <= n / 2; i++)
                for (uint32_t j = i + 1; j < n; j++)
                    if (mv[j] < mv[i]) {
                        float t = mv[i];
                        mv[i] = mv[j];
                        mv[j] = t;
                    }
            med = mv[n / 2];
        }
    }
    return false;
}

static float stray(const uint8_t *cur, const uint8_t *prev, uint32_t stride, uint32_t nv, uint32_t ncur,
                     uint32_t nprev)
{
    return stray_n(cur, prev, stride, nv, ncur, nprev, 3);
}

typedef struct pair_cand {
    float d;
    uint16_t a, b;      /* index in the group: previous frame, this frame */
} pair_cand;
#define GROUP_MAX 1024     /* alike draws a group may have to be paired (match_frames) */

static int cmp_cand(const void *x, const void *y)
{
    const pair_cand *a = x, *b = y;
    if (a->d != b->d)
        return a->d < b->d ? -1 : 1;
    if (a->a != b->a)               /* ties: the frame before's order, then this one's */
        return a->a < b->a ? -1 : 1;
    return a->b < b->b ? -1 : a->b > b->b;
}

/* Pair cur's draws with prev's (prev may be NULL: nothing pairs). */
static uint32_t st_close;   /* alike draws paired with a runner-up near as good (log) */
static uint32_t st_swapped; /* pairs undone: another draw was far nearer (log) */
static uint32_t st_rebuilt; /* pairs not blended: vertices rebuilt in another order (log) */

/* Whether a draw samples the picture: a texture that is a render target
 * (texture_for found the memory is one -- the back buffer too, whose
 * target reads data 0 in the frame's own commands), or memory this frame
 * drew to or copied to or from (a copy of the picture made into a
 * texture). A copy of the picture pasted back through a quad. */
static uint32_t rt_addr[32];      /* the frame's targets and copies, phys (rt_gather) */
static int rt_n;
static const frame_data *rt_of;
static uint64_t rt_frame;           /* frame data is pooled: the frame it was for */

static void rt_gather(const frame_data *f)
{
    rt_n = 0;
    rt_of = f;
    rt_frame = f->frame;
    for (uint32_t q = 0; q < f->ncmds && rt_n < 30; q++) {
        const command *t = &f->cmds[q];
        if (t->kind != CMD_TARGET && t->kind != CMD_COPY)
            continue;
        if (t->surf.data)
            rt_addr[rt_n++] = phys(t->surf.data);
        if (t->kind == CMD_COPY && t->surf2.data)
            rt_addr[rt_n++] = phys(t->surf2.data);
    }
}

static bool reads_target(const frame_data *f, const command *c)
{
    uint32_t k = (uint32_t)(c - f->cmds);
    if (rt_of != f || rt_frame != f->frame)
        rt_gather(f);
    for (int st = 0; st < 4; st++) {
        uint32_t d = c->draw.tex[st].data;
        if (f->tex[k * 4 + st].target_data)
            return true;
        if (d)
            for (int i = 0; i < rt_n; i++)
                if (phys(d) == rt_addr[i])
                    return true;
    }
    return false;
}

/* match_frames' last call, by stage (the slow-pairing log): the key
 * passes, the cross-model pass, the wrong-pair check, the picture's move,
 * the diagnostics, the cut test. */
static Uint64 mf_ns[6];
#define MF_MARK(i) do { Uint64 _t = SDL_GetTicksNS(); mf_ns[i] = _t - mf_t0; mf_t0 = _t; } while (0)

/* A 3D program pair whose draw moved on screen far further than the
 * frame's pairs usually do (first and last vertex, game pixels) is a wrong
 * pair: not blended. Mad Dash flickered now and then in the first level,
 * interpolating only (vertices flying for an in-between frame), too rarely
 * to capture: whichever pass made the pair, it is caught here, and the
 * first few a while are logged. Over 6 times the median move and over 96
 * pixels; a camera cut is handled on its own. */
static void undo_far_pairs(const frame_data *prev, frame_data *cur)
{
    static float mv[4096];
    static uint64_t win;
    static uint32_t logs;
    uint32_t n = 0, undone = 0;
    float med;

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            if (n < 8)
                return;
            for (uint32_t q = 0; q <= n / 2; q++)      /* partial selection sort: the median */
                for (uint32_t r = q + 1; r < n; r++)
                    if (mv[r] < mv[q]) {
                        float t = mv[q];
                        mv[q] = mv[r];
                        mv[r] = t;
                    }
            med = mv[n / 2];
        }
        for (uint32_t k = 0; k < cur->ncmds; k++) {
            command *c = &cur->cmds[k];
            const command *pc;
            float m = 0.0f;
            bool ok = true;
            if (c->kind != CMD_DRAW || !c->vsh || c->unpaired || c->pair_prev >= prev->ncmds || !c->anchored)
                continue;
            pc = &prev->cmds[c->pair_prev];
            if (!pc->vsh || !pc->anchored)
                continue;
            for (int a = 0; a < 2; a++) {
                float dx = c->anchor[4 * a] - pc->anchor[4 * a], dy = c->anchor[4 * a + 1] - pc->anchor[4 * a + 1];
                if (!(dx == dx && dy == dy) || SDL_fabsf(dx) > 1e5f || SDL_fabsf(dy) > 1e5f)
                    ok = false;
                else
                    m = SDL_max(m, SDL_fabsf(dx) + SDL_fabsf(dy));
            }
            if (!ok)
                continue;
            if (pass == 0) {
                if (n < SDL_arraysize(mv))
                    mv[n++] = m;
                continue;
            }
            if (m > 96.0f && m > 6.0f * med) {
                if (cur->frame >= win + 600) {
                    win = cur->frame;
                    logs = 0;
                }
                if (logs++ < 5)
                    SDL_Log("interp: frame %llu: a pair moved %.0f px (median %.1f): program %d nv %u -> not blended",
                            (unsigned long long)cur->frame, m, med, c->vu.info[0], c->id_nv);
                c->unpaired = true;
                c->vu.interp[0] = -1;
                c->vu.interp[1] = 0;
                memset(c->vu.prev_prog, 0, sizeof c->vu.prev_prog);
                memcpy(c->vu.prev_scale, c->vu.scale, sizeof c->vu.prev_scale);
                memcpy(c->vu.prev_offset, c->vu.offset, sizeof c->vu.prev_offset);
                undone++;
            }
        }
    }
    (void)undone;
}

/* 3D vertex-program draws left unpaired, rebuilt every frame (Mad Dash's
 * stencil shadow volumes, made anew from each character's outline): their
 * vertices match nothing in the frame before, so they showed as the game
 * drew them, the newest camera included, while everything else blended --
 * the shadows of running characters jumped a frame ahead of their bodies
 * at the game's rate (and the water, its waves made anew each frame). Each
 * is given the constants of a draw of its program in the frame before
 * whose registers it reads are all within a tenth of its own (the same
 * camera, moved a little; another object's transform is further off): its
 * own vertices through both frames' constants, blended. The vertex
 * pre-pass runs such a draw twice, the second time on those constants
 * (vout_alt); drawn by the vertex interpreter or its own shader, the
 * constants blend (interp.y 0: its own streams alone). It stays on the
 * path it has either way: moved off the pre-pass (ea63d88, reverted),
 * these draws flickered on AMD, where the other path's pipelines are made
 * in the background. */
static void pair_constants(const frame_data *prev, frame_data *cur)
{
    uint32_t n = 0;

    for (uint32_t k = 0; k < cur->ncmds; k++) {
        command *c = &cur->cmds[k];
        int32_t best = -1;
        float best_d = 3.4e38f;
        const float *cb;

        if (c->kind != CMD_DRAW || !c->vsh || !c->unpaired || c->vu.info[0] < 0 || c->vu.info[2] < 0 ||
            (uint32_t)c->vu.info[2] + 192 > cur->nvconsts || c->vu.blend_t[1] != 0.0f || !is_3d(cur, c))
            continue;
        /* Never screen space (w 1 at its first and last vertex: text, the
         * HUD, menus): 2D is not blended at all, and here the pause
         * screen's text took another text draw's constants and showed
         * doubled. */
        if (SDL_fabsf(c->anchor[3] - 1.0f) < 1e-4f && SDL_fabsf(c->anchor[7] - 1.0f) < 1e-4f)
            continue;
        cb = cur->vconsts[c->vu.info[2]];
        for (uint32_t m = 0; m < prev->ncmds; m++) {
            const command *pc = &prev->cmds[m];
            const float *ca;
            float d = 0.0f;
            bool close = true;
            if (pc->kind != CMD_DRAW || !pc->vsh || pc->vu.info[0] != c->vu.info[0] || pc->vu.info[2] < 0 ||
                (uint32_t)pc->vu.info[2] + 192 > prev->nvconsts)
                continue;
            ca = prev->vconsts[pc->vu.info[2]];
            for (int q = 0; q < 192 && close; q++) {
                float dq = 0.0f, mq = 0.0f;
                if (!(c->consts_read[q >> 3] >> (q & 7) & 1))
                    continue;
                for (int e = 0; e < 4; e++) {
                    float x = ca[4 * q + e], y = cb[4 * q + e];
                    if (!(SDL_fabsf(x) < 1e6f && SDL_fabsf(y) < 1e6f)) {
                        close = false;
                        break;
                    }
                    dq += SDL_fabsf(x - y);
                    mq += SDL_fabsf(x) + SDL_fabsf(y);
                }
                close = close && dq <= 0.1f * mq + 1e-3f;
                d += dq;
            }
            if (close && d < best_d) {
                best_d = d;
                best = (int32_t)m;
            }
        }
        if (best < 0)
            continue;
        {
            const command *pc = &prev->cmds[best];
            c->vu.interp[0] = pc->vu.info[2];
            c->vu.interp[1] = 0;        /* its own streams alone */
            memcpy(c->vu.prev_scale, pc->vu.scale, sizeof c->vu.prev_scale);
            memcpy(c->vu.prev_offset, pc->vu.offset, sizeof c->vu.prev_offset);
            c->consts_only = true;
            n++;
        }
    }
    {
        static uint64_t win;
        static uint32_t logs;
        if (cur->frame >= win + 600) {
            win = cur->frame;
            logs = 0;
        }
        if (n && logs++ < 1)
            SDL_Log("interp: frame %llu: %u unpaired program draws blended by their constants alone",
                    (unsigned long long)cur->frame, n);
    }
}

/* 3D vertex-program draws left without a partner that read exactly the
 * same constants as a draw that has one (same program, same render
 * target): the same transform this frame, so the same move since the frame
 * before -- the partner's previous constants serve for it too, blended
 * over its own vertices (consts_only, as pair_constants). Terrain pieces
 * coming into view have no partner of their own: shown as the newer frame
 * while the pieces around them blended, where they met a seam opened for
 * a game frame (the King's fortress, by the lava, many pieces appearing
 * as one drives). Particles batched into one mesh (the lava's embers,
 * rebuilt each frame) move with the camera the same way. An exact match of
 * every register the program reads, by a hash index: cheap. */
typedef struct { uint64_t key; uint32_t cmd; } twin_key;

static int twin_key_cmp(const void *x, const void *y)
{
    const twin_key *a = x, *b = y;
    if (a->key != b->key)
        return a->key < b->key ? -1 : 1;
    return a->cmd < b->cmd ? -1 : a->cmd > b->cmd;
}

static bool twin_consts_ok(const frame_data *f, const command *c)
{
    return c->kind == CMD_DRAW && c->vsh && c->vu.info[0] >= 0 && c->vu.info[2] >= 0 &&
           (uint32_t)c->vu.info[2] + 192 <= f->nvconsts && c->vu.blend_t[1] == 0.0f && is_3d(f, c) &&
           !(SDL_fabsf(c->anchor[3] - 1.0f) < 1e-4f && SDL_fabsf(c->anchor[7] - 1.0f) < 1e-4f);
}

static uint64_t twin_hash(const frame_data *f, const command *c, uint64_t target)
{
    uint64_t h = 1469598103934665603ull ^ target;
    const float *k = f->vconsts[c->vu.info[2]];
    h = (h ^ (uint32_t)c->vu.info[0]) * 1099511628211ull;
    h = (h ^ (uint32_t)c->vu.info[1]) * 1099511628211ull;
    for (int q = 0; q < 192; q++) {
        if (!(c->consts_read[q >> 3] >> (q & 7) & 1))
            continue;
        for (int e = 0; e < 4; e++) {
            uint32_t v;
            memcpy(&v, &k[4 * q + e], 4);
            h = (h ^ v) * 1099511628211ull;
        }
    }
    return h;
}

static uint32_t pair_twins(frame_data *cur)
{
    static twin_key *keys;
    static uint64_t *tgt;
    static uint32_t cap_keys, cap_tgt;
    uint32_t nk = 0, n = 0;
    uint64_t t = 0;

    tgt = grow(tgt, &cap_tgt, cur->ncmds + 1, sizeof *tgt);
    keys = grow(keys, &cap_keys, cur->ncmds + 1, sizeof *keys);
    for (uint32_t k = 0; k < cur->ncmds; k++) {
        const command *c = &cur->cmds[k];
        if (c->kind == CMD_TARGET)
            t = target_key(c);
        tgt[k] = t;
        /* A partner of its own, on its own constants (not one blended by
         * constants alone, and not one whose program switched). */
        if (!twin_consts_ok(cur, c) || c->unpaired || c->consts_only || c->vu.interp[0] < 0)
            continue;
        keys[nk].key = twin_hash(cur, c, t);
        keys[nk].cmd = k;
        nk++;
    }
    if (!nk)
        return 0;
    qsort(keys, nk, sizeof *keys, twin_key_cmp);
    for (uint32_t k = 0; k < cur->ncmds; k++) {
        command *c = &cur->cmds[k];
        uint64_t want;
        uint32_t lo = 0, hi = nk;
        if (!twin_consts_ok(cur, c) || !c->unpaired || c->consts_only)
            continue;
        want = twin_hash(cur, c, tgt[k]);
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (keys[mid].key < want)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (uint32_t ki = lo; ki < nk && keys[ki].key == want; ki++) {
            const command *tw = &cur->cmds[keys[ki].cmd];
            const float *a = cur->vconsts[c->vu.info[2]], *b = cur->vconsts[tw->vu.info[2]];
            bool same = tw->vu.info[0] == c->vu.info[0] && tw->vu.info[1] == c->vu.info[1] &&
                        tgt[keys[ki].cmd] == tgt[k] && memcmp(tw->consts_read, c->consts_read, sizeof c->consts_read) == 0;
            for (int q = 0; q < 192 && same; q++)
                if (c->consts_read[q >> 3] >> (q & 7) & 1)
                    same = memcmp(&a[4 * q], &b[4 * q], 16) == 0;
            if (!same)
                continue;           /* a hash collision */
            c->vu.interp[0] = tw->vu.interp[0];
            c->vu.interp[1] = 0;    /* its own streams alone */
            memcpy(c->vu.prev_scale, tw->vu.prev_scale, sizeof c->vu.prev_scale);
            memcpy(c->vu.prev_offset, tw->vu.prev_offset, sizeof c->vu.prev_offset);
            c->consts_only = true;
            n++;
            break;
        }
    }
    return n;
}

static void match_frames(frame_data *prev, frame_data *cur)
{
    Uint64 mf_t0 = SDL_GetTicksNS();
    static draw_key *pk, *ck;
    static uint8_t *taken, *grouped;    /* prev draws paired; cur draws that had alike ones */
    static uint32_t cap_pk, cap_ck, cap_taken, cap_grouped;
    uint32_t np = 0, nc, i = 0, j = 0, fvf_pairs = 0, fvf_jumps = 0;
    /* Groups of alike 3D draws whose size changed from the frame before
     * (the log, below): how many, and the first few as before -> now x nv. */
    uint32_t resized = 0;
    Uint64 tt_open = 0;     /* the slow-pairing log: this group's per-pair tests began */
    float cam_step = -1.0f, cam_avg = -1.0f;    /* the picture's move, and the eight before (log) */
    static float moves[512];                     /* on-screen moves of paired draws (log) */
    uint32_t n_moves = 0;
    /* Why 3D draws were not blended, and paired fixed-function draws whose
     * matrices did not change at all (a frame the game held still). */
    uint32_t n_forced = 0, n_jumped = 0, n_rebuilt = 0, n_swapped = 0, n_still = 0, n_fvf_paired = 0;
    uint32_t n_lod = 0;     /* vertex-program draws paired across models (below) */
    uint32_t n_progswitch = 0;
        uint32_t n_outblend = 0;    /* same program, a read register jumped: outputs blended */
    uint32_t n_screen = 0;  /* copies of the picture pasted on screen, not blended */  /* paired with the same draw on another program (boost, brake end) */
    char resized_txt[96] = "";

    for (uint32_t k = 0; k < cur->ncmds; k++) {
        command *c = &cur->cmds[k];
        if (c->kind != CMD_DRAW)
            continue;
        c->prev_vbase = -1;
        c->unpaired = true;
        c->has_mvel = false;
        c->strayed = false;
        c->no_partner = false;
        c->consts_only = false;
        if (c->vsh) {
            c->vu.interp[0] = -1;
            c->vu.interp[1] = 0;
            memset(c->vu.prev_prog, 0, sizeof c->vu.prev_prog);
            memcpy(c->vu.prev_scale, c->vu.scale, sizeof c->vu.prev_scale);
            memcpy(c->vu.prev_offset, c->vu.offset, sizeof c->vu.prev_offset);
        }
        if (c->fvf >= 0) {
            cur->fvf_us[c->fvf].interp[0] = -1;
            cur->fvf_us[c->fvf].interp2[0] = 0;
        }
    }
    /* Only races blend (the owner): menus are shown as the game draws them,
     * as without interpolation. Their text slid, popped and shook between
     * frames however the pairing was ruled, and it sits still anyway. */
    if (!prev || !cur->race)
        return;
    taken = grow(taken, &cap_taken, prev->ncmds + 1, 1);
    grouped = grow(grouped, &cap_grouped, cur->ncmds + 1, 1);
    memset(taken, 0, prev->ncmds);
    memset(grouped, 0, cur->ncmds);
    /* Two passes: draws from the same vertex data; then a draw that found
     * none, with the one left in the previous frame that is alike but for
     * its data -- only when it is the one such in both frames. The game
     * builds some vertices (the dragon's) into a buffer that alternates
     * between two places: those parts never paired and showed a frame
     * ahead of the rest of the dragon. A third: vertex-program draws that
     * had nothing alike on their own program, with those left on another
     * (a boost's or a brake's end), nearest first. */
    memset(mf_ns, 0, sizeof mf_ns);
    mf_t0 = SDL_GetTicksNS();
    for (int pass = 0; pass < 3; pass++) {
    {
        Uint64 kt = SDL_GetTicksNS();
        np = keys_of(prev, &pk, &cap_pk, pass >= 1, pass == 2, taken);
        nc = keys_of(cur, &ck, &cap_ck, pass >= 1, pass == 2, grouped);
        mf_keys_ns += SDL_GetTicksNS() - kt;
    }
    i = j = 0;
    while (i < np && j < nc) {
        uint32_t i2 = i, j2 = j;
        if (pk[i].h < ck[j].h) { i++; continue; }
        if (pk[i].h > ck[j].h) { j++; continue; }
        while (i2 < np && pk[i2].h == pk[i].h) i2++;
        while (j2 < nc && ck[j2].h == ck[j].h) j2++;
        for (uint32_t k = j; k < j2; k++)
            grouped[ck[k].cmd] = 1;
        if (pass == 1 && (i2 - i != 1 || j2 - j != 1)) {
            i = i2;
            j = j2;
            continue;               /* not the one such in both */
        }
        if (pass == 0 && i2 - i != j2 - j && is_3d(cur, &cur->cmds[ck[j].cmd])) {
            if (resized++ < 6) {
                size_t len = strlen(resized_txt);
                snprintf(resized_txt + len, sizeof resized_txt - len, " %u->%ux%u", i2 - i, j2 - j,
                         cur->cmds[ck[j].cmd].id_nv);
            }
        }
        /* Groups up to GROUP_MAX: over 256, as before, a whole group went
         * unblended. The King's fortress draws its ground and hills as
         * about 485 alike four-vertex pieces: all of them showed the
         * newer frame while the rest of the world blended, and where they
         * met blended pieces (and smaller groups that paired on some
         * frames) the seams opened and closed at the screen's rate. */
        if (i2 - i <= GROUP_MAX && j2 - j <= GROUP_MAX) {
            uint32_t na = i2 - i, n = j2 - j;
            static uint32_t order[GROUP_MAX];
            static bool forced[GROUP_MAX];
            static pair_cand *cand;
            static uint32_t cap_cand;

            /* Which previous draw each one pairs with: alone in both, the
             * one; otherwise nearest first, as many as pair (a pack whose
             * size changed: the rest of it stays blended, the new ones
             * show the newer frame). */
            Uint64 tsort0 = 0;
            for (uint32_t b = 0; b < n; b++)
                forced[b] = true;           /* until paired */
            if (n == 1 && na == 1) {
                order[0] = 0;
                forced[0] = false;
            } else {
                static bool used_a[GROUP_MAX], used_b[GROUP_MAX];
                memset(used_a, 0, na);
                memset(used_b, 0, n);
                uint32_t nc2 = 0;
                cand = grow(cand, &cap_cand, na * n, sizeof *cand);
                /* A big group (episode 10's boss: 247 alike crystal spikes, 61,000
                 * pairs a frame, most of the main thread): each draw's full
                 * distance only to its few nearest by where it is (near_fast),
                 * not to every one. Groups up to 16 x 16 as before. */
                /* Over 16 x 16 (was 64 x 64): by the King's lava, with its
                 * terrain and embers paired, the full distance for every
                 * pair was 30,000 a frame and pairing 15 ms of the 16.7. */
                bool big = na * n > 256;
                enum { NEAR_K = 6 };
                static uint16_t near_a[GROUP_MAX][NEAR_K];
                static uint8_t near_n[GROUP_MAX];
                static near_pos npa[GROUP_MAX], npb[GROUP_MAX];
                Uint64 tn0 = SDL_GetTicksNS();
                if (big) {
                    for (uint32_t a = 0; a < na; a++)
                        near_pos_of(prev, &prev->cmds[pk[i + a].cmd], &npa[a]);
                    for (uint32_t b = 0; b < n; b++)
                        near_pos_of(cur, &cur->cmds[ck[j + b].cmd], &npb[b]);
                }
                /* The frame before's draws by their raw corners: a draw
                 * whose corners only a few share (a terrain piece: itself)
                 * shortlists those without scanning the group -- the scan
                 * was 235,000 near_fast a frame for the King's terrain,
                 * 7-8 ms. Many alike corners (a pack of one model) or none
                 * (particles, a new place each frame): the scan. */
                static corner_key bycorner[GROUP_MAX];
                uint32_t nbc = 0;
                if (big) {
                    for (uint32_t a = 0; a < na; a++)
                        if (npa[a].has_corners) {
                            bycorner[nbc].h = hash_bytes((const uint8_t *)npa[a].corners, sizeof npa[a].corners);
                            bycorner[nbc].a = (uint16_t)a;
                            nbc++;
                        }
                    qsort(bycorner, nbc, sizeof *bycorner, corner_key_cmp);
                }
                if (big)
                    for (uint32_t b = 0; b < n; b++) {
                        float nd[NEAR_K];
                        near_n[b] = 0;
                        if (npb[b].has_corners && nbc) {
                            uint64_t h = hash_bytes((const uint8_t *)npb[b].corners, sizeof npb[b].corners);
                            uint32_t lo = 0, hi = nbc, cnt = 0;
                            while (lo < hi) {
                                uint32_t mid = (lo + hi) / 2;
                                if (bycorner[mid].h < h)
                                    lo = mid + 1;
                                else
                                    hi = mid;
                            }
                            for (uint32_t x = lo; x < nbc && bycorner[x].h == h && cnt <= NEAR_K; x++)
                                if (memcmp(npa[bycorner[x].a].corners, npb[b].corners, sizeof npb[b].corners) == 0)
                                    cnt++;
                            if (cnt >= 1 && cnt <= NEAR_K) {
                                for (uint32_t x = lo; x < nbc && bycorner[x].h == h; x++)
                                    if (memcmp(npa[bycorner[x].a].corners, npb[b].corners, sizeof npb[b].corners) == 0)
                                        near_a[b][near_n[b]++] = bycorner[x].a;
                                continue;
                            }
                        }
                        for (uint32_t a = 0; a < na; a++) {
                            float d = near_fast(&npa[a], &npb[b]);
                            int m = near_n[b];
                            if (m == NEAR_K && d >= nd[m - 1])
                                continue;
                            if (m < NEAR_K)
                                near_n[b]++;
                            else
                                m--;
                            while (m > 0 && nd[m - 1] > d) {    /* kept in order, nearest first */
                                nd[m] = nd[m - 1];
                                near_a[b][m] = near_a[b][m - 1];
                                m--;
                            }
                            nd[m] = d;
                            near_a[b][m] = (uint16_t)a;
                        }
                    }
                Uint64 tn1 = SDL_GetTicksNS();
                mf_near_ns += tn1 - tn0;
                /* Big: each draw's shortlist (a loop over every pair to
                 * find them was 235,000 x 6 tests for the King's terrain). */
                uint32_t npairs = big ? 0 : na * n;
                if (big)
                    for (uint32_t b = 0; b < n; b++)
                        npairs += near_n[b];
                for (uint32_t pi = 0, bq = 0, qq = 0; pi < npairs; pi++) {
                        uint32_t a, b;
                        if (big) {
                            while (qq >= near_n[bq]) {
                                bq++;
                                qq = 0;
                            }
                            b = bq;
                            a = near_a[bq][qq++];
                        } else {
                            a = pi / n;
                            b = pi % n;
                        }
                        cand[nc2].d = draw_distance(prev, &prev->cmds[pk[i + a].cmd], cur, &cur->cmds[ck[j + b].cmd]);
                        /* Ties keep the draw order: a mesh drawn twice in one
                         * place (the dragon's passes, on other programs each)
                         * pairs first with first, second with second. As a
                         * boost or a brake ends every program changes, the
                         * other-program tie-break counted alike for all, and
                         * a pass blended toward another pass's constants: the
                         * dragon came out brighter for that frame. */
                        cand[nc2].d += 1e-5f * SDL_fabsf((float)a - (float)b);
                        cand[nc2].a = (uint16_t)a;
                        cand[nc2].b = (uint16_t)b;
                        nc2++;
                    }
                static float best[GROUP_MAX], second[GROUP_MAX];
                for (uint32_t b = 0; b < n; b++)
                    best[b] = second[b] = 3.4e38f;
                for (uint32_t k = 0; k < nc2; k++)
                    if (cand[k].d < best[cand[k].b]) {
                        second[cand[k].b] = best[cand[k].b];
                        best[cand[k].b] = cand[k].d;
                    } else if (cand[k].d < second[cand[k].b]) {
                        second[cand[k].b] = cand[k].d;
                    }
                Uint64 tn2 = SDL_GetTicksNS();
                mf_cand_ns += tn2 - tn1;
                tsort0 = tn2;
                qsort(cand, nc2, sizeof *cand, cmp_cand);
                for (uint32_t k = 0; k < nc2; k++)
                    if (!used_a[cand[k].a] && !used_b[cand[k].b]) {
                        used_a[cand[k].a] = used_b[cand[k].b] = true;
                        order[cand[k].b] = cand[k].a;
                        /* Its nearest went to another: what is left can be
                         * far (the end of a chain of alike segments that
                         * each moved one along). Not blended. */
                        forced[cand[k].b] = cand[k].d > best[cand[k].b] * 2.0f + 1e-3f;
                        /* A close call (the log): the runner-up within 25%,
                         * and not the same (a draw made twice in one place). */
                        if (cand[k].d > 1e-2f && second[cand[k].b] < cand[k].d * 1.25f &&
                            second[cand[k].b] > cand[k].d * 1.02f) {
                            st_close++;
                        }
                        if (dbg_groups) {
                            const command *c0 = &cur->cmds[ck[j + cand[k].b].cmd];
                            float sec = 3.4e38f;
                            for (uint32_t q = 0; q < nc2; q++)
                                if (cand[q].b == cand[k].b && q != k && cand[q].d < sec)
                                    sec = cand[q].d;
                            float ca[8] = { 0 }, cb[8] = { 0 };
                            corners_of(prev, &prev->cmds[pk[i + cand[k].a].cmd], ca);
                            corners_of(cur, c0, cb);
                            SDL_Log("grp: cmd %u kind %d na %u n %u nv %u b %u -> a %u d %g best %g second %g%s "
                                    "corners now %g %g %g %g | %g %g %g %g before %g %g %g %g | %g %g %g %g",
                                    ck[j + cand[k].b].cmd, c0->vsh ? 1 : c0->fvf >= 0 ? 2 : 3, na, n, c0->id_nv,
                                    cand[k].b, cand[k].a, cand[k].d, best[cand[k].b], sec,
                                    forced[cand[k].b] ? " FORCED" : "", cb[0], cb[1], cb[2], cb[3], cb[4], cb[5],
                                    cb[6], cb[7], ca[0], ca[1], ca[2], ca[3], ca[4], ca[5], ca[6], ca[7]);
                        }
                    }
            }
            Uint64 tt0 = SDL_GetTicksNS();
            tt_open = tt0;
            if (tsort0)
                mf_sort_ns += tt0 - tsort0;
            for (uint32_t k = 0; k < n; k++) {
                const command *pc;
                command *c = &cur->cmds[ck[j + k].cmd];
                if (forced[k]) {
                    c->no_partner = true;
                    n_forced += is_3d(cur, c);
                    continue;           /* no partner (order[k] unset) */
                }
                pc = &prev->cmds[pk[i + order[k]].cmd];
                /* A copy of the picture pasted back on screen (the boost's
                 * and the brake's swirl lays one over the scene through a
                 * quad whose corners move each frame): not blended. Blended,
                 * the quad slid between its two places while what it shows
                 * is this moment's picture, and for that frame a shifted
                 * copy of the whole scene, the dragon in it, ghosted over
                 * the screen. Shown as the newer frame, it sits where the
                 * game puts it. */
                if (!is_3d(cur, c) && reads_target(cur, c)) {
                    n_screen++;
                    continue;
                }
                if (!c->vsh && c->fvf < 0 && !pc->vsh && pc->fvf < 0) {
                    /* Rebuilt in another order (below, fixed-function), on
                     * CPU-made vertices too (JSRF's
                     * lightning, a new zigzag each frame, blended point by
                     * point was all over the screen). */
                    uint32_t nb = (uint32_t)sizeof(mdr_vertex);
                    float sv = c->vbase + c->id_nv <= cur->nverts && pc->vbase + c->id_nv <= prev->nverts
                        ? stray((const uint8_t *)&cur->verts[c->vbase], (const uint8_t *)&prev->verts[pc->vbase], nb,
                                c->id_nv, (cur->nverts - c->vbase) * nb, (prev->nverts - pc->vbase) * nb)
                        : 0.0f;
                    c->strayed = sv > 0.2f;
                    if (sv > 0.5f || (c->strayed && pc->strayed)) {
                        st_rebuilt++;
                        n_rebuilt++;
                        continue;
                    }
                    c->prev_vbase = (int32_t)pc->vbase;
                    c->unpaired = false;
                    taken[pk[i + order[k]].cmd] = 1;
                    c->pair_prev = pk[i + order[k]].cmd;
                } else if (c->vsh && pc->vsh) {
                    bool same_in = true, regs_jumped = false;
                    if (c->vu.info[2] < 0 || (uint32_t)c->vu.info[2] + 192 > cur->nvconsts ||
                        pc->vu.info[2] < 0 || (uint32_t)pc->vu.info[2] + 192 > prev->nvconsts)
                        continue;   /* constants outside the frame's: not blended */
                    if (SDL_fabsf(c->anchor[3] - 1.0f) < 1e-4f && SDL_fabsf(c->anchor[7] - 1.0f) < 1e-4f &&
                        SDL_fabsf(pc->anchor[3] - 1.0f) < 1e-4f && SDL_fabsf(pc->anchor[7] - 1.0f) < 1e-4f) {
                        /* Screen space (2D: the race's HUD and text): not
                         * blended, shown at the game's rate. It sits still;
                         * paired with other pieces it slid and popped. */
                        continue;
                    }
                    {   /* Rebuilt in another order: as below, on every input of
                         * floats of a vertex program (JSRF's
                         * lightning keeps its positions and makes each zigzag
                         * from another input); r: the worst one. */
                        int r = -1;
                        float sv = 0.0f;
                        for (int q = 0; q < 16; q++) {
                            int nc = c->vu.inputs[q][3] >> 4;
                            if ((c->vu.inputs[q][3] & 15) != 2 || nc < 1 || pc->vu.inputs[q][1] != c->vu.inputs[q][1] ||
                                pc->vu.inputs[q][3] != c->vu.inputs[q][3])
                                continue;
                            uint32_t a = (uint32_t)c->vu.inputs[q][0] + (uint32_t)c->vu.inputs[q][2];
                            uint32_t b = (uint32_t)pc->vu.inputs[q][0] + (uint32_t)pc->vu.inputs[q][2];
                            if (a >= cur->nblob || b >= prev->nblob)
                                continue;
                            float v = stray_n(cur->blob + a, prev->blob + b, (uint32_t)c->vu.inputs[q][1], c->id_nv,
                                              cur->nblob - a, prev->nblob - b, nc > 3 ? 3 : nc);
                            if (v > sv)
                                sv = v, r = q;
                        }
                        /* The constants rebuilt: registers whose four values
                         * changed by over half their size in one frame
                         * (JSRF's lightning keeps its
                         * vertices and draws each zigzag through new random
                         * constants; blended, the mixed transforms flung
                         * the bolts over the screen). Things animated
                         * through constants (skinned characters, the
                         * camera) change a little a frame. */
                        int jumped_regs = 0, read_regs = 0;
                        {
                            const float *ca = prev->vconsts[pc->vu.info[2]], *cb = cur->vconsts[c->vu.info[2]];
                            for (int q = 0; q < 192; q++) {
                                float d = 0.0f, m = 0.0f;
                                if (!(c->consts_read[q >> 3] >> (q & 7) & 1))
                                    continue;   /* not read: another draw's leftovers */
                                read_regs++;
                                for (int e = 0; e < 4; e++) {
                                    float x = ca[4 * q + e], y = cb[4 * q + e];
                                    if (!(SDL_fabsf(x) < 1e6f && SDL_fabsf(y) < 1e6f))
                                        break;          /* stale, huge or NaN */
                                    d += SDL_fabsf(x - y);
                                    m += SDL_fabsf(x) + SDL_fabsf(y);
                                }
                                if (d > 0.5f * m && d > 1e-3f)
                                    jumped_regs++;
                            }
                        }
                        /* Rebuilt: four or more, and half of those it reads
                         * (JSRF's lightning: nearly all). Orta's creatures
                         * flap through their bone registers, and five or six
                         * of them swinging past half their size left a
                         * flying creature unblended at the game's rate. */
                        regs_jumped = jumped_regs > 0;
                        bool consts_rebuilt = jumped_regs >= 4 && jumped_regs * 2 >= read_regs &&
                                              pc->vu.info[0] == c->vu.info[0];  /* another program: its own constants */
                        c->strayed = sv > 0.2f;
                        if (dbg_groups)
                            SDL_Log("vsh pair: cmd %u nv %u worst input %d (stride %d, prev %d) stray %.2f, "
                                    "%d of %d read constant registers jumped%s",
                                    ck[j + k].cmd, c->id_nv, r, r >= 0 ? c->vu.inputs[r][1] : 0,
                                    r >= 0 ? pc->vu.inputs[r][1] : 0, sv, jumped_regs, read_regs,
                                    sv > 0.5f || (c->strayed && pc->strayed) || consts_rebuilt ? " -> not blended"
                                                                                                  : "");
                        /* Big programs (episode 4's battleships, 500+ vertices):
                         * a line when one is left unblended or pairs narrowly,
                         * at most ten in 300 frames. */
                        if (c->id_nv >= 500) {
                            static uint64_t win;
                            static int logs;
                            bool notb = sv > 0.5f || (c->strayed && pc->strayed) || consts_rebuilt;
                            float dch = draw_distance(prev, pc, cur, c), dmin = 3.4e38f;
                            int nread = 0;
                            for (uint32_t a = i; a < i2; a++)
                                if (pk[a].cmd != pk[i + order[k]].cmd)
                                    dmin = SDL_min(dmin, draw_distance(prev, &prev->cmds[pk[a].cmd], cur, c));
                            for (int q = 0; q < 192; q++)
                                nread += c->consts_read[q >> 3] >> (q & 7) & 1;
                            if (cur->frame >= win + 300) {
                                win = cur->frame;
                                logs = 0;
                            }
                            if ((notb || dmin < dch * 1.3f) && logs++ < 10)
                                SDL_Log("interp: big program draw: frame %llu cmd %u nv %u group %u->%u, own %.1f "
                                        "other %.1f, stray %.2f, %d of %d read registers jumped%s",
                                        (unsigned long long)cur->frame, ck[j + k].cmd, c->id_nv, i2 - i, j2 - j,
                                        dch, dmin, sv, jumped_regs, nread, notb ? " -> not blended" : "");
                        }
                        if (sv > 0.5f || (c->strayed && pc->strayed) || consts_rebuilt) {
                            /* MDR_DBG_NOBLEND=1: each program
                             * draw refused here, and by which test -- the stray,
                             * the registers that jumped and the one that
                             * changed most (in JSRF a hand left unblended was
                             * the game snapping a bone ~100 degrees in a frame,
                             * which blended would squash). */
                            static int dbg_noblend = -1;
                            static uint32_t nb_lines;
                            if (dbg_noblend < 0)
                                dbg_noblend = getenv("MDR_DBG_NOBLEND") && atoi(getenv("MDR_DBG_NOBLEND"));
                            if (dbg_noblend && nb_lines < 20000) {
                                int worst = -1;
                                float wd = 0.0f;
                                const float *ca = prev->vconsts[pc->vu.info[2]], *cb = cur->vconsts[c->vu.info[2]];
                                for (int q = 0; q < 192; q++) {
                                    float d = 0.0f;
                                    for (int e = 0; e < 4; e++)
                                        d += SDL_fabsf(ca[4 * q + e] - cb[4 * q + e]);
                                    if (d > wd && d < 1e6f)
                                        wd = d, worst = q;
                                }
                                nb_lines++;
                                SDL_Log("noblend: frame %llu program %x nv %u idx %u stray %.2f strayed %d/%d "
                                        "jumped %d of %d (most changed c%d by %.3f: %.3f %.3f %.3f %.3f -> %.3f %.3f "
                                        "%.3f %.3f)",
                                        (unsigned long long)cur->frame, (unsigned)c->vu.info[0], c->id_nv,
                                        c->vsh_index_count, sv, c->strayed, pc->strayed, jumped_regs, read_regs, worst,
                                        wd, worst >= 0 ? ca[4 * worst] : 0.0f, worst >= 0 ? ca[4 * worst + 1] : 0.0f,
                                        worst >= 0 ? ca[4 * worst + 2] : 0.0f, worst >= 0 ? ca[4 * worst + 3] : 0.0f,
                                        worst >= 0 ? cb[4 * worst] : 0.0f, worst >= 0 ? cb[4 * worst + 1] : 0.0f,
                                        worst >= 0 ? cb[4 * worst + 2] : 0.0f, worst >= 0 ? cb[4 * worst + 3] : 0.0f);
                            }
                            st_rebuilt++;
                            n_rebuilt++;
                            continue;
                        }
                    }
                    for (int r = 0; r < 16; r++) {
                        if (c->vu.inputs[r][1] != pc->vu.inputs[r][1] || c->vu.inputs[r][2] != pc->vu.inputs[r][2] ||
                            c->vu.inputs[r][3] != pc->vu.inputs[r][3])
                            same_in = false;
                        c->vu.prev_in[r] = pc->vu.inputs[r][0];
                    }
                    c->vu.interp[0] = pc->vu.info[2];
                    c->vu.interp[1] = same_in;
                    memcpy(c->vu.prev_scale, pc->vu.scale, sizeof c->vu.prev_scale);
                    memcpy(c->vu.prev_offset, pc->vu.offset, sizeof c->vu.prev_offset);
                    c->unpaired = false;
                    if (pc->vu.info[0] != c->vu.info[0] || regs_jumped) {
                        n_progswitch += pc->vu.info[0] != c->vu.info[0];
                        n_outblend += regs_jumped;
                        /* A boost's or a brake's end: every model on
                         * screen goes back to its usual program. One
                         * program run on a mix of two programs' constants
                         * came out neither frame (the dragon brighter,
                         * everything a little off): each runs its own.
                         * The same when a register it reads jumped (by
                         * over half its size): the game moved what it
                         * holds -- a skinned model's bones to other
                         * registers, as the boost's end hands the dragon
                         * to its usual pose -- and blended register by
                         * register, bones mixed with other bones (the
                         * dragon with a second pair of wings for that
                         * frame, capture of a boost's end). Each frame's
                         * run is as the game drew it, and the outputs
                         * blend. */
                        if (fs_wait && pc->vu.info[0] != c->vu.info[0]) {
                            /* Only the vertex interpreter runs two programs,
                             * and with a custom driver its pipelines are
                             * not made (Turnip ran the RP6 out of memory
                             * over them, interpolating at 120 Hz): this
                             * frame's alone, not blended (a boost's end,
                             * one frame). The same program with registers
                             * jumped runs twice in its own shader (Mad
                             * Dash's running characters move a few bone
                             * registers that far every frame; left
                             * unblended, they ran at the game's rate). */
                            c->vu.interp[0] = -1;
                            c->vu.interp[1] = 0;
                            memcpy(c->vu.prev_scale, c->vu.scale, sizeof c->vu.prev_scale);
                            memcpy(c->vu.prev_offset, c->vu.offset, sizeof c->vu.prev_offset);
                            c->unpaired = true;
                        } else {
                            c->vu.prev_prog[0] = pc->vu.info[0];
                            c->vu.prev_prog[1] = pc->vu.info[1];
                        }
                    }
                    taken[pk[i + order[k]].cmd] = 1;
                    c->pair_prev = pk[i + order[k]].cmd;
                } else if (c->fvf >= 0 && pc->fvf >= 0) {
                    mdr_fvf_uniforms *u = &cur->fvf_us[c->fvf];
                    const mdr_fvf_uniforms *pu = &prev->fvf_us[pc->fvf];
                    float x0, y0, x1, y1, a4[8], b4[8];
                    /* Screen space (pre-transformed: sprites, text): not
                     * blended at all, as 2D program draws are not. */
                    if (u->layout0[2] & MDR_FVF_PRE)
                        continue;
                    if ((u->layout0[2] & MDR_FVF_PRE) && draw_corners(prev, pc, a4) && draw_corners(cur, c, b4)) {
                        /* A sprite that jumped: not blended. A quarter of the
                         * screen, or over half its own size (Concept of
                         * Love: JSRF's character select swaps its icons a
                         * slot at a time, and the in-between frames slid and
                         * ghosted them); things that really slide move a few
                         * pixels a frame. Size: across its first and last
                         * vertices. */
                        float dx = SDL_fabsf(a4[0] - b4[0]), dy = SDL_fabsf(a4[1] - b4[1]);
                        float size = SDL_max(SDL_fabsf(b4[4] - b4[0]), SDL_fabsf(b4[5] - b4[1]));
                        float moved = SDL_max(dx, dy);
                        if (dx > u->rt[0] * 0.25f || dy > u->rt[1] * 0.25f || (moved > 2.0f && moved > size * 0.5f))
                            continue;
                    }
                    /* Jumped: only judged with the origin on screen in both
                     * frames -- near the eye, behind it or off screen it
                     * swings far while the object hardly moves, and judged
                     * there it made ordinary frames look like camera cuts:
                     * the whole frame then showed unblended, and flying
                     * packs flashed and jittered as frames went in and out
                     * of blending. */
                    if (!(u->layout0[2] & MDR_FVF_PRE) && origin_ndc(pu->wvp, &x0, &y0) &&
                        origin_ndc(u->wvp, &x1, &y1) && SDL_fabsf(x0) < 1.0f && SDL_fabsf(y0) < 1.0f &&
                        SDL_fabsf(x1) < 1.0f && SDL_fabsf(y1) < 1.0f) {
                        fvf_pairs++;
                        if (n_moves < SDL_arraysize(moves))
                            moves[n_moves++] = SDL_fabsf(x1 - x0) + SDL_fabsf(y1 - y0);
                        if (SDL_fabsf(x1 - x0) > 0.5f || SDL_fabsf(y1 - y0) > 0.5f) {
                            fvf_jumps++;
                            n_jumped++;
                            continue;   /* jumped: not blended */
                        }
                    }
                    /* How far its vertices strayed from their common move, in
                     * the draw's size: over half, rebuilt in another order
                     * (the reticle, 78%); over a fifth twice running, too --
                     * a scramble lasts (reticle, packs), while animated
                     * parts (an episode 5 dragon's wings) only now and then
                     * pass a fifth, and left unblended for that one frame
                     * they flickered. */
                    float sv = stray(cur->blob + u->layout0[0], prev->blob + pu->layout0[0], (uint32_t)u->layout0[1],
                                     c->id_nv, cur->nblob - (uint32_t)u->layout0[0],
                                     prev->nblob - (uint32_t)pu->layout0[0]);
                    c->strayed = sv > 0.2f;
                    if (sv > 0.5f || (c->strayed && pc->strayed)) {
                        st_rebuilt++;
                        n_rebuilt++;
                        if (dbg_groups)
                            SDL_Log("rebuilt: cmd %u nv %u tex %08x", ck[j + k].cmd, c->id_nv,
                                    (unsigned)c->draw.tex[0].data);
                        continue;       /* rebuilt in another order: not blended */
                    }
                    /* see-through, no depth written, quads: a particle system */
                    if (c->draw.ps.blend_enable && !c->draw.ps.z_write && c->id_nv % 4 == 0 &&
                        quads_resorted(cur->blob + u->layout0[0], prev->blob + pu->layout0[0],
                                       (uint32_t)u->layout0[1], c->id_nv, cur->nblob - (uint32_t)u->layout0[0],
                                       prev->nblob - (uint32_t)pu->layout0[0])) {
                        st_rebuilt++;
                        n_rebuilt++;
                        if (dbg_groups)
                            SDL_Log("resorted: cmd %u nv %u tex %08x", ck[j + k].cmd, c->id_nv,
                                    (unsigned)c->draw.tex[0].data);
                        continue;       /* particles changed places: not blended */
                    }
                    u->interp[0] = pu->layout0[0];
                    u->interp[1] = 1;
                    /* Texture matrices (projected textures follow the
                     * camera) blend too, stage by stage -- unless one
                     * jumped by over half its size (a flipbook or random
                     * offset: blended it would slide). */
                    u->interp2[0] = 0;
                    for (int st = 0; st < 4; st++) {
                        float dmax = 0.0f, mag = 0.0f;
                        if (!(u->stage_tt[st] & 0xFF) || (u->stage_tt[st] & 0xFF) != (pu->stage_tt[st] & 0xFF))
                            continue;
                        for (int m = 0; m < 16; m++) {
                            dmax = SDL_max(dmax, SDL_fabsf(u->tex[st][m] - pu->tex[st][m]));
                            mag = SDL_max(mag, SDL_max(SDL_fabsf(u->tex[st][m]), SDL_fabsf(pu->tex[st][m])));
                        }
                        if (dmax <= mag * 0.5f)
                            u->interp2[0] |= 1 << st;
                    }
                    memcpy(u->prev_tex, pu->tex, sizeof u->prev_tex);
                    c->unpaired = false;
                    for (int m = 0; m < 16; m++) {
                        c->mvel[m] = u->wvp[m] - pu->wvp[m];
                        c->mvel[16 + m] = u->world[m] - pu->world[m];
                    }
                    c->has_mvel = true;
                    n_fvf_paired++;
                    n_still += memcmp(u->wvp, pu->wvp, sizeof u->wvp) == 0;
                    taken[pk[i + order[k]].cmd] = 1;
                    c->pair_prev = pk[i + order[k]].cmd;
                    memcpy(u->prev_wvp, pu->wvp, sizeof u->prev_wvp);
                    memcpy(u->prev_wv, pu->wv, sizeof u->prev_wv);
                    memcpy(u->prev_world, pu->world, sizeof u->prev_world);
                    memcpy(u->prev_rz, pu->rz, sizeof u->prev_rz);
                }
            }
        }
        if (tt_open) {
            mf_tests_ns += SDL_GetTicksNS() - tt_open;
            tt_open = 0;
        }
        i = i2;
        j = j2;
    }
    }
    MF_MARK(0);
    /* A vertex-program draw that found no partner, with an unused one of the
     * same program in the frame before, in the same render target, by the
     * constants the program reads alone -- its vertices may differ. Episode
     * 4's battleships switch between a detailed and simpler models as they
     * move (the detailed one's parts, 3131, 721, 862... vertices, going 6->5,
     * 2->3 while 1462- and 1184-vertex ones come and go): the switched ship
     * had no partner, showed a frame ahead, and jittered as it switched back
     * and forth. Paired, it blends its constants over this frame's vertices
     * (interp[1] 0: the streams are not the same). Only a clear choice: the
     * nearest at least twice as near as the next. */
    {
        static uint64_t *tp, *tc;
        static lod_key *keys;
        static uint32_t cap_tp, cap_tc, cap_keys;
        uint32_t nkeys = 0;
        uint64_t t = 0;
        tp = grow(tp, &cap_tp, prev->ncmds + 1, sizeof *tp);
        tc = grow(tc, &cap_tc, cur->ncmds + 1, sizeof *tc);
        for (uint32_t k = 0; k < prev->ncmds; k++) {
            if (prev->cmds[k].kind == CMD_TARGET)
                t = target_key(&prev->cmds[k]);
            tp[k] = t;
        }
        t = 0;
        for (uint32_t k = 0; k < cur->ncmds; k++) {
            if (cur->cmds[k].kind == CMD_TARGET)
                t = target_key(&cur->cmds[k]);
            tc[k] = t;
        }
        /* The frame before's vertex-program draws, sorted by what a
         * candidate must share (target, program words, first texture): each
         * draw below looks only at its own key's run, in the frame's order
         * as before. Scanning every draw for each was most of the pairing
         * on levels of 1500 draws (King's fortress: up to 8 ms a frame). */
        keys = grow(keys, &cap_keys, prev->ncmds + 1, sizeof *keys);
        for (uint32_t q = 0; q < prev->ncmds; q++) {
            const command *pc = &prev->cmds[q];
            if (pc->kind != CMD_DRAW || !pc->vsh)
                continue;
            keys[nkeys].key = lod_hash(tp[q], pc->vu.info[0], pc->vu.info[1], pc->draw.tex[0].data);
            keys[nkeys].q = q;
            nkeys++;
        }
        qsort(keys, nkeys, sizeof *keys, lod_key_cmp);
        for (uint32_t k = 0; k < cur->ncmds; k++) {
            command *c = &cur->cmds[k];
            float best = 3.4e38f, next = 3.4e38f;
            int32_t bi = -1;
            uint64_t want;
            uint32_t lo = 0, hi = nkeys;
            if (c->kind != CMD_DRAW || !c->vsh || !c->unpaired || !c->id_src || (grouped[k] && !c->no_partner))
                continue;           /* its pair refused by a test (stray, constants jumped): on purpose */
            want = lod_hash(tc[k], c->vu.info[0], c->vu.info[1], c->draw.tex[0].data);
            while (lo < hi) {
                uint32_t mid = (lo + hi) / 2;
                if (keys[mid].key < want)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            {   /* Among many alike (terrain: hundreds of one piece) no one is
                 * twice as near as the next, and each candidate costs up to
                 * 192 registers: 100-240 ms a frame by the King's lava once
                 * its groups paired (and left a few without a partner). */
                uint32_t run = 0;
                while (lo + run < nkeys && keys[lo + run].key == want && run <= 16)
                    run++;
                if (run > 16)
                    continue;
            }
            for (uint32_t ki = lo; ki < nkeys && keys[ki].key == want; ki++) {
                uint32_t q = keys[ki].q;
                const command *pc = &prev->cmds[q];
                const float *a, *b;
                float d = 0.0f;
                if (pc->kind != CMD_DRAW || !pc->vsh || taken[q] || tp[q] != tc[k] ||
                    pc->vu.info[0] != c->vu.info[0] || pc->vu.info[1] != c->vu.info[1] ||
                    pc->draw.tex[0].data != c->draw.tex[0].data)
                    continue;
                /* Both draws' constants within their frames' (a crash here
                 * read past the frame before's). */
                if (pc->vu.info[2] < 0 || (uint32_t)pc->vu.info[2] + 192 > prev->nvconsts ||
                    c->vu.info[2] < 0 || (uint32_t)c->vu.info[2] + 192 > cur->nvconsts)
                    continue;
                a = prev->vconsts[pc->vu.info[2]];
                b = cur->vconsts[c->vu.info[2]];
                {   /* Only one of the same thing: every register it reads
                     * within a tenth (a model's other detail level has the
                     * same transform and bones). Mad Dash's characters share
                     * programs and textures between their parts: paired
                     * with another one's part by nearest alone, a part was
                     * blended toward that one's bones and its vertices flew
                     * for an in-between frame (flicker in the first level). */
                    bool same = true;
                    for (int q = 0; q < 192 && same; q++) {
                        float dq = 0.0f, mq = 0.0f;
                        if (!(c->consts_read[q >> 3] >> (q & 7) & 1))
                            continue;
                        for (int e = 0; e < 4; e++) {
                            float x = a[4 * q + e], y = b[4 * q + e];
                            if (!(SDL_fabsf(x) < 1e6f && SDL_fabsf(y) < 1e6f))
                                continue;
                            dq += SDL_fabsf(x - y);
                            mq += SDL_fabsf(x) + SDL_fabsf(y);
                        }
                        same = dq <= 0.1f * mq + 1e-3f;
                    }
                    if (!same)
                        continue;
                }
                for (int e = 0; e < 192 * 4; e++)
                    if ((c->consts_read[e >> 5] >> ((e >> 2) & 7) & 1) && SDL_fabsf(a[e]) < 1e6f &&
                        SDL_fabsf(b[e]) < 1e6f)
                        d += SDL_fabsf(a[e] - b[e]);
                if (d < best) {
                    next = best;
                    best = d;
                    bi = (int32_t)q;
                } else if (d < next) {
                    next = d;
                }
            }
            if (bi < 0 || !(best * 2.0f < next))
                continue;
            for (int r = 0; r < 16; r++)
                c->vu.prev_in[r] = prev->cmds[bi].vu.inputs[r][0];
            c->vu.interp[0] = prev->cmds[bi].vu.info[2];
            c->vu.interp[1] = 0;
            memcpy(c->vu.prev_scale, prev->cmds[bi].vu.scale, sizeof c->vu.prev_scale);
            memcpy(c->vu.prev_offset, prev->cmds[bi].vu.offset, sizeof c->vu.prev_offset);
            c->unpaired = false;
            c->pair_prev = (uint32_t)bi;
            taken[bi] = 1;
            n_lod++;
        }
    }
    MF_MARK(1);
    /* A check on every 3D pair, data aside: paired by the address of its
     * vertex data, a draw is taken on trust when it alone has that address
     * in both frames -- but the game hands out vertex buffers from a pool,
     * and a fighter in a pack could be drawn from the buffer another used
     * the frame before: blended toward that one, the pack warped between
     * each other's places (episode 1). Among the alike draws of the frame
     * before (data aside), one under half as far as the partner means the
     * pair is wrong: not blended. */
    {
        static draw_key *lk;
        static uint32_t cap_lk;
        uint32_t nl;
        uint64_t target = 0;
        memset(taken, 0, prev->ncmds);      /* keys_of's skip: none */
        nl = keys_of(prev, &lk, &cap_lk, true, false, taken);
        for (uint32_t k = 0; k < cur->ncmds; k++) {
            command *c = &cur->cmds[k];
            uint64_t h;
            uint32_t lo = 0, hi = nl, e;
            float dc, dmin = 3.4e38f;
            if (c->kind == CMD_TARGET)
                target = target_key(c);
            if (c->kind != CMD_DRAW || c->unpaired || !is_3d(cur, c))
                continue;
            h = (key_of(cur, c, true, false) ^ target) * 1099511628211ull;   /* as keys_of */
            while (lo < hi) {               /* the first key >= h */
                uint32_t m = (lo + hi) / 2;
                if (lk[m].h < h) lo = m + 1; else hi = m;
            }
            for (e = lo; e < nl && lk[e].h == h; e++)
                ;
            if (e - lo < 2 || e - lo > 64)
                continue;                   /* alone, or too many to look at */
            dc = draw_distance(prev, &prev->cmds[c->pair_prev], cur, c);
            for (uint32_t m = lo; m < e; m++)
                if (lk[m].cmd != c->pair_prev) {
                    float d = draw_distance(prev, &prev->cmds[lk[m].cmd], cur, c);
                    if (d < dmin)
                        dmin = d;
                }
            if (dmin * 2.0f < dc) {
                c->unpaired = true;
                c->prev_vbase = -1;
                if (c->vsh) {
                    c->vu.interp[0] = -1;
                    c->vu.interp[1] = 0;
                }
                if (c->fvf >= 0) {
                    cur->fvf_us[c->fvf].interp[0] = -1;
                    cur->fvf_us[c->fvf].interp[1] = 0;
                }
                c->has_mvel = false;
                st_swapped++;
                n_swapped++;
            }
        }
    }
    MF_MARK(2);
    /* How far the picture moved this frame: the 75th percentile of the
     * on-screen moves of the paired fixed-function draws on screen (the
     * world is most of them, past the dragon's parts and afterimages; Orta places them round the eye, so the camera is not read
     * from a matrix). A frame moving far less than the eight before (the
     * freeze as the boost ends: the ground stood still while the dragon
     * moved) is logged. */
    {
        static float steps[8];
        static uint32_t nsteps, cam_logs, cam_frames;
        if (++cam_frames >= 300)
            cam_frames = cam_logs = 0;
        if (n_moves >= 8) {
            float step, avg = 0.0f;
            /* by a partial selection sort (n_moves <= 512) */
            for (uint32_t q = 0; q <= n_moves * 3 / 4; q++)
                for (uint32_t r = q + 1; r < n_moves; r++)
                    if (moves[r] < moves[q]) {
                        float t = moves[q];
                        moves[q] = moves[r];
                        moves[r] = t;
                    }
            step = moves[n_moves * 3 / 4];
            for (uint32_t q = 0; q < SDL_min(nsteps, 8u); q++)
                avg += steps[q] / (float)SDL_min(nsteps, 8u);
            if (nsteps >= 8 && avg > 0.002f && step < avg * 0.3f && cam_logs++ < 10)
                SDL_Log("interp: frame %llu: the picture moved %.4f, against %.4f a frame before (%u draws)",
                        (unsigned long long)cur->frame, step, avg, n_moves);
            steps[nsteps++ % 8] = step;
            cam_step = step;
            cam_avg = avg;
        } else {
            nsteps = 0;
        }
    }
    MF_MARK(3);
    /* What did not blend, when it is a lot or alike groups changed size:
     * a one-frame freeze with a ghost of the dragon as the boost ends
     * (episodes 2, 3) is still unexplained. At most ten lines in 300 frames. */
    {
        static uint32_t odd_frames, odd_logs;
        static bool was_still;
        bool still = n_fvf_paired >= 20 && n_still * 10 >= n_fvf_paired * 9;
        uint32_t unp3d = 0, all3d = 0;
        for (uint32_t k = 0; k < cur->ncmds; k++) {
            const command *c = &cur->cmds[k];
            if (c->kind == CMD_DRAW && blendable(c) && is_3d(cur, c)) {
                all3d++;
                unp3d += c->unpaired;
            }
        }
        if (++odd_frames >= 300)
            odd_frames = odd_logs = 0;
        if ((resized >= 3 || unp3d * 4 > all3d || (still && !was_still)) && odd_logs < 10) {
            /* Unblended draws that had nothing alike in the frame before (no
             * reason counted): which part of the key kept them apart, from a
             * draw of the frame before alike in kind, program or layout and
             * counts -- the render target, the first texture or the
             * program's other word. Boost end (episode 1): 43 of 127 such. */
            uint32_t nokey = 0, d_target = 0, d_tex = 0, d_info = 0, d_none = 0, alone = 0;
            uint64_t tc = 0, ptgt[8] = { 0 }, ctgt[8] = { 0 };
            uint32_t nptgt = 0, nctgt = 0, ptn[8] = { 0 }, ctn[8] = { 0 };
            for (uint32_t k = 0; k < prev->ncmds; k++)
                if (prev->cmds[k].kind == CMD_TARGET) {
                    uint64_t t = target_key(&prev->cmds[k]);
                    uint32_t q = 0;
                    while (q < nptgt && ptgt[q] != t) q++;
                    if (q == nptgt && nptgt < 8) ptgt[nptgt++] = t;
                    if (q < 8) ptn[q]++;
                }
            for (uint32_t k = 0; k < cur->ncmds; k++) {
                const command *c = &cur->cmds[k];
                if (c->kind == CMD_TARGET) {
                    uint32_t q = 0;
                    tc = target_key(c);
                    while (q < nctgt && ctgt[q] != tc) q++;
                    if (q == nctgt && nctgt < 8) ctgt[nctgt++] = tc;
                    if (q < 8) ctn[q]++;
                }
                if (c->kind != CMD_DRAW || !blendable(c) || !is_3d(cur, c) || !c->unpaired || grouped[k])
                    continue;
                nokey++;
                {
                    uint64_t tp = 0;
                    bool found = false, t_same = false, x_same = false, i_same = false;
                    for (uint32_t q = 0; q < prev->ncmds; q++) {
                        const command *pc = &prev->cmds[q];
                        if (pc->kind == CMD_TARGET)
                            tp = target_key(pc);
                        if (pc->kind != CMD_DRAW || !blendable(pc) || !is_3d(prev, pc) || pc->vsh != c->vsh ||
                            pc->id_nv != c->id_nv || pc->vsh_index_count != c->vsh_index_count)
                            continue;
                        if (c->vsh ? pc->vu.info[0] != c->vu.info[0]
                                   : prev->fvf_us[pc->fvf].layout0[1] != cur->fvf_us[c->fvf].layout0[1] ||
                                     prev->fvf_us[pc->fvf].layout0[2] != cur->fvf_us[c->fvf].layout0[2])
                            continue;
                        found = true;
                        t_same |= tp == tc;
                        x_same |= pc->draw.tex[0].data == c->draw.tex[0].data;
                        i_same |= !c->vsh || pc->vu.info[1] == c->vu.info[1];
                    }
                    if (!found) alone++;
                    else if (!t_same) d_target++;
                    else if (!x_same) d_tex++;
                    else if (!i_same) d_info++;
                    else d_none++;
                }
            }
            if (nokey) {
                char tt[160] = "";
                for (uint32_t q = 0; q < nptgt; q++) {
                    size_t len = strlen(tt);
                    snprintf(tt + len, sizeof tt - len, " %llx:%u", (unsigned long long)ptgt[q], ptn[q]);
                }
                {
                    size_t len = strlen(tt);
                    snprintf(tt + len, sizeof tt - len, " ->");
                }
                for (uint32_t q = 0; q < nctgt; q++) {
                    size_t len = strlen(tt);
                    snprintf(tt + len, sizeof tt - len, " %llx:%u", (unsigned long long)ctgt[q], ctn[q]);
                }
                SDL_Log("interp: frame %llu: %u unblended had nothing alike before: %u new, %u another target, "
                        "%u another texture, %u another program word, %u other; targets%s",
                        (unsigned long long)cur->frame, nokey, alone, d_target, d_tex, d_info, d_none, tt);
            }
            /* Many new (the boost end): which draws are new, and which of the
             * frame before have nothing alike now (gone): v/f, program or
             * layout, vertices, indices, first texture, where on screen. */
            if (alone >= 10) {
                for (int side = 0; side < 2; side++) {
                    const frame_data *f = side ? prev : cur, *o = side ? cur : prev;
                    char txt[1024] = "";
                    uint32_t n = 0;
                    for (uint32_t k = 0; k < f->ncmds; k++) {
                        const command *c = &f->cmds[k];
                        bool found = false;
                        float x = 9.0f, y = 9.0f;
                        if (c->kind != CMD_DRAW || !blendable(c) || !is_3d(f, c) || (!side && (!c->unpaired || grouped[k])))
                            continue;
                        for (uint32_t q = 0; q < o->ncmds && !found; q++) {
                            const command *pc = &o->cmds[q];
                            if (pc->kind != CMD_DRAW || !blendable(pc) || !is_3d(o, pc) || pc->vsh != c->vsh ||
                                pc->id_nv != c->id_nv || pc->vsh_index_count != c->vsh_index_count)
                                continue;
                            found = c->vsh ? pc->vu.info[0] == c->vu.info[0]
                                           : o->fvf_us[pc->fvf].layout0[1] == f->fvf_us[c->fvf].layout0[1] &&
                                             o->fvf_us[pc->fvf].layout0[2] == f->fvf_us[c->fvf].layout0[2];
                        }
                        if (found)
                            continue;
                        if (c->vsh && c->anchored)
                            x = c->anchor[0], y = c->anchor[1];
                        else if (!c->vsh && !origin_ndc(f->fvf_us[c->fvf].wvp, &x, &y))
                            x = y = 9.0f;
                        if (n++ < 16) {
                            size_t len = strlen(txt);
                            snprintf(txt + len, sizeof txt - len, " %c%x/%u/%u/%x@%.2f,%.2f", c->vsh ? 'v' : 'f',
                                     c->vsh ? (unsigned)c->vu.info[0] : (unsigned)f->fvf_us[c->fvf].layout0[1],
                                     c->id_nv, c->vsh_index_count, (unsigned)c->draw.tex[0].data, x, y);
                        }
                    }
                    SDL_Log("interp: frame %llu: %u %s:%s", (unsigned long long)cur->frame, n,
                            side ? "gone since the frame before" : "new", txt);
                }
            }
        }
        if ((resized >= 3 || unp3d * 4 > all3d || (still && !was_still)) && odd_logs++ < 10)
            SDL_Log("interp: frame %llu: %u of %u 3D draws not blended (%u no partner near, %u jumped, %u rebuilt, "
                    "%u undone, %u paired across models); %u of %u paired did not move; picture moved %.4f (%.4f before); "
                    "%u alike groups changed size:%s",
                    (unsigned long long)cur->frame, unp3d, all3d, n_forced, n_jumped, n_rebuilt, n_swapped, n_lod,
                    n_still, n_fvf_paired, cam_step, cam_avg, resized, resized_txt);
        was_still = still;
        /* The boost's and the brake's end: many draws on other programs. */
        programs_switched = n_progswitch >= 8;
        {   /* The scene's render size changed (a boost's or a brake's end:
             * 512x360 at 0,12 -> 426x320 at 0,0 in episode 1): the most
             * used viewport of the 3D draws, against the frame before's. */
            static float last_vp[4];
            static uint32_t vp_logs, vp_frames;
            float best[4] = { 0, 0, 0, 0 };
            uint32_t best_n = 0;
            if (++vp_frames >= 300)
                vp_frames = vp_logs = 0;
            for (uint32_t k = 0; k < cur->ncmds && best_n < 8; k++) {
                const command *c = &cur->cmds[k];
                uint32_t n = 0;
                if (c->kind != CMD_DRAW || !is_3d(cur, c))
                    continue;
                for (uint32_t q = k; q < cur->ncmds; q++)
                    if (cur->cmds[q].kind == CMD_DRAW && is_3d(cur, &cur->cmds[q]) &&
                        !memcmp(cur->cmds[q].draw.viewport, c->draw.viewport, 4 * sizeof(float)))
                        n++;
                if (n > best_n) {
                    best_n = n;
                    memcpy(best, c->draw.viewport, sizeof best);
                }
                if (best_n * 2 > all3d)
                    break;
            }
            viewport_changed = best_n && last_vp[2] > 0 && memcmp(best, last_vp, sizeof best) != 0;
            if (viewport_changed && vp_logs++ < 10)
                SDL_Log("interp: frame %llu: the scene's viewport changed, %.0f,%.0f %.0fx%.0f -> %.0f,%.0f %.0fx%.0f",
                        (unsigned long long)cur->frame, last_vp[0], last_vp[1], last_vp[2], last_vp[3], best[0],
                        best[1], best[2], best[3]);
            if (best_n)
                memcpy(last_vp, best, sizeof last_vp);
        }
        {   /* The draws that sample the picture, when they change (the swirl
             * of a boost's or a brake's end comes and goes): at most 20
             * lines in 300 frames. */
            static uint64_t last_sig;
            static uint32_t pic_logs, pic_frames;
            static int dbg_picture = -1;     /* MDR_DBG_PICTURE=1: this log (it looks at every draw) */
            if (dbg_picture < 0)
                dbg_picture = getenv("MDR_DBG_PICTURE") && atoi(getenv("MDR_DBG_PICTURE"));
            uint64_t sig = 1469598103934665603ull;
            char txt[600] = "";
            uint32_t n = 0;
            if (++pic_frames >= 300)
                pic_frames = pic_logs = 0;
            for (uint32_t k = 0; dbg_picture && k < cur->ncmds; k++) {
                const command *c = &cur->cmds[k];
                float b4[8];
                bool corners;
                if (c->kind != CMD_DRAW || !reads_target(cur, c))
                    continue;
                n++;
                sig = (sig ^ ((uint64_t)c->id_nv << 8 | (uint64_t)is_3d(cur, c) << 1 | (uint64_t)(c->fvf >= 0)))
                      * 1099511628211ull;
                corners = draw_corners(cur, c, b4);
                if (strlen(txt) < sizeof txt - 90) {
                    size_t len = strlen(txt);
                    snprintf(txt + len, sizeof txt - len, " %s/%u/%s%s/tex %08x@%.0f,%.0f-%.0f,%.0f",
                             c->vsh ? "v" : c->fvf >= 0 ? "f" : "c", c->id_nv, is_3d(cur, c) ? "3d" : "2d",
                             c->unpaired ? "" : "/blended", (unsigned)c->draw.tex[0].data,
                             corners ? b4[0] : -1.0f, corners ? b4[1] : -1.0f, corners ? b4[4] : -1.0f,
                             corners ? b4[5] : -1.0f);
                }
            }
            if (dbg_picture && sig != last_sig && pic_logs++ < 20)
                SDL_Log("interp: frame %llu: %u draws sample the picture:%s", (unsigned long long)cur->frame, n, txt);
            last_sig = sig;
        }
        static uint32_t switch_logs;    /* its own budget: the lines above use theirs up in fights */
        if (odd_frames == 0)
            switch_logs = 0;
        if (programs_switched && switch_logs++ < 10) {
            /* and every draw that samples the picture, 3D ones too: kind, vertices, screen corners */
            char txt[512] = "";
            uint32_t n3 = 0;
            for (uint32_t k = 0; k < cur->ncmds; k++) {
                const command *c = &cur->cmds[k];
                float b4[8];
                if (c->kind != CMD_DRAW || !reads_target(cur, c))
                    continue;
                n3 += is_3d(cur, c);
                if (strlen(txt) < sizeof txt - 80) {
                    size_t len = strlen(txt);
                    bool corners = draw_corners(cur, c, b4);
                    snprintf(txt + len, sizeof txt - len, " %s/%u/%s%s@%.0f,%.0f-%.0f,%.0f", c->vsh ? "v" : c->fvf >= 0 ? "f" : "c",
                             c->id_nv, is_3d(cur, c) ? "3d" : "2d", c->unpaired ? "" : "/blended",
                             corners ? b4[0] : -1.0f, corners ? b4[1] : -1.0f, corners ? b4[4] : -1.0f, corners ? b4[5] : -1.0f);
                }
            }
            SDL_Log("interp: frame %llu: %u draws paired with the same one on another program, %u whose read "
                    "registers jumped; %u copies of the picture on screen not blended; %u 3D draws sample the picture; "
                    "those sampling it:%s",
                    (unsigned long long)cur->frame, n_progswitch, n_outblend, n_screen, n3, txt);
        }
    }
    undo_far_pairs(prev, cur);
    {   /* MDR_PAIR_CONSTS=1: never found a pair in Mad Dash's levels (its
         * own tests leave out what it was for), and every unpaired draw
         * against every draw of the frame before, 192 registers each, was
         * most of a game frame's pairing at the first level's huts (12 ms,
         * the picture stuttering). Off. */
        static int on = -1;
        if (on < 0)
            on = getenv("MDR_PAIR_CONSTS") && atoi(getenv("MDR_PAIR_CONSTS")) != 0;
        if (on)
            pair_constants(prev, cur);
    }
    {   /* Unpartnered 3D program draws on a partnered one's exact constants. */
        uint32_t nt = pair_twins(cur);
        static uint64_t win;
        static uint32_t logs;
        if (cur->frame >= win + 600) {
            win = cur->frame;
            logs = 0;
        }
        if (nt && logs++ < 2)
            SDL_Log("interp: frame %llu: %u draws without a partner blended on a partnered twin's constants",
                    (unsigned long long)cur->frame, nt);
    }
    MF_MARK(4);
    /* A camera cut: most things jumped. Show the new frame as it is. */
    {   /* A camera cut: over half of those on screen jumped. */
        static uint32_t st_frames, st_cuts;
        /* The scene's render size changed (a boost's or a brake's end): the
         * frame is shown as the game drew it, as on a cut: blended across
         * the change, episode 4's dragon showed a frame in another pose at
         * the boost's end. At most a one-frame step, as at 60. */
        if (viewport_changed) {
            match_frames(NULL, cur);    /* returns before it looks at the viewport */
        } else if (fvf_pairs >= 8 && fvf_jumps * 2 > fvf_pairs) {
            match_frames(NULL, cur);
            st_cuts++;
            /* Rare, and a whole frame shown unblended: always logged. */
            SDL_Log("interp: camera cut at frame %llu (%u of %u on screen jumped)",
                    (unsigned long long)cur->frame, fvf_jumps, fvf_pairs);
        }
        if (++st_frames == 300) {
            SDL_Log("interp: %u camera cuts in the last 300 frames; %.1f close calls, %.1f wrong pairs undone, "
                    "%.1f rebuilt draws a frame",
                    st_cuts, st_close / 300.0, st_swapped / 300.0, st_rebuilt / 300.0);
            st_frames = st_cuts = st_close = st_swapped = st_rebuilt = 0;
        }
    }
}

/* ── The two threads ──────────────────────────────────────────────────── */

/* A frame data no thread holds (with q_lock held): not recorded into, not
 * handed over, not the one last drawn. */
static frame_data *free_frame(void)
{
    for (int i = 0; i < (int)SDL_arraysize(pool); i++)
        if (&pool[i] != F && &pool[i] != ready && &pool[i] != held_cur && &pool[i] != held_prev
            && &pool[i] != held_next && &pool[i] != held_taken && (held_nq < 1 || &pool[i] != held_q[0])
            && (held_nq < 2 || &pool[i] != held_q[1]))
            return &pool[i];
    return NULL;
}

/* Game thread, at Swap: resolve the frame's textures while guest memory
 * still holds them, then hand it over and go on recording into another. */
static uint64_t frame_time_ns;     /* mdr_gfx_set_frame_time, for the next hand_over */
static bool race_next;             /* mdr_gfx_set_race, for the next hand_over */

static void hand_over(void)
{
    Uint64 tex_t0 = SDL_GetTicksNS();
    frame_data *next = NULL;

    F->frame = frames;
    F->race = race_next;
    /* On the vblank grid: stamped when recording ended, frames wobbled by
     * however long the game took, and blending with them did too. */
    F->stamp = frame_time_ns ? frame_time_ns : tex_t0;
    frame_time_ns = 0;
    F->tex = grow(F->tex, &F->cap_tex, F->ncmds * 4 + 4, sizeof *F->tex);
    if (!F->ups)
        F->ups = SDL_malloc(MAX_UPLOADS * sizeof *F->ups);
    for (uint32_t i = 0; i < F->ncmds; i++)
        if (F->cmds[i].kind == CMD_DRAW)
            for (int s = 0; s < 4; s++)
                F->tex[i * 4 + s] = texture_for(&F->cmds[i].draw.tex[s]);
    F->staging_len = 0;
    F->nups = 0;
    check_textures(&F->staging, &F->staging_len, &F->staging_cap, F->ups, &F->nups);
    texture_ns += SDL_GetTicksNS() - tex_t0;
    if (progs_dirty) {
        F->progs = grow(F->progs, &F->cap_progs, nprogs, sizeof *F->progs);
        memcpy(F->progs, progs, nprogs * sizeof *progs);
        F->nprogs = nprogs;
        F->progs_new = true;
        progs_dirty = false;
    }
    if (game_gamma_dirty) {
        memcpy(F->gamma, game_gamma, sizeof F->gamma);
        F->gamma_new = true;
        game_gamma_dirty = false;
    }

    SDL_LockMutex(q_lock);
    /* The options menu holds the game here. Otherwise no waiting: a frame
     * the main thread has not taken yet (it is behind, the display or the
     * GPU slower than the game) is dropped for this newer one. */
    while (paused)
        SDL_WaitCondition(q_cond, q_lock);
    while (ready && ready->frame >= capture_frame && ready->frame < capture_frame + capture_seq)
        SDL_WaitConditionTimeout(q_cond, q_lock, 2);   /* a capture is never dropped */
    next = ready ? ready : free_frame();
    if (!next) {
        /* None free (should not happen with the pool's spares): this frame
         * is dropped and recorded over, never a frame another thread holds. */
        frames_dropped++;
        drops_total++;
        for (int i = 0; i < F->nups; i++)
            F->ups[i].t->uploaded = false;      /* its texture uploads: again next time used */
        SDL_UnlockMutex(q_lock);
        reset_frame(F);
        return;
    }
    if (ready) {
        /* What the dropped frame alone carried goes with this one: its
         * texture uploads (this frame skipped a texture the dropped one
         * uploaded, and would draw it never filled), programs and gamma. */
        frames_dropped++;
        drops_total++;
        for (int i = 0; i < F->nups; i++)
            F->ups[i].t->staged_in = F->frame;
        for (int i = 0; i < ready->nups; i++) {
            pending_upload *u = &ready->ups[i];
            uint32_t need = u->bytes;
            if (u->t->staged_in == F->frame)
                continue;           /* this frame has a newer copy */
            F->staging_len = (F->staging_len + 15) & ~15u;   /* BC copies' alignment */
            if (F->nups == MAX_UPLOADS) {
                u->t->uploaded = false;     /* next time it is used */
                continue;
            }
            if (F->staging_len + need > F->staging_cap) {
                F->staging_cap = (F->staging_len + need) * 2;
                F->staging = SDL_realloc(F->staging, F->staging_cap);
            }
            memcpy(F->staging + F->staging_len, ready->staging + u->offset, need);
            F->ups[F->nups] = *u;
            F->ups[F->nups].offset = F->staging_len;
            F->nups++;
            F->staging_len += need;
        }
        if (ready->progs_new && !F->progs_new) {
            F->progs = grow(F->progs, &F->cap_progs, nprogs, sizeof *F->progs);
            memcpy(F->progs, progs, nprogs * sizeof *progs);
            F->nprogs = nprogs;
            F->progs_new = true;
        }
        if (ready->gamma_new && !F->gamma_new) {
            memcpy(F->gamma, ready->gamma, sizeof F->gamma);
            F->gamma_new = true;
        }
    }
    ready = F;
    F = next;
    SDL_BroadcastCondition(q_cond);
    SDL_UnlockMutex(q_lock);
    reset_frame(F);
}

void mdr_gfx_set_frame_time(uint64_t ns)
{
    frame_time_ns = ns;
}

void mdr_gfx_set_race(bool race)
{
    race_next = race;
}

bool mdr_gfx_present(void)
{
    RECORDING();
    frames++;
    if (!dev)
        return true;
    {
        /* MDR_NO_DRAW=1: drop the frame's commands unless it is captured or
         * screenshotted, so a debugging run reaches a stage at the game's
         * own pace on a slow (software) GPU. */
        static int no_draw = -1;
        bool shot = shot_dir && frames >= shot_from && frames - shot_from <= 300 * (uint64_t)shot_every &&
                    frames % (uint64_t)shot_every == 0;
        if (no_draw < 0)
            no_draw = getenv("MDR_NO_DRAW") && atoi(getenv("MDR_NO_DRAW")) != 0;
        if (no_draw && !shot && frames != capture_frame && frames + 1 != capture_frame) {
            reset_frame(F);
            return true;
        }
    }
    hand_over();
    return true;
}

static bool shot_frame(const frame_data *f)
{
    return shot_dir && f->frame >= shot_from && f->frame - shot_from <= 300 * (uint64_t)shot_every &&
           f->frame % (uint64_t)shot_every == 0;
}

/* Main thread: draw a handed-over frame and present it; with prev, the
 * frame between prev and f at t (0 prev, 1 f). Captures and screenshots
 * are of frames as they are. */
static double frame_interval = 1e9 / 59.94;    /* between game frames, smoothed */
/* Interpolating (MDR_PACE=0 to go back to the stamps alone): the blend
 * runs show_delay behind the game frames' vblank stamps. A frame is stamped with the vblank its Swap saw, and when
 * the game finished after that vblank it is ready (handed over and paired)
 * up to a refresh and more later: on the stamps alone the blend toward the
 * frame before had already ended, the picture stood still, and the new
 * blend started that far in (running characters looked doubled). The delay
 * is how late frames are ready, up at once to a late one's and down 1% a
 * frame; up to two paired frames wait for their turn (held_q), so the next
 * one arriving does not cut a blend short. */
static double show_delay;
/* For the log, either way: how far the game time shown moved from one
 * picture to the next against the real time between them (0: even motion;
 * a picture standing still or a jump shows as a refresh's worth). */
static double motion_err_ns, last_shown_game, last_shown_real;
static uint32_t motion_n, motion_bad;

static bool pace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = SDL_getenv("MDR_PACE");
        on = !(e && *e == '0');
        if (!on)
            SDL_Log("interp: paced on the frames' stamps alone (MDR_PACE=0)");
    }
    return on;
}

/* Frames in flight on the GPU, for the timing log (draw_frame_main). */
static struct { SDL_GPUFence *fence; Uint64 submitted; } gpu_q[8];
static int gpu_n;
static Uint64 gpu_busy_ns, gpu_last_end, main_submit_ns;
static uint32_t gpu_frames;

/* Take finished frames off the queue (polled: their end is known to the
 * time between polls, about a frame), then queue this one. */
static void gpu_note(SDL_GPUFence *fence, Uint64 now)
{
    int k = 0;
    for (int i = 0; i < gpu_n; i++) {
        if (SDL_QueryGPUFence(dev, gpu_q[i].fence)) {
            Uint64 start = gpu_q[i].submitted > gpu_last_end ? gpu_q[i].submitted : gpu_last_end;
            gpu_busy_ns += now > start ? now - start : 0;
            gpu_last_end = now;
            gpu_frames++;
            SDL_ReleaseGPUFence(dev, gpu_q[i].fence);
        } else {
            gpu_q[k++] = gpu_q[i];
        }
    }
    gpu_n = k;
    if (!fence)
        return;
    if (gpu_n == 8) {
        SDL_ReleaseGPUFence(dev, gpu_q[0].fence);
        memmove(gpu_q, gpu_q + 1, 7 * sizeof *gpu_q);
        gpu_n = 7;
    }
    gpu_q[gpu_n].fence = fence;
    gpu_q[gpu_n].submitted = now;
    gpu_n++;
}

/* t < 0: interpolating, work t out once the window's image is in hand. */
static uint32_t ls_generated;    /* frames frame generation made for this one */
static uint32_t ls_extra_shown;  /* its pictures beyond one a game frame, for the main loop's log */

static void draw_frame_main(frame_data *f, frame_data *prev, float t)
{
    SDL_GPUCommandBuffer *cmd;
    bool shot = !prev && shot_frame(f);

    F = f;
    P = prev;
    blend = t;
    shown_movie = movie_only(f, shown_movie_rect, shown_cap_rect, &shown_cap);
    if (f->gamma_new) {
        memcpy(gamma_rgba, f->gamma, sizeof gamma_rgba);
        gamma_dirty = true;
    }
    if (!prev && f->frame == capture_frame) {
        capture_steps();
        capture_shadows();
        if (getenv("MDR_CAPTURE_TEXCHECK"))
            capture_check_textures();
        capture_vsh();
    }
    apply_quality();
    apply_vsync();
    cmd = SDL_AcquireGPUCommandBuffer(dev);
    if (!cmd)
        return;
    if (t < 0.0f) {
        /* Interpolating: where between the frames, worked out once the
         * window has an image for it -- that wait (up to a refresh, two
         * when one is missed) came after the blend was chosen, so what
         * reached the screen was late by a different amount each time
         * and fast movers (flying packs) jittered. */
        double d;
        pre_swap = NULL;
        if (have_swapchain && screen_pipeline) {
            Uint64 t0 = SDL_GetTicksNS();
            if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, window, &pre_swap, &pre_sw, &pre_sh))
                pre_swap = NULL;
                main_wait_ns += SDL_GetTicksNS() - t0;
        }
        {
            /* Over the gap between these two frames: stamped on the vblanks
             * their Swaps waited for, a frame that took the game two
             * vblanks (busy scenes) spans two -- over the usual one the
             * blend ran to its end early, stopped, and jumped. */
            double gap = prev ? (double)(f->stamp - prev->stamp) : 0;
            if (!(gap > 8e6 && gap < 70e6))
                gap = frame_interval;
            d = ((double)(SDL_GetTicksNS() - f->stamp) - show_delay) / gap;
        }
        blend = t = (float)(d < 0 ? 0 : d > 1 ? 1 : d);
        if (prev) {
            double game = (double)prev->stamp + t * (double)(f->stamp - prev->stamp), real = (double)SDL_GetTicksNS();
            if (last_shown_real > 0.0 && real - last_shown_real < 50e6) {
                double e = SDL_fabs((game - last_shown_game) - (real - last_shown_real));
                motion_err_ns += e;
                motion_n++;
                motion_bad += e > 4e6;
            }
            last_shown_game = game;
            last_shown_real = real;
        }
    }
    {
        Uint64 r0 = SDL_GetTicksNS();
        prof_frame = prof_on;
        /* Drawn into the other picture; one with draws left out while
         * their pipelines are made (AMD's driver makes them in the
         * background) is not shown: the last complete one stays, up to
         * 100 ms. The owner's flashes, interpolating: whole pictures of the
         * clear alone, or most of the scene missing, as a new effect's
         * pipelines were made. */
        static Uint64 held_since;
        bool can_hold = frame_alt && !frame_ms && !shot && !prof_frame && !(f->frame == capture_frame);
        if (can_hold) {
            SDL_GPUTexture *t = frame_color;
            frame_color = frame_alt;
            frame_alt = t;
        }
        pic_bad = false;
        pic_building = 0;
        replay(cmd);
        if (can_hold) {
            Uint64 now = SDL_GetTicksNS();
            if (pic_building == 0) {
                held_since = 0;
            } else {
                if (!held_since)
                    held_since = now;
                if (now - held_since < 100000000ull) {
                    SDL_GPUTexture *t = frame_color;     /* the last complete one again */
                    frame_color = frame_alt;
                    frame_alt = t;
                    held_pictures++;
                }
            }
        }
        if (prof_frame)
            cmd = prof_cmd_out;     /* the profile submitted the passes before */
        present_pass(cmd);
        prof_cut(&cmd, 2);
        prof_frame = false;
        main_record_ns += SDL_GetTicksNS() - r0;
    }
    /* Frame generation: the window pass into ls_tex, taken in and the
     * frames before it generated in this command buffer. */
    ls_draw = lsfg_on;
    ls_drawn = false;
    present_to_window(cmd);
    ls_draw = false;
#ifdef MDR_HAVE_LSFG
    if (ls_drawn) {
        const mdr_settings *st = mdr_settings_get();
        mdr_lsfg_configure(st->lsfg_multiplier, st->lsfg_performance);
        ls_generated = mdr_lsfg_record(cmd, ls_tex, ls_w, ls_h);
    }
#endif
    if (shot)
        save_screenshot(&cmd, shot_dir, "frame");
    else if (!prev && f->frame >= capture_frame && f->frame < capture_frame + capture_seq) {
        /* MDR_CAPTURE_SEQ=n: the n frames from it, each as it is */
        save_screenshot(&cmd, ".", "capture");
        SDL_Log("capture: saved capture_%05llu.bmp", (unsigned long long)f->frame);
    }
    if (cmd) {
        /* Timing: how long submitting blocks, and when the GPU finishes
         * each frame (its fence, looked at on later frames): a frame's GPU
         * time is from its submit, or from the previous frame's end if
         * that was later. */
        Uint64 s0 = SDL_GetTicksNS();
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        Uint64 s1 = SDL_GetTicksNS();
        main_submit_ns += s1 - s0;
        /* Frame generation's scene-cut test reads what the GPU just did. */
        if (ls_drawn && fence)
            SDL_WaitForGPUFences(dev, true, &fence, 1);
        if (prof_on) {
            prof_window_fence(fence, s1);   /* the profile times it, and releases it */
            prof_report();
        } else {
            gpu_note(fence, s1);
        }
#ifdef __ANDROID__
        {   /* two seconds of frames: a custom GPU driver works */
            static uint32_t shown;
            if (++shown == 120)
                mdr_android_gpu_driver_started();
        }
#endif
    }
    if (ls_drawn) {
        /* The frame counter counts what reached the screen. */
        int shown = lsfg_show(ls_generated);
        for (int i = 1; i < shown; i++)
            mdr_overlay_frame();
        if (shown > 1)
            ls_extra_shown += (uint32_t)(shown - 1);
        ls_drawn = false;
    }
    mdr_overlay_frame();
}

static void draw_frame(frame_data *f, frame_data *prev, float t)
{
    tls_drawing = true;
    draw_frame_main(f, prev, t);
    tls_drawing = false;
}

/* The game waits at its next Swap or vblank, its vblank clock stops and the
 * sound holds, until release_game. */
static void hold_game(void)
{
    SDL_LockMutex(q_lock);
    paused = true;
    SDL_UnlockMutex(q_lock);
    SDL_LockSpinlock(&pause_lock);
    pause_start_ns = SDL_GetTicksNS();
    SDL_SetAtomicInt(&pause_on, 1);
    SDL_UnlockSpinlock(&pause_lock);
    mdr_mixer_set_paused(true);
}

static void release_game(void)
{
    mdr_mixer_set_paused(false);
    SDL_LockSpinlock(&pause_lock);
    paused_total_ns += SDL_GetTicksNS() - pause_start_ns;
    SDL_SetAtomicInt(&pause_on, 0);
    SDL_UnlockSpinlock(&pause_lock);
    SDL_LockMutex(q_lock);
    paused = false;
    SDL_BroadcastCondition(q_cond);
    SDL_UnlockMutex(q_lock);
}

/* The app in the background (Android): SDL stops the main thread inside its
 * event pump until the app is back, but the game's own thread ran on without
 * a picture (a menu left alone started its demo race). Held as the options
 * menu holds it; SDL tells watchers on the main thread, just before it stops
 * and just after it goes on. If the menu is open the game is held already
 * and stays so. Desktops never send these. */
static bool SDLCALL background_watch(void *unused, SDL_Event *ev)
{
    static bool held;

    (void)unused;
    if (ev->type == SDL_EVENT_DID_ENTER_BACKGROUND && !held && !paused) {
        held = true;
        hold_game();
        SDL_Log("gfx: in the background: the game is held");
    } else if (ev->type == SDL_EVENT_DID_ENTER_FOREGROUND && held) {
        held = false;
        SDL_Log("gfx: back after %.1f s: the game goes on", (double)(SDL_GetTicksNS() - pause_start_ns) / 1e9);
        release_game();
    }
    return true;
}

/* The options menu is open: the game is held, while the last frame is shown
 * with the menu over it. */
static void hold_for_overlay(void)
{
    hold_game();
    while (mdr_overlay_open()) {
        SDL_GPUCommandBuffer *cmd;

        if (!mdr_gfx_pump_events()) {
            SDL_Log("d3d: window closed");
            mdr_settings_save();        /* the window's place and size */
            exit(0);
        }
        cmd = SDL_AcquireGPUCommandBuffer(dev);
        if (cmd) {
            present_to_window(cmd);
            SDL_SubmitGPUCommandBuffer(cmd);
        }
        if (!have_swapchain)
            SDL_Delay(16);
    }
    release_game();
}

uint64_t mdr_gfx_paused_ns(void)
{
    Uint64 ns;

    SDL_LockSpinlock(&pause_lock);
    ns = paused_total_ns;
    if (SDL_GetAtomicInt(&pause_on))
        ns += SDL_GetTicksNS() - pause_start_ns;    /* now >= start: read after it */
    SDL_UnlockSpinlock(&pause_lock);
    return ns;
}

bool mdr_gfx_paused(void)
{
    return SDL_GetAtomicInt(&pause_on) != 0;
}

void mdr_gfx_prepare_threads(void)
{
    main_thread = SDL_GetCurrentThreadID();
    q_lock = SDL_CreateMutex();
    q_cond = SDL_CreateCondition();
}

void mdr_gfx_game_finished(void)
{
    SDL_LockMutex(q_lock);
    game_done = true;
    SDL_BroadcastCondition(q_cond);
    SDL_UnlockMutex(q_lock);
}

/* Display > Frame rate 30 (the main program only): every other game frame is shown, a
 * steady 30 fps -- smoother on a weak GPU than a rate that swings between 30
 * and 60, and half its work. The game still runs at 60; an odd frame is left
 * where the game thread hands frames over, so the next one replaces it and
 * carries its texture uploads, as for any frame not drawn. One waiting over
 * 40 ms (the game paused or loading), a capture or a screenshot is shown. (Orta
 * Recomp's pd1 kept its own 20 fps, each frame three vblanks.) */
static bool skip_odd_frame(const frame_data *f, bool cap30)
{
    return cap30 && (f->frame & 1) && !shot_frame(f)
           && !(f->frame >= capture_frame && f->frame < capture_frame + capture_seq)
           && SDL_GetTicksNS() - f->stamp < 40000000ull;
}

/* Pairs prev and cur (match_frames), with the slow-pairing log. */
static void run_match(frame_data *prev, frame_data *cur)
{
    static uint32_t slow_logs;
    static Uint64 slow_window;
    Uint64 m0 = SDL_GetTicksNS(), dm;

    programs_switched = viewport_changed = false;
    dd_calls = 0;
    mf_stray_ns = mf_keys_ns = 0;
    mf_near_ns = mf_cand_ns = mf_sort_ns = mf_tests_ns = 0;
    mf_stray_full = mf_stray_verts = 0;
    match_frames(prev, cur);
    dm = SDL_GetTicksNS() - m0;
    SDL_AddAtomicU32(&pair_us, (int)(dm / 1000));
    if (m0 - slow_window > 5000000000ull) {
        slow_window = m0;
        slow_logs = 0;
    }
    if (dm > 8000000 && slow_logs++ < 5) {     /* a frame's pairing over 8 ms */
        uint32_t nd = 0;
        for (uint32_t k = 0; k < cur->ncmds; k++)
            nd += cur->cmds[k].kind == CMD_DRAW;
        SDL_Log("interp: frame %llu: pairing took %.1f ms (%u draws, %u distances): passes %.1f (stray tests %.1f, "
                "%u over changed vertices, %u of them; keys %.1f; groups: shortlist %.1f, distances %.1f, sort %.1f, "
                "pair tests %.1f), across models %.1f, "
                "wrong pairs %.1f, picture %.1f, logs and last checks %.1f", (unsigned long long)cur->frame, dm / 1e6, nd, dd_calls,
                mf_ns[0] / 1e6, mf_stray_ns / 1e6, mf_stray_full, mf_stray_verts, mf_keys_ns / 1e6,
                mf_near_ns / 1e6, mf_cand_ns / 1e6, mf_sort_ns / 1e6, mf_tests_ns / 1e6,
                mf_ns[1] / 1e6, mf_ns[2] / 1e6, mf_ns[3] / 1e6, mf_ns[4] / 1e6);
    }
}

/* Interpolating, a new game frame is paired with the one before on a
 * thread of its own: on the RP6 that took 4-5 ms a game frame, and on the
 * main thread it cost the in-between frame after it its vblank (100 fps of
 * 120). Meanwhile the main thread goes on drawing the pair before, which
 * by then shows its newer frame (t past 1): the new pair takes over when
 * paired, as its blend begins. match_frames writes only to the newer
 * frame (and to its own statics, used on this thread alone then), which
 * no other thread touches until it is done. */
static SDL_Mutex *pair_lock;
static SDL_Condition *pair_cond;
static SDL_Thread *pair_thread;
static frame_data *pair_prev, *pair_cur;     /* the job (under pair_lock) */
static bool pair_busy, pair_done;
static Uint64 pair_done_ns;     /* when the pairing thread finished its last job */

static int SDLCALL pair_main(void *unused)
{
    (void)unused;
    SDL_LockMutex(pair_lock);
    for (;;) {
        while (!pair_busy || pair_done)
            SDL_WaitCondition(pair_cond, pair_lock);
        SDL_UnlockMutex(pair_lock);
        run_match(pair_prev, pair_cur);
        SDL_LockMutex(pair_lock);
        pair_done = true;
        pair_done_ns = SDL_GetTicksNS();
        SDL_BroadcastCondition(pair_cond);
    }
    return 0;
}

/* Starts pairing prev and cur on the pairing thread: false if there is none. */
static bool pair_start(frame_data *prev, frame_data *cur)
{
    if (!pair_thread) {
        static bool tried;
        if (tried || getenv("MDR_PAIR_HERE"))
            return false;
        tried = true;
        pair_lock = SDL_CreateMutex();
        pair_cond = SDL_CreateCondition();
        if (pair_lock && pair_cond)
            pair_thread = SDL_CreateThread(pair_main, "pairing", NULL);
        if (!pair_thread)
            return false;
    }
    SDL_LockMutex(pair_lock);
    pair_prev = prev;
    pair_cur = cur;
    pair_done = false;
    pair_busy = true;
    SDL_BroadcastCondition(pair_cond);
    SDL_UnlockMutex(pair_lock);
    return true;
}

/* The pairing thread's job is done (waiting for it when wait): true once,
 * then the paired frame is the main thread's to draw. */
static bool pair_finished(bool wait)
{
    bool done;
    if (!pair_thread)
        return false;
    SDL_LockMutex(pair_lock);
    while (wait && pair_busy && !pair_done)
        SDL_WaitCondition(pair_cond, pair_lock);
    done = pair_busy && pair_done;
    if (done)
        pair_busy = false;
    SDL_UnlockMutex(pair_lock);
    return done;
}

/* f takes over as the newest shown (prev, cur the main loop's pair). */
static void take_over(frame_data **prev, frame_data **cur, frame_data *f)
{
    *prev = *cur;
    *cur = f;
    SDL_LockMutex(q_lock);
    held_prev = *prev;
    held_cur = *cur;
    SDL_UnlockMutex(q_lock);
}

/* MDR_PACE: the paired frame (held_next) waits for its turn; how late it
 * was ready moves show_delay. With two waiting already, the oldest takes
 * over now. */
static void queue_paired(frame_data **prev, frame_data **cur)
{
    frame_data *f = held_next;
    double late = (double)pair_done_ns - (double)f->stamp;
    if (late < 0.0)
        late = 0.0;
    if (late > frame_interval * 1.8)
        late = frame_interval * 1.8;
    if (late > show_delay)
        show_delay = late;
    else
        show_delay += (late - show_delay) * 0.01;
    if (held_nq == 2) {
        frame_data *o = held_q[0];
        SDL_LockMutex(q_lock);
        held_q[0] = held_q[1];
        held_nq = 1;
        SDL_UnlockMutex(q_lock);
        take_over(prev, cur, o);
    }
    SDL_LockMutex(q_lock);
    held_q[held_nq++] = f;
    held_next = NULL;
    SDL_UnlockMutex(q_lock);
}

/* MDR_PACE: the oldest waiting frame takes over. */
static void dequeue(frame_data **prev, frame_data **cur)
{
    frame_data *o = held_q[0];
    SDL_LockMutex(q_lock);
    held_q[0] = held_q[1];
    held_nq--;
    SDL_UnlockMutex(q_lock);
    take_over(prev, cur, o);
}

/* Android, Adreno: the GPU's clock (MHz) and how busy it was (%), from
 * the kernel's files where the app may read them; -1 where not. For the
 * second-by-second line when blending is held off: a clock still low
 * after a quiet stretch (a load) or lowered by heat. */
static void gpu_clock_and_busy(int *mhz, int *busy)
{
    *mhz = *busy = -1;
#ifdef __ANDROID__
    char b[64];
    FILE *fp = fopen("/sys/class/kgsl/kgsl-3d0/gpuclk", "r");
    if (fp) {
        if (fgets(b, sizeof b, fp))
            *mhz = (int)(atoll(b) / 1000000);
        fclose(fp);
    }
    fp = fopen("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", "r");
    if (fp) {
        if (fgets(b, sizeof b, fp))
            *busy = atoi(b);
        fclose(fp);
    }
#endif
}

void mdr_gfx_main_loop(void)
{
    frame_data *cur = NULL, *prev = NULL;


    interp_tint = getenv("MDR_INTERP_TINT") && atoi(getenv("MDR_INTERP_TINT"));

    /* Interpolation only pays when the screen gets well over the game's
     * rate: near it, game frames are skipped and the blends land unevenly
     * -- worse than showing each frame once. Checked each second; off for
     * five seconds when the screen is under 1.5 times the game's rate,
     * then tried again. */
    bool interp_ok = true;
    int bad_windows = 0;    /* seconds in a row under 1.5 times */
    Uint64 win_start = SDL_GetTicksNS(), retry_at = 0;
    uint32_t win_games = 0, win_shown = 0, win_drops = drops_total, log_n = 0;

    for (;;) {
        frame_data *f;
        bool async;             /* the new frame is paired on the pairing thread */
        /* Frame generation makes the frames between the game's instead. */
        /* pd1 draws its frame itself, one flat picture: no geometry to
         * blend, only frames to repeat (the counter rose, the motion not). */
        bool cap30 = mdr_settings_get()->fps30 && !lsfg_on && !getenv("MDR_BENCHMARK")
                     && mdr_program_active() == MDR_PROGRAM_MAIN;
        bool want = mdr_settings_get()->frame_interp && !lsfg_on && !getenv("MDR_BENCHMARK")
                    && mdr_program_active() == MDR_PROGRAM_MAIN && !cap30;
        bool interp = want && interp_ok;
        Uint64 now = SDL_GetTicksNS();

        if (now - win_start >= 1000000000ull) {
            double secs = (double)(now - win_start) / 1e9;
            double games = win_games / secs, shown = (win_shown + ls_extra_shown) / secs;
            uint32_t skipped = drops_total - win_drops;
            /* Skipped game frames alone do not count: in busy scenes the
             * game itself runs late, and holding blending off then made
             * it worse. */
            /* Two seconds in a row: one short stall (a load, a pipeline made
             * the first time, an effect starting) turned blending off for five
             * seconds, again and again through episode 9's and 10's bosses. */
            /* This second, for the line below when blending is held off
             * (the 5 s log shows one second in five: the dips fell
             * between). */
            static char sec_before[320];
            char sec[320];
            {
                static uint32_t draws_seen;
                uint32_t dn = rec_draws >= draws_seen ? rec_draws - draws_seen : rec_draws;
                int mhz, busy;
                draws_seen = rec_draws;
                gpu_clock_and_busy(&mhz, &busy);
                snprintf(sec, sizeof sec, "%.0f fps, %.0f game frames, %u draws recorded; %.0f ms pairing, %.0f "
                         "recording, %.0f waiting for the window, %.0f submitting; GPU about %.1f ms a frame, "
                         "clock %d MHz, %d%% busy", shown, games, dn,
                         (double)SDL_GetAtomicU32(&pair_us) / 1e3 / secs, main_record_ns / 1e6 / secs,
                         main_wait_ns / 1e6 / secs, main_submit_ns / 1e6 / secs,
                         gpu_frames ? gpu_busy_ns / 1e6 / gpu_frames : 0.0, mhz, busy);
            }
            bad_windows = want && interp_ok && games > 30 && shown < games * 1.5 ? bad_windows + 1 : 0;
            if (bad_windows >= 2) {
                bad_windows = 0;
                interp_ok = false;
                retry_at = now + 5000000000ull;
                SDL_Log("interp: off for 5 s: %.0f fps on screen for %.0f game frames, %u skipped", shown, games,
                        skipped);
                SDL_Log("interp: the second before: %s", sec_before);
                SDL_Log("interp: this second: %s", sec);
            } else if (!interp_ok && now >= retry_at) {
                interp_ok = true;
            }
            SDL_strlcpy(sec_before, sec, sizeof sec_before);
            main_match_ns = (Uint64)SDL_SetAtomicU32(&pair_us, 0) * 1000;
            if ((log_n + 1) % 30 == 0) {  /* with the line below, every 30 s: the draws' shaders and the recording's costs */
                uint32_t own, interpreted, bgp;
                double bgms;
                mdr_gfx_take_vsh_counts(&own, &interpreted, &bgp, &bgms);
            }
            if (++log_n % 5 == 0)
                SDL_Log("main: %.0f fps on screen, %.0f game frames; per second %.0f ms pairing%s, %.0f ms recording, "
                        "%.0f ms waiting for the window, %.0f ms submitting; GPU about %.1f ms a frame; blending %s "
                        "(motion off by %.1f ms a picture on average, %u pictures by over 4 ms; %.1f ms behind); "
                        "%u pictures held while pipelines were made",
                        shown, games, main_match_ns / 1e6 / secs, pair_thread ? " (its own thread)" : "",
                        main_record_ns / 1e6 / secs, main_wait_ns / 1e6 / secs, main_submit_ns / 1e6 / secs,
                        gpu_frames ? gpu_busy_ns / 1e6 / gpu_frames : 0.0,
                        !want ? "off" : interp_ok ? "on" : "held off",
                        motion_n ? motion_err_ns / motion_n / 1e6 : 0.0, motion_bad, show_delay / 1e6,
                        held_pictures);
            held_pictures = 0;
            main_record_ns = main_wait_ns = main_submit_ns = gpu_busy_ns = main_match_ns = 0;
            motion_err_ns = 0.0;
            motion_n = motion_bad = 0;
            gpu_frames = 0;
            win_start = now;
            win_games = win_shown = ls_extra_shown = 0;
            win_drops = drops_total;
        }

        if (dev && !mdr_gfx_pump_events()) {
            SDL_Log("d3d: window closed");
            mdr_settings_save();        /* the window's place and size */
            exit(0);
        }
        if (dev && mdr_overlay_open())     /* opened while no frame comes (loading) */
            hold_for_overlay();
        SDL_LockMutex(q_lock);
        /* Interpolating, frames are drawn whether a new one came or not. */
        if ((!ready || skip_odd_frame(ready, cap30)) && !game_done && init_state != 1 && !(interp && prev))
            SDL_WaitConditionTimeout(q_cond, q_lock, 4);
        if (init_state == 1) {
            SDL_UnlockMutex(q_lock);
            bool ok = init_here(init_w, init_h);
            SDL_LockMutex(q_lock);
            init_state = ok ? 2 : 3;
            SDL_BroadcastCondition(q_cond);
        }
        if (game_done && !ready) {
            SDL_UnlockMutex(q_lock);
            return;
        }
        f = ready && !skip_odd_frame(ready, cap30) ? ready : NULL;
        if (f) {
            ready = NULL;
            held_taken = f;     /* held from here (free_frame) */
        }
        win_games += f != NULL;
        SDL_UnlockMutex(q_lock);

        if (f && pair_finished(true)) {     /* the one before is paired: it takes over first */
            if (pace_on()) {
                queue_paired(&prev, &cur);      /* or waits for its turn */
            } else {
                prev = cur;
                cur = held_next;
                SDL_LockMutex(q_lock);
                held_prev = prev;
                held_cur = cur;
                held_next = NULL;
                SDL_UnlockMutex(q_lock);
            }
        }
        async = f && interp && cur && !shot_frame(f) && !(f->frame >= capture_frame && f->frame < capture_frame + capture_seq);
        if (f && !async)
            while (held_nq)             /* shown as it is: those waiting first */
                dequeue(&prev, &cur);
        SDL_LockMutex(q_lock);
        if (f && async) {
            held_next = f;
        } else if (f) {
            held_prev = cur;
            held_cur = f;
        }
        held_taken = NULL;      /* f is held as one of them now */
        SDL_UnlockMutex(q_lock);

        if (f) {
            frame_data *tail = held_nq ? held_q[held_nq - 1] : cur;   /* the frame before f */
            if (tail && interp) {
                /* Whole-screen hitches: a game frame over a vblank late
                 * (the game took longer), or one that reached this thread
                 * after the blend toward the one before had run out. */
                double gap = (double)(f->stamp - tail->stamp), late = (double)(SDL_GetTicksNS() - f->stamp);
                static Uint64 hitch_window;
                static uint32_t hitch_logs;
                if (now - hitch_window > 5000000000ull) {
                    hitch_window = now;
                    hitch_logs = 0;
                }
                if ((gap > frame_interval * 1.5 || late > frame_interval) && hitch_logs++ < 10)
                    SDL_Log("interp: frame %llu %.1f ms after the one before, here %.1f ms after its vblank",
                            (unsigned long long)f->frame, gap / 1e6, late / 1e6);
            }
            if (tail) {
                double d = (double)(f->stamp - tail->stamp);
                if (d > 8e6 && d < 50e6)
                    frame_interval += (d - frame_interval) * 0.1;
            }
            if (async && pair_start(tail, f))
                f = NULL;       /* drawn once paired (pair_finished, below) */
            else if (async) {
                SDL_LockMutex(q_lock);      /* no pairing thread: here, as before */
                held_prev = cur;
                held_cur = f;
                held_next = NULL;
                SDL_UnlockMutex(q_lock);
            }
        }
        if (f) {
            prev = cur;
            cur = f;
            run_match(interp ? prev : NULL, cur);
            if (prev && f->frame >= capture_frame && f->frame < capture_frame + capture_seq)
                capture_interp(prev, cur);
            /* Captures and screenshots are of the frame as it is. */
            if (!interp || !prev || shot_frame(f) ||
                (f->frame >= capture_frame && f->frame < capture_frame + capture_seq)) {
                draw_frame(f, NULL, 1.0f);
                win_shown++;
                SDL_LockMutex(q_lock);
                frames_drawn++;
                SDL_UnlockMutex(q_lock);
                if (!interp)
                    continue;
            }
        }
        if (!f && pace_on()) {
            /* Paired: waits for its turn; the oldest waiting takes over once
             * the blend toward the one before has reached it. */
            bool took = false;
            if (pair_finished(false))
                queue_paired(&prev, &cur);
            while (held_nq && (!interp || (double)SDL_GetTicksNS() >= (double)held_q[0]->stamp + show_delay)) {
                dequeue(&prev, &cur);
                took = true;
            }
            if (took && !interp) {
                draw_frame(cur, NULL, 1.0f);
                win_shown++;
                SDL_LockMutex(q_lock);
                frames_drawn++;
                SDL_UnlockMutex(q_lock);
            }
        } else if (!f && pair_finished(false)) {   /* paired: the new pair takes over */
            prev = cur;
            cur = held_next;
            SDL_LockMutex(q_lock);
            held_prev = prev;
            held_cur = cur;
            held_next = NULL;
            SDL_UnlockMutex(q_lock);
            if (!interp) {      /* blending went off meanwhile: shown as it is */
                draw_frame(cur, NULL, 1.0f);
                win_shown++;
                SDL_LockMutex(q_lock);
                frames_drawn++;
                SDL_UnlockMutex(q_lock);
            }
        }
        if (!interp || !prev || !cur)
            continue;
        {
            /* One game frame behind: as the newest arrives, show the one
             * before; as the next is due, the newest (t worked out in
             * draw_frame_main, once the window's image is in hand). */
            draw_frame(cur, prev, -1.0f);
            win_shown++;
            SDL_LockMutex(q_lock);
            frames_drawn++;
            SDL_UnlockMutex(q_lock);
            if (!have_swapchain)
                SDL_Delay(1);
        }
    }
}

/* A warm reboot (src/guest/guest.c): the same guest addresses will hold the
 * new boot's textures. Each is hashed in full and uploaded again the next
 * time it is used, rather than trusted on a few samples. */
void mdr_gfx_forget_textures(void)
{
    for (int i = 0; i < ntextures; i++) {
        textures[i].stable = 0;
        textures[i].uploaded = false;
        textures[i].hash = 0;
        textures[i].sample = 0;
    }
}
