/*
 * Copyright (C) 2026 James Pearce
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef __SETTINGS_FILE_H__
#define __SETTINGS_FILE_H__

#include <stdbool.h>
#include <stddef.h>
#include <json.h>

// File I/O for the settings file on a path. json-c and libc only, no logger:
// every function returns 0 or a negative errno, so the caller logs.

#define SETTINGS_FILE_MODE      0640
#define SETTINGS_DIR_MODE       0750
#define SETTINGS_FILE_BAK_EXT   ".bak"
#define SETTINGS_FILE_TMP_EXT   ".tmp"

// Writes data (len bytes, and a trailing newline) to path so that at every
// instant path and path.bak together hold at least one complete previous or
// new copy: tmp file and fsync, the current file (if it parses) hard-linked to
// .bak, rename, directory fsync. Mode SETTINGS_FILE_MODE. Returns 0, 1 when
// written but the .bak could not be refreshed (errno kept in *bak_errno if
// non-NULL), or -errno.
int
settings_file_write(const char *path, const char *data, size_t len, int *bak_errno);

// Parses path; if it is missing or does not parse, parses path.bak. Sets
// *from_backup. Returns NULL when neither parses (errno is that of the main
// file: ENOENT when it is missing, EINVAL when it exists but does not parse).
json_object *
settings_file_load(const char *path, bool *from_backup);

// Parses a file and, if it parses, writes it to path with
// settings_file_write(). For the legacy migration and the backup restore.
// Returns 0, -EINVAL when the source does not parse, or -errno.
int
settings_file_copy(const char *from, const char *to);

// Creates the parent directory of path with SETTINGS_DIR_MODE if it is
// missing (one level). Returns 0 (also when it exists) or -errno.
int
settings_file_dir_ensure(const char *path);

#endif /* !__SETTINGS_FILE_H__ */
