/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD FUSE Mount - Main Entry Point
 * Command-line interface for mounting a source folder. Linux only, always read-only, always in the
 * foreground.
 * Usage: sacd-iso-vfs [options] <source_dir> <mount_point>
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
#include "fuse_ops.h"

#include <libsautil/log.h>

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define VERSION "0.9.1"

/* =============================================================================
 * Configuration
 * ===========================================================================*/

static struct {
    char *source_dir;
    char *mount_point;
    int cache_timeout;
    bool debug;
    int log_level;
    bool no_stereo;
    bool no_multichannel;
    struct fuse_args fuse;      /* options for FUSE (allow_other, ...) */
} g_options = { .cache_timeout = 300, .log_level = SA_LOG_INFO };

static int _parse_log_level(const char *name)
{
    static const struct { const char *name; int level; } levels[] = {
        { "quiet", SA_LOG_QUIET }, { "panic", SA_LOG_PANIC }, { "fatal", SA_LOG_FATAL }, { "error", SA_LOG_ERROR },
        { "warning", SA_LOG_WARNING }, { "info", SA_LOG_INFO }, { "verbose", SA_LOG_VERBOSE },
        { "debug", SA_LOG_DEBUG }, { "trace", SA_LOG_TRACE }
    };
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++)
        if (!strcasecmp(name, levels[i].name)) return levels[i].level;
    return INT_MIN;
}

static void print_usage(FILE *f, const char *prog)
{
    fprintf(f,
        "sacd-iso-vfs " VERSION " - shows a folder of SACD ISOs as folders of DSF files\n"
        "\n"
        "Usage: %s [options] <source_dir> <mount_point>\n"
        "\n"
        "Options:\n"
        "  -o no_stereo        Hide the stereo area (unless it's the only area)\n"
        "  -o no_multichannel  Hide the multichannel area (unless it's the only area)\n"
        "  -o cache_timeout=N  Close an unused ISO after N seconds (default: 300; 0: only when\n"
        "                      many are open)\n"
        "  -o log_level=LEVEL  quiet, error, warning, info (default), verbose, debug or trace\n"
        "  -o OPTION           Other options go to FUSE, e.g. allow_other\n"
        "  -v                  Same as log_level=verbose\n"
        "  -d                  Debug mode (enables FUSE debug output)\n"
        "  -f                  Accepted for compatibility: it always runs in the foreground\n"
        "  -h, --help          Show this help message\n"
        "  -V, --version       Show the version\n"
        "\n"
        "Example:\n"
        "  %s -o allow_other,no_multichannel /srv/music/SACD /mnt/sacd\n"
        "\n",
        prog, prog);
}

/* One option of a comma-separated -o list */
static int _parse_o(const char *o)
{
    if (!strcmp(o, "no_stereo")) g_options.no_stereo = true;
    else if (!strcmp(o, "no_multichannel")) g_options.no_multichannel = true;
    else if (!strncmp(o, "cache_timeout=", 14)) {
        char *end;
        long v = strtol(o + 14, &end, 10);
        if (!o[14] || *end || v < 0 || v > INT_MAX) {
            fprintf(stderr, "Error: not a number of seconds: %s\n", o);
            return -1;
        }
        g_options.cache_timeout = (int)v;
    } else if (!strncmp(o, "log_level=", 10)) {
        g_options.log_level = _parse_log_level(o + 10);
        if (g_options.log_level == INT_MIN) {
            fprintf(stderr, "Error: unknown log level: %s\n", o + 10);
            return -1;
        }
    } else if (*o && (fuse_opt_add_arg(&g_options.fuse, "-o") || fuse_opt_add_arg(&g_options.fuse, o))) {
        return -1;
    }
    return 0;
}

/* 0 go on, 1 help or version was shown, -1 error */
static int parse_options(int argc, char *argv[])
{
    static const struct option long_options[] = {
        { "help", no_argument, 0, 'h' },
        { "version", no_argument, 0, 'V' },
        { 0, 0, 0, 0 }
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "fdvo:hV", long_options, NULL)) != -1) {
        switch (opt) {
        case 'f':
            break;
        case 'd':
            g_options.debug = true;
            g_options.log_level = SA_LOG_DEBUG;
            break;
        case 'v':
            if (g_options.log_level < SA_LOG_VERBOSE) g_options.log_level = SA_LOG_VERBOSE;
            break;
        case 'o':
            for (char *save = NULL, *o = strtok_r(optarg, ",", &save); o; o = strtok_r(NULL, ",", &save))
                if (_parse_o(o)) return -1;
            break;
        case 'h':
            print_usage(stdout, argv[0]);
            return 1;
        case 'V':
            puts("sacd-iso-vfs " VERSION);
            return 1;
        default:
            print_usage(stderr, argv[0]);
            return -1;
        }
    }
    if (optind + 2 != argc) {
        fprintf(stderr, "Error: a source folder and a mount point are needed\n");
        print_usage(stderr, argv[0]);
        return -1;
    }
    if (g_options.no_stereo && g_options.no_multichannel) {
        fprintf(stderr, "Error: no_stereo and no_multichannel exclude each other\n");
        return -1;
    }
    g_options.source_dir = argv[optind];
    g_options.mount_point = argv[optind + 1];
    return 0;
}

/* =============================================================================
 * Source and mount point
 * ===========================================================================*/

/* A mount point inside the source, or a source inside the mount point, makes no sense: the filesystem would
 * read itself. (It takes care not to, so that it doesn't hang; see sacd_source.h.) Before mounting only
 * the names are compared, as they are: asking for the source could take forever, and meanwhile the bare
 * mount point would look like an empty folder. The rest is for the keeper below. */
static void _plain_name(const char *path, char *out)        /* out: PATH_MAX; no "//", "." or ".." */
{
    char full[2 * PATH_MAX], cwd[PATH_MAX];
    size_t n = 0;
    if (path[0] == '/' || !getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
    snprintf(full, sizeof(full), "%s/%s", cwd, path);
    for (char *save = NULL, *p = strtok_r(full, "/", &save); p; p = strtok_r(NULL, "/", &save)) {
        if (!strcmp(p, ".")) continue;
        if (!strcmp(p, "..")) { while (n > 0 && out[--n] != '/') { } continue; }
        if (n + strlen(p) + 2 > PATH_MAX) break;
        out[n++] = '/';
        memcpy(out + n, p, strlen(p));
        n += strlen(p);
    }
    if (n == 0) out[n++] = '/';
    out[n] = '\0';
}

static bool _under(const char *a, const char *b)        /* a == b, or a inside b */
{
    size_t n = strlen(b);
    return !strcmp(b, "/") || (!strncmp(a, b, n) && (a[n] == '\0' || a[n] == '/'));
}

static bool _overlaps(const char *source, const char *mount_point)
{
    char s[PATH_MAX], m[PATH_MAX];
    _plain_name(source, s);
    _plain_name(mount_point, m);
    return _under(s, m) || _under(m, s);
}

static void _refuse_overlap(void)
{
    fprintf(stderr, "Error: the mount point %s and the source %s overlap: choose a mount point outside the source\n",
            g_options.mount_point, g_options.source_dir);
}

/* Every open ISO and file needs descriptors, and running out of them looks like unreadable discs. */
static void _raise_file_limit(void)
{
    struct rlimit l;
    if (getrlimit(RLIMIT_NOFILE, &l) || l.rlim_cur >= 65536 || l.rlim_cur == l.rlim_max) return;
    l.rlim_cur = l.rlim_max == RLIM_INFINITY || l.rlim_max > 65536 ? 65536 : l.rlim_max;
    setrlimit(RLIMIT_NOFILE, &l);
}

/* =============================================================================
 * The keeper: a thread for all that may take long and that no request has to wait for
 * ===========================================================================*/

static struct {
    sacd_overlay_ctx_t *ctx;
    char mount_point[PATH_MAX];     /* its real name */
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool stop;
    atomic_bool refused;            /* the source can't be served here */
} g_keeper = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };

static void _check_source(bool *checked, bool first)
{
    switch (sacd_overlay_check_source(g_keeper.ctx, g_keeper.mount_point)) {
    case SACD_OVERLAY_SOURCE_FINE:
        *checked = true;
        break;
    case SACD_OVERLAY_SOURCE_AWAY:
        if (first) fprintf(stderr, "Source not available, waiting for it: %s\n", g_options.source_dir);
        break;
    case SACD_OVERLAY_SOURCE_NO_FOLDER:
        fprintf(stderr, "Error: the source is not a folder: %s\n", g_options.source_dir);
        g_keeper.refused = true;
        break;
    case SACD_OVERLAY_SOURCE_OVERLAPS:
        _refuse_overlap();
        g_keeper.refused = true;
        break;
    }
}

static void *_keeper(void *unused)
{
    int tick = g_options.cache_timeout > 0 && g_options.cache_timeout < 5 ? g_options.cache_timeout : 5;
    bool checked = false, first = true;
    pthread_mutex_lock(&g_keeper.lock);
    while (!g_keeper.stop) {
        pthread_mutex_unlock(&g_keeper.lock);
        if (!checked && !g_keeper.refused) _check_source(&checked, first);
        first = false;
        if (g_keeper.refused) kill(getpid(), SIGTERM);      /* to the main thread; again until it has ended */
        else sacd_overlay_housekeeping(g_keeper.ctx);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += g_keeper.refused ? 1 : tick;
        pthread_mutex_lock(&g_keeper.lock);
        if (!g_keeper.stop) pthread_cond_timedwait(&g_keeper.wake, &g_keeper.lock, &until);
    }
    pthread_mutex_unlock(&g_keeper.lock);
    return unused;
}

static bool _start_keeper(sacd_overlay_ctx_t *ctx)
{
    sigset_t all, before;
    g_keeper.ctx = ctx;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &before);              /* signals are for the main thread */
    int r = pthread_create(&g_keeper.thread, NULL, _keeper, NULL);
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    return r == 0;
}

/* false: it hangs in a source that doesn't answer */
static bool _stop_keeper(void)
{
    struct timespec until;
    pthread_mutex_lock(&g_keeper.lock);
    g_keeper.stop = true;
    pthread_cond_signal(&g_keeper.wake);
    pthread_mutex_unlock(&g_keeper.lock);
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    return pthread_timedjoin_np(g_keeper.thread, NULL, &until) == 0;
}

/* =============================================================================
 * Main
 * ===========================================================================*/

static struct fuse *g_fuse = NULL;

static void signal_handler(int sig)
{
    (void)sig;
    if (g_fuse) fuse_exit(g_fuse);
}

static void setup_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static int serve(struct fuse *fuse)
{
    if (g_options.debug) return fuse_loop(fuse);    /* one request at a time: the output is unreadable otherwise */
    /* a request that waits for a slow disk holds up its thread: enough of them for the others */
    struct fuse_loop_config *cfg = fuse_loop_cfg_create();
    if (!cfg) return -ENOMEM;
    fuse_loop_cfg_set_max_threads(cfg, 64);
    fuse_loop_cfg_set_idle_threads(cfg, 10);
    int r = fuse_loop_mt(fuse, cfg);
    fuse_loop_cfg_destroy(cfg);
    return r;
}

int main(int argc, char *argv[])
{
    int ret = 1;

    fuse_opt_add_arg(&g_options.fuse, argv[0]);
    int parsed = parse_options(argc, argv);
    if (parsed) return parsed > 0 ? 0 : 1;
    sa_log_set_level(g_options.log_level);

    if (_overlaps(g_options.source_dir, g_options.mount_point)) {
        _refuse_overlap();
        return 1;
    }
    _raise_file_limit();

    char source[PATH_MAX];          /* absolute: the working directory is given up below */
    if (g_options.source_dir[0] == '/') snprintf(source, sizeof(source), "%s", g_options.source_dir);
    else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd)) || snprintf(source, sizeof(source), "%s/%s", cwd, g_options.source_dir) >= PATH_MAX)
            source[0] = '\0';
    }
    sacd_overlay_config_t config = {
        .source_dir = source,
        .cache_timeout_seconds = g_options.cache_timeout,
        .stereo_visible = !g_options.no_stereo,
        .multichannel_visible = !g_options.no_multichannel,
    };
    sacd_overlay_ctx_t *ctx = sacd_overlay_create(&config);
    if (!ctx) {
        fprintf(stderr, "Error: can't use the source folder: %s%s\n", strerror(errno), errno == ENOSYS ? " (Linux 5.8 or newer is needed)" : "");
        return 1;
    }
    if (!realpath(g_options.mount_point, g_keeper.mount_point)) {
        fprintf(stderr, "Error: no such mount point: %s (%s)\n", g_options.mount_point, strerror(errno));
        sacd_overlay_destroy(ctx);
        return 1;
    }

    /* Last, so that no option undoes them: never anything but read-only, and the name by which our mounts
     * are recognised (sacd_source.h) */
    if (g_options.debug) _parse_o("debug");
    if (_parse_o("subtype=" SACD_OVERLAY_SUBTYPE) || _parse_o("fsname=" SACD_OVERLAY_SUBTYPE) || _parse_o("ro")) {
        sacd_overlay_destroy(ctx);
        return 1;
    }
    bool keeper = false, kept = true;
    struct fuse *fuse = fuse_new(&g_options.fuse, &sacd_fuse_ops, sizeof(sacd_fuse_ops), ctx);
    if (!fuse) {
        fprintf(stderr, "Error: Failed to create FUSE instance\n");
        goto cleanup;
    }
    /* Mounted whether the source is there or not: until it is, the mount gives I/O errors. The bare mount
     * point would look like an empty folder, and a player would drop the music. */
    if (fuse_mount(fuse, g_keeper.mount_point) != 0) {
        fprintf(stderr, "Error: Failed to mount filesystem at %s\n", g_options.mount_point);
        goto cleanup;
    }
    g_fuse = fuse;
    setup_signal_handlers();
    if (chdir("/")) { /* only so that no folder is kept busy */ }

    printf("sacd-iso-vfs: %s mounted at %s\n", g_options.source_dir, g_options.mount_point);
    fflush(stdout);

    keeper = _start_keeper(ctx);
    if (keeper) {
        ret = serve(fuse);
        if (ret == -ECONNABORTED) ret = 0;      /* the connection was ended from outside: a way to unmount, too */
        if (ret != 0) fprintf(stderr, "Error in FUSE event loop: %d\n", ret);
        ret = ret != 0 || g_keeper.refused;
    }

cleanup:
    g_fuse = NULL;
    if (fuse) fuse_unmount(fuse);
    if (keeper) kept = _stop_keeper();
    if (!kept) {
        fflush(NULL);
        _exit(ret);
    }
    if (fuse) fuse_destroy(fuse);
    fuse_opt_free_args(&g_options.fuse);
    sacd_overlay_destroy(ctx);
    return ret;
}
