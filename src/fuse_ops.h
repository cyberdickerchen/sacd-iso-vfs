/*
 * This file is part of DSD-Nexus.
 * Copyright (c) 2026 Alexander Wichers
 * Modified in 2026 for sacd-iso-vfs by cyberdickerchen, see NOTICE.
 *
 * @brief SACD FUSE Operations - Header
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
#ifndef SACD_VFS_FUSE_OPS_H
#define SACD_VFS_FUSE_OPS_H

#define FUSE_USE_VERSION 312
#include <fuse3/fuse.h>

#include <libsacdvfs/sacd_overlay.h>

/** The operations; the overlay context is FUSE's private data (the last argument of fuse_new()). */
extern const struct fuse_operations sacd_fuse_ops;

#endif /* SACD_VFS_FUSE_OPS_H */
