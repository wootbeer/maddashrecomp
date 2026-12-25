/* Locating, checking and importing the player's own game files. */

#include "assets.h"

#include "config.h"
#include "xiso.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <string.h>

void mdr_assets_default_import_dir(char *out, size_t len)
{
    snprintf(out, len, "%sgame", mdr_data_dir());
}

static void join(char *out, size_t len, const char *dir, const char *name)
{
    size_t n = strlen(dir);
    bool sep = n && (dir[n - 1] == '/' || dir[n - 1] == '\\');
    snprintf(out, len, "%s%s%s", dir, sep ? "" : "/", name);
}

/* name in dir in any case, as start_guest (main.c) and the kernel layer
 * find it: a disc copy may say DEFAULT.XBE, and case matters off Windows. */
static void join_any_case(char *out, size_t len, const char *dir, const char *name)
{
    int n = 0;
    char **found = SDL_GlobDirectory(dir, name, SDL_GLOB_CASEINSENSITIVE, &n);

    join(out, len, dir, found && n > 0 ? found[0] : name);
    SDL_free(found);
}

/* Mad Dash reads its data from D:\media (media\game.erg first, then
 * media\gogames\gac\...): a game folder must hold that folder beside
 * default.xbe. */
static SDL_EnumerationResult SDLCALL find_data_cb(void *userdata, const char *dirname, const char *fname)
{
    bool *found = userdata;

    if (SDL_strcasecmp(fname, "media") != 0)
        return SDL_ENUM_CONTINUE;
    *found = true;
    return SDL_ENUM_SUCCESS;
}

bool mdr_assets_check_dir(const char *dir, mdr_game_check *check, char *err, size_t err_len)
{
    char path[MDR_PATH_MAX];
    bool found = false;
    void *data;
    size_t size;
    bool ok;

    memset(check, 0, sizeof *check);
    check->verdict = MDR_XBE_INVALID;

    join_any_case(path, sizeof path, dir, "default.xbe");
    data = SDL_LoadFile(path, &size);
    if (!data) {
        snprintf(err, err_len, "No default.xbe in %s", dir);
        return false;
    }
    ok = mdr_xbe_parse(data, size, &check->xbe, err, err_len);
    SDL_free(data);
    if (!ok)
        return false;

    check->verdict = mdr_xbe_identify(&check->xbe);
    if (check->verdict != MDR_XBE_KNOWN && check->verdict != MDR_XBE_LAYOUT_MATCH) {
        snprintf(err, err_len, "default.xbe is %s.", mdr_xbe_verdict_text(check->verdict));
        return false;
    }

    SDL_EnumerateDirectory(dir, find_data_cb, &found);
    check->has_data = found;
    if (!found) {
        snprintf(err, err_len, "%s has no media folder beside default.xbe. Pick the "
                               "whole game, not just default.xbe.", dir);
        return false;
    }
    return true;
}

/* ── Finding the game without a dialog ─────────────────────────────── */

typedef struct iso_find {
    char path[MDR_PATH_MAX];
    int  count;
} iso_find;

static SDL_EnumerationResult SDLCALL iso_cb(void *userdata, const char *dirname, const char *fname)
{
    iso_find *f = userdata;
    size_t n = strlen(fname);

    if ((n > 4 && SDL_strcasecmp(fname + n - 4, ".iso") == 0) ||
        (n > 5 && SDL_strcasecmp(fname + n - 5, ".xiso") == 0) ||
        (n > 4 && SDL_strcasecmp(fname + n - 4, ".chd") == 0)) {
        if (f->count++ == 0)
            join(f->path, sizeof f->path, dirname, fname);
    }
    return SDL_ENUM_CONTINUE;
}

bool mdr_assets_autodetect(char *out, size_t len, bool *is_iso)
{
#ifdef __ANDROID__
    /* SDL's base path there is "./", which SDL's own file calls take as the
     * app's storage but the kernel layer's open() as relative to "/": the
     * game then found none of its files on the disc. The app's storage
     * alone, by its full path. */
    const char *roots[2] = { mdr_data_dir(), NULL };
#else
    const char *roots[2] = { SDL_GetBasePath(), mdr_data_dir() };
#endif
    mdr_game_check check;
    char path[MDR_PATH_MAX], err[512];
    int i;

    for (i = 0; i < 2; i++) {
        if (!roots[i] || !roots[i][0])
            continue;
        join_any_case(path, sizeof path, roots[i], "game");    /* or Game, GAME */
        if (mdr_assets_check_dir(path, &check, err, sizeof err)) {
            SDL_strlcpy(out, path, len);
            *is_iso = false;
            return true;
        }
    }
    for (i = 0; i < 2; i++) {
        iso_find f;

        if (!roots[i] || !roots[i][0])
            continue;
        SDL_zero(f);
        SDL_EnumerateDirectory(roots[i], iso_cb, &f);
        if (f.count == 1) {     /* more than one: ambiguous, let the player pick */
            SDL_strlcpy(out, f.path, len);
            *is_iso = true;
            return true;
        }
    }
    return false;
}

/* ── Disc image import ──────────────────────────────────────────────── */

static SDL_EnumerationResult SDLCALL remove_cb(void *userdata, const char *dirname, const char *fname)
{
    char path[MDR_PATH_MAX];
    SDL_PathInfo info;

    join(path, sizeof path, dirname, fname);
    if (SDL_GetPathInfo(path, &info) && info.type == SDL_PATHTYPE_DIRECTORY)
        SDL_EnumerateDirectory(path, remove_cb, NULL);
    SDL_RemovePath(path);
    return SDL_ENUM_CONTINUE;
}

static void remove_tree(const char *dir)
{
    if (!SDL_GetPathInfo(dir, NULL))
        return;
    SDL_EnumerateDirectory(dir, remove_cb, NULL);
    SDL_RemovePath(dir);
}

typedef struct import_ctx {
    mdr_xiso       *iso;
    const char     *dst;
    mdr_progress_fn progress;
    void           *userdata;
    uint64_t        total, done;
    const char     *current;
    char           *err;
    size_t          err_len;
    bool            failed;
    /* first pass */
    bool            have_xbe;
    uint32_t        xbe_sector, xbe_size;
} import_ctx;

static bool size_cb(void *userdata, const char *relpath, bool is_dir, uint32_t sector, uint32_t size)
{
    import_ctx *c = userdata;

    if (!is_dir)
        c->total += size;
    if (!is_dir && SDL_strcasecmp(relpath, "default.xbe") == 0) {
        c->have_xbe = true;
        c->xbe_sector = sector;
        c->xbe_size = size;
    }
    return true;
}

static void bytes_cb(void *userdata, uint64_t bytes)
{
    import_ctx *c = userdata;

    c->done += bytes;
    if (c->progress)
        c->progress(c->userdata, c->total ? (double)c->done / (double)c->total : 1.0, c->current);
}

static bool extract_cb(void *userdata, const char *relpath, bool is_dir, uint32_t sector, uint32_t size)
{
    import_ctx *c = userdata;
    char path[MDR_PATH_MAX];

    join(path, sizeof path, c->dst, relpath);
    if (is_dir) {
        if (!SDL_CreateDirectory(path)) {
            snprintf(c->err, c->err_len, "cannot create %s: %s", path, SDL_GetError());
            c->failed = true;
            return false;
        }
        return true;
    }
    if (SDL_strcasecmp(relpath, "default.xbe") == 0)
        return true;    /* already extracted and checked */
    c->current = relpath;
    if (!mdr_xiso_extract(c->iso, sector, size, path, bytes_cb, c, c->err, c->err_len)) {
        c->failed = true;
        return false;
    }
    return true;
}

bool mdr_assets_import_iso(const char *iso_path, const char *dst_dir,
                           mdr_progress_fn progress, void *userdata,
                           mdr_game_check *check, char *err, size_t err_len)
{
    import_ctx c;
    char staging[MDR_PATH_MAX], old[MDR_PATH_MAX], xbe_path[MDR_PATH_MAX];
    bool ok = false, had;

    memset(&c, 0, sizeof c);
    memset(check, 0, sizeof *check);
    c.progress = progress;
    c.userdata = userdata;
    c.err = err;
    c.err_len = err_len;

    c.iso = mdr_xiso_open(iso_path, err, err_len);
    if (!c.iso)
        return false;
    if (!mdr_xiso_walk(c.iso, size_cb, &c, err, err_len))
        goto done;
    if (!c.have_xbe) {
        snprintf(err, err_len, "This disc image has no default.xbe.");
        goto done;
    }

    /* Extract into a staging folder and only swap it in once complete, so a
     * cancelled or failed import never leaves a half-copied game behind. */
    snprintf(staging, sizeof staging, "%s.partial", dst_dir);
    remove_tree(staging);
    if (!SDL_CreateDirectory(staging)) {
        snprintf(err, err_len, "cannot create %s: %s", staging, SDL_GetError());
        goto done;
    }
    c.dst = staging;

    join(xbe_path, sizeof xbe_path, staging, "default.xbe");
    c.current = "default.xbe";
    if (!mdr_xiso_extract(c.iso, c.xbe_sector, c.xbe_size, xbe_path, bytes_cb, &c, err, err_len))
        goto done;
    {
        void *data;
        size_t size;
        bool parsed;

        data = SDL_LoadFile(xbe_path, &size);
        if (!data) {
            snprintf(err, err_len, "cannot read back default.xbe: %s", SDL_GetError());
            goto done;
        }
        parsed = mdr_xbe_parse(data, size, &check->xbe, err, err_len);
        SDL_free(data);
        if (!parsed)
            goto done;
        check->verdict = mdr_xbe_identify(&check->xbe);
        if (check->verdict != MDR_XBE_KNOWN && check->verdict != MDR_XBE_LAYOUT_MATCH) {
            snprintf(err, err_len, "This disc is %s.", mdr_xbe_verdict_text(check->verdict));
            goto done;
        }
    }

    if (!mdr_xiso_walk(c.iso, extract_cb, &c, err, err_len) || c.failed)
        goto done;

    /* All of it checked before the copy already there is touched, and that
     * one kept aside until the new one is in its place. */
    if (!mdr_assets_check_dir(staging, check, err, err_len)) {
        char *at = strstr(err, staging);    /* a folder about to go: name the image */
        if (at) {
            char rest[1024];
            SDL_strlcpy(rest, at + strlen(staging), sizeof rest);
            snprintf(at, err_len - (size_t)(at - err), "%s%s", iso_path, rest);
        }
        goto done;
    }
    snprintf(old, sizeof old, "%s.old", dst_dir);
    had = SDL_GetPathInfo(dst_dir, NULL);
    if (had) {
        remove_tree(old);
        if (!SDL_RenamePath(dst_dir, old)) {
            snprintf(err, err_len, "cannot replace the game in %s: %s", dst_dir, SDL_GetError());
            goto done;
        }
    }
    if (!SDL_RenamePath(staging, dst_dir)) {
        snprintf(err, err_len, "cannot move the game into %s: %s", dst_dir, SDL_GetError());
        if (had)
            SDL_RenamePath(old, dst_dir);
        goto done;
    }
    if (had)
        remove_tree(old);
    ok = true;

done:
    mdr_xiso_close(c.iso);
    if (!ok && c.dst)
        remove_tree(staging);
    return ok;
}
