/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD Overlay VFS - a source folder with its ISOs shown as folders of DSF files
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
#ifndef LIBSACDVFS_SACD_OVERLAY_H
#define LIBSACDVFS_SACD_OVERLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

/** The filesystem type of a mount must be "fuse." and this: links into our own mounts are not followed,
 * and this is how they are recognised. */
#define SACD_OVERLAY_SUBTYPE "sacd-iso-vfs"

/** Opaque overlay context handle. All functions may be called from several threads. */
typedef struct sacd_overlay_ctx sacd_overlay_ctx_t;

/** Opaque file handle */
typedef struct sacd_overlay_file sacd_overlay_file_t;

typedef struct {
    const char *source_dir;
    int cache_timeout_seconds;      /**< An unused ISO is closed after this; 0 = never */
    bool stereo_visible;            /**< Show the stereo area (always shown when it is the only one) */
    bool multichannel_visible;      /**< Likewise */
} sacd_overlay_config_t;

/** One directory entry; is_dir: 1, 0, or -1 when that can't be told. Returns non-zero to stop. */
typedef int (*sacd_overlay_readdir_cb)(const char *name, int is_dir, void *userdata);

/*
 * All functions return 0 or a negative errno. A path that doesn't exist gives -ENOENT only when that
 * is known; when the source can't be read, everything gives -EIO, and a listing is complete or fails.
 */

/** The source folder doesn't have to be there. NULL with errno set on failure. */
sacd_overlay_ctx_t *sacd_overlay_create(const sacd_overlay_config_t *config);
void sacd_overlay_destroy(sacd_overlay_ctx_t *ctx);

int sacd_overlay_stat(sacd_overlay_ctx_t *ctx, const char *path, struct stat *st);
int sacd_overlay_readdir(sacd_overlay_ctx_t *ctx, const char *path,
                         sacd_overlay_readdir_cb callback, void *userdata);

int sacd_overlay_open(sacd_overlay_ctx_t *ctx, const char *path, sacd_overlay_file_t **file);
/** Number of bytes read, or a negative errno. */
int sacd_overlay_read(sacd_overlay_file_t *file, void *buffer, size_t size, uint64_t offset);
void sacd_overlay_close(sacd_overlay_file_t *file);

/** Can the source be served at mount_point (a real name)? Ask once it is mounted there: a source that
 * hangs holds this up. */
typedef enum {
    SACD_OVERLAY_SOURCE_FINE,
    SACD_OVERLAY_SOURCE_AWAY,       /**< can't tell yet */
    SACD_OVERLAY_SOURCE_NO_FOLDER,
    SACD_OVERLAY_SOURCE_OVERLAPS
} sacd_overlay_source_t;
sacd_overlay_source_t sacd_overlay_check_source(sacd_overlay_ctx_t *ctx, const char *mount_point);

/** To be called every few seconds, from a thread that may be held up: closes ISOs that were not used for
 * the cache timeout, and tries those again that could not be read. */
void sacd_overlay_housekeeping(sacd_overlay_ctx_t *ctx);

#endif /* LIBSACDVFS_SACD_OVERLAY_H */
