/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD Overlay Virtual Filesystem - Implementation
 * This module provides a directory overlay layer that shadows a source
 * directory and automatically presents SACD ISO files as folders of DSF files.
 *
 * sacd-iso-vfs: the album layout. Many music servers group a multi-disc set only when every disc's
 * tracks sit directly in a folder named like "Disc 1"/"CD1" under one album folder. So each source
 * folder that holds ISOs gets a "plan":
 *
 *  1. one ISO, or all ISOs named "Disc N.iso" (one album per folder):
 *       <folder>/<area>/tracks                    one ISO
 *       <folder>/<area>/Disc N/tracks             several
 *  2. several ISOs with other names that all belong to one album (same album title from the disc,
 *     ignoring "Disc 1"/"CD2" suffixes, and same set size):
 *       <folder>/<area>/Disc k/tracks             k by the disc's set sequence number when usable,
 *                                                 else by name
 *  3. ISOs of several albums in one folder:
 *       <folder>/<album title>/<area>/[Disc k/]tracks     one subfolder per album
 *
 * An ISO that can't be read keeps a place of its own, which gives I/O errors, and as far as possible the
 * others stay where they are (see _place_broken()).
 *
 * <area> is "Stereo" / "Multi-channel". The ISOs themselves are not listed. Covers and booklets next to
 * the ISOs (and images in Scans/) appear in the area and disc folders too, because servers take them
 * from the folder the tracks are in. Everything else in the source is passed through.
 *
 * DSD-Nexus is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * DSD-Nexus is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with DSD-Nexus; if not, see <https://www.gnu.org/licenses/>.
 */
#define _GNU_SOURCE
#include <libsacdvfs/sacd_overlay.h>
#include <libsacdvfs/sacd_vfs.h>

#include "sacd_source.h"
#include "sacd_tags.h"

#include <libsacd/sacd.h>
#include <libsautil/log.h>
#include <libsautil/sastring.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#define NAME_SIZE   SACD_VFS_MAX_FILENAME
#define BUCKETS     1024
#define MAX_PLANS   4096                /* folders whose layout is remembered */
#define MAX_TAGS    512                 /* folders whose tags.txt is remembered */
#define MAX_IDLE    64                  /* discs kept open though nobody uses them */
#define RECHECK     2                   /* s: a plan is compared with its ISOs again after this */
#define CLEANUP     30                  /* s between two looks for idle discs */
#define RETRY       60                  /* s until an ISO with an unreadable spot is tried again */
#define RETRY_SOON  10                  /* the same, for the first time, or when nothing of it can be read */
#define OPEN_WAIT   20                  /* s to wait for another request that is opening the same ISO */
#define TAGS_FILE_MAX (8 << 20)

static const char *const area_names[2] = { "Stereo", "Multi-channel" };
#define AREA_BIT(a) (1 << (a))

/* =============================================================================
 * Internal Types
 * ===========================================================================*/

/** What a disc says about itself */
typedef struct {
    char title[NAME_SIZE];              /* of the album; "" = it has none */
    char artist[NAME_SIZE];
    int seq, size;                      /* place in the album set, and its size */
    int areas;                          /* AREA_BIT()s it has */
    bool unsure;                        /* the tables of contents of one of them can't be read */
} about_t;

/** An ISO file and what is known about it. Belongs to one content: a changed file gets a new one. */
typedef struct disc {
    struct disc *next;
    char *path;
    struct stat st;                     /* as it was judged (size and time count) */
    int refs;
    bool detached;                      /* no longer in the table: the last user frees it */
    time_t last_use;
    pthread_mutex_t lock;               /* opening: one at a time */
    _Atomic enum { UNJUDGED, SACD, NOT_SACD } verdict;
    about_t about;                      /* SACD: doesn't change any more, stays when the image is closed */
    /* It (or one of its areas) could not be read, and nobody has to wait for another attempt: that is
     * made by sacd_overlay_housekeeping(), from this time on. 0: it is fine, or not known. */
    _Atomic time_t retry;
    time_t tried;                       /* the last such attempt */
    int failures;                       /* in a row */
    int fd;
    sacd_vfs_ctx_t *vfs;                /* NULL: not open now */
} disc_t;

/** One ISO in a plan */
typedef struct {
    char *path;
    struct stat st;
    bool sacd;                          /* shown; else only watched for changes */
    bool gone;                          /* was not there (or leads out of the source) */
    bool broken;                        /* can't be read: shown, but gives errors */
    bool unsure;                        /* broken, or an area of it is */
    int has, areas;                     /* AREA_BIT()s it has, and those that are shown */
    int group;
    char label[NAME_SIZE];              /* "" = flat, else the disc folder name */
    int number, count;                  /* for the tags; 0 = as on the disc */
} plan_iso_t;

typedef struct {
    char name[NAME_SIZE];               /* "" = the folder itself (cases 1 and 2), else the album subfolder */
    char album[NAME_SIZE];              /* title for the tags; "" = each disc's own */
    int count;
} plan_group_t;

/** Layout of one source folder. Not changed once it is in the table. */
typedef struct plan {
    struct plan *next;
    char *dir;
    struct timespec mtime;              /* of the folder. (Lock held: _plan_forget() changes it.) */
    int refs;
    time_t checked, last_use;
    bool preliminary;                   /* the folder or an ISO in it is being written: not for long */
    int mode;                           /* 0 no ISOs, 1, 2 or 3 (see above) */
    int n, ngroups;
    plan_iso_t *iso;
    plan_group_t *group;
} plan_t;

/** tags.txt of a folder */
typedef struct tagfile {
    struct tagfile *next;
    char *path;
    struct stat st;
    int refs;
    bool detached;
    time_t last_use;
    sacd_tags_t *tags;
} tagfile_t;

struct sacd_overlay_ctx {
    sacd_source_t src;
    int cache_timeout;
    int visible;                        /* AREA_BIT()s */
    mtx_t lock;                         /* the tables and all refs */
    disc_t *discs[BUCKETS];
    plan_t *plans[BUCKETS];
    tagfile_t *tags[BUCKETS];
    int nplans, ntags, nidle;           /* nidle: open discs without a user */
    time_t last_cleanup;
};

/** What a path of the mount means */
typedef enum {
    N_DIR,                              /* a real folder */
    N_FILE,                             /* a real file, passed through (also a cover in a track folder) */
    N_GROUP,                            /* album subfolder of case 3 */
    N_AREA,                             /* area folder of an album with several discs */
    N_DISC,                             /* folder with the tracks of one disc */
    N_TRACK
} node_kind_t;

typedef struct {
    node_kind_t kind;
    char src[PATH_MAX];                 /* the real folder or file; the folder of the ISOs for the virtual ones */
    struct stat st;                     /* N_DIR, N_FILE */
    src_chain_t chain;
    plan_t *plan;
    int group, area, iso;
    char name[NAME_SIZE];               /* N_TRACK */
} node_t;

struct sacd_overlay_file {
    sacd_overlay_ctx_t *ctx;
    mtx_t lock;                         /* one read at a time: a handle has one decoder */
    char *path;                         /* the real file: the ISO, or the one passed through */
    struct stat st;                     /* as it was at open */
    int fd;                             /* passed through; -1 for a track */
    disc_t *disc;
    int area, track;
    sacd_vfs_file_t *vfs_file;
};

/* =============================================================================
 * Small things
 * ===========================================================================*/

static time_t _mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static uint32_t _hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

static unsigned _bucket(const char *s)
{
    return _hash(s) % BUCKETS;
}

static int _join(char *out, const char *dir, const char *name)        /* out: PATH_MAX */
{
    int n = snprintf(out, PATH_MAX, "%s/%s", strcmp(dir, "/") ? dir : "", name);
    return n > 0 && n < PATH_MAX ? 0 : -ENOENT;
}

static bool _is_iso(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && !strcasecmp(name + n - 4, ".iso");
}

static int _area_of(const char *name)       /* 0, 1, or -1 */
{
    return !strcmp(name, area_names[0]) ? 0 : !strcmp(name, area_names[1]) ? 1 : -1;
}

/* Not there, or away together with the whole source? */
static int _missing(sacd_overlay_ctx_t *ctx, int r)
{
    return r == -ENOENT && !src_there(&ctx->src) ? -EIO : r;
}

/* =============================================================================
 * Discs
 * ===========================================================================*/

static void _disc_close(disc_t *d)
{
    sacd_vfs_close(d->vfs);
    if (d->fd >= 0) close(d->fd);
    d->vfs = NULL;
    d->fd = -1;
}

static void _disc_free(disc_t *d)
{
    _disc_close(d);
    pthread_mutex_destroy(&d->lock);
    free(d->path);
    free(d);
}

/* Takes d out of the table (lock held); it is freed here or by its last user. */
static void _disc_detach(sacd_overlay_ctx_t *ctx, disc_t *d)
{
    if (d->detached) return;
    for (disc_t **p = &ctx->discs[_bucket(d->path)]; *p; p = &(*p)->next)
        if (*p == d) { *p = d->next; break; }
    d->detached = true;
    if (d->refs == 0) {
        if (d->vfs) ctx->nidle--;
        _disc_free(d);
    }
}

/* Closes images nobody uses: those idle for the timeout, and the longest idle ones beyond MAX_IDLE
 * (listing a folder of thousands of ISOs opens them all). What is known about them stays for a day: it
 * is small, and spares reading them all again for the layout of their folder. Lock held. */
static void _disc_cleanup(sacd_overlay_ctx_t *ctx)
{
    time_t now = _mono();
    ctx->last_cleanup = now;
    for (int b = 0; b < BUCKETS; b++)
        for (disc_t *d = ctx->discs[b], *next; d; d = next) {
            next = d->next;
            if (d->refs > 0) continue;
            time_t idle = now - d->last_use;
            if (d->vfs && ctx->cache_timeout > 0 && idle >= ctx->cache_timeout) {
                _disc_close(d);
                ctx->nidle--;
            }
            if (!d->vfs && idle >= 24 * 3600) _disc_detach(ctx, d);
        }
    while (ctx->nidle > MAX_IDLE) {
        disc_t *oldest = NULL;
        for (int b = 0; b < BUCKETS; b++)
            for (disc_t *d = ctx->discs[b]; d; d = d->next)
                if (d->refs == 0 && d->vfs && (!oldest || d->last_use < oldest->last_use)) oldest = d;
        if (!oldest) break;
        _disc_close(oldest);
        ctx->nidle--;
    }
}

static void _disc_put(sacd_overlay_ctx_t *ctx, disc_t *d, bool drop)
{
    if (!d) return;
    mtx_lock(&ctx->lock);
    d->last_use = _mono();
    d->refs--;
    if (d->detached) {
        if (d->refs == 0) _disc_free(d);
    } else {
        if (d->refs == 0 && d->vfs) ctx->nidle++;
        if (drop) _disc_detach(ctx, d);
        else if (ctx->nidle > MAX_IDLE + 16) _disc_cleanup(ctx);
    }
    mtx_unlock(&ctx->lock);
}

typedef enum {
    DISC_OK,                            /* a reference is held, and it is open */
    DISC_NOT,                           /* read, and it is no SACD image */
    DISC_NOT_YET,                       /* likewise, but the file is still being written */
    DISC_GONE,                          /* no such file, or none of the source */
    DISC_ERROR,                         /* can't be read, though the source is there */
    DISC_BUSY,                          /* can't be told: the source is away, we ran out of something, or
                                         * another request is still busy with it */
    DISC_CHANGED                        /* changed while it was read (internal) */
} disc_result_t;

/* Opening it failed (its lock held). On a failing disk every attempt takes seconds, and holds up whoever
 * asks: for a while the answer is known. Not so when the whole source is away: once it is back,
 * everything must be right at once. */
static disc_result_t _disc_failed(sacd_overlay_ctx_t *ctx, disc_t *d, int fd)
{
    if (d->failures++ == 0) sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: can't be read right now: %s\n", d->path);
    if (src_there(&ctx->src)) {
        char c;
        if (fd >= 0) posix_fadvise(fd, 0, 4096, POSIX_FADV_DONTNEED);
        bool spot = fd >= 0 && pread(fd, &c, 1, 0) == 1;
        d->retry = _mono() + (spot && d->failures > 1 ? RETRY : RETRY_SOON);
        return DISC_ERROR;
    }
    return DISC_BUSY;
}

/* Opens the image of d (its lock held) and judges it. */
static disc_result_t _disc_open(sacd_overlay_ctx_t *ctx, disc_t *d)
{
    struct stat st, now;
    int fd = src_open_file(&ctx->src, d->path, &st);
    if (fd < 0) return fd == -ENOENT ? DISC_GONE : errno ? DISC_BUSY : _disc_failed(ctx, d, -1);
    if (!src_same(&st, &d->st)) {
        close(fd);
        return DISC_CHANGED;
    }
    sacd_vfs_ctx_t *vfs = NULL;
    int r = sacd_vfs_open(fd, &vfs);
    if (r == SACD_VFS_OK || r == SACD_VFS_ERROR_FORMAT) {
        /* is that verdict about this file? */
        if (fstat(fd, &now)) r = SACD_VFS_ERROR_IO;
        else if (!src_same(&now, &d->st)) r = SACD_VFS_OK + 1;
    }
    if (r == SACD_VFS_OK) {
        about_t a = { 0 };
        for (int i = 0; i < 2; i++) {
            bool unreadable = sacd_vfs_area_unreadable(vfs, i);
            if (unreadable || sacd_vfs_track_count(vfs, i) > 0) a.areas |= AREA_BIT(i);
            a.unsure |= unreadable;
        }
        if (d->verdict == SACD && (a.areas != d->about.areas || a.unsure != d->about.unsure)) r = SACD_VFS_OK + 1;
        else {
            if (d->verdict != SACD) {
                sacd_vfs_get_album(vfs, a.title, NAME_SIZE, a.artist, NAME_SIZE, &a.seq, &a.size);
                d->about = a;
                d->verdict = SACD;
            }
            d->fd = fd;
            d->vfs = vfs;
            d->failures = 0;
            d->retry = a.unsure ? _mono() + RETRY : 0;
            return DISC_OK;
        }
    }
    sacd_vfs_close(vfs);
    disc_result_t v = r > SACD_VFS_OK ? DISC_CHANGED : r == SACD_VFS_ERROR_IO ? _disc_failed(ctx, d, fd)
                      : r != SACD_VFS_ERROR_FORMAT ? DISC_BUSY : src_settled(&st) ? DISC_NOT : DISC_NOT_YET;
    if (v == DISC_NOT) {
        d->verdict = NOT_SACD;
        d->retry = 0;
        sa_log(NULL, SA_LOG_INFO, "sacd-iso-vfs: not a (readable) SACD image, ignored: %s\n", d->path);
    }
    close(fd);
    return v;
}

static void _disc_ref(sacd_overlay_ctx_t *ctx, disc_t *d)       /* lock held */
{
    if (d->refs++ == 0 && d->vfs) ctx->nidle--;
}

static disc_t *_disc_find(sacd_overlay_ctx_t *ctx, const char *path)    /* lock held */
{
    disc_t *d = ctx->discs[_bucket(path)];
    while (d && strcmp(d->path, path)) d = d->next;
    return d;
}

/* A new entry in the table; nothing is known about it yet. NULL: no memory. Lock held. */
static disc_t *_disc_new(sacd_overlay_ctx_t *ctx, const char *path, const struct stat *st)
{
    disc_t *d = calloc(1, sizeof(*d));
    if (d) d->path = strdup(path);
    if (!d || !d->path || pthread_mutex_init(&d->lock, NULL)) {
        if (d) free(d->path);
        free(d);
        return NULL;
    }
    unsigned b = _bucket(path);
    d->st = *st;
    d->fd = -1;
    d->last_use = _mono();
    d->next = ctx->discs[b];
    ctx->discs[b] = d;
    return d;
}

/* The open image of d (a reference is held) is of no use any more, say because its share was mounted anew.
 * An entry that isn't open takes its place, with all that is known: the layout must not change. */
static void _disc_renew(sacd_overlay_ctx_t *ctx, disc_t *d)
{
    mtx_lock(&ctx->lock);
    if (!d->detached) {
        _disc_detach(ctx, d);
        disc_t *n = _disc_new(ctx, d->path, &d->st);
        if (n && d->verdict == SACD) {
            n->about = d->about;
            n->verdict = SACD;
        }
    }
    mtx_unlock(&ctx->lock);
}

/* The disc in the ISO file at path. With out, it is open and a reference is held; with about, only
 * what it says is asked. *st gets the file's state unless that failed. */
static disc_result_t _disc_get(sacd_overlay_ctx_t *ctx, const char *path, struct stat *st, disc_t **out, about_t *about)
{
    if (out) *out = NULL;
    for (int attempt = 0; attempt < 4; attempt++) {
        int e = src_stat(&ctx->src, path, st, NULL);
        if (e == -ENOENT) return DISC_GONE;
        if (e) {
            disc_result_t known = errno ? DISC_BUSY : DISC_ERROR;
            mtx_lock(&ctx->lock);
            disc_t *d = out ? NULL : _disc_find(ctx, path);
            if (d && d->verdict != UNJUDGED) {          /* what it says is known all the same */
                known = d->verdict == SACD ? DISC_OK : DISC_NOT;
                if (about) *about = d->about;
                *st = d->st;
            }
            mtx_unlock(&ctx->lock);
            return known;
        }
        if (!S_ISREG(st->st_mode)) return DISC_GONE;

        mtx_lock(&ctx->lock);
        disc_t *d = _disc_find(ctx, path);
        if (d && !src_same(&d->st, st)) {
            _disc_detach(ctx, d);
            d = NULL;
        }
        if (!d && !(d = _disc_new(ctx, path, st))) {
            mtx_unlock(&ctx->lock);
            return DISC_BUSY;
        }
        _disc_ref(ctx, d);
        mtx_unlock(&ctx->lock);

        disc_result_t r;
        bool dead = false;              /* its share was mounted anew meanwhile */
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += OPEN_WAIT;
        if (d->verdict == NOT_SACD) r = DISC_NOT;
        else if (!out && d->verdict == SACD) r = DISC_OK;
        else if (d->retry && !(d->verdict == SACD && d->about.unsure)) r = DISC_ERROR;          /* known to fail */
        else if (pthread_mutex_timedlock(&d->lock, &until)) r = DISC_BUSY;
        else {
            struct stat now;
            dead = d->vfs && fstat(d->fd, &now);
            r = dead ? DISC_CHANGED : d->verdict == NOT_SACD ? DISC_NOT : d->vfs || (!out && d->verdict == SACD) ? DISC_OK
                : d->retry && !(d->verdict == SACD && d->about.unsure) ? DISC_ERROR : _disc_open(ctx, d);
            pthread_mutex_unlock(&d->lock);
        }
        if (r == DISC_OK && about) *about = d->about;
        if (r == DISC_OK && out) {
            *out = d;
            return r;
        }
        if (dead) _disc_renew(ctx, d);
        _disc_put(ctx, d, r == DISC_CHANGED || r == DISC_NOT_YET || r == DISC_GONE);
        if (r != DISC_CHANGED) return r;
    }
    return DISC_BUSY;                   /* it keeps changing */
}

/* Tries an ISO again that could not be read, or one of whose areas could not. (Has a reference.) */
static void _disc_retry(sacd_overlay_ctx_t *ctx, disc_t *d)
{
    disc_result_t r = DISC_OK;
    if (!src_there(&ctx->src)) {
        d->retry = 0;                   /* all is unreadable now: ask again when it is back */
    } else if (d->verdict == SACD && d->about.unsure) {
        /* its good area may be in use: look with another image, and leave this one to its users if there
         * is something new */
        struct stat st;
        sacd_vfs_ctx_t *vfs = NULL;
        int fd = src_open_file(&ctx->src, d->path, &st);
        if (fd >= 0 && sacd_vfs_open(fd, &vfs) == SACD_VFS_OK && !sacd_vfs_area_unreadable(vfs, 0) && !sacd_vfs_area_unreadable(vfs, 1))
            r = DISC_CHANGED;
        sacd_vfs_close(vfs);
        if (fd >= 0) close(fd);
        d->retry = _mono() + RETRY;
    } else {
        pthread_mutex_lock(&d->lock);
        if (d->vfs || (r = _disc_open(ctx, d)) == DISC_BUSY) d->retry = 0;
        pthread_mutex_unlock(&d->lock);
    }
    mtx_lock(&ctx->lock);
    d->tried = _mono() + 1;             /* giving it back counts as a use, too */
    mtx_unlock(&ctx->lock);
    _disc_put(ctx, d, r != DISC_OK && r != DISC_ERROR && r != DISC_BUSY && r != DISC_NOT);
}

/* =============================================================================
 * tags.txt
 * ===========================================================================*/

static void _tagfile_free(tagfile_t *t)
{
    sacd_tags_free(t->tags);
    free(t->path);
    free(t);
}

static void _tagfile_detach(sacd_overlay_ctx_t *ctx, tagfile_t *t)      /* lock held */
{
    if (t->detached) return;
    for (tagfile_t **p = &ctx->tags[_bucket(t->path)]; *p; p = &(*p)->next)
        if (*p == t) { *p = t->next; break; }
    t->detached = true;
    ctx->ntags--;
    if (t->refs == 0) _tagfile_free(t);
}

static void _tagfile_put(sacd_overlay_ctx_t *ctx, tagfile_t *t)
{
    if (!t) return;
    mtx_lock(&ctx->lock);
    if (--t->refs == 0 && t->detached) _tagfile_free(t);
    mtx_unlock(&ctx->lock);
}

static char *_read_all(int fd, off_t size, const char *path, size_t *len)
{
    if (size > TAGS_FILE_MAX) {
        sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: too large, only the first %d MB are read\n", path, TAGS_FILE_MAX >> 20);
        size = TAGS_FILE_MAX;
    }
    char *buf = malloc((size_t)size + 1);
    *len = 0;
    while (buf && *len < (size_t)size) {
        ssize_t n = pread(fd, buf + *len, (size_t)size - *len, (off_t)*len);
        if (n < 0) { free(buf); return NULL; }
        if (n == 0) break;
        *len += (size_t)n;
    }
    return buf;
}

/* tags.txt of the folder dir: 0 with *out NULL when it has none, -EIO when it can't be read (the disc's
 * own tags would look like a change). */
static int _tagfile_get(sacd_overlay_ctx_t *ctx, const char *dir, tagfile_t **out)
{
    char path[PATH_MAX];
    struct stat st;
    *out = NULL;
    if (_join(path, dir, "tags.txt")) return 0;
    int r = src_stat(&ctx->src, path, &st, NULL);
    if (r) return r == -ENOENT ? 0 : r;
    if (!S_ISREG(st.st_mode)) return 0;

    mtx_lock(&ctx->lock);
    unsigned b = _bucket(path);
    tagfile_t *t = ctx->tags[b];
    while (t && strcmp(t->path, path)) t = t->next;
    if (t && src_same(&t->st, &st)) {
        t->refs++;
        t->last_use = _mono();
        mtx_unlock(&ctx->lock);
        *out = t;
        return 0;
    }
    mtx_unlock(&ctx->lock);

    int fd = src_open_file(&ctx->src, path, &st);
    if (fd < 0) return fd == -ENOENT ? 0 : fd;
    size_t len;
    char *text = _read_all(fd, st.st_size, path, &len);
    close(fd);
    t = text ? calloc(1, sizeof(*t)) : NULL;
    if (t) {
        t->path = strdup(path);
        t->tags = t->path ? sacd_tags_parse(text, len, path) : NULL;
        t->st = st;
        t->refs = 1;
        t->last_use = _mono();
    }
    free(text);
    if (!t || !t->tags) {
        if (t) _tagfile_free(t);
        return -EIO;
    }
    mtx_lock(&ctx->lock);
    for (tagfile_t *o = ctx->tags[b]; o; o = o->next)
        if (!strcmp(o->path, path)) { _tagfile_detach(ctx, o); break; }
    while (ctx->ntags >= MAX_TAGS) {
        tagfile_t *oldest = NULL;
        for (int i = 0; i < BUCKETS; i++)
            for (tagfile_t *o = ctx->tags[i]; o; o = o->next)
                if (!oldest || o->last_use < oldest->last_use) oldest = o;
        if (!oldest) break;
        _tagfile_detach(ctx, oldest);
    }
    t->next = ctx->tags[b];
    ctx->tags[b] = t;
    ctx->ntags++;
    mtx_unlock(&ctx->lock);
    *out = t;
    return 0;
}

/* Time of a virtual entry: the newer of the ISO's and tags.txt's, so that an edit shows as a change. */
static struct timespec _newest(const struct stat *iso, const struct stat *tags)
{
    struct timespec a = iso->st_mtim;
    if (tags && (tags->st_mtim.tv_sec > a.tv_sec ||
                 (tags->st_mtim.tv_sec == a.tv_sec && tags->st_mtim.tv_nsec > a.tv_nsec))) a = tags->st_mtim;
    return a;
}

/* =============================================================================
 * Album layout
 * ===========================================================================*/

static void _plan_free(plan_t *p)
{
    if (!p) return;
    for (int i = 0; i < p->n; i++) free(p->iso[i].path);
    free(p->iso);
    free(p->group);
    free(p->dir);
    free(p);
}

static void _plan_put(sacd_overlay_ctx_t *ctx, plan_t *p)
{
    if (!p) return;
    mtx_lock(&ctx->lock);
    bool last = --p->refs == 0;         /* the table holds one, too */
    mtx_unlock(&ctx->lock);
    if (last) _plan_free(p);
}

/* "Disc N" (case-insensitive, optionally followed by " (k)" from a name collision) -> N, else 0 */
static int _disc_n(const char *s)
{
    int n = 0, used = 0;
    if (strncasecmp(s, "Disc ", 5) != 0) return 0;
    if (sscanf(s + 5, "%9d%n", &n, &used) != 1 || n <= 0) return 0;
    const char *r = s + 5 + used;
    if (*r == '\0') return n;
    int k = 0;
    char close_paren = 0;
    return (sscanf(r, " (%9d%c", &k, &close_paren) == 2 && close_paren == ')') ? n : 0;
}

/* cut s to at most max bytes without splitting a UTF-8 sequence */
static void _utf8_cut(char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) return;
    while (max > 0 && ((unsigned char)s[max] & 0xC0) == 0x80) max--;
    s[max] = '\0';
}

static void _lower(char *s) { for (; *s; s++) if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32); }

/* album title without a trailing disc marker ("... - Disc 1", "(CD 2)", "SACD3", "Disc 1 of 2");
 * returns the length to keep; *key gets a lower-case copy of that part */
static size_t _title_stem(const char *t, char *key, size_t keysz)
{
    size_t n = strlen(t);
    for (;;) {
        size_t e = n;
        while (e > 0 && (t[e - 1] == ' ' || t[e - 1] == ')' || t[e - 1] == ']')) e--;
        size_t d = e;
        while (d > 0 && t[d - 1] >= '0' && t[d - 1] <= '9') d--;
        if (d == e) break;                              /* no trailing number */
        size_t w = d;
        while (w > 0 && (t[w - 1] == ' ' || t[w - 1] == '.' || t[w - 1] == '_')) w--;
        if (w > 3 && t[w - 3] == ' ' && strncasecmp(t + w - 2, "of", 2) == 0) {     /* "1 of 2": to the 1 */
            size_t m = w - 3;
            while (m > 0 && t[m - 1] == ' ') m--;
            for (w = m; w > 0 && t[w - 1] >= '0' && t[w - 1] <= '9'; ) w--;
            if (w == m) break;                          /* "The Best of 2" */
            while (w > 0 && (t[w - 1] == ' ' || t[w - 1] == '.' || t[w - 1] == '_')) w--;
        }
        size_t k = w;
        while (k > 0 && ((t[k - 1] | 32) >= 'a' && (t[k - 1] | 32) <= 'z')) k--;
        size_t len = w - k;
        if (!((len == 4 && strncasecmp(t + k, "disc", 4) == 0) || (len == 4 && strncasecmp(t + k, "disk", 4) == 0) ||
              (len == 2 && strncasecmp(t + k, "cd", 2) == 0) || (len == 4 && strncasecmp(t + k, "sacd", 4) == 0)))
            break;
        n = k;
        while (n > 0 && strchr(" -:,([_", t[n - 1])) n--;
    }
    size_t i;
    for (i = 0; i < n && i + 1 < keysz; i++) key[i] = t[i];
    key[i] = '\0';
    _lower(key);
    return n;
}

/* By name, with numbers as numbers: "ring-2" before "ring-10" */
static int _by_name(const void *pa, const void *pb)
{
    const char *a = *(char *const *)pa, *b = *(char *const *)pb, *x = a, *y = b;
    while (*x && *y) {
        size_t n = strspn(x, "0123456789"), m = strspn(y, "0123456789");
        if (n && m) {
            size_t zx = strspn(x, "0"), zy = strspn(y, "0");
            if (n - zx != m - zy) return n - zx < m - zy ? -1 : 1;
            int c = strncmp(x + zx, y + zy, n - zx);
            if (c) return c;
            x += n;
            y += m;
        } else {
            if (*x != *y) return (unsigned char)*x < (unsigned char)*y ? -1 : 1;
            x++;
            y++;
        }
    }
    return *x ? 1 : *y ? -1 : strcmp(a, b);
}

/* The .iso names in a folder, sorted. 0, -ENOENT, -EIO. */
static int _iso_names(sacd_overlay_ctx_t *ctx, const char *dir, char ***names, int *count)
{
    int r, cap = 0;
    *names = NULL;
    *count = 0;
    DIR *d = src_open_folder(&ctx->src, dir, &r);
    if (!d) return r;
    struct dirent *e;
    while (errno = 0, (e = readdir(d))) {
        if (e->d_type == DT_DIR || !_is_iso(e->d_name)) continue;
        if (*count == cap) {
            char **bigger = realloc(*names, sizeof(char *) * (size_t)(cap = cap ? cap * 2 : 16));
            if (!bigger) { r = -EIO; break; }
            *names = bigger;
        }
        if (!((*names)[*count] = strdup(e->d_name))) { r = -EIO; break; }
        (*count)++;
    }
    if (!r && errno) r = -EIO;          /* incomplete: useless */
    closedir(d);
    if (*count) qsort(*names, (size_t)*count, sizeof(char *), _by_name);
    if (!r) return 0;
    for (int i = 0; i < *count; i++) free((*names)[i]);
    free(*names);
    *names = NULL;
    *count = 0;
    return r;
}

/* A file name without its numbers, to see which files belong together; "" when that leaves no word */
static void _name_pattern(const char *name, char *out)           /* out: NAME_SIZE */
{
    size_t n = 0;
    bool word = false;
    for (; *name && n + 1 < NAME_SIZE; name++) {
        bool digit = *name >= '0' && *name <= '9';
        if (digit && n > 0 && out[n - 1] == '#') continue;
        out[n++] = digit ? '#' : *name;
        word |= !digit && ((*name | 32) >= 'a' && (*name | 32) <= 'z' ? true : (unsigned char)*name >= 0x80);
    }
    out[word ? n : 0] = '\0';
    _lower(out);
}

/* The groups of ISOs that can't be read, so don't say what they are. One belongs to the album
 *  - whose files have the same name but for the numbers ("walkure-1", "walkure-2"),
 *  - else to the only set that has as many discs missing.
 * Else it is an album of its own, named after its file. */
static void _place_broken(plan_t *p, plan_iso_t **s, char (*base)[NAME_SIZE], const about_t *about, int k)
{
    char mine[NAME_SIZE], other[NAME_SIZE];
    int left = 0, sets = 0, set = -1, missing = 0;
    for (int i = 0; i < k; i++) {
        if (!s[i]->broken) continue;
        s[i]->group = -1;
        _name_pattern(base[i], mine);
        for (int j = 0; mine[0] && j < k; j++) {
            if (s[j]->broken) continue;
            _name_pattern(base[j], other);
            if (strcmp(mine, other) || s[j]->group == s[i]->group) continue;
            if (s[i]->group >= 0) { s[i]->group = -1; break; }          /* several fit */
            s[i]->group = s[j]->group;
        }
        if (s[i]->group >= 0) p->group[s[i]->group].count++;
        else left++;
    }
    for (int g = 0; g < p->ngroups; g++) {
        int size = 0;
        for (int i = 0; i < k; i++) if (!s[i]->broken && s[i]->group == g && about[i].size > size) size = about[i].size;
        if (size < 2 || size > 99 || size <= p->group[g].count) continue;
        sets++;
        set = g;
        missing = size - p->group[g].count;
    }
    for (int i = 0; i < k; i++) {
        if (s[i]->group >= 0) continue;
        s[i]->group = sets == 1 && left <= missing ? set : p->ngroups++;
        plan_group_t *g = &p->group[s[i]->group];
        if (!g->name[0]) snprintf(g->name, NAME_SIZE, "%s", base[i]);
        g->count++;
    }
}

/* Unknown areas of an ISO that can't be read: those of the others in its album, else both */
static void _areas_of_broken(plan_t *p, int visible)
{
    for (int i = 0; i < p->n; i++) {
        if (!p->iso[i].broken) continue;
        p->iso[i].areas = 0;
        for (int j = 0; j < p->n; j++)
            if (p->iso[j].sacd && !p->iso[j].broken && p->iso[j].group == p->iso[i].group) p->iso[i].areas |= p->iso[j].areas;
        if (!p->iso[i].areas) p->iso[i].areas = visible;
    }
}

/* A text with characters that this system couldn't convert may look like another one: it can't tell what
 * belongs together. */
static bool _lost(const char *text)
{
    return strstr(text, SACD_TEXT_LOST) != NULL;
}

/* Two sets of the same title and size have the same discs twice. If different artists made them ("Symphony
 * No. 2"), they are separated by artist; else they stay one. (A set may name another artist on every disc,
 * so the artist alone says nothing.) */
static void _split_by_artist(plan_t *p, plan_iso_t **s, const about_t *about, int k)
{
    for (int g = 0, groups = p->ngroups; g < groups; g++) {
        int own = p->ngroups, first = -1;               /* the groups made of this one start here */
        bool split = false;
        for (int i = 0; i < k; i++)
            for (int j = 0; j < i; j++)
                if (!s[i]->broken && !s[j]->broken && s[i]->group == g && s[j]->group == g && about[i].seq > 0 &&
                    about[i].seq == about[j].seq && strcmp(about[i].artist, about[j].artist)) split = true;
        for (int i = 0; split && i < k; i++) {
            int to = -1;
            if (s[i]->broken || s[i]->group != g) continue;
            if (first < 0) first = i;                   /* its artist keeps the group */
            for (int j = first; j < i && to < 0; j++)
                if (!s[j]->broken && (s[j]->group == g || s[j]->group >= own) && !strcmp(about[j].artist, about[i].artist))
                    to = s[j]->group;
            if (i == first || to == g) continue;
            if (to < 0) {
                to = p->ngroups++;
                p->group[to] = p->group[g];
                p->group[to].count = 0;
            }
            p->group[g].count--;
            p->group[to].count++;
            s[i]->group = to;
        }
    }
}

/* Case 1, several discs: titles that only differ in the disc ("..., CD 1", "..., CD 2") are one title. If
 * they differ otherwise, every disc keeps its own. */
static void _shared_title(plan_group_t *g, plan_iso_t **s, const about_t *about, int k)
{
    char stem[NAME_SIZE], first[NAME_SIZE];
    const char *title = NULL;
    size_t keep = 0;
    bool differ = false;
    for (int i = 0; i < k; i++) {
        if (s[i]->broken) continue;
        const char *t = about[i].title;
        size_t n = _title_stem(t, stem, sizeof(stem));
        if (n == 0 || _lost(t)) return;
        if (!title) {
            title = t;
            keep = n;
            memcpy(first, stem, sizeof(first));
        } else {
            if (strcmp(stem, first)) return;
            differ |= strcmp(t, title) != 0;
        }
    }
    if (differ) snprintf(g->album, NAME_SIZE, "%.*s", (int)keep, title);
}

/* The folder names of the albums, case 3: none may clash with another one, with a real entry or an area
 * folder. All albums of a clash get their (first) file name added, not only the later ones: if a name went
 * from one album to another when a third one comes, a player would take one for the other. */
static int _album_names(sacd_overlay_ctx_t *ctx, plan_t *p, plan_iso_t **s, char (*base)[NAME_SIZE], int k)
{
    bool *clash = calloc((size_t)p->ngroups, sizeof(*clash)), any = true;
    int r = clash ? 0 : -EIO;
    for (int g = 0; g < p->ngroups; g++) {
        if (!p->group[g].name[0]) snprintf(p->group[g].name, NAME_SIZE, "Unknown Album");
        _utf8_cut(p->group[g].name, NAME_SIZE - 16);
    }
    /* once is enough, unless a title looks like another one with a file name added */
    for (int round = 0; any && !r && round < 8; round++) {
        any = false;
        for (int g = 0; g < p->ngroups && !r; g++) {
            char *name = p->group[g].name, full[PATH_MAX];
            clash[g] = _area_of(name) >= 0;
            for (int h = 0; h < p->ngroups; h++) if (h != g && !strcmp(p->group[h].name, name)) clash[g] = true;
            if (!clash[g] && !_join(full, p->dir, name)) {
                r = src_exists(&ctx->src, full);
                clash[g] = !r;
                if (r == -ENOENT) r = 0;
            }
            any |= clash[g];
        }
        for (int g = 0; g < p->ngroups && !r; g++) {
            char *name = p->group[g].name, file[NAME_SIZE], add[NAME_SIZE];
            int i = 0;
            if (!clash[g]) continue;
            while (i < k - 1 && s[i]->group != g) i++;
            snprintf(file, sizeof(file), "%s", base[i]);
            _utf8_cut(file, 80);
            if (!strcmp(file, base[i])) snprintf(add, sizeof(add), " (%s)", file);
            else snprintf(add, sizeof(add), " (%s~%08x)", file, _hash(base[i]));
            _utf8_cut(name, NAME_SIZE - 1 - strlen(add));
            memcpy(name + strlen(name), add, strlen(add) + 1);
        }
    }
    free(clash);
    return r;
}

/* Layout for the SACD ISOs s[0..k-1], cases 2 and 3. */
static int _plan_albums(sacd_overlay_ctx_t *ctx, plan_t *p, plan_iso_t **s, char (*base)[NAME_SIZE], about_t *about, int k)
{
    /* group by album title stem + album artist + set size; a disc without text is its own album
     * (named after its file) */
    char (*key)[NAME_SIZE * 2 + 16] = calloc((size_t)k, sizeof(*key));
    if (!key) return -EIO;
    int r = 0;
    for (int i = 0; i < k; i++) {
        about_t *a = &about[i];
        if (s[i]->broken) continue;
        char fold[NAME_SIZE], stem[NAME_SIZE];                      /* folder-safe title */
        if (!a->title[0] || _lost(a->title)) {
            snprintf(a->title, sizeof(a->title), "%s", base[i]);
            snprintf(fold, sizeof(fold), "%s", base[i]);
            snprintf(key[i], sizeof(key[i]), "\x01%s", base[i]);
        } else {
            snprintf(fold, sizeof(fold), "%s", a->title);
            sa_sanitize_filename(fold, sizeof(fold));
            size_t keep = _title_stem(a->title, stem, sizeof(stem));
            if (keep == 0) { snprintf(stem, sizeof(stem), "%s", a->title); _lower(stem); keep = strlen(a->title); }
            a->title[keep] = '\0';
            char unused[NAME_SIZE];
            size_t fkeep = _title_stem(fold, unused, sizeof(unused));
            if (fkeep) fold[fkeep] = '\0';
            /* the artist only separates single discs (set size 1) of the same title
             * ("Greatest Hits"); within real sets it often differs per disc (see _split_by_artist()) */
            _lower(a->artist);
            if (a->size > 1) snprintf(key[i], sizeof(key[i]), "%s||%d", stem, a->size);
            else if (_lost(a->artist)) snprintf(key[i], sizeof(key[i]), "\x01%s", base[i]);
            else snprintf(key[i], sizeof(key[i]), "%s|%s|%d", stem, a->artist, a->size);
        }
        int g = -1;
        for (int j = 0; j < i && g < 0; j++) if (!s[j]->broken && !strcmp(key[j], key[i])) g = s[j]->group;
        if (g < 0) {
            g = p->ngroups++;
            p->group[g].count = 0;
            snprintf(p->group[g].name, NAME_SIZE, "%s", fold[0] ? fold : base[i]);
            snprintf(p->group[g].album, NAME_SIZE, "%s", a->title);
        }
        s[i]->group = g;
        p->group[g].count++;
    }
    free(key);
    _split_by_artist(p, s, about, k);
    _place_broken(p, s, base, about, k);
    p->mode = p->ngroups == 1 ? 2 : 3;
    if (p->mode == 2) p->group[0].name[0] = '\0';
    else {
        r = _album_names(ctx, p, s, base, k);
    }
    /* disc order within each group: set sequence numbers when they are distinct (only their order, if one
     * is beyond the count: then some discs are missing), else the (sorted) names. An ISO that can't be
     * read takes the first number that is free. */
    for (int g = 0; g < p->ngroups; g++) {
        int cnt = p->group[g].count, by_name = 0, last = 0;
        bool use_seq = true;
        for (int i = 0; i < k; i++) if (s[i]->group == g && !s[i]->broken) {
            int rank = 1;
            if (about[i].seq < 1) use_seq = false;
            if (about[i].seq > last) last = about[i].seq;
            for (int j = 0; j < k; j++) if (j != i && s[j]->group == g && !s[j]->broken) {
                if (about[j].seq == about[i].seq) use_seq = false;
                if (about[j].seq < about[i].seq) rank++;
            }
            s[i]->number = rank;
        }
        for (int i = 0; i < k; i++) if (last > cnt && s[i]->group == g && !s[i]->broken) about[i].seq = s[i]->number;
        if (cnt == 1) p->group[g].album[0] = '\0';
        for (int i = 0; i < k; i++) if (s[i]->group == g && cnt > 1) {
            int number = ++by_name;
            if (use_seq && !s[i]->broken) number = about[i].seq;
            else if (use_seq) {
                bool taken = true;
                for (number = 0; taken; ) {
                    number++;
                    taken = false;
                    for (int j = 0; j < k; j++)
                        if (s[j]->group == g && (s[j]->broken ? j < i && s[j]->number == number : about[j].seq == number)) taken = true;
                }
            }
            s[i]->number = number;
            s[i]->count = cnt;
            snprintf(s[i]->label, NAME_SIZE, "Disc %d", s[i]->number);
        }
    }
    return r;
}

/* Is it these ISOs that can't be read, or everything? (A server may be gone while what is known about
 * its files still comes from memory.) Asks up to three of the others: one may have gone bad itself. */
static bool _others_readable(sacd_overlay_ctx_t *ctx, const plan_t *p)
{
    for (int i = 0, asked = 0; i < p->n && asked < 3; i++) {
        struct stat st;
        disc_t *d;
        if (!p->iso[i].sacd || p->iso[i].broken) continue;
        asked++;
        if (_disc_get(ctx, p->iso[i].path, &st, &d, NULL) != DISC_OK) continue;
        bool ok = sacd_vfs_readable(d->vfs);
        _disc_put(ctx, d, false);
        if (ok) return true;
    }
    return false;
}

/* Builds the plan of dir. */
static int _plan_build(sacd_overlay_ctx_t *ctx, const char *dir, const struct stat *dst, plan_t **out)
{
    char **names;
    int n, k = 0, broken = 0, busy = 0;
    *out = NULL;
    int r = _iso_names(ctx, dir, &names, &n);
    if (r) return r;
    plan_t *p = calloc(1, sizeof(*p));
    plan_iso_t **s = calloc((size_t)n + 1, sizeof(*s));
    char (*base)[NAME_SIZE] = calloc((size_t)n + 1, sizeof(*base));
    about_t *about = calloc((size_t)n + 1, sizeof(*about));
    if (p) {
        p->dir = strdup(dir);
        p->mtime = dst->st_mtim;
        /* a folder changed just now may change again within the same tick of its clock */
        p->preliminary = !src_settled(dst);
        p->iso = calloc((size_t)n + 1, sizeof(*p->iso));
        p->group = calloc((size_t)n + 1, sizeof(*p->group));
        p->refs = 1;
    }
    if (!p || !p->dir || !p->iso || !p->group || !s || !base || !about) r = -EIO;
    for (int i = 0; i < n && !r; i++) {
        plan_iso_t *iso = &p->iso[p->n];
        char full[PATH_MAX];
        if (_join(full, dir, names[i])) continue;
        if (!(iso->path = strdup(full))) { r = -EIO; break; }
        p->n++;
        disc_result_t v = _disc_get(ctx, full, &iso->st, NULL, &about[k]);
        if (v == DISC_NOT) continue;
        if (v == DISC_NOT_YET) { p->preliminary = true; continue; }
        if (v == DISC_GONE) { iso->gone = true; continue; }
        if (v == DISC_ERROR || v == DISC_BUSY) {
            broken++;
            iso->broken = iso->unsure = true;           /* its folder gives the error */
            if (v == DISC_BUSY) busy++;
        } else {
            iso->has = iso->areas = about[k].areas;
            iso->unsure = about[k].unsure;
            if (iso->areas & ctx->visible) iso->areas &= ctx->visible;      /* else it has only the other one */
        }
        iso->sacd = true;
        s[k] = iso;
        snprintf(base[k], NAME_SIZE, "%s", names[i]);
        *strrchr(base[k], '.') = '\0';
        size_t len = strlen(base[k]);
        for (int j = 0, c = 0; j < k; j++)              /* "x.iso" and "x.ISO" */
            if (!strcmp(base[j], base[k])) {
                if (len > NAME_SIZE - 16) { _utf8_cut(base[k], NAME_SIZE - 16); len = strlen(base[k]); }
                snprintf(base[k] + len, NAME_SIZE - len, " (%d)", ++c);
                j = -1;
            }
        k++;
    }
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);

    if (!r && k > 0) {
        /* case 1: one ISO, or every ISO named "Disc N" -- the folder is the album */
        bool all_disc = true;
        int maxn = 0;
        for (int i = 0; i < k; i++) {
            int dn = _disc_n(base[i]);
            if (!dn) all_disc = false;
            if (dn > maxn) maxn = dn;
        }
        if (k == 1 || all_disc) {
            p->mode = 1;
            p->ngroups = 1;
            p->group[0].count = k;
            for (int i = 0; i < k; i++) {
                if (k > 1) snprintf(s[i]->label, NAME_SIZE, "%s", base[i]);
                s[i]->number = _disc_n(base[i]);
                if (s[i]->number) s[i]->count = maxn > k ? maxn : k;
            }
            if (k > 1) _shared_title(&p->group[0], s, about, k);
        } else if (busy || (broken && !_others_readable(ctx, p))) {
            r = -EIO;                   /* the layout depends on what the discs say */
        } else {
            r = _plan_albums(ctx, p, s, base, about, k);
        }
        _areas_of_broken(p, ctx->visible);
    }
    /* a source that went away meanwhile makes files look gone */
    if (!r && !src_there(&ctx->src)) r = -EIO;
    free(s);
    free(base);
    free(about);
    if (r) {
        _plan_free(p);
        return r;
    }
    *out = p;
    return 0;
}

/* Do the ISOs still look as they did when the plan was made? One that can't be looked at right now is
 * no reason to change the layout: its own folders give the error. */
static bool _plan_current(sacd_overlay_ctx_t *ctx, const plan_t *p)
{
    for (int i = 0; i < p->n; i++) {
        const plan_iso_t *iso = &p->iso[i];
        struct stat st;
        about_t about;
        int r = src_stat(&ctx->src, iso->path, &st, NULL);
        if (r == -EIO) continue;
        bool gone = r == -ENOENT || !S_ISREG(st.st_mode);
        if (gone != iso->gone || (!gone && !src_same(&st, &iso->st))) return false;
        if (!iso->unsure) continue;
        disc_result_t v = _disc_get(ctx, iso->path, &st, NULL, &about);
        if (iso->broken ? v != DISC_ERROR && v != DISC_BUSY : v == DISC_OK && (about.areas != iso->has || !about.unsure)) return false;
    }
    return true;
}

/* The layout of the source folder dir (a reference). 0, -ENOENT, -EIO. */
static int _plan_get(sacd_overlay_ctx_t *ctx, const char *dir, plan_t **out)
{
    struct stat st;
    *out = NULL;
    int r = src_stat(&ctx->src, dir, &st, NULL);
    if (r) return _missing(ctx, r);
    if (!S_ISDIR(st.st_mode)) return -ENOTDIR;

    unsigned b = _bucket(dir);
    mtx_lock(&ctx->lock);
    plan_t *p = ctx->plans[b];
    while (p && strcmp(p->dir, dir)) p = p->next;
    if (p && (p->mtime.tv_sec != st.st_mtim.tv_sec || p->mtime.tv_nsec != st.st_mtim.tv_nsec)) p = NULL;
    time_t start = _mono();
    bool check = false;
    if (p) {
        p->refs++;
        p->last_use = start;
        check = start - p->checked >= RECHECK;
        if (check) p->checked = start;          /* one request looks, the others go on with it */
    }
    mtx_unlock(&ctx->lock);
    if (check && (p->preliminary || !_plan_current(ctx, p))) {
        _plan_put(ctx, p);
        p = NULL;
    }
    if (p) {
        *out = p;
        return 0;
    }

    r = _plan_build(ctx, dir, &st, &p);
    if (r) return _missing(ctx, r);
    plan_t *drop = NULL;
    mtx_lock(&ctx->lock);
    for (plan_t **q = &ctx->plans[b]; *q; q = &(*q)->next)
        if (!strcmp((*q)->dir, dir)) {
            drop = *q;
            *q = drop->next;
            ctx->nplans--;
            break;
        }
    if (ctx->nplans >= MAX_PLANS) {             /* full: forget one that was not used for long */
        plan_t **oldest = NULL;
        for (int i = 0; i < BUCKETS; i++)
            for (plan_t **q = &ctx->plans[i]; *q; q = &(*q)->next)
                if (!oldest || (*q)->last_use < (*oldest)->last_use) oldest = q;
        plan_t *o = *oldest;
        *oldest = o->next;
        ctx->nplans--;
        if (--o->refs == 0) _plan_free(o);
    }
    p->checked = p->last_use = start;
    p->refs++;
    p->next = ctx->plans[b];
    ctx->plans[b] = p;
    ctx->nplans++;
    mtx_unlock(&ctx->lock);
    _plan_put(ctx, drop);
    *out = p;
    return 0;
}

/* The folder isn't as this plan has it: don't use it again. */
static void _plan_forget(sacd_overlay_ctx_t *ctx, plan_t *p)
{
    mtx_lock(&ctx->lock);
    p->mtime.tv_nsec = -1;              /* no folder has this time */
    mtx_unlock(&ctx->lock);
}

/* For bsearch() of a file name among the ISOs of a plan, which are in the order of _by_name() */
static int _by_iso(const void *name, const void *iso)
{
    const char *n = name, *i = strrchr(((const plan_iso_t *)iso)->path, '/') + 1;
    return _by_name(&n, &i);
}

static int _group_areas(const plan_t *p, int group)
{
    int areas = 0;
    for (int i = 0; i < p->n; i++)
        if (p->iso[i].sacd && p->iso[i].group == group) areas |= p->iso[i].areas;
    return areas;
}

/* =============================================================================
 * Covers and booklets
 * ===========================================================================*/

#define EXTRA_SCANS_PREFIX "Scans - "

static bool _is_extra(const char *name)
{
    static const char *const exts[] = { "jpg", "jpeg", "png", "gif", "bmp", "webp", "tif", "tiff", "pdf" };
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return false;
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
        if (!strcasecmp(dot + 1, exts[i])) return true;
    return false;
}

/* The real file behind an extra shown in the track folders of dir. */
static int _extra_find(sacd_overlay_ctx_t *ctx, const char *dir, const char *name, char *src, struct stat *st)
{
    if (!_is_extra(name)) return -ENOENT;
    if (!strncmp(name, EXTRA_SCANS_PREFIX, strlen(EXTRA_SCANS_PREFIX))) {
        char scans[PATH_MAX];
        if (!_join(scans, dir, "Scans") && !_join(src, scans, name + strlen(EXTRA_SCANS_PREFIX))) {
            int r = src_stat(&ctx->src, src, st, NULL);
            if (r == -EIO || (!r && S_ISREG(st->st_mode))) return r;
        }
    }
    if (_join(src, dir, name)) return -ENOENT;
    int r = src_stat(&ctx->src, src, st, NULL);
    return r ? r : S_ISREG(st->st_mode) ? 0 : -ENOENT;
}

/* Lists the extras of folder dir, with prefix. 1: stopped by the callback. */
static int _extras_of(sacd_overlay_ctx_t *ctx, const char *dir, const char *prefix,
                      sacd_overlay_readdir_cb cb, void *ud)
{
    int r;
    DIR *d = src_open_folder(&ctx->src, dir, &r);
    if (!d) return r;
    struct dirent *e;
    while (!r && (errno = 0, (e = readdir(d)))) {
        char full[PATH_MAX], shown[NAME_SIZE];
        struct stat st;
        if (e->d_type == DT_DIR || !_is_extra(e->d_name) || _join(full, dir, e->d_name)) continue;
        if (snprintf(shown, sizeof(shown), "%s%s", prefix, e->d_name) >= (int)sizeof(shown)) continue;
        if (!*prefix && !strncmp(e->d_name, EXTRA_SCANS_PREFIX, strlen(EXTRA_SCANS_PREFIX))) {
            char other[PATH_MAX];               /* Scans/ may have a file that is shown under this name */
            if (!_extra_find(ctx, dir, e->d_name, other, &st) && strcmp(other, full)) continue;
        }
        int is_dir = 0;
        if (e->d_type != DT_REG) {
            bool is_link;
            int x = src_stat(&ctx->src, full, &st, &is_link);
            if (x == -EIO && is_link) is_dir = -1;      /* not a problem of this folder: shown, but fails */
            else if (x == -EIO) r = x;
            if ((x && is_dir == 0) || (!x && !S_ISREG(st.st_mode))) continue;
        }
        if (cb(shown, is_dir, ud)) r = 1;
    }
    if (!r && errno) r = -EIO;
    closedir(d);
    return r;
}

static int _list_extras(sacd_overlay_ctx_t *ctx, const char *dir, sacd_overlay_readdir_cb cb, void *ud)
{
    char scans[PATH_MAX];
    struct stat st;
    int r = _extras_of(ctx, dir, "", cb, ud);
    if (r || _join(scans, dir, "Scans")) return r;
    /* A link that fails or a closed folder: the tracks are more important. (Scans itself is shown in the
     * folder of the ISOs, and gives the error.) */
    bool is_link;
    r = src_stat(&ctx->src, scans, &st, &is_link);
    if (r || !S_ISDIR(st.st_mode)) return r == -EIO && !is_link ? r : 0;
    errno = 0;
    r = _extras_of(ctx, scans, EXTRA_SCANS_PREFIX, cb, ud);
    return r == -ENOENT || (r == -EIO && (is_link || errno == EACCES || errno == EPERM)) ? 0 : r;
}

/* =============================================================================
 * Paths
 * ===========================================================================*/

static void _node_done(sacd_overlay_ctx_t *ctx, node_t *n)
{
    _plan_put(ctx, n->plan);
    n->plan = NULL;
    src_chain_free(&n->chain);
}

static void _node_plan(sacd_overlay_ctx_t *ctx, node_t *n, plan_t *p)
{
    _plan_put(ctx, n->plan);
    n->plan = p;
}

/* From a group into one of its area folders */
static int _step_area(node_t *n, int group, int area)
{
    const plan_t *p = n->plan;
    if (area < 0 || !(_group_areas(p, group) & AREA_BIT(area))) return -ENOENT;
    n->group = group;
    n->area = area;
    n->kind = N_AREA;
    if (p->group[group].count == 1)
        for (int i = 0; i < p->n; i++)
            if (p->iso[i].sacd && p->iso[i].group == group) { n->iso = i; n->kind = N_DISC; }
    return 0;
}

/* The entry name of the folder n */
static int _step(sacd_overlay_ctx_t *ctx, node_t *n, const char *name)
{
    char full[PATH_MAX];
    struct stat st;
    plan_t *p;
    int r, area = _area_of(name);

    switch (n->kind) {
    case N_DIR:
        if (area >= 0) {                /* the area folders hide a real folder of that name */
            if ((r = _plan_get(ctx, n->src, &p))) return r;
            _node_plan(ctx, n, p);
            if (p->mode == 1 || p->mode == 2) return _step_area(n, 0, area);
        }
        if (_join(full, n->src, name)) return -ENOENT;
        bool is_link;
        r = src_stat(&ctx->src, full, &st, &is_link);
        if (r == -EIO) return r;
        if (!r && S_ISDIR(st.st_mode)) {
            if (is_link) {
                if (!src_link_ok(&ctx->src, &n->chain, n->src, full)) return -ENOENT;
                if ((r = src_chain_follow(&ctx->src, &n->chain, n->src))) return r;
            }
            memcpy(n->src, full, sizeof(full));
            n->st = st;
            return 0;
        }
        if (!r) {                       /* ISOs are shown as folders only; no pipes, no devices */
            if (!S_ISREG(st.st_mode) || _is_iso(name)) return -ENOENT;
            memcpy(n->src, full, sizeof(full));
            n->st = st;
            n->kind = N_FILE;
            return 0;
        }
        /* nothing real: an album of case 3? */
        if (area < 0) {
            if ((r = _plan_get(ctx, n->src, &p))) return r;
            _node_plan(ctx, n, p);
        }
        for (int g = 0; n->plan->mode == 3 && g < n->plan->ngroups; g++)
            if (!strcmp(n->plan->group[g].name, name)) {
                n->group = g;
                n->kind = N_GROUP;
                return 0;
            }
        return -ENOENT;
    case N_GROUP:
        return _step_area(n, n->group, area);
    case N_AREA:
        for (int i = 0; i < n->plan->n; i++) {
            const plan_iso_t *iso = &n->plan->iso[i];
            if (iso->sacd && iso->group == n->group && (iso->areas & AREA_BIT(n->area)) && !strcmp(iso->label, name)) {
                n->iso = i;
                n->kind = N_DISC;
                return 0;
            }
        }
        break;
    case N_DISC:
        break;
    default:
        return -ENOTDIR;
    }
    /* in an area or disc folder: a cover or booklet, else a track */
    r = _extra_find(ctx, n->src, name, full, &st);
    if (r == -EIO) return r;
    if (!r) {
        memcpy(n->src, full, sizeof(full));
        n->st = st;
        n->kind = N_FILE;
        return 0;
    }
    if (n->kind != N_DISC) return -ENOENT;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->kind = N_TRACK;                  /* whether it exists is for the disc to say */
    return 0;
}

/* What path means. The caller calls _node_done() in any case. */
static int _resolve(sacd_overlay_ctx_t *ctx, const char *path, node_t *n)
{
    memset(n, 0, sizeof(*n));
    n->kind = N_DIR;
    memcpy(n->src, ctx->src.path, sizeof(ctx->src.path));
    if (src_stat(&ctx->src, n->src, &n->st, NULL) || !S_ISDIR(n->st.st_mode)) return -EIO;
    int r = 0;
    while (*path && !r) {
        if (*path == '/') { path++; continue; }
        size_t len = strcspn(path, "/");
        char name[NAME_SIZE];
        if (len >= sizeof(name)) return -ENAMETOOLONG;
        memcpy(name, path, len);
        name[len] = '\0';
        path += len;
        r = !strcmp(name, ".") || !strcmp(name, "..") ? -ENOENT : _step(ctx, n, name);
    }
    return _missing(ctx, r);
}

/* The disc of an N_DISC or N_TRACK node, and the tags of its folder. */
static int _node_disc(sacd_overlay_ctx_t *ctx, const node_t *n, disc_t **disc, tagfile_t **tags)
{
    struct stat st;
    *tags = NULL;
    disc_result_t v = _disc_get(ctx, n->plan->iso[n->iso].path, &st, disc, NULL);
    if (v == DISC_GONE) return _missing(ctx, -ENOENT);
    if (v != DISC_OK) return v == DISC_NOT ? -ENOENT : -EIO;
    int r = sacd_vfs_area_unreadable((*disc)->vfs, n->area) ? -EIO : _tagfile_get(ctx, n->src, tags);
    if (r) {
        _disc_put(ctx, *disc, false);
        *disc = NULL;
    }
    return r;
}

static sacd_vfs_tagging_t _tagging(const node_t *n, const tagfile_t *tags)
{
    const plan_iso_t *iso = &n->plan->iso[n->iso];
    sacd_vfs_tagging_t t = { iso->number, iso->count, n->plan->group[iso->group].album, tags ? tags->tags : NULL };
    return t;
}

static int _vfs_errno(int r)
{
    return r == SACD_VFS_OK ? 0 : r == SACD_VFS_ERROR_NOT_FOUND ? -ENOENT : r == SACD_VFS_ERROR_MEMORY ? -ENOMEM : -EIO;
}

/* =============================================================================
 * Public API
 * ===========================================================================*/

sacd_overlay_ctx_t *sacd_overlay_create(const sacd_overlay_config_t *config)
{
    sacd_overlay_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    int r = src_init(&ctx->src, config->source_dir);
    if (!r && mtx_init(&ctx->lock, mtx_plain) != thrd_success) {
        src_free(&ctx->src);
        r = -ENOMEM;
    }
    if (r) {
        free(ctx);
        errno = -r;
        return NULL;
    }
    ctx->cache_timeout = config->cache_timeout_seconds;
    ctx->visible = (config->stereo_visible ? AREA_BIT(0) : 0) | (config->multichannel_visible ? AREA_BIT(1) : 0);
    ctx->last_cleanup = _mono();
    return ctx;
}

void sacd_overlay_destroy(sacd_overlay_ctx_t *ctx)
{
    if (!ctx) return;
    for (int b = 0; b < BUCKETS; b++) {
        for (disc_t *d = ctx->discs[b], *next; d; d = next) { next = d->next; _disc_free(d); }
        for (plan_t *p = ctx->plans[b], *next; p; p = next) { next = p->next; _plan_free(p); }
        for (tagfile_t *t = ctx->tags[b], *next; t; t = next) { next = t->next; _tagfile_free(t); }
    }
    mtx_destroy(&ctx->lock);
    src_free(&ctx->src);
    free(ctx);
}

sacd_overlay_source_t sacd_overlay_check_source(sacd_overlay_ctx_t *ctx, const char *mount_point)
{
    switch (src_check(&ctx->src, mount_point)) {
    case SRC_FINE:      return SACD_OVERLAY_SOURCE_FINE;
    case SRC_NO_FOLDER: return SACD_OVERLAY_SOURCE_NO_FOLDER;
    case SRC_OVERLAPS:  return SACD_OVERLAY_SOURCE_OVERLAPS;
    default:            return SACD_OVERLAY_SOURCE_AWAY;
    }
}

void sacd_overlay_housekeeping(sacd_overlay_ctx_t *ctx)
{
    time_t start = _mono();
    int every = ctx->cache_timeout > 0 && ctx->cache_timeout < CLEANUP ? ctx->cache_timeout : CLEANUP;
    mtx_lock(&ctx->lock);
    if (start - ctx->last_cleanup >= every - 1) _disc_cleanup(ctx);     /* (these are whole seconds) */
    for (int b = 0; b < BUCKETS; b++) {
        disc_t *d = ctx->discs[b];
        /* due, and asked for since the last attempt */
        while (d && !(d->retry && d->retry <= start && d->last_use > d->tried)) d = d->next;
        if (!d) continue;
        _disc_ref(ctx, d);
        mtx_unlock(&ctx->lock);
        _disc_retry(ctx, d);            /* may take long; also gives the reference back */
        mtx_lock(&ctx->lock);
        b--;                            /* the chain may have changed: from its start again */
    }
    mtx_unlock(&ctx->lock);
}

static void _fill(struct stat *st, mode_t mode, uint64_t size, struct timespec mtime)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = mode;
    st->st_nlink = S_ISDIR(mode) ? 2 : 1;
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_size = (off_t)size;
    st->st_blocks = (blkcnt_t)((size + 511) / 512);
    st->st_atim = st->st_mtim = st->st_ctim = mtime;
}

int sacd_overlay_stat(sacd_overlay_ctx_t *ctx, const char *path, struct stat *st)
{
    node_t n;
    int r = _resolve(ctx, path, &n);
    if (r) goto done;
    if (n.kind == N_DIR || n.kind == N_FILE) {
        _fill(st, n.kind == N_DIR ? S_IFDIR | 0555 : S_IFREG | 0444, n.kind == N_DIR ? 0 : (uint64_t)n.st.st_size, n.st.st_mtim);
    } else if (n.kind == N_TRACK) {
        disc_t *d;
        tagfile_t *tags;
        uint64_t size = 0;
        if ((r = _node_disc(ctx, &n, &d, &tags))) goto done;
        sacd_vfs_tagging_t tg = _tagging(&n, tags);
        int track = sacd_vfs_find_track(d->vfs, n.area, n.name);
        r = _vfs_errno(track < 0 ? track : sacd_vfs_track_size(d->vfs, n.area, track, &tg, &size));
        if (!r) _fill(st, S_IFREG | 0444, size, _newest(&d->st, tags ? &tags->st : NULL));
        _tagfile_put(ctx, tags);
        _disc_put(ctx, d, false);
    } else {
        /* a virtual folder: as new as the newest of its discs or their tags.txt */
        char tpath[PATH_MAX];
        struct stat ts;
        bool have_tags = !_join(tpath, n.src, "tags.txt") && !src_stat(&ctx->src, tpath, &ts, NULL) && S_ISREG(ts.st_mode);
        struct timespec newest = { 0 };
        for (int i = 0; i < n.plan->n; i++) {
            const plan_iso_t *iso = &n.plan->iso[i];
            if (!iso->sacd || iso->group != n.group || (n.kind == N_DISC && i != n.iso)) continue;
            struct timespec m = _newest(&iso->st, have_tags ? &ts : NULL);
            if (m.tv_sec > newest.tv_sec || (m.tv_sec == newest.tv_sec && m.tv_nsec > newest.tv_nsec)) newest = m;
        }
        _fill(st, S_IFDIR | 0555, 0, newest);
    }
done:
    _node_done(ctx, &n);
    return r;
}

/* A real folder: its own entries, without the ISOs, and what the layout adds */
static int _list_dir(sacd_overlay_ctx_t *ctx, node_t *n, sacd_overlay_readdir_cb cb, void *ud)
{
    plan_t *p;
    int r = _plan_get(ctx, n->src, &p);
    if (r) return r;
    _node_plan(ctx, n, p);
    int known = 0, real[2] = { 0 };     /* a real entry named like an area folder: 2 + is_dir */
    bool news = false;
    DIR *d = src_open_folder(&ctx->src, n->src, &r);
    if (!d) return r;
    struct dirent *e;
    while (!r && (errno = 0, (e = readdir(d)))) {
        char full[PATH_MAX];
        struct stat st;
        int is_dir = e->d_type == DT_DIR;
        bool is_link;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || _join(full, n->src, e->d_name)) continue;
        if (e->d_type != DT_DIR && _is_iso(e->d_name)) {        /* as in _iso_names() */
            if (bsearch(e->d_name, p->iso, (size_t)p->n, sizeof(*p->iso), _by_iso)) known++;
            else news = true;
        }
        if (e->d_type != DT_DIR && e->d_type != DT_REG) {
            if (e->d_type != DT_LNK && e->d_type != DT_UNKNOWN) continue;
            int x = src_stat(&ctx->src, full, &st, &is_link);
            if (x == -EIO && !is_link) r = x;
            if (x == -EIO && is_link) is_dir = -1;      /* not a problem of this folder: shown, but fails */
            else if (x || !(S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) continue;
            else is_dir = S_ISDIR(st.st_mode);
            if (is_dir > 0 && is_link && !src_link_ok(&ctx->src, &n->chain, n->src, full)) continue;
        }
        if (is_dir <= 0 && _is_iso(e->d_name)) continue;
        if (_area_of(e->d_name) >= 0) real[_area_of(e->d_name)] = 2 + is_dir;
        else if (cb(e->d_name, is_dir, ud)) r = 1;
    }
    if (!r && errno) r = -EIO;
    closedir(d);
    if (!r && (news || known != p->n)) {        /* on some filesystems (FAT) the time of the folder doesn't tell */
        _plan_forget(ctx, p);
        if ((r = _plan_get(ctx, n->src, &p))) return r;
        _node_plan(ctx, n, p);
    }
    bool areas = p->mode == 1 || p->mode == 2;
    for (int a = 0; a < 2 && !r; a++)
        if (areas ? _group_areas(p, 0) & AREA_BIT(a) : real[a]) r = cb(area_names[a], areas ? 1 : real[a] - 2, ud) ? 1 : 0;
    for (int g = 0; p->mode == 3 && g < p->ngroups && !r; g++) r = cb(p->group[g].name, true, ud) ? 1 : 0;
    return r;
}

int sacd_overlay_readdir(sacd_overlay_ctx_t *ctx, const char *path,
                         sacd_overlay_readdir_cb callback, void *userdata)
{
    node_t n;
    int r = _resolve(ctx, path, &n);
    if (r) goto done;
    switch (n.kind) {
    case N_DIR:
        r = _list_dir(ctx, &n, callback, userdata);
        break;
    case N_GROUP:
        r = -EIO;                       /* unless there is a disc that can be read */
        for (int i = 0; i < n.plan->n; i++)
            if (n.plan->iso[i].sacd && !n.plan->iso[i].broken && n.plan->iso[i].group == n.group) r = 0;
        for (int a = 0; a < 2 && !r; a++)
            if (_group_areas(n.plan, n.group) & AREA_BIT(a)) r = callback(area_names[a], true, userdata) ? 1 : 0;
        break;
    case N_AREA:
        for (int i = 0; i < n.plan->n && !r; i++) {
            const plan_iso_t *iso = &n.plan->iso[i];
            if (iso->sacd && iso->group == n.group && (iso->areas & AREA_BIT(n.area)))
                r = callback(iso->label, true, userdata) ? 1 : 0;
        }
        if (!r) r = _list_extras(ctx, n.src, callback, userdata);
        break;
    case N_DISC: {
        disc_t *d;
        tagfile_t *tags;
        if ((r = _node_disc(ctx, &n, &d, &tags))) break;
        int count = sacd_vfs_track_count(d->vfs, n.area);
        for (int t = 1; t <= count && !r; t++) {
            char name[NAME_SIZE];
            r = _vfs_errno(sacd_vfs_track_name(d->vfs, n.area, t, name, sizeof(name)));
            if (!r) r = callback(name, false, userdata) ? 1 : 0;
        }
        _tagfile_put(ctx, tags);
        _disc_put(ctx, d, false);
        if (!r) r = _list_extras(ctx, n.src, callback, userdata);
        break;
    }
    default:
        r = -ENOTDIR;
    }
    /* went away while we read it: what we have is not the whole folder */
    if (r >= 0 && !src_there(&ctx->src)) r = -EIO;
    if (r > 0) r = 0;
    r = _missing(ctx, r);
done:
    _node_done(ctx, &n);
    return r;
}

/* =============================================================================
 * Files
 * ===========================================================================*/

int sacd_overlay_open(sacd_overlay_ctx_t *ctx, const char *path, sacd_overlay_file_t **file)
{
    node_t n;
    *file = NULL;
    sacd_overlay_file_t *f = calloc(1, sizeof(*f));
    if (!f || mtx_init(&f->lock, mtx_plain) != thrd_success) {
        free(f);
        return -ENOMEM;
    }
    f->ctx = ctx;
    f->fd = -1;
    int r = _resolve(ctx, path, &n);
    if (r) goto done;
    if (n.kind == N_FILE) {
        f->path = strdup(n.src);
        f->fd = f->path ? src_open_file(&ctx->src, f->path, &f->st) : -ENOMEM;
        if (f->fd < 0) r = _missing(ctx, f->fd);
    } else if (n.kind == N_TRACK) {
        disc_t *d = NULL;
        tagfile_t *tags = NULL;
        for (int attempt = 0; attempt < 2; attempt++) {
            if ((r = _node_disc(ctx, &n, &d, &tags))) break;
            sacd_vfs_tagging_t tg = _tagging(&n, tags);
            f->area = n.area;
            f->track = sacd_vfs_find_track(d->vfs, n.area, n.name);
            f->st = d->st;
            r = f->track < 0 ? f->track : sacd_vfs_file_open(d->vfs, n.area, f->track, &tg, path, &f->vfs_file);
            r = _vfs_errno(r);
            _tagfile_put(ctx, tags);
            if (!r) break;
            /* an image kept open since before its share was away is of no use any more: open it anew */
            if (r == -EIO) _disc_renew(ctx, d);
            _disc_put(ctx, d, false);
            d = NULL;
            if (r != -EIO) break;
        }
        f->disc = d;
        if (!r) f->path = strdup(d->path);
        if (!r && !f->path) r = -ENOMEM;
    } else {
        r = -EISDIR;
    }
done:
    _node_done(ctx, &n);
    if (r) {
        sacd_overlay_close(f);
        return r;
    }
    *file = f;
    return 0;
}

void sacd_overlay_close(sacd_overlay_file_t *f)
{
    if (!f) return;
    sacd_vfs_file_close(f->vfs_file);           /* before the disc, whose image it reads */
    _disc_put(f->ctx, f->disc, false);
    if (f->fd >= 0) close(f->fd);
    mtx_destroy(&f->lock);
    free(f->path);
    free(f);
}

/* Has the file changed, or has another one taken its name, since it was opened? Then its old content
 * must not be mixed with the new one. A file that is just gone is read to its end. */
static bool _changed(const sacd_overlay_file_t *f)
{
    struct stat st;
    return !src_stat(&f->ctx->src, f->path, &st, NULL) && !src_same(&st, &f->st);
}

int sacd_overlay_read(sacd_overlay_file_t *f, void *buffer, size_t size, uint64_t offset)
{
    ssize_t n;
    bool patched = false;
    if (offset > INT64_MAX - size) return -EINVAL;
    if (size > INT_MAX) size = INT_MAX;
    if (f->fd >= 0) {
        n = pread(f->fd, buffer, size, (off_t)offset);
        if (n < 0) n = -EIO;
    } else {
        size_t got = 0;
        mtx_lock(&f->lock);
        int r = sacd_vfs_file_read(f->vfs_file, buffer, size, offset, &got, &patched);
        mtx_unlock(&f->lock);
        n = r == SACD_VFS_OK ? (ssize_t)got : -EIO;
    }
    /* after reading: what is returned is from before a change */
    if (n >= 0 && (_changed(f) || (patched && !src_there(&f->ctx->src)))) n = -EIO;
    if (n < 0) src_log(f->path, "read error", 60);
    return (int)n;
}
