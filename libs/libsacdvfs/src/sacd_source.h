/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * Access to the source folder. Everything in it is reached through these functions, which walk to it
 * one name at a time, because the mount is served by root to every user, and by this very process:
 *  - nothing outside the source is ever opened or shown: a symlink that leads out of it is treated
 *    as missing (whoever may write to the source could otherwise read any file through the mount).
 *    What matters is what was opened, not what the name meant a moment earlier;
 *  - a mount of this program is never entered: following a link into it, the filesystem would wait
 *    for itself. For the same reason a link is not followed into any other filesystem outside the
 *    source, which may be one that hangs. Filesystems mounted inside the source are fine;
 *  - only regular files are opened (a FIFO would block, a device could do anything);
 *  - "missing" and "could not be read" are never confused: told that a file doesn't exist, a player
 *    drops it from its library.
 *
 * All paths start with the path given to src_init(). Results are 0 (or a file descriptor), -ENOENT for
 * "not there", -EIO for "could not be read", also for anything while the source folder is away.
 */
#ifndef LIBSACDVFS_SACD_SOURCE_H
#define LIBSACDVFS_SACD_SOURCE_H

#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <sys/stat.h>

#define SRC_MAX_MOUNTS 64

typedef struct {
    char path[PATH_MAX];            /* as given, without a trailing slash */
    size_t len;
    /* Mount points seen in the source, or the source itself. Once a folder was one, its bare folder is
     * not the real thing: an unmounted share would look empty. */
    pthread_mutex_t lock;
    char *mount[SRC_MAX_MOUNTS];
    int mounts;
} sacd_source_t;

/* Folder symlinks followed one inside the other. More has no use, and folders that all link to each
 * other would otherwise multiply into an endless number of paths. */
#define SRC_MAX_LINKS 2

/* The real names of the folders a path was reached through, to find loops. */
typedef struct {
    char *name[SRC_MAX_LINKS];      /* the folder each followed link lay in */
    int links;
} src_chain_t;

int  src_init(sacd_source_t *s, const char *path);
void src_free(sacd_source_t *s);

/* Is the source folder there? No: it is offline, unmounted, not there yet. */
bool src_there(sacd_source_t *s);

/* Can the source be served at mount_point (a real name)? Asked once it is mounted there. */
typedef enum {
    SRC_FINE,
    SRC_AWAY,                       /* can't tell yet */
    SRC_NO_FOLDER,
    SRC_OVERLAPS                    /* one lies in the other, or the source in a mount of this program */
} src_check_t;
src_check_t src_check(sacd_source_t *s, const char *mount_point);

/* What path leads to. A link that leads out of the source or nowhere is -ENOENT, one whose target can't be
 * read right now -EIO. *is_link (may be NULL, also set on failure): path itself is a symlink. On failure
 * errno is as for src_open_file(). */
int  src_stat(sacd_source_t *s, const char *path, struct stat *st, bool *is_link);

/* Is there an entry of this name, whatever it is (a dead link counts)? 0, -ENOENT, -EIO. */
int  src_exists(sacd_source_t *s, const char *path);

/* Opens a regular file for reading: fd, -ENOENT or -EIO. st describes what was opened. On failure errno is
 * not 0 when it was only our own shortage (of file descriptors, memory). */
int  src_open_file(sacd_source_t *s, const char *path, struct stat *st);

/* opendir(); NULL with *err set to -ENOENT or -EIO, and errno to the reason. */
DIR *src_open_folder(sacd_source_t *s, const char *path, int *err);

/* May the folder symlink at path (inside dir, the folder reached so far) be followed? 1 yes, 0 no: it
 * loops back to a folder it was reached through, or lies too deep. The chain starts zeroed. */
int  src_link_ok(sacd_source_t *s, const src_chain_t *c, const char *dir, const char *path);
/* A link in dir is followed. 0, -ENOENT, -EIO. */
int  src_chain_follow(sacd_source_t *s, src_chain_t *c, const char *dir);
void src_chain_free(src_chain_t *c);

/* Same size and time (to the nanosecond)? Not the inode: some network filesystems invent them. */
bool src_same(const struct stat *a, const struct stat *b);

/* Not written to within the last seconds: it is no longer growing. */
bool src_settled(const struct stat *st);

/* Logs msg for this path, but not again within so many seconds (0: only once). */
void src_log(const char *path, const char *msg, int seconds);

#endif
