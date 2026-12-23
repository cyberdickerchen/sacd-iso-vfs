/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * Access to the source folder; see sacd_source.h.
 */
#define _GNU_SOURCE
#include "sacd_source.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libsacdvfs/sacd_overlay.h>
#include <libsautil/log.h>

#define MAX_SYMLINKS 40                 /* as in the kernel */
#define MAX_WAY 32

void src_free(sacd_source_t *s)
{
    for (int i = 0; i < s->mounts; i++) free(s->mount[i]);
    s->mounts = 0;
    pthread_mutex_destroy(&s->lock);
}

/* ---- names and mounts, without asking the filesystem in question anything ------------------- */

/* The kernel's own name for an open file. Used for both sides of every comparison (realpath() would
 * keep the spelling asked for on a case-insensitive filesystem). */
static int fd_name(int fd, char *out, size_t len)
{
    char l[64];
    snprintf(l, sizeof(l), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, out, len - 1);
    if (n <= 0 || (size_t)n >= len - 1) return -EIO;
    out[n] = '\0';
    return 0;
}

static bool under(const char *a, const char *b)      /* a == b, or a inside b */
{
    size_t n = strlen(b);
    return !strcmp(b, "/") || (!strncmp(a, b, n) && (a[n] == '\0' || a[n] == '/'));
}

typedef struct {
    mode_t type;
    uint64_t mount;                     /* id of its mount */
    bool mount_root;                    /* it is where that one is mounted */
} what_t;

static int fd_what(int fd, what_t *w)
{
    struct statx sx;
    if (statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_TYPE | STATX_MNT_ID, &sx)) return -errno;
    if (!(sx.stx_mask & STATX_MNT_ID)) return -ENOSYS;          /* Linux before 5.8 */
    w->type = sx.stx_mode & S_IFMT;
    w->mount = sx.stx_mnt_id;
    w->mount_root = sx.stx_attributes & STATX_ATTR_MOUNT_ROOT;
    return 0;
}

int src_init(sacd_source_t *s, const char *path)
{
    memset(s, 0, sizeof(*s));
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    if (n == 0 || n >= sizeof(s->path) - 3) return -ENAMETOOLONG;
    memcpy(s->path, path, n);
    s->path[n] = '\0';
    s->len = strcmp(s->path, "/") ? n : 0;
    what_t w;
    int fd = open("/", O_PATH | O_CLOEXEC), r = fd < 0 ? -errno : fd_what(fd, &w);
    if (fd >= 0) close(fd);
    if (r) return r;
    pthread_mutex_init(&s->lock, NULL);
    return 0;
}

/* Is this a mount of this program? 1, 0, or -EIO if it can't be told. */
static int own_mount(uint64_t id)
{
    FILE *f = fopen("/proc/self/mountinfo", "re");
    if (!f) return -EIO;
    char *line = NULL;
    size_t cap = 0;
    int r = -EIO;                       /* gone meanwhile */
    while (r < 0 && getline(&line, &cap, f) > 0) {
        char *type = strstr(line, " - ");
        if (strtoull(line, NULL, 10) != id || !type) continue;
        static const char ours[] = " - fuse." SACD_OVERLAY_SUBTYPE " ";
        r = !strncmp(type, ours, sizeof(ours) - 1);
    }
    free(line);
    fclose(f);
    return r;
}

/* Remembers a mount point of the source / was this folder one once? */
static void mount_seen(sacd_source_t *s, const char *name)
{
    pthread_mutex_lock(&s->lock);
    int i = 0;
    while (i < s->mounts && strcmp(s->mount[i], name)) i++;
    if (i == s->mounts && i < SRC_MAX_MOUNTS && (s->mount[i] = strdup(name))) s->mounts++;
    pthread_mutex_unlock(&s->lock);
}

static bool was_mount(sacd_source_t *s, int fd)
{
    char name[PATH_MAX];
    pthread_mutex_lock(&s->lock);
    int n = s->mounts, i = n;
    if (n > 0 && !fd_name(fd, name, sizeof(name)))
        for (i = 0; i < n && strcmp(s->mount[i], name); ) i++;
    pthread_mutex_unlock(&s->lock);
    return i < n;
}

/* ---- the walk ------------------------------------------------------------------------------- */

typedef struct {
    sacd_source_t *s;
    int fd;                             /* where we are (O_PATH) */
    what_t at;
    char root[PATH_MAX];                /* name of the source folder; "" on the way to it */
    uint64_t way[MAX_WAY];              /* the mounts it is reached through: "/" and so on */
    int nway;
    int links;                          /* symlinks followed so far */
} walk_t;

static void walk_to(walk_t *w, int fd, const what_t *at)
{
    if (w->fd >= 0) close(w->fd);
    w->fd = fd;
    w->at = *at;
}

/* May the walk go on to fd, which lies on another mount? Nothing was asked of that filesystem yet. */
static int walk_enter(walk_t *w, int fd, const what_t *at)
{
    for (int i = 0; i < w->nway; i++)
        if (w->way[i] == at->mount) return 0;
    char name[PATH_MAX];
    if (w->root[0]) {                   /* from inside the source only */
        if (fd_name(w->fd, name, sizeof(name))) return -EIO;
        if (!under(name, w->root)) return -EXDEV;
    }
    int own = own_mount(at->mount);
    if (own < 0) return own;
    if (own) return -EXDEV;
    if (!w->root[0]) {
        if (w->nway == MAX_WAY) return -EIO;
        w->way[w->nway++] = at->mount;
    }
    return 0;
}

/* One step: the entry name of the current folder. last: it may be anything, else it must be a folder
 * (or a link). A link is not followed: its target is left in link[PATH_MAX]. */
static int walk_step(walk_t *w, const char *name, bool last, char *link)
{
    const int flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
    what_t at;
    link[0] = '\0';
    /* O_DIRECTORY makes the kernel mount what is to be mounted there on demand */
    int fd = openat(w->fd, name, flags | O_DIRECTORY);
    if (fd < 0 && errno == ENOTDIR) fd = openat(w->fd, name, flags);
    if (fd < 0) return -errno;
    int r = fd_what(fd, &at);
    if (!r && at.mount != w->at.mount) r = walk_enter(w, fd, &at);
    if (!r && S_ISLNK(at.type)) {
        ssize_t n = readlinkat(fd, "", link, PATH_MAX);
        if (n < 0) r = -errno;
        else if (n == 0 || n >= PATH_MAX) r = -ENAMETOOLONG;
        else link[n] = '\0';
        close(fd);
        return r;
    }
    if (!r && !last && !S_ISDIR(at.type)) r = -ENOTDIR;
    if (!r && at.mount_root) {
        char real[PATH_MAX];
        if (!fd_name(fd, real, sizeof(real)) && (!w->root[0] || under(real, w->root))) mount_seen(w->s, real);
    } else if (!r && S_ISDIR(at.type) && was_mount(w->s, fd)) {
        r = -ESTALE;                    /* the share that belongs here isn't mounted */
    }
    if (r) {
        close(fd);
        return r;
    }
    walk_to(w, fd, &at);
    return 0;
}

static int walk_slash(walk_t *w)
{
    what_t at;
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    int r = fd_what(fd, &at);
    if (r) {
        close(fd);
        return r;
    }
    walk_to(w, fd, &at);
    return 0;
}

/* Follows path from where we are. *is_link: its last name is a symlink; it is followed unless
 * nofollow. 0 or the negative errno. */
static int walk_path(walk_t *w, const char *path, bool nofollow, bool *is_link)
{
    char todo[2 * PATH_MAX], rest[2 * PATH_MAX], link[PATH_MAX], name[NAME_MAX + 1];
    bool own = true;                    /* still in the names of path itself, not in a link's target */
    *is_link = false;
    if (strlen(path) >= PATH_MAX) return -ENAMETOOLONG;
    strcpy(todo, path);
    for (char *p = todo; ; ) {
        p += strspn(p, "/");
        if (!*p) return 0;
        size_t n = strcspn(p, "/");
        if (n > NAME_MAX) return -ENAMETOOLONG;
        memcpy(name, p, n);
        name[n] = '\0';
        p += n;
        p += strspn(p, "/");
        if (!strcmp(name, ".")) continue;
        bool last = !*p;
        int r = walk_step(w, name, last, link);
        if (r) return r;
        if (!link[0]) continue;
        if (own && last) *is_link = true;
        if (last && nofollow) return 0;
        if (++w->links > MAX_SYMLINKS) return -ELOOP;
        if (link[0] == '/' && (r = walk_slash(w))) return r;
        /* the target, then what is left. (After a link in the middle the last name is still path's.) */
        if (snprintf(rest, sizeof(rest), "%s/%s", link, p) >= (int)sizeof(rest)) return -ENAMETOOLONG;
        if (last) own = false;
        strcpy(todo, rest);
        p = todo;
    }
}

/* To the source folder itself. */
static int walk_root(walk_t *w, sacd_source_t *s)
{
    bool is_link;
    w->s = s;
    w->fd = -1;
    w->root[0] = '\0';
    w->nway = w->links = 0;
    int r = walk_slash(w);
    if (!r) {
        w->way[w->nway++] = w->at.mount;
        r = walk_path(w, s->path, false, &is_link);
    }
    if (!r) r = fd_name(w->fd, w->root, sizeof(w->root));
    if (r && w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
    w->links = 0;
    return r;
}

/* What the error e says about the entry at path: -ENOENT for "not there", or -EIO. Anything but the errors
 * named here (a network share going away, a disk error) means "don't know". No permission is no reason to
 * hide something either, except for a link to it. */
static int entry_error(const char *path, int e, bool link)
{
    if (e == ENOENT || e == ELOOP || e == ENAMETOOLONG || e == ENOTDIR || e == EXDEV) return -ENOENT;
    if (e != EACCES && e != EPERM) return -EIO;
    if (link) return -ENOENT;
    src_log(path, "no permission to read it", 0);
    return -EIO;
}

/* Our own shortage: says nothing about the entry, not even about a link */
static bool shortage(int e)
{
    return e == EMFILE || e == ENFILE || e == ENOMEM || e == ENOSYS;
}

/* Opens (O_PATH) what path leads to; the walk_t is only scratch space. */
static int src_walk(sacd_source_t *s, const char *path, bool nofollow, bool *is_link, walk_t *w)
{
    char name[PATH_MAX];
    *is_link = false;
    int r = walk_root(w, s);
    if (r) {
        errno = shortage(-r) ? -r : 0;
        return -EIO;
    }
    r = walk_path(w, path + s->len, nofollow, is_link);
    /* the names of the path itself lie inside; only a link can lead out */
    if (!r && w->links > 0) r = fd_name(w->fd, name, sizeof(name)) ? -EIO : under(name, w->root) ? 0 : -EXDEV;
    if (!r) return w->fd;
    if (r == -EXDEV) src_log(path, "leads out of the source or into a mount of this program, hidden", 0);
    int v = entry_error(fd_name(w->fd, name, sizeof(name)) ? path : name, -r, *is_link);     /* (the closed folder) */
    close(w->fd);
    errno = shortage(-r) ? -r : 0;
    return v;
}

/* ---- what the filesystem needs --------------------------------------------------------------- */

bool src_there(sacd_source_t *s)
{
    walk_t w;
    struct stat st;
    if (walk_root(&w, s)) return false;
    bool there = !fstat(w.fd, &st) && S_ISDIR(st.st_mode);
    close(w.fd);
    return there;
}

src_check_t src_check(sacd_source_t *s, const char *mount_point)
{
    walk_t w;
    int r = walk_root(&w, s);
    if (r) return r == -EXDEV ? SRC_OVERLAPS : SRC_AWAY;
    src_check_t c = !S_ISDIR(w.at.type) ? SRC_NO_FOLDER : under(mount_point, w.root) || under(w.root, mount_point) ? SRC_OVERLAPS
                                                                                                                : SRC_FINE;
    close(w.fd);
    return c;
}

int src_stat(sacd_source_t *s, const char *path, struct stat *st, bool *is_link)
{
    walk_t w;
    bool link;
    int fd = src_walk(s, path, false, &link, &w);
    if (is_link) *is_link = link;
    if (fd < 0) return fd;
    int r = fstat(fd, st) ? -EIO : 0;
    close(fd);
    errno = 0;
    return r;
}

int src_exists(sacd_source_t *s, const char *path)
{
    walk_t w;
    bool link;
    int fd = src_walk(s, path, true, &link, &w);
    if (fd < 0) return fd;
    close(fd);
    return 0;
}

int src_open_file(sacd_source_t *s, const char *path, struct stat *st)
{
    walk_t w;
    bool link;
    int pfd = src_walk(s, path, false, &link, &w), fd = -1;
    if (pfd < 0) return pfd;
    int r = fstat(pfd, st) ? -EIO : S_ISREG(st->st_mode) ? 0 : -ENOENT;
    if (!r) {
        char l[64];
        snprintf(l, sizeof(l), "/proc/self/fd/%d", pfd);
        fd = open(l, O_RDONLY | O_CLOEXEC);
        int e = fd < 0 ? errno : 0;
        if (fd < 0) r = entry_error(path, e, false);
        else if (fstat(fd, st)) r = -EIO;
        errno = shortage(e) ? e : 0;
    } else {
        errno = 0;
    }
    int e = errno;
    close(pfd);
    errno = e;
    if (r) {
        if (fd >= 0) close(fd);
        return r;
    }
    return fd;
}

DIR *src_open_folder(sacd_source_t *s, const char *path, int *err)
{
    walk_t w;
    bool link;
    int pfd = src_walk(s, path, false, &link, &w);
    if (pfd < 0) {
        *err = pfd;
        return NULL;
    }
    int fd = openat(pfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC), e = errno;
    close(pfd);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    if (d) {
        *err = 0;
        return d;
    }
    if (fd >= 0) {
        close(fd);
        e = ENOMEM;
    }
    *err = entry_error(path, e, false);
    errno = e;
    return NULL;
}

/* ---- loops ---------------------------------------------------------------------------------
 * The mount shows a symlinked folder as a plain folder, so a walker can't see a loop. A folder
 * symlink is hidden when its target is one of the folders it was reached through, or contains one of
 * them: that covers a link to an ancestor and links pointing at each other (A/toB -> B, B/toA -> A).
 * Between two links the folders passed are the parts of one path, so its end stands for them all. */

static int real_name(sacd_source_t *s, const char *path, char *out, size_t len)
{
    walk_t w;
    bool link;
    int fd = src_walk(s, path, false, &link, &w);
    if (fd < 0) return fd;
    int r = fd_name(fd, out, len);
    close(fd);
    return r;
}

int src_link_ok(sacd_source_t *s, const src_chain_t *c, const char *dir, const char *path)
{
    char target[PATH_MAX], here[PATH_MAX];
    if (c->links >= SRC_MAX_LINKS) return 0;
    int r = real_name(s, path, target, sizeof(target));
    if (!r) r = real_name(s, dir, here, sizeof(here));
    if (r) return r == -EIO;            /* no reason to hide it: what is done with it next fails, too */
    if (under(here, target)) return 0;
    for (int i = 0; i < c->links; i++)
        if (under(c->name[i], target)) return 0;
    return 1;
}

int src_chain_follow(sacd_source_t *s, src_chain_t *c, const char *dir)
{
    char here[PATH_MAX];
    if (c->links >= SRC_MAX_LINKS) return -ENOENT;
    int r = real_name(s, dir, here, sizeof(here));
    if (r) return r;
    c->name[c->links] = strdup(here);
    if (!c->name[c->links]) return -EIO;
    c->links++;
    return 0;
}

void src_chain_free(src_chain_t *c)
{
    for (int i = 0; i < c->links; i++) free(c->name[i]);
    c->links = 0;
}

/* ---- small things --------------------------------------------------------------------------- */

bool src_same(const struct stat *a, const struct stat *b)
{
    return a->st_size == b->st_size && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

bool src_settled(const struct stat *st)
{
    long long age = (long long)time(NULL) - (long long)st->st_mtim.tv_sec;
    return age > 10 || age < -10;       /* a clock that is off (a file "from the future") must not count forever */
}

void src_log(const char *path, const char *msg, int seconds)
{
    enum { SLOTS = 4096 };
    static struct { uint64_t what; time_t when; } seen[SLOTS];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t h = 1469598103934665603ull;
    for (const char *p = path; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    for (const char *p = msg; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    pthread_mutex_lock(&mu);
    bool known = seen[h % SLOTS].what == h && (!seconds || now.tv_sec - seen[h % SLOTS].when < seconds);
    if (!known) {
        seen[h % SLOTS].what = h;
        seen[h % SLOTS].when = now.tv_sec;
    }
    pthread_mutex_unlock(&mu);
    if (!known) sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: %s\n", msg, path);
}
