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

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#ifndef _GNU_SOURCE
# define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "settings_file.h"

// Fills out with path + ext; 0 or -ENAMETOOLONG
static int
name_with_ext(char *out, size_t size, const char *path, const char *ext)
{
  int n = snprintf(out, size, "%s%s", path, ext);

  if (n < 0 || (size_t)n >= size)
    return -ENAMETOOLONG;
  return 0;
}

// The directory part of path into dir ("." when there is none)
static int
dir_of(char *dir, size_t size, const char *path)
{
  const char *slash = strrchr(path, '/');
  size_t len;

  if (!slash)
    {
      snprintf(dir, size, ".");
      return 0;
    }

  len = (slash == path) ? 1 : (size_t)(slash - path);
  if (len >= size)
    return -ENAMETOOLONG;

  memcpy(dir, path, len);
  dir[len] = '\0';
  return 0;
}

static int
write_all(int fd, const char *data, size_t len)
{
  ssize_t n;

  while (len > 0)
    {
      n = write(fd, data, len);
      if (n < 0)
	{
	  if (errno == EINTR)
	    continue;
	  return -errno;
	}
      data += n;
      len -= n;
    }
  return 0;
}

int
settings_file_write(const char *path, const char *data, size_t len, int *bak_errno)
{
  char tmp[PATH_MAX];
  char bak[PATH_MAX];
  char dir[PATH_MAX];
  json_object *current;
  int dirfd;
  int fd;
  int ret;
  int result = 0;

  if (bak_errno)
    *bak_errno = 0;

  if ((ret = name_with_ext(tmp, sizeof(tmp), path, SETTINGS_FILE_TMP_EXT)) < 0
      || (ret = name_with_ext(bak, sizeof(bak), path, SETTINGS_FILE_BAK_EXT)) < 0
      || (ret = dir_of(dir, sizeof(dir), path)) < 0)
    return ret;

  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, SETTINGS_FILE_MODE);
  if (fd < 0)
    return -errno;

  // The mode given to open() is masked by the umask, which differs before and
  // after the daemon detaches
  ret = 0;
  if (fchmod(fd, SETTINGS_FILE_MODE) < 0)
    ret = -errno;
  if (ret == 0)
    ret = write_all(fd, data, len);
  if (ret == 0)
    ret = write_all(fd, "\n", 1);
  if (ret == 0 && fsync(fd) < 0)
    ret = -errno;

  if (ret < 0)
    {
      close(fd);
      unlink(tmp);
      return ret;
    }

  if (close(fd) < 0)
    {
      ret = -errno;
      unlink(tmp);
      return ret;
    }

  // The current file becomes the backup by a hard link, so the backup is the
  // previous complete file at every instant and there is no window with no
  // file. A current file that does not parse (or is missing) is not a copy
  // worth keeping: the existing backup stays.
  current = json_object_from_file(path);
  if (current)
    {
      json_object_put(current);

      if (unlink(bak) < 0 && errno != ENOENT)
	{
	  result = 1;
	  if (bak_errno)
	    *bak_errno = errno;
	}
      else if (link(path, bak) < 0)
	{
	  result = 1;
	  if (bak_errno)
	    *bak_errno = errno;
	}
    }

  if (rename(tmp, path) < 0)
    {
      ret = -errno;
      unlink(tmp);
      return ret;
    }

  dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dirfd >= 0)
    {
      fsync(dirfd);
      close(dirfd);
    }

  return result;
}

json_object *
settings_file_load(const char *path, bool *from_backup)
{
  char bak[PATH_MAX];
  struct stat sb;
  json_object *jsonobj;
  int main_errno;

  *from_backup = false;

  jsonobj = json_object_from_file(path);
  if (jsonobj)
    return jsonobj;

  main_errno = (stat(path, &sb) == 0) ? EINVAL : ENOENT;

  if (name_with_ext(bak, sizeof(bak), path, SETTINGS_FILE_BAK_EXT) == 0)
    {
      jsonobj = json_object_from_file(bak);
      if (jsonobj)
	{
	  *from_backup = true;
	  return jsonobj;
	}
    }

  errno = main_errno;
  return NULL;
}

int
settings_file_copy(const char *from, const char *to)
{
  json_object *jsonobj;
  const char *json;
  int bak_errno;
  int ret;

  jsonobj = json_object_from_file(from);
  if (!jsonobj)
    return (access(from, F_OK) == 0) ? -EINVAL : -ENOENT;

  json = json_object_to_json_string_ext(jsonobj, JSON_C_TO_STRING_PRETTY);
  ret = settings_file_write(to, json, strlen(json), &bak_errno);

  json_object_put(jsonobj);
  return (ret < 0) ? ret : 0;
}

int
settings_file_dir_ensure(const char *path)
{
  char dir[PATH_MAX];
  int ret;

  if ((ret = dir_of(dir, sizeof(dir), path)) < 0)
    return ret;

  if (mkdir(dir, SETTINGS_DIR_MODE) < 0)
    return (errno == EEXIST) ? 0 : -errno;

  // The mode given to mkdir() is masked by the umask
  if (chmod(dir, SETTINGS_DIR_MODE) < 0)
    return -errno;

  return 0;
}
