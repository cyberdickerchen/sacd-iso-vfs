/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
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

#include "sacd_id3.h"

#include <libsacd/sacd.h>

#include <libsautil/mem.h>
#include <libsautil/macros.h>

#include <id3v2/id3v2.h>
#include <id3v2/id3v2Frame.h>
#include <id3v2/id3v2Context.h>
#include <id3v2/id3v2TagIdentity.h>
#include <id3v2/id3v2Types.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <stdbool.h>

/* sacd-iso-vfs: no text may be longer than this in the tag (the longest on about 120 real discs has
 * 189 bytes). A damaged or hostile disc can hold up to 64 KB per text. */
#define ID3_MAX_TEXT 1000

/* The text for a tag, cut at a character boundary into buf; NULL for a missing or empty one (an
 * empty performer must not hide the disc artist). */
static const char *_usable(const char *str, char buf[ID3_MAX_TEXT + 1])
{
    if (!str || !str[0]) return NULL;
    size_t n = strnlen(str, ID3_MAX_TEXT + 1);
    if (n <= ID3_MAX_TEXT) return str;
    n = ID3_MAX_TEXT;
    while (n > 0 && ((unsigned char)str[n] & 0xC0) == 0x80) n--;
    memcpy(buf, str, n);
    buf[n] = '\0';
    return buf;
}

static void _insert_text(const char *id, const char *str, Id3v2Tag *tag)
{
    char buf[ID3_MAX_TEXT + 1];
    str = _usable(str, buf);
    if (str) id3v2InsertTextFrame(id, ID3V2_ENCODING_UTF8, str, tag);
}

/* sacd_get_*_text() with an empty text as "not there" */
static const char *_track_text(sacd_t *ctx, uint8_t track_num, track_type_t type)
{
    const char *str = NULL;
    return sacd_get_track_text(ctx, track_num, 1, type, &str) == SACD_OK && str && str[0] ? str : NULL;
}

static const char *_album_text(sacd_t *ctx, album_text_type_t type)
{
    const char *str = NULL;
    return sacd_get_album_text(ctx, 1, type, &str) == SACD_OK && str && str[0] ? str : NULL;
}

static const char *_disc_text(sacd_t *ctx, album_text_type_t type)
{
    const char *str = NULL;
    return sacd_get_disc_text(ctx, 1, type, &str) == SACD_OK && str && str[0] ? str : NULL;
}

/* the first text that is there: album, album phonetic, disc, disc phonetic (artist: disc first) */
static const char *_album_title(sacd_t *ctx)
{
    const char *s = _album_text(ctx, ALBUM_TEXT_TYPE_TITLE);
    if (!s) s = _album_text(ctx, ALBUM_TEXT_TYPE_TITLE_PHONETIC);
    if (!s) s = _disc_text(ctx, ALBUM_TEXT_TYPE_TITLE);
    if (!s) s = _disc_text(ctx, ALBUM_TEXT_TYPE_TITLE_PHONETIC);
    return s;
}

static const char *_disc_artist(sacd_t *ctx)
{
    const char *s = _disc_text(ctx, ALBUM_TEXT_TYPE_ARTIST);
    if (!s) s = _disc_text(ctx, ALBUM_TEXT_TYPE_ARTIST_PHONETIC);
    if (!s) s = _album_text(ctx, ALBUM_TEXT_TYPE_ARTIST);
    if (!s) s = _album_text(ctx, ALBUM_TEXT_TYPE_ARTIST_PHONETIC);
    return s;
}

/**
 * Helper function to add a custom TXXX frame (user-defined text)
 */
static int add_txxx_frame(Id3v2Tag *tag, const char *description, const char *str)
{
    char buf[ID3_MAX_TEXT + 1];
    str = _usable(str, buf);
    if (!str || !tag || !description)
        return -1;

    List *context = id3v2CreateUserDefinedTextFrameContext();
    if (!context) {
        return -1;
    }

    List *entries = listCreate(id3v2PrintContentEntry, id3v2DeleteContentEntry,
                               id3v2CompareContentEntry, id3v2CopyContentEntry);
    if (!entries) {
        listFree(context);
        return -1;
    }

    /* Add encoding byte (UTF-8 = 0x03) */
    Id3v2ContentEntry *entry = id3v2CreateContentEntry((void *)"\x03", 1);
    if (entry) listInsertBack(entries, entry);

    entry = id3v2CreateContentEntry((void *)description, strlen(description) + 1);
    if (entry) listInsertBack(entries, entry);

    entry = id3v2CreateContentEntry((void *)str, strlen(str) + 1);
    if (entry) listInsertBack(entries, entry);

    /* Create frame header */
    Id3v2FrameHeader *frameHeader = id3v2CreateFrameHeader(
        (uint8_t *)"TXXX", 0, 0, 0, 0, 0, 0, 0);

    if (!frameHeader) {
        listFree(entries);
        listFree(context);
        return -1;
    }

    /* Create and attach frame */
    Id3v2Frame *frame = id3v2CreateFrame(frameHeader, context, entries);
    if (!frame) {
        return -1;
    }

    return id3v2AttachFrameToTag(tag, frame);
}

int sacd_id3_tag_render(sacd_t *ctx, uint8_t *buffer, size_t capacity, uint8_t track_num)
{
    Id3v2Tag *tag = NULL;
    Id3v2TagHeader *header = NULL;
    List *frames = NULL;
    char tmp[200];
    int len = 0;
    int result;
    const char *str;
    uint8_t *serialized_tag = NULL;
    size_t tag_size = 0;

    if (!ctx || !buffer)
        return 0;

    /* Create ID3v2.4 tag structure */
    header = id3v2CreateTagHeader(ID3V2_TAG_VERSION_4, 0, 0, NULL);
    if (!header)
        return 0;

    frames = listCreate(id3v2PrintFrame, id3v2DeleteFrame,
                        id3v2CompareFrame, id3v2CopyFrame);
    if (!frames) {
        id3v2DestroyTagHeader(&header);
        return 0;
    }

    tag = id3v2CreateTag(header, frames);
    if (!tag)
        return 0;

    memset(tmp, 0, sizeof(tmp));

    /* TIT2: Track title, else the album or disc title */
    str = _track_text(ctx, track_num, TRACK_TYPE_TITLE);
    _insert_text("TIT2", str ? str : _album_title(ctx), tag);

    /* TALB: Album title */
    _insert_text("TALB", _album_title(ctx), tag);

    /* TPE1: Track artist/performer, else the disc or album artist */
    str = _track_text(ctx, track_num, TRACK_TYPE_PERFORMER);
    _insert_text("TPE1", str ? str : _disc_artist(ctx), tag);

    /* TPE2: Album artist (band/orchestra) */
    _insert_text("TPE2", _album_text(ctx, ALBUM_TEXT_TYPE_ARTIST), tag);

    /* TXXX: Performer (custom frame) */
    add_txxx_frame(tag, "Performer", _track_text(ctx, track_num, TRACK_TYPE_PERFORMER));

    /* TCOM: Composer */
    _insert_text("TCOM", _track_text(ctx, track_num, TRACK_TYPE_COMPOSER), tag);

    /* TSRC: ISRC code */
    {
        area_isrc_t isrc = {0};

        result = sacd_get_track_isrc_num(ctx, track_num, &isrc);
        if (result == SACD_OK && isrc.country_code[0])
        {
            char isrc_str[16];

            snprintf(isrc_str, sizeof(isrc_str), "%.2s%.3s%.2s%.5s",
                     isrc.country_code, isrc.owner_code,
                     isrc.recording_year, isrc.designation_code);

            /* sacd-iso-vfs: some discs hold junk there */
            bool ascii = true;
            for (const char *c = isrc_str; *c; c++) ascii = ascii && *c > 0x20 && *c < 0x7f;
            if (ascii) _insert_text("TSRC", isrc_str, tag);
        }
    }

    /* TPUB: Publisher */
    _insert_text("TPUB", _album_text(ctx, ALBUM_TEXT_TYPE_PUBLISHER), tag);

    /* TCOP: Copyright */
    _insert_text("TCOP", _album_text(ctx, ALBUM_TEXT_TYPE_COPYRIGHT), tag);

    /* TEXT: Lyricist/Songwriter */
    _insert_text("TEXT", _track_text(ctx, track_num, TRACK_TYPE_SONGWRITER), tag);

    /* TXXX: Arranger, comment (message), extra message */
    add_txxx_frame(tag, "Arranger", _track_text(ctx, track_num, TRACK_TYPE_ARRANGER));
    add_txxx_frame(tag, "Comment", _track_text(ctx, track_num, TRACK_TYPE_MESSAGE));
    add_txxx_frame(tag, "Extra Message", _track_text(ctx, track_num, TRACK_TYPE_EXTRA_MESSAGE));

    /* TPOS: Part of set (disc sequence/set size) */
    {
        uint16_t disc_sequence_num = 0;
        uint16_t num_disc = 0;

        result = sacd_get_disc_sequence_num(ctx, &disc_sequence_num);
        if (result == SACD_OK)
        {
            result = sacd_get_album_disc_count(ctx, &num_disc);
            if (result == SACD_OK && disc_sequence_num)     /* sacd-iso-vfs: 0 = not given */
            {
                if (num_disc) snprintf(tmp, sizeof(tmp), "%d/%d", disc_sequence_num, num_disc);
                else snprintf(tmp, sizeof(tmp), "%d", disc_sequence_num);
                id3v2InsertTextFrame("TPOS", ID3V2_ENCODING_UTF8, tmp, tag);
            }
        }
    }

    /* TCON: Genre */
    {
        uint8_t genre_table_id = 0;
        uint16_t genre_index = 0;

        result = sacd_get_track_genre(ctx, track_num, &genre_table_id, &genre_index);
        if (result == SACD_OK && genre_table_id)
        {
            /* sacd-iso-vfs: 0 and 1 of the general table are "Reserved" and "Not defined", and an
             * index beyond a table is no genre (was: its last one) */
            switch (genre_table_id) {
                case CATEGORY_GENERAL:
                    if (genre_index > 1 && genre_index <= 29)
                        id3v2InsertTextFrame("TCON", ID3V2_ENCODING_UTF8, album_genre_general[genre_index], tag);
                    break;
                case CATEGORY_JAPANESE:
                    if (genre_index <= 24)
                        id3v2InsertTextFrame("TCON", ID3V2_ENCODING_UTF8, album_genre_japanese[genre_index], tag);
                    break;
            }
        }
    }

    /* TDRC: Recording time (ID3v2.4 ISO 8601 format) */
    {
        uint16_t year = 0;
        uint8_t month = 0, day = 0;

        result = sacd_get_disc_date(ctx, &year, &month, &day);
        if (result == SACD_OK && year > 0 && year <= 9999)  /* sacd-iso-vfs: only as much as is given */
        {
            len = snprintf(tmp, sizeof(tmp), "%04d", year);
            if (month >= 1 && month <= 12) {
                len += snprintf(tmp + len, sizeof(tmp) - (size_t)len, "-%02d", month);
                if (day >= 1 && day <= 31) snprintf(tmp + len, sizeof(tmp) - (size_t)len, "-%02d", day);
            }
            len = 0;
            id3v2InsertTextFrame("TDRC", ID3V2_ENCODING_UTF8, tmp, tag);
        }
    }

    /* TRCK: Track number/total tracks */
    {
        uint8_t track_count = 0;
        result = sacd_get_track_count(ctx, &track_count);
        if (result == SACD_OK)
        {
            snprintf(tmp, sizeof(tmp), "%d/%d", track_num, track_count);
            id3v2InsertTextFrame("TRCK", ID3V2_ENCODING_UTF8, tmp, tag);
        }
    }

    /* Serialize tag to buffer */
    serialized_tag = id3v2TagSerialize(tag, &tag_size);
    if (serialized_tag)
    {
        if (tag_size <= capacity)
        {
            memcpy(buffer, serialized_tag, tag_size);
            len = (int)tag_size;
        }
        free(serialized_tag);
    }

    /* Clean up */
    id3v2DestroyTag(&tag);

    return len;
}
