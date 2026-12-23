/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD VFS - one disc: its areas and tracks as DSF files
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
#ifndef LIBSACDVFS_SACD_VFS_H
#define LIBSACDVFS_SACD_VFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SACD_VFS_MAX_FILENAME       256     /* with the terminator */

/* DSF file structure constants */
#define DSF_DSD_CHUNK_SIZE          28
#define DSF_FMT_CHUNK_SIZE          52
#define DSF_DATA_CHUNK_HEADER_SIZE  12
#define DSF_HEADER_SIZE             (DSF_DSD_CHUNK_SIZE + DSF_FMT_CHUNK_SIZE + DSF_DATA_CHUNK_HEADER_SIZE)
#define DSF_BLOCK_SIZE_PER_CHANNEL  4096

/* =============================================================================
 * Error Codes
 * ===========================================================================*/

typedef enum {
    SACD_VFS_OK = 0,
    SACD_VFS_ERROR_NOT_FOUND = -1,
    SACD_VFS_ERROR_IO = -2,             /* could not be read: says nothing about the image */
    SACD_VFS_ERROR_MEMORY = -3,
    SACD_VFS_ERROR_FORMAT = -4          /* read, and it is no (usable) SACD image */
} sacd_vfs_error_t;

/** Channel/area type */
typedef enum {
    SACD_VFS_AREA_STEREO = 0,
    SACD_VFS_AREA_MULTICHANNEL = 1
} sacd_vfs_area_t;

/** Opaque disc context handle. All functions on it may be called from several threads. */
typedef struct sacd_vfs_ctx sacd_vfs_ctx_t;

/** Opaque virtual file handle. One thread at a time. */
typedef struct sacd_vfs_file sacd_vfs_file_t;

/** What the folder layout and tags.txt say about a disc's tags */
typedef struct {
    int disc_number, disc_count;        /* 0 = as on the disc */
    const char *album;                  /* shared album title of a grouped set, or NULL */
    struct sacd_tags *tags;             /* parsed tags.txt, or NULL */
} sacd_vfs_tagging_t;

/* =============================================================================
 * Disc
 * ===========================================================================*/

/**
 * Open a disc image. fd stays the caller's and must stay open as long as the context and the files
 * opened from it: all reading goes through it, never through a name.
 */
int sacd_vfs_open(int fd, sacd_vfs_ctx_t **ctx);
void sacd_vfs_close(sacd_vfs_ctx_t *ctx);

/** Album (else disc) title and artist from the disc; "" when it has none. Album set position and size. */
void sacd_vfs_get_album(sacd_vfs_ctx_t *ctx, char *title, size_t title_size, char *artist, size_t artist_size,
                        int *set_number, int *set_size);

/** Number of tracks of an area, 0 when the disc doesn't have it. */
int sacd_vfs_track_count(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area);

/** The disc has this area, but its tables of contents can't be read. */
bool sacd_vfs_area_unreadable(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area);

/** Can the image be read at all right now? Asks the disk or the server, not some cache. */
bool sacd_vfs_readable(const sacd_vfs_ctx_t *ctx);

/** File name of a track ("01. Title.dsf"), at most SACD_VFS_MAX_FILENAME - 1 bytes. */
int sacd_vfs_track_name(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track, char *name, size_t size);

/** The track with exactly this file name: its number, or SACD_VFS_ERROR_NOT_FOUND. */
int sacd_vfs_find_track(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, const char *name);

/** Size of the virtual file. */
int sacd_vfs_track_size(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                        const sacd_vfs_tagging_t *tagging, uint64_t *size);

/* =============================================================================
 * Files
 * ===========================================================================*/

/** name is for log messages only. */
int sacd_vfs_file_open(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                       const sacd_vfs_tagging_t *tagging, const char *name, sacd_vfs_file_t **file);
void sacd_vfs_file_close(sacd_vfs_file_t *file);

/**
 * Read at offset. The same offset always gives the same bytes. *bytes_read may be less than size at
 * the end of the file and before a spot that can't be read; the next read then gives the error.
 *
 * @param patched set to true when a frame that could not be read was replaced by silence although the
 *                image as a whole is readable. (Never set to false.)
 */
int sacd_vfs_file_read(sacd_vfs_file_t *file, uint8_t *buffer, size_t size, uint64_t offset,
                       size_t *bytes_read, bool *patched);

#endif /* LIBSACDVFS_SACD_VFS_H */
