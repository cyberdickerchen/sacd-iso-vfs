/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * LD_PRELOAD library for run_tests.py: makes a disk fail. The rules are in the file $IO_SHIM, one per line, and
 * are read again at every call:
 *
 *   read PART ACTION FROM TO     reads that touch the bytes FROM..TO-1 of files whose name contains PART
 *   open PART ACTION             opening them (also each step on the way to them)
 *   stat PART ACTION
 *   fstat PART ACTION            the same, but only of files that are open for reading
 *   readdir PART ACTION SKIP     listing them, after SKIP entries
 *   iconv NAME ACTION            there is no such character set
 *   nomem NAME ACTION            asking for it runs out of memory
 *   all PART ACTION              all of these (but the last two)
 *   clock SECONDS                the monotonic clock is that much ahead
 *
 * PART: a '?' stands for a space.
 * ACTION: an I/O error after so many milliseconds ("0": at once), or "+N": a delay of N ms, then the real call.
 * Every read a rule applies to is counted: one byte is appended to $IO_SHIM.count.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <iconv.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define REAL(name) static __typeof__(&name) real; if (!real) real = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

static size_t rules(char *b, size_t size)
{
    const char *name = getenv("IO_SHIM");
    int fd = name ? (int)syscall(SYS_openat, AT_FDCWD, name, O_RDONLY | O_CLOEXEC) : -1;
    long n = fd < 0 ? 0 : syscall(SYS_read, fd, b, size - 1);
    if (fd >= 0) syscall(SYS_close, fd);
    b[n > 0 ? n : 0] = '\0';
    return n > 0 ? (size_t)n : 0;
}

/* Does this call fail? */
static int fails(const char *call, const char *path, long long from, long long to, int seen)
{
    char b[4096], *save = NULL;
    if (!rules(b, sizeof(b))) return 0;
    for (char *l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char c[16], part[512], action[32];
        long long a = 0, z = 1LL << 62;
        if (sscanf(l, "%15s %511s %31s %lld %lld", c, part, action, &a, &z) < 3) continue;
        for (char *q = part; (q = strchr(q, '?')); ) *q = ' ';
        if ((strcmp(c, call) && (strcmp(c, "all") || !strcmp(call, "iconv") || !strcmp(call, "nomem"))) || !strstr(path, part)) continue;
        if (!strcmp(call, "read") && (to <= a || from >= z)) continue;
        if (!strcmp(call, "readdir") && seen < a) continue;
        int ms = atoi(action + (action[0] == '+'));
        struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
        if (ms) syscall(SYS_nanosleep, &t, NULL);
        if (!strcmp(call, "read")) {
            char name[4200];
            snprintf(name, sizeof(name), "%s.count", getenv("IO_SHIM"));
            int fd = (int)syscall(SYS_openat, AT_FDCWD, name, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd >= 0) { syscall(SYS_write, fd, "x", 1); syscall(SYS_close, fd); }
        }
        if (action[0] == '+') return 0;
        errno = EIO;
        return 1;
    }
    return 0;
}

static const char *fd_path(int fd, char *out)      /* out: 4096 */
{
    char l[40];
    snprintf(l, sizeof(l), "/proc/self/fd/%d", fd);
    long n = syscall(SYS_readlink, l, out, 4095);
    out[n > 0 ? n : 0] = '\0';
    return out;
}

/* open() has a third argument only when it may create a file */
#define MODE(flags, mode)                                               \
    mode_t mode = 0;                                                    \
    if ((flags) & O_CREAT || ((flags) & O_TMPFILE) == O_TMPFILE) {      \
        va_list ap;                                                     \
        va_start(ap, flags);                                            \
        mode = va_arg(ap, mode_t);                                      \
        va_end(ap);                                                     \
    }

int openat64(int dir, const char *name, int flags, ...)
{
    REAL(openat64);
    MODE(flags, mode)
    char path[8192];
    size_t n = strlen(fd_path(dir, path));
    snprintf(path + n, sizeof(path) - n, "/%s", name);
    return fails("open", path, 0, 0, 0) ? -1 : real(dir, name, flags, mode);
}

int open64(const char *name, int flags, ...)
{
    REAL(open64);
    MODE(flags, mode)
    char path[4096];
    int fd;
    return fails("open", sscanf(name, "/proc/self/fd/%d", &fd) == 1 ? fd_path(fd, path) : name, 0, 0, 0) ? -1 : real(name, flags, mode);
}

int fstat64(int fd, struct stat64 *st)
{
    REAL(fstat64);
    char path[4096];
    if (fails("stat", fd_path(fd, path), 0, 0, 0)) return -1;
    return !(fcntl(fd, F_GETFL) & O_PATH) && fails("fstat", path, 0, 0, 0) ? -1 : real(fd, st);
}

struct dirent64 *readdir64(DIR *d)
{
    REAL(readdir64);
    static __thread DIR *last;
    static __thread int seen;
    char path[4096];
    seen = d == last ? seen + 1 : 0;
    last = d;
    if (fails("readdir", fd_path(dirfd(d), path), 0, 0, seen)) { last = NULL; return NULL; }
    struct dirent64 *e = real(d);
    if (!e) last = NULL;
    return e;
}

ssize_t pread64(int fd, void *buf, size_t size, off64_t at)
{
    REAL(pread64);
    char path[4096];
    return fails("read", fd_path(fd, path), at, at + (long long)size, 0) ? -1 : real(fd, buf, size, at);
}

static int fread_fails(size_t bytes, FILE *f)
{
    char path[4096];
    long long at = ftello64(f);
    return fails("read", fd_path(fileno(f), path), at, at + (long long)bytes, 0);
}

size_t fread(void *buf, size_t size, size_t n, FILE *f)
{
    REAL(fread);
    return fread_fails(size * n, f) ? 0 : real(buf, size, n, f);
}

size_t __fread_chk(void *buf, size_t room, size_t size, size_t n, FILE *f);
size_t __fread_chk(void *buf, size_t room, size_t size, size_t n, FILE *f)
{
    REAL(__fread_chk);
    return fread_fails(size * n, f) ? 0 : real(buf, room, size, n, f);
}

iconv_t iconv_open(const char *to, const char *from)
{
    REAL(iconv_open);
    bool none = fails("iconv", from, 0, 0, 0);
    if (!none && !fails("nomem", from, 0, 0, 0)) return real(to, from);
    errno = none ? EINVAL : ENOMEM;
    return (iconv_t)-1;
}

int clock_gettime(clockid_t id, struct timespec *t)
{
    char b[4096], *l;
    long r = syscall(SYS_clock_gettime, id, t);
    if (!r && id == CLOCK_MONOTONIC && rules(b, sizeof(b)) && (l = strstr(b, "clock "))) t->tv_sec += atoi(l + 6);
    return (int)r;
}
