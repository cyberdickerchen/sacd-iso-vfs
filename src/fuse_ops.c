/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD FUSE Operations - Implementation
 * FUSE callback implementations for the SACD overlay VFS. Read-only: there are no others.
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

#include <errno.h>
#include <fcntl.h>
#include <string.h>

static sacd_overlay_ctx_t *_ctx(void)
{
    return (sacd_overlay_ctx_t *)fuse_get_context()->private_data;
}

static int fuse_sacd_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
    (void)fi;
    return sacd_overlay_stat(_ctx(), path, stbuf);
}

typedef struct {
    void *buf;
    fuse_fill_dir_t filler;
} readdir_ctx_t;

static int _fill(const char *name, int is_dir, void *userdata)
{
    readdir_ctx_t *r = (readdir_ctx_t *)userdata;
    struct stat st = { .st_mode = is_dir < 0 ? 0 : is_dir ? S_IFDIR : S_IFREG };     /* only the type is used here */
    return r->filler(r->buf, name, &st, 0, 0);
}

static int fuse_sacd_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                             struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi; (void)flags;
    readdir_ctx_t r = { buf, filler };
    if (_fill(".", true, &r) || _fill("..", true, &r)) return -ENOMEM;
    return sacd_overlay_readdir(_ctx(), path, _fill, &r);
}

static int fuse_sacd_open(const char *path, struct fuse_file_info *fi)
{
    sacd_overlay_file_t *file;
    if ((fi->flags & O_ACCMODE) != O_RDONLY) return -EROFS;
    int r = sacd_overlay_open(_ctx(), path, &file);
    if (r) return r;
    fi->fh = (uint64_t)(uintptr_t)file;
    fi->direct_io = 1;                  /* no page cache: it is kept per name, not per open file */
    return 0;
}

static int fuse_sacd_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    (void)path;
    return sacd_overlay_read((sacd_overlay_file_t *)(uintptr_t)fi->fh, buf, size, (uint64_t)offset);
}

static int fuse_sacd_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    sacd_overlay_close((sacd_overlay_file_t *)(uintptr_t)fi->fh);
    return 0;
}

static void *fuse_sacd_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    /* else the kernel sends one lookup per folder at a time, and an ISO that is slow to open holds up
     * everything beside it */
    if (conn->capable & FUSE_CAP_PARALLEL_DIROPS) conn->want |= FUSE_CAP_PARALLEL_DIROPS;
    cfg->kernel_cache = 0;
    cfg->entry_timeout = 10.0;
    cfg->attr_timeout = 10.0;
    cfg->negative_timeout = 0;          /* never cache "not found": a folder that comes back must be found at once */
    return fuse_get_context()->private_data;
}

const struct fuse_operations sacd_fuse_ops = {
    .init       = fuse_sacd_init,
    .getattr    = fuse_sacd_getattr,
    .readdir    = fuse_sacd_readdir,
    .open       = fuse_sacd_open,
    .read       = fuse_sacd_read,
    .release    = fuse_sacd_release,
};
