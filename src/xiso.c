/*
 * XDVDFS reader.
 *
 * The volume descriptor sits 32 sectors into the game partition and starts
 * and ends with "MICROSOFT*XBOX*MEDIA". Directories are binary trees of
 * 4-byte-aligned entries:
 *
 *   u16 left, u16 right   child offsets in dwords from the directory start
 *   u32 sector, u32 size  file data, or the child directory's table
 *   u8  attributes        0x10 = directory
 *   u8  name length, then the name (no terminator)
 *
 * A left offset of 0xFFFF marks padding to the end of a sector. The image is
 * untrusted input: every offset is bounds-checked and names are filtered.
 *
 * The image is a plain file (.iso, .xiso) or a CHD (MAME's compressed hunks
 * of data, read with libchdr: chdman createdvd, createraw or createcd of such
 * an image). A CHD holds the same bytes in hunks of hunkbytes; one hunk is
 * decoded at a time and kept for the reads after it. createcd puts each
 * 2048-byte sector in a CD frame of 2448 bytes (2352 of sector, 96 of
 * subcode): only the sectors' data is read from those.
 */

#include "xiso.h"

#include <SDL3/SDL.h>
#include <libchdr/chd.h>

#include <stdio.h>
#include <string.h>

#define SECTOR        2048u
#define MAGIC         "MICROSOFT*XBOX*MEDIA"
#define MAGIC_LEN     20
#define CD_FRAME      2448u
#define MAX_DEPTH     32
#define MAX_ENTRIES   200000
#define MAX_DIR_SIZE  (16u * 1024u * 1024u)

/* Partition offsets: trimmed xiso, then XGD1/XGD2/XGD3 full dumps. */
static const uint64_t partition_offsets[] = {
    0, 0x18300000ull, 0x0FD90000ull, 0x02080000ull,
};

struct mdr_xiso {
    SDL_IOStream *io;           /* a plain image; NULL for a CHD */
    chd_file     *chd;
    uint8_t      *hunk;         /* the CHD's last decoded hunk */
    uint32_t      hunk_bytes, hunk_count, hunk_at;
    bool          cd;           /* a CHD of CD frames ... */
    uint32_t      cd_skip;      /* ... and where in each the data starts */
    uint64_t      chd_size;     /* of the data, without the frames' rest */
    uint64_t      partition;
    uint32_t      root_sector, root_size;
    int           entries_seen;
};

static bool read_at(mdr_xiso *iso, uint64_t offset, void *buf, size_t len)
{
    uint8_t *out = buf;

    if (iso->io) {
        if (SDL_SeekIO(iso->io, (Sint64)offset, SDL_IO_SEEK_SET) < 0)
            return false;
        return SDL_ReadIO(iso->io, buf, len) == len;
    }
    if (offset > iso->chd_size || len > iso->chd_size - offset) {
        SDL_SetError("past the end of the image");
        return false;
    }
    while (len) {
        uint64_t at = iso->cd ? offset / SECTOR * CD_FRAME + iso->cd_skip + offset % SECTOR : offset;
        uint32_t h = (uint32_t)(at / iso->hunk_bytes), in = (uint32_t)(at % iso->hunk_bytes);
        size_t n = SDL_min(len, (size_t)(iso->cd ? SECTOR - offset % SECTOR : iso->hunk_bytes - in));
        if (h != iso->hunk_at) {
            chd_error e = chd_read(iso->chd, h, iso->hunk);
            if (e != CHDERR_NONE) {
                iso->hunk_at = UINT32_MAX;
                SDL_SetError("CHD hunk %u: %s", h, chd_error_string(e));
                return false;
            }
            iso->hunk_at = h;
        }
        memcpy(out, iso->hunk + in, n);
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

/* libchdr reads the file through these, so paths work as SDL opens them
 * (UTF-8 on Windows, content URIs on Android). It closes the stream. */
static uint64_t chd_io_size(void *io)
{
    Sint64 n = SDL_GetIOSize(io);
    return n < 0 ? (uint64_t)-1 : (uint64_t)n;
}

static size_t chd_io_read(void *buf, size_t size, size_t count, void *io)
{
    return size && count ? SDL_ReadIO(io, buf, size * count) / size : 0;
}

static int chd_io_close(void *io)
{
    return SDL_CloseIO(io) ? 0 : -1;
}

static int chd_io_seek(void *io, int64_t offset, int whence)
{
    SDL_IOWhence w = whence == SEEK_CUR ? SDL_IO_SEEK_CUR : whence == SEEK_END ? SDL_IO_SEEK_END : SDL_IO_SEEK_SET;
    return SDL_SeekIO(io, offset, w) < 0 ? -1 : 0;
}

static const core_file_callbacks chd_io = { chd_io_size, chd_io_read, chd_io_close, chd_io_seek };

/* A CHD starts with "MComprHD". */
static bool open_chd(mdr_xiso *iso, SDL_IOStream *io, char *err, size_t err_len)
{
    const chd_header *h;
    chd_error e = chd_open_core_file_callbacks(&chd_io, io, CHD_OPEN_READ, NULL, &iso->chd);

    if (e != CHDERR_NONE) {
        snprintf(err, err_len, "cannot open the CHD: %s", chd_error_string(e));
        return false;
    }
    h = chd_get_header(iso->chd);
    iso->cd = h->unitbytes == CD_FRAME;
    if (!h->hunkbytes || (iso->cd && h->hunkbytes % CD_FRAME != 0)) {
        snprintf(err, err_len, "cannot open the CHD: unknown layout");
        return false;
    }
    iso->hunk_bytes = h->hunkbytes;
    iso->hunk_count = h->totalhunks;
    iso->chd_size = iso->cd ? h->logicalbytes / CD_FRAME * SECTOR : h->logicalbytes;
    iso->hunk_at = UINT32_MAX;
    iso->hunk = SDL_malloc(h->hunkbytes);
    if (!iso->hunk) {
        snprintf(err, err_len, "out of memory");
        return false;
    }
    return true;
}

/* The game partition's volume descriptor, at one of the known places. */
static bool find_volume(mdr_xiso *iso)
{
    for (size_t i = 0; i < SDL_arraysize(partition_offsets); i++) {
        uint8_t vd[0x800];

        if (!read_at(iso, partition_offsets[i] + 32ull * SECTOR, vd, sizeof vd))
            continue;
        if (memcmp(vd, MAGIC, MAGIC_LEN) != 0 || memcmp(vd + 0x7EC, MAGIC, MAGIC_LEN) != 0)
            continue;
        iso->partition   = partition_offsets[i];
        iso->root_sector = (uint32_t)vd[20] | vd[21] << 8 | vd[22] << 16 | (uint32_t)vd[23] << 24;
        iso->root_size   = (uint32_t)vd[24] | vd[25] << 8 | vd[26] << 16 | (uint32_t)vd[27] << 24;
        return true;
    }
    return false;
}

mdr_xiso *mdr_xiso_open(const char *path, char *err, size_t err_len)
{
    mdr_xiso *iso = SDL_calloc(1, sizeof *iso);

    if (!iso) {
        snprintf(err, err_len, "out of memory");
        return NULL;
    }
    iso->io = SDL_IOFromFile(path, "rb");
    if (!iso->io) {
        snprintf(err, err_len, "cannot open %s: %s", path, SDL_GetError());
        SDL_free(iso);
        return NULL;
    }
    {
        char magic[8];
        if (SDL_ReadIO(iso->io, magic, sizeof magic) == sizeof magic && memcmp(magic, "MComprHD", 8) == 0) {
            SDL_IOStream *io = iso->io;
            iso->io = NULL;
            if (SDL_SeekIO(io, 0, SDL_IO_SEEK_SET) < 0) {
                snprintf(err, err_len, "cannot read %s: %s", path, SDL_GetError());
                SDL_CloseIO(io);
                mdr_xiso_close(iso);
                return NULL;
            }
            if (!open_chd(iso, io, err, err_len)) {     /* libchdr closes io */
                mdr_xiso_close(iso);
                return NULL;
            }
        }
    }

    if (find_volume(iso))
        return iso;
    /* Raw CD sectors: the data after the sync and header (mode 1), or after
     * those and the subheader (mode 2). */
    if (iso->cd)
        for (iso->cd_skip = 16; iso->cd_skip <= 24; iso->cd_skip += 8)
            if (find_volume(iso))
                return iso;

    snprintf(err, err_len, "not an Xbox disc image (no XDVDFS volume found)");
    mdr_xiso_close(iso);
    return NULL;
}

void mdr_xiso_close(mdr_xiso *iso)
{
    if (!iso)
        return;
    if (iso->io)
        SDL_CloseIO(iso->io);
    if (iso->chd)
        chd_close(iso->chd);
    SDL_free(iso->hunk);
    SDL_free(iso);
}

static bool name_is_safe(const char *name)
{
    const char *p;

    if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return false;
    for (p = name; *p; p++)
        if (*p == '/' || *p == '\\' || *p == ':' || (unsigned char)*p < 0x20)
            return false;
    return true;
}

typedef struct walk_ctx {
    mdr_xiso         *iso;
    mdr_xiso_visit_fn visit;
    void             *userdata;
    char             *err;
    size_t            err_len;
    bool              stopped;
} walk_ctx;

static bool walk_dir(walk_ctx *w, uint32_t sector, uint32_t size, const char *prefix, int depth);

/* Visit every entry of one directory table. Sibling order does not matter to
 * callers, only that a directory is visited before its contents, so the tree
 * is walked with an explicit stack: no recursion depth to blow up, and a
 * visited bitmap rejects malformed images whose links loop. */
static bool walk_table(walk_ctx *w, const uint8_t *table, uint32_t size,
                       const char *prefix, int depth)
{
    uint32_t  slots = size / 4 + 1;
    uint32_t *stack = SDL_malloc(slots * sizeof *stack);
    uint8_t  *seen = SDL_calloc(slots / 8 + 1, 1);
    uint32_t  top = 0;
    char      name[256], path[1024];
    bool      ok = false;

    if (!stack || !seen) {
        snprintf(w->err, w->err_len, "out of memory");
        goto out;
    }
    stack[top++] = 0;

    while (top) {
        uint32_t at = stack[--top], sec, len, slot = at / 4;
        uint16_t left, right;
        uint8_t  attr, name_len;

        if (at + 14 > size)
            continue;
        left = (uint16_t)(table[at] | table[at + 1] << 8);
        if (left == 0xFFFF)
            continue;   /* sector padding, no entry here */
        if (seen[slot / 8] & (1u << (slot % 8))) {
            snprintf(w->err, w->err_len, "disc image directory is malformed");
            goto out;
        }
        seen[slot / 8] |= (uint8_t)(1u << (slot % 8));
        if (++w->iso->entries_seen > MAX_ENTRIES) {
            snprintf(w->err, w->err_len, "disc image has too many files");
            goto out;
        }

        right = (uint16_t)(table[at + 2] | table[at + 3] << 8);
        sec  = (uint32_t)table[at + 4] | table[at + 5] << 8 | table[at + 6] << 16 | (uint32_t)table[at + 7] << 24;
        len  = (uint32_t)table[at + 8] | table[at + 9] << 8 | table[at + 10] << 16 | (uint32_t)table[at + 11] << 24;
        attr = table[at + 12];
        name_len = table[at + 13];
        if (at + 14 + name_len > size) {
            snprintf(w->err, w->err_len, "disc image directory is truncated");
            goto out;
        }
        memcpy(name, table + at + 14, name_len);
        name[name_len] = '\0';
        if (!name_is_safe(name)) {
            snprintf(w->err, w->err_len, "disc image contains an unsafe file name");
            goto out;
        }

        /* Each entry is pushed at most once (seen bitmap), so two children
         * per popped entry can never exceed the slot count. */
        if (left && top < slots)
            stack[top++] = (uint32_t)left * 4;
        if (right && top < slots)
            stack[top++] = (uint32_t)right * 4;

        snprintf(path, sizeof path, "%s%s%s", prefix, prefix[0] ? "/" : "", name);
        if (!w->visit(w->userdata, path, (attr & 0x10) != 0, sec, len)) {
            w->stopped = true;
            goto out;
        }
        if ((attr & 0x10) && len && !walk_dir(w, sec, len, path, depth + 1))
            goto out;
    }
    ok = true;

out:
    SDL_free(stack);
    SDL_free(seen);
    return ok;
}

static bool walk_dir(walk_ctx *w, uint32_t sector, uint32_t size, const char *prefix, int depth)
{
    uint8_t *table;
    bool ok;

    if (depth > MAX_DEPTH || size > MAX_DIR_SIZE) {
        snprintf(w->err, w->err_len, "disc image directory is malformed");
        return false;
    }
    table = SDL_malloc(size);
    if (!table) {
        snprintf(w->err, w->err_len, "out of memory");
        return false;
    }
    if (!read_at(w->iso, w->iso->partition + (uint64_t)sector * SECTOR, table, size)) {
        snprintf(w->err, w->err_len, "cannot read disc image: %s", SDL_GetError());
        SDL_free(table);
        return false;
    }
    ok = walk_table(w, table, size, prefix, depth);
    SDL_free(table);
    return ok;
}

bool mdr_xiso_walk(mdr_xiso *iso, mdr_xiso_visit_fn visit, void *userdata,
                   char *err, size_t err_len)
{
    walk_ctx w = { iso, visit, userdata, err, err_len, false };

    iso->entries_seen = 0;
    if (!iso->root_size)
        return true;
    return walk_dir(&w, iso->root_sector, iso->root_size, "", 0) || w.stopped;
}

bool mdr_xiso_extract(mdr_xiso *iso, uint32_t sector, uint32_t size, const char *dst_path,
                      void (*progress)(void *userdata, uint64_t bytes), void *userdata,
                      char *err, size_t err_len)
{
    static uint8_t buf[1024 * 1024];
    SDL_IOStream *out;
    uint32_t left = size;
    uint64_t at = iso->partition + (uint64_t)sector * SECTOR;

    out = SDL_IOFromFile(dst_path, "wb");
    if (!out) {
        snprintf(err, err_len, "cannot create %s: %s", dst_path, SDL_GetError());
        return false;
    }
    while (left) {
        size_t n = left < sizeof buf ? left : sizeof buf;
        if (!read_at(iso, at, buf, n)) {
            snprintf(err, err_len, "disc image ended early: %s", SDL_GetError());
            SDL_CloseIO(out);
            return false;
        }
        if (SDL_WriteIO(out, buf, n) != n) {
            snprintf(err, err_len, "cannot write %s: %s", dst_path, SDL_GetError());
            SDL_CloseIO(out);
            return false;
        }
        at += n;
        left -= (uint32_t)n;
        if (progress)
            progress(userdata, n);
    }
    if (!SDL_CloseIO(out)) {
        snprintf(err, err_len, "cannot finish writing %s: %s", dst_path, SDL_GetError());
        return false;
    }
    return true;
}
