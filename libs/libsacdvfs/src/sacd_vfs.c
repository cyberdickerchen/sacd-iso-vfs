/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD VFS - one disc: its areas and tracks as DSF files
 * DST decompression, conversion to DSF blocks and ID3 tags, computed while reading.
 *
 * sacd-iso-vfs: tracks are addressed by area and number (not by searching path names), all reading
 * goes through a file descriptor opened and checked by the caller, and a frame that is damaged is
 * told apart from an image that can't be read right now.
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
#include <libsacdvfs/sacd_vfs.h>

#include <libsacd/sacd.h>
#include <libdst/decoder.h>
#include "sacd_id3.h"
#include "sacd_source.h"
#include "sacd_tags.h"

#include <libsautil/log.h>
#include <libsautil/mem.h>
#include <libsautil/reverse.h>
#include <libsautil/sastring.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

/* =============================================================================
 * Internal Types
 * ===========================================================================*/

/** The tag of a track as rendered from the disc; the layout and tags.txt are applied to copies */
typedef struct {
    uint8_t *data;
    size_t size;
} id3_cache_entry_t;

/** Area information cache */
typedef struct {
    int track_count;                    /* 0: the disc doesn't have this area */
    bool unreadable;                    /* it has, but the tables of contents can't be read */
    uint32_t channel_count;
    uint32_t sample_rate;
    frame_format_t frame_format;
    id3_cache_entry_t *id3_cache;       /* one entry per track */
} area_info_t;

struct sacd_vfs_ctx {
    int fd;                             /* the image; the caller's */
    off_t toc[3];                       /* where the signatures of its main table of contents lie */
    sacd_t *reader;
    area_info_t areas[2];               /* [0]=stereo, [1]=multichannel */
    mtx_t lock;                         /* the reader (its selected area) and the ID3 cache */
};

/** Virtual file handle */
struct sacd_vfs_file {
    sacd_vfs_ctx_t *ctx;
    char *name;
    int track;
    uint32_t channel_count;
    frame_format_t frame_format;

    /* Per-file SACD reader instance for concurrent access */
    sacd_t *reader;

    /* Virtual file layout */
    uint64_t position;                  /* where the audio state below stands */
    uint64_t metadata_offset;
    uint64_t total_size;
    uint8_t dsf_header[DSF_HEADER_SIZE];
    uint8_t *id3;                       /* tag as rendered at open (consistent reads) */
    size_t id3_size;

    /* Track timing */
    uint32_t start_frame;
    uint32_t end_frame;
    uint32_t current_frame;
    uint32_t bad_frames;                /* frames replaced by silence (log limit) */
    uint32_t unreadable_run;            /* ... in a row because of read errors */
    time_t unreadable_since;

    dst_decoder_t *dst_decoder;

    /* A frame as read. A DST frame may be stored uncompressed: one byte more than the audio. */
    uint8_t frame_buffer[(SACD_FRAME_SIZE_64 + 1) * MAX_CHANNEL_COUNT];
    uint8_t dsd_buffer[SACD_FRAME_SIZE_64 * MAX_CHANNEL_COUNT];

    /* Block accumulation buffers for DSF conversion: DSF requires continuous DSD data in 4096-byte
     * blocks per channel. We accumulate data until we have complete blocks to output. */
    uint8_t channel_buffers[MAX_CHANNEL_COUNT][DSF_BLOCK_SIZE_PER_CHANNEL];
    size_t bytes_buffered;              /* Bytes buffered per channel (same for all) */

    /* Output buffer (complete block groups; a frame completes at most two) */
    uint8_t transform_buffer[2 * DSF_BLOCK_SIZE_PER_CHANNEL * MAX_CHANNEL_COUNT];
    size_t transform_buffer_pos;
    size_t transform_buffer_len;

    /* Seek alignment - bytes to skip from output after seeking mid-audio */
    size_t seek_skip_bytes;
};

/* =============================================================================
 * The image
 * ===========================================================================*/

static channel_t _channel_type(sacd_vfs_area_t area)
{
    return area == SACD_VFS_AREA_MULTICHANNEL ? MULTI_CHANNEL : TWO_CHANNEL;
}

/* A reader of its own on the image: a new description of the file behind fd, whatever its name
 * means by now. */
static int _open_reader(int fd, sacd_t **reader)
{
    char path[48];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    *reader = sacd_create();
    if (!*reader) return SACD_VFS_ERROR_MEMORY;
    errno = 0;
    int r = sacd_init(*reader, path, 1, 1), e = errno;
    if (r == SACD_OK) return SACD_VFS_OK;
    sacd_destroy(*reader);
    *reader = NULL;
    if (r == SACD_MEMORY_ALLOCATION_ERROR || e == EMFILE || e == ENFILE || e == ENOMEM) return SACD_VFS_ERROR_MEMORY;
    return r == SACD_IO_ERROR ? SACD_VFS_ERROR_IO : SACD_VFS_ERROR_FORMAT;
}

/* Can the image be read at all right now? Reads its table of contents again, from the disk or the
 * server and not from memory. If so, a frame that fails is a damaged spot; if not, the source is
 * away and nothing may be said about the audio. */
bool sacd_vfs_readable(const sacd_vfs_ctx_t *ctx)
{
    char b[8];
    for (int i = 0; i < 3; i++) {
        if (!ctx->toc[i]) continue;
        posix_fadvise(ctx->fd, ctx->toc[i] & ~(off_t)4095, 8192, POSIX_FADV_DONTNEED);
        if (pread(ctx->fd, b, sizeof(b), ctx->toc[i]) == sizeof(b) && !memcmp(b, "SACDMTOC", sizeof(b))) return true;
    }
    return false;
}

/* Is it still being written? Then what is missing may be on its way. */
static bool _image_complete(const sacd_vfs_ctx_t *ctx)
{
    struct stat st;
    return !fstat(ctx->fd, &st) && src_settled(&st);
}

int sacd_vfs_open(int fd, sacd_vfs_ctx_t **out)
{
    *out = NULL;
    sacd_vfs_ctx_t *ctx = sa_mallocz(sizeof(*ctx));
    if (!ctx) return SACD_VFS_ERROR_MEMORY;
    if (mtx_init(&ctx->lock, mtx_plain) != thrd_success) {
        sa_free(ctx);
        return SACD_VFS_ERROR_MEMORY;
    }
    ctx->fd = fd;
    int r = _open_reader(fd, &ctx->reader);
    if (r != SACD_VFS_OK) goto fail;
    for (unsigned i = 0; i < 3; i++) ctx->toc[i] = (off_t)sacd_get_toc_offset(ctx->reader, i);

    int tracks = 0;
    for (int i = 0; i < 2; i++) {
        area_info_t *a = &ctx->areas[i];
        uint8_t n = 0;
        uint16_t channels = 0;
        a->unreadable = sacd_area_unreadable(ctx->reader, _channel_type(i));
        if (sacd_select_channel_type(ctx->reader, _channel_type(i)) != SACD_OK) continue;
        sacd_get_track_count(ctx->reader, &n);
        sacd_get_area_channel_count(ctx->reader, &channels);
        sacd_get_area_sample_frequency(ctx->reader, &a->sample_rate);
        sacd_get_area_frame_format_enum(ctx->reader, &a->frame_format);
        if (n == 0 || channels == 0 || channels > MAX_CHANNEL_COUNT || a->sample_rate != SACD_SAMPLING_FREQUENCY)
            continue;
        a->id3_cache = sa_calloc(n, sizeof(id3_cache_entry_t));
        if (!a->id3_cache) {
            r = SACD_VFS_ERROR_MEMORY;
            goto fail;
        }
        a->channel_count = channels;
        a->track_count = n;
        tracks += n;
    }
    if (!tracks) {
        r = SACD_VFS_ERROR_FORMAT;
        goto fail;
    }
    *out = ctx;
    return SACD_VFS_OK;
fail:
    sacd_vfs_close(ctx);
    return r;
}

void sacd_vfs_close(sacd_vfs_ctx_t *ctx)
{
    if (!ctx) return;
    for (int i = 0; i < 2; i++) {
        for (int t = 0; ctx->areas[i].id3_cache && t < ctx->areas[i].track_count; t++)
            sa_free(ctx->areas[i].id3_cache[t].data);
        sa_free(ctx->areas[i].id3_cache);
    }
    if (ctx->reader) sacd_destroy(ctx->reader);
    mtx_destroy(&ctx->lock);
    sa_free(ctx);
}

/* =============================================================================
 * What the disc says
 * ===========================================================================*/

static void _copy_text(char *out, size_t size, sacd_t *reader, album_text_type_t type)
{
    const char *t = NULL;
    out[0] = '\0';
    if (sacd_get_album_text(reader, 1, type, &t) != SACD_OK || !t || !t[0])
        if (sacd_get_disc_text(reader, 1, type, &t) != SACD_OK) t = NULL;
    if (t) sa_utf8_strlcpy(out, t, size);
}

void sacd_vfs_get_album(sacd_vfs_ctx_t *ctx, char *title, size_t title_size, char *artist, size_t artist_size,
                        int *set_number, int *set_size)
{
    uint16_t number = 0, size = 0;
    mtx_lock(&ctx->lock);
    _copy_text(title, title_size, ctx->reader, ALBUM_TEXT_TYPE_TITLE);
    _copy_text(artist, artist_size, ctx->reader, ALBUM_TEXT_TYPE_ARTIST);
    if (sacd_get_disc_sequence_num(ctx->reader, &number) != SACD_OK) number = 0;
    if (sacd_get_album_disc_count(ctx->reader, &size) != SACD_OK) size = 0;
    mtx_unlock(&ctx->lock);
    *set_number = number;
    *set_size = size;
}

int sacd_vfs_track_count(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area)
{
    return ctx->areas[area].track_count;
}

bool sacd_vfs_area_unreadable(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area)
{
    return ctx->areas[area].unreadable;
}

int sacd_vfs_track_name(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track, char *name, size_t size)
{
    char title[SACD_VFS_MAX_FILENAME];
    const char *t = NULL;
    if (track < 1 || track > ctx->areas[area].track_count) return SACD_VFS_ERROR_NOT_FOUND;
    mtx_lock(&ctx->lock);
    sacd_select_channel_type(ctx->reader, _channel_type(area));
    if (sacd_get_track_text(ctx->reader, (uint8_t)track, 1, TRACK_TYPE_TITLE, &t) == SACD_OK && t && t[0]) {
        /* room for "NNN. " and ".dsf", so that a long title never loses the extension */
        sa_utf8_strlcpy(title, t, sizeof(title) - (track > 99 ? 9 : 8));
        sa_sanitize_filename(title, sizeof(title));
    } else {
        snprintf(title, sizeof(title), "Track %02d", track);
    }
    mtx_unlock(&ctx->lock);
    int n = snprintf(name, size, "%02d. %s.dsf", track, title);
    return n > 0 && (size_t)n < size ? SACD_VFS_OK : SACD_VFS_ERROR_NOT_FOUND;
}

int sacd_vfs_find_track(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, const char *name)
{
    char real[SACD_VFS_MAX_FILENAME];
    int track = 0;
    for (const char *c = name; *c >= '0' && *c <= '9' && track < 1000; c++) track = track * 10 + (*c - '0');
    if (sacd_vfs_track_name(ctx, area, track, real, sizeof(real)) != SACD_VFS_OK || strcmp(real, name))
        return SACD_VFS_ERROR_NOT_FOUND;
    return track;
}

/* The tag of a track, with the layout and tags.txt applied, in buf[SACD_ID3_TAG_CAP] */
static int _render_tag(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                       const sacd_vfs_tagging_t *tagging, uint8_t *buf, size_t *size)
{
    id3_cache_entry_t *cache = &ctx->areas[area].id3_cache[track - 1];
    int r = SACD_VFS_OK;
    mtx_lock(&ctx->lock);
    if (cache->data) {
        memcpy(buf, cache->data, cache->size);
        *size = cache->size;
    } else {
        sacd_select_channel_type(ctx->reader, _channel_type(area));
        int n = sacd_id3_tag_render(ctx->reader, buf, SACD_ID3_TAG_CAP, (uint8_t)track);
        if (n <= 0) r = SACD_VFS_ERROR_MEMORY;
        else {
            *size = (size_t)n;
            cache->data = sa_malloc(*size);
            if (cache->data) {
                memcpy(cache->data, buf, *size);
                cache->size = *size;
            }
        }
    }
    mtx_unlock(&ctx->lock);
    if (r == SACD_VFS_OK) *size = sacd_tags_apply(tagging, track, buf, *size);
    return r;
}

/* Frame range of a track and the size of its DSF audio data */
static int _track_frames(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                         uint32_t *start, uint32_t *count, uint64_t *audio_size)
{
    if (track < 1 || track > ctx->areas[area].track_count) return SACD_VFS_ERROR_NOT_FOUND;
    *start = *count = 0;
    mtx_lock(&ctx->lock);
    sacd_select_channel_type(ctx->reader, _channel_type(area));
    int r = sacd_get_track_frame_length(ctx->reader, (uint8_t)track, count);
    if (r == SACD_OK) r = sacd_get_track_index_start(ctx->reader, (uint8_t)track, 1, start);
    mtx_unlock(&ctx->lock);
    if (r != SACD_OK) return SACD_VFS_ERROR_FORMAT;
    uint64_t per_channel = (uint64_t)*count * SACD_FRAME_SIZE_64;
    uint64_t blocks = (per_channel + DSF_BLOCK_SIZE_PER_CHANNEL - 1) / DSF_BLOCK_SIZE_PER_CHANNEL;
    *audio_size = blocks * DSF_BLOCK_SIZE_PER_CHANNEL * ctx->areas[area].channel_count;
    return SACD_VFS_OK;
}

int sacd_vfs_track_size(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                        const sacd_vfs_tagging_t *tagging, uint64_t *size)
{
    uint8_t tag[SACD_ID3_TAG_CAP];
    size_t tag_size;
    uint32_t start, count;
    uint64_t audio_size;
    int r = _track_frames(ctx, area, track, &start, &count, &audio_size);
    if (r == SACD_VFS_OK) r = _render_tag(ctx, area, track, tagging, tag, &tag_size);
    if (r == SACD_VFS_OK) *size = DSF_HEADER_SIZE + audio_size + tag_size;
    return r;
}

/* =============================================================================
 * File Operations
 * ===========================================================================*/

static void _put_le(uint8_t **p, uint64_t v, int bytes)
{
    while (bytes--) { *(*p)++ = (uint8_t)v; v >>= 8; }
}

static void _generate_dsf_header(sacd_vfs_file_t *f, uint32_t sample_rate, uint64_t audio_size)
{
    /* DSF channel type: 2 = stereo, 6 = 5 channels, 7 = 5.1 (an SACD has no other) */
    static const uint8_t channel_types[] = { 2, 1, 2, 3, 4, 6, 7 };
    uint8_t *p = f->dsf_header;

    memcpy(p, "DSD ", 4); p += 4;
    _put_le(&p, DSF_DSD_CHUNK_SIZE, 8);
    _put_le(&p, f->total_size, 8);
    _put_le(&p, f->metadata_offset, 8);

    memcpy(p, "fmt ", 4); p += 4;
    _put_le(&p, DSF_FMT_CHUNK_SIZE, 8);
    _put_le(&p, 1, 4);                                      /* format version */
    _put_le(&p, 0, 4);                                      /* format ID: DSD raw */
    _put_le(&p, channel_types[f->channel_count], 4);
    _put_le(&p, f->channel_count, 4);
    _put_le(&p, sample_rate, 4);
    _put_le(&p, 1, 4);                                      /* bits per sample */
    _put_le(&p, (uint64_t)(f->end_frame - f->start_frame) * SACD_FRAME_SIZE_64 * 8, 8);     /* per channel */
    _put_le(&p, DSF_BLOCK_SIZE_PER_CHANNEL, 4);
    _put_le(&p, 0, 4);

    memcpy(p, "data", 4); p += 4;
    _put_le(&p, DSF_DATA_CHUNK_HEADER_SIZE + audio_size, 8);
}

int sacd_vfs_file_open(sacd_vfs_ctx_t *ctx, sacd_vfs_area_t area, int track,
                       const sacd_vfs_tagging_t *tagging, const char *name, sacd_vfs_file_t **file)
{
    uint8_t tag[SACD_ID3_TAG_CAP];
    uint32_t start, count;
    uint64_t audio_size;
    *file = NULL;
    int r = _track_frames(ctx, area, track, &start, &count, &audio_size);
    if (r != SACD_VFS_OK) return r;
    sacd_vfs_file_t *f = sa_mallocz(sizeof(*f));
    if (!f) return SACD_VFS_ERROR_MEMORY;
    f->ctx = ctx;
    f->track = track;
    f->channel_count = ctx->areas[area].channel_count;
    f->frame_format = ctx->areas[area].frame_format;
    f->start_frame = f->current_frame = start;
    f->end_frame = start + count;

    /* Each open file gets its own reader to avoid race conditions when several files are read
     * simultaneously. */
    r = _open_reader(ctx->fd, &f->reader);
    if (r == SACD_VFS_OK && sacd_select_channel_type(f->reader, _channel_type(area)) != SACD_OK)
        r = SACD_VFS_ERROR_FORMAT;
    if (r == SACD_VFS_OK) r = _render_tag(ctx, area, track, tagging, tag, &f->id3_size);
    if (r == SACD_VFS_OK) {
        f->name = sa_strdup(name);
        f->id3 = sa_malloc(f->id3_size);
        if (!f->name || !f->id3) r = SACD_VFS_ERROR_MEMORY;
    }
    if (r == SACD_VFS_OK && f->frame_format == FRAME_FORMAT_DST &&
        dst_decoder_init(&f->dst_decoder, (int)f->channel_count, SACD_SAMPLING_FREQUENCY))
        r = SACD_VFS_ERROR_MEMORY;
    if (r != SACD_VFS_OK) {
        sacd_vfs_file_close(f);
        return r;
    }
    memcpy(f->id3, tag, f->id3_size);
    f->metadata_offset = DSF_HEADER_SIZE + audio_size;
    f->total_size = f->metadata_offset + f->id3_size;
    f->position = DSF_HEADER_SIZE;
    _generate_dsf_header(f, ctx->areas[area].sample_rate, audio_size);
    *file = f;
    return SACD_VFS_OK;
}

void sacd_vfs_file_close(sacd_vfs_file_t *file)
{
    if (!file) return;
    if (file->dst_decoder) dst_decoder_close(file->dst_decoder);
    if (file->reader) sacd_destroy(file->reader);
    sa_free(file->id3);
    sa_free(file->name);
    sa_free(file);
}

/* =============================================================================
 * Audio
 * ===========================================================================*/

/* Frames in a row that may be silence because of read errors: one second. A bad spot is shorter; more
 * means that the audio can't be read, though the table of contents still can (some cache holds it). */
#define MAX_UNREADABLE_RUN 75

/* The DSD data of a frame: SACD_FRAME_SIZE_64 bytes per channel, interleaved by byte, MSB first.
 *
 * sacd-iso-vfs: a frame that is damaged (can't be found, read or decoded) becomes one frame of DSD
 * silence, so everything after it stays at the right position. But only a damaged one: while the
 * image can't be read, is still being written or ends before the frame, the result is an I/O error. */
static int _load_frame(sacd_vfs_file_t *file, uint32_t frame, const uint8_t **data, bool *patched)
{
    const int want = (int)(SACD_FRAME_SIZE_64 * file->channel_count);
    const char *why = NULL;

    (void)sacd_take_read_failure(file->reader);
    for (int attempt = 0; ; attempt++) {
        uint32_t frames = 1;
        uint16_t size = 0;
        int r = sacd_get_sound_data(file->reader, file->frame_buffer, frame, &frames, &size);
        if (r != SACD_OK || frames != 1) {
            why = "unreadable";
        } else if (file->frame_format != FRAME_FORMAT_DST) {
            *data = file->frame_buffer;
            if (size == want) break;
            why = "incomplete";
        } else {
            int decoded = 0;
            *data = file->dsd_buffer;
            if (dst_decoder_decode(file->dst_decoder, file->frame_buffer, size, file->dsd_buffer, &decoded) == 0 &&
                decoded == want)
                break;
            why = "failed to decode (DST)";
        }
        sacd_read_failure_t failure = sacd_take_read_failure(file->reader);
        if (failure == SACD_READ_PAST_END) return SACD_VFS_ERROR_IO;        /* a copy that was cut off */
        if (failure != SACD_READ_ERROR) goto silence;
        if (!sacd_vfs_readable(file->ctx)) return SACD_VFS_ERROR_IO;
        if (attempt == 1 || file->unreadable_run > 0) {     /* once more: it may have been away for a moment */
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (file->unreadable_run == 0) file->unreadable_since = now.tv_sec;
            if (file->unreadable_run >= MAX_UNREADABLE_RUN ||
                (file->unreadable_run >= 5 && now.tv_sec - file->unreadable_since > 10))    /* a slow failure */
                return SACD_VFS_ERROR_IO;
            file->unreadable_run++;
            *patched = true;
            goto silence;
        }
    }
    file->unreadable_run = 0;
    return SACD_VFS_OK;

silence:
    if (!_image_complete(file->ctx)) return SACD_VFS_ERROR_IO;

    if (file->bad_frames++ < 5)
        sa_log(NULL, SA_LOG_WARNING, "sacd-iso-vfs: %s: frame %u %s, replaced by 1 frame of silence%s\n",
               file->name, frame - file->start_frame, why, file->bad_frames == 5 ? " (more not logged)" : "");
    memset(file->dsd_buffer, 0x69, (size_t)want);       /* the DSD idle pattern */
    *data = file->dsd_buffer;
    return SACD_VFS_OK;
}

/**
 * @brief Transform DSD frame data for DSF output
 *
 * Accumulates frame data into per-channel buffers and outputs complete 4096-byte blocks to the
 * transform buffer. DSF requires continuous DSD data with padding only at the very end of the file.
 * Partial data remains in channel_buffers for the next frame.
 *
 * Input format (SACD byte-interleaved): [L0][R0][L1][R1][L2][R2]..., MSB first; DSF is LSB first.
 */
static void _transform_dsd_frame(sacd_vfs_file_t *file, const uint8_t *src)
{
    uint32_t channel_count = file->channel_count;
    size_t output_pos = 0;

    for (size_t i = 0; i < SACD_FRAME_SIZE_64; i++) {
        for (uint32_t ch = 0; ch < channel_count; ch++)
            file->channel_buffers[ch][file->bytes_buffered] = ff_reverse[*src++];
        if (++file->bytes_buffered == DSF_BLOCK_SIZE_PER_CHANNEL) {
            for (uint32_t ch = 0; ch < channel_count; ch++, output_pos += DSF_BLOCK_SIZE_PER_CHANNEL)
                memcpy(&file->transform_buffer[output_pos], file->channel_buffers[ch], DSF_BLOCK_SIZE_PER_CHANNEL);
            file->bytes_buffered = 0;
        }
    }
    file->transform_buffer_pos = 0;
    file->transform_buffer_len = output_pos;
}

/** The last, partial block group: padded with zeros */
static void _flush_block_buffers(sacd_vfs_file_t *file)
{
    size_t pad = DSF_BLOCK_SIZE_PER_CHANNEL - file->bytes_buffered;
    for (uint32_t ch = 0; ch < file->channel_count; ch++) {
        uint8_t *block = &file->transform_buffer[ch * DSF_BLOCK_SIZE_PER_CHANNEL];
        memcpy(block, file->channel_buffers[ch], file->bytes_buffered);
        memset(block + file->bytes_buffered, 0, pad);
    }
    file->transform_buffer_pos = 0;
    file->transform_buffer_len = (size_t)DSF_BLOCK_SIZE_PER_CHANNEL * file->channel_count;
    file->bytes_buffered = 0;
}

/* Position the audio state at a file offset inside the audio data.
 *
 * SACD frames are 4704 bytes/channel, DSF blocks are 4096 bytes. GCD(4704, 4096) = 32, so frame and
 * block boundaries only align every 128 frames = 147 blocks. All frames can be decoded on their own:
 * go to the aligned boundary before the target and skip the output up to it. */
static void _seek_audio(sacd_vfs_file_t *file, uint64_t position)
{
    enum { ALIGNED_FRAMES = 128, ALIGNED_BLOCKS = ALIGNED_FRAMES * SACD_FRAME_SIZE_64 / DSF_BLOCK_SIZE_PER_CHANNEL };
    uint64_t audio_offset = position - DSF_HEADER_SIZE;
    uint64_t aligned_size = (uint64_t)ALIGNED_BLOCKS * DSF_BLOCK_SIZE_PER_CHANNEL * file->channel_count;
    uint64_t group = audio_offset / aligned_size;

    file->position = position;
    file->transform_buffer_pos = file->transform_buffer_len = 0;
    file->bytes_buffered = 0;
    file->unreadable_run = 0;
    file->current_frame = file->start_frame + (uint32_t)(group * ALIGNED_FRAMES);
    file->seek_skip_bytes = (size_t)(audio_offset - group * aligned_size);
}

static int _read_audio(sacd_vfs_file_t *file, uint8_t *buffer, size_t size, bool *patched)
{
    while (size > 0) {
        if (file->transform_buffer_pos < file->transform_buffer_len) {
            size_t n = file->transform_buffer_len - file->transform_buffer_pos;
            if (file->seek_skip_bytes > 0) {        /* after a seek: up to the target */
                if (n > file->seek_skip_bytes) n = file->seek_skip_bytes;
                file->seek_skip_bytes -= n;
                file->transform_buffer_pos += n;
                continue;
            }
            if (n > size) n = size;
            memcpy(buffer, file->transform_buffer + file->transform_buffer_pos, n);
            file->transform_buffer_pos += n;
            file->position += n;
            buffer += n;
            size -= n;
            continue;
        }
        if (file->current_frame >= file->end_frame) {
            if (file->bytes_buffered == 0) return SACD_VFS_ERROR_FORMAT;    /* can't happen: the sizes match */
            _flush_block_buffers(file);
            continue;
        }
        const uint8_t *data;
        int r = _load_frame(file, file->current_frame, &data, patched);
        if (r != SACD_VFS_OK) return r;
        file->current_frame++;
        _transform_dsd_frame(file, data);
    }
    return SACD_VFS_OK;
}

int sacd_vfs_file_read(sacd_vfs_file_t *file, uint8_t *buffer, size_t size, uint64_t offset,
                       size_t *bytes_read, bool *patched)
{
    size_t total = 0;
    *bytes_read = 0;
    if (offset >= file->total_size) return SACD_VFS_OK;
    if (size > file->total_size - offset) size = (size_t)(file->total_size - offset);

    while (total < size) {
        uint64_t pos = offset + total;
        size_t n = size - total;
        if (pos < DSF_HEADER_SIZE) {
            if (n > DSF_HEADER_SIZE - pos) n = (size_t)(DSF_HEADER_SIZE - pos);
            memcpy(buffer + total, file->dsf_header + pos, n);
        } else if (pos < file->metadata_offset) {
            if (n > file->metadata_offset - pos) n = (size_t)(file->metadata_offset - pos);
            if (pos != file->position) _seek_audio(file, pos);
            int r = _read_audio(file, buffer + total, n, patched);
            if (r != SACD_VFS_OK) {
                *bytes_read = (size_t)(file->position - offset);    /* what came before the error */
                return *bytes_read > 0 ? SACD_VFS_OK : r;
            }
        } else {
            memcpy(buffer + total, file->id3 + (pos - file->metadata_offset), n);
        }
        total += n;
    }
    *bytes_read = total;
    return SACD_VFS_OK;
}
