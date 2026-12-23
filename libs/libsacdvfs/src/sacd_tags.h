/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * Part of sacd-iso-vfs, new in 2026. Copyright (c) 2026 cyberdickerchen.
 *
 * tags.txt: overrides for the tags from the disc.
 *
 * A plain UTF-8 text file "tags.txt" next to the ISO:
 *     album = ...            (TALB)     albumartist = ... (TPE2)
 *     artist = ...           (TPE1)     composer = ...    (TCOM)
 *     conductor = ...        (TPE3)     year = ...        (TDRC)
 *     genre = ...            (TCON)     title = ...       (TIT2)
 *     disc = 2/3             (TPOS)
 *     [disc 2]               following lines apply to disc 2 only
 *     track 3 title = ...    one track (of the current [disc N], or of every disc before any section)
 * "#" starts a comment line. The most specific value wins (track > disc > album-wide). Disc number and
 * count come from the folder layout unless "disc" is set. Stereo and multichannel get the same tags.
 */
#ifndef LIBSACDVFS_SACD_TAGS_H
#define LIBSACDVFS_SACD_TAGS_H

#include <stddef.h>
#include <stdint.h>

#include <libsacdvfs/sacd_vfs.h>

#define SACD_ID3_TAG_CAP 16384      /* max. rendered ID3 tag, with tags.txt */

typedef struct sacd_tags sacd_tags_t;

/* Parses len bytes of a tags.txt; path is for messages about ignored lines. NULL: out of memory. */
sacd_tags_t *sacd_tags_parse(const char *text, size_t len, const char *path);
void sacd_tags_free(sacd_tags_t *t);

/* Applies tagging to the ID3v2.4 tag of len bytes in buf (which holds SACD_ID3_TAG_CAP bytes).
 * Returns the new length, or len when nothing applies or the result would not fit. */
size_t sacd_tags_apply(const sacd_vfs_tagging_t *tagging, int track, uint8_t *buf, size_t len);

#endif
