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

// Checks the settings file writer and loader with no daemon and no framework.
// "make check" builds and runs it; it needs json-c.
//
// Exits 0 when every case passes, 1 otherwise.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../settings_file.h"

static int cases_run;
static int cases_failed;

static void
check(const char *what, int ok)
{
  cases_run++;
  if (!ok)
    {
      cases_failed++;
      printf("FAIL %s\n", what);
    }
}

static int
exists(const char *path)
{
  struct stat sb;

  return stat(path, &sb) == 0;
}

static int
mode_of(const char *path)
{
  struct stat sb;

  if (stat(path, &sb) < 0)
    return -1;
  return sb.st_mode & 0777;
}

// The value of "a" in the file, or -1 when it does not parse
static int
a_of(const char *path)
{
  json_object *obj = json_object_from_file(path);
  json_object *a;
  int ret = -1;

  if (!obj)
    return -1;
  if (json_object_object_get_ex(obj, "a", &a))
    ret = json_object_get_int(a);
  json_object_put(obj);
  return ret;
}

static void
write_text(const char *path, const char *text)
{
  FILE *f = fopen(path, "w");

  if (f)
    {
      fputs(text, f);
      fclose(f);
    }
}

int
main(void)
{
  char dir[256];
  char path[300];
  char bak[310];
  char tmp[310];
  char bad[300];
  char dst[300];
  char missing[320];
  char newdir[300];
  char newpath[320];
  const char *base = getenv("TMPDIR");
  int bak_errno = 0;
  bool from_backup;
  json_object *obj;
  int ret;

  snprintf(dir, sizeof(dir), "%s/settings_file_test.XXXXXX", base ? base : "/tmp");
  if (!mkdtemp(dir))
    {
      perror("mkdtemp");
      return 1;
    }

  snprintf(path, sizeof(path), "%s/s.json", dir);
  snprintf(bak, sizeof(bak), "%s.bak", path);
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);

  // 1. First write: the file, the right mode, no backup, no tmp
  ret = settings_file_write(path, "{\"a\":1}", 7, &bak_errno);
  check("first write returns 0", ret == 0);
  check("first write parses", a_of(path) == 1);
  check("mode is 0640", mode_of(path) == 0640);
  check("no tmp left", !exists(tmp));
  check("no backup on the first write", !exists(bak));

  // 2. Second write: the previous content becomes the backup
  ret = settings_file_write(path, "{\"a\":2}", 7, &bak_errno);
  check("second write returns 0", ret == 0);
  check("file holds 2", a_of(path) == 2);
  check("backup holds 1", a_of(bak) == 1);
  check("backup mode is 0640", mode_of(bak) == 0640);
  check("no tmp after the second write", !exists(tmp));

  // A main file that does not parse does not replace the good backup
  check("truncate before a write", truncate(path, 0) == 0);
  ret = settings_file_write(path, "{\"a\":3}", 7, &bak_errno);
  check("write over a truncated file", ret == 0 && a_of(path) == 3);
  check("good backup kept", a_of(bak) == 1);
  settings_file_write(path, "{\"a\":2}", 7, NULL);
  check("backup follows again", a_of(bak) == 3);

  // 3. A truncated main file falls back to the backup
  check("truncate", truncate(path, 0) == 0);
  errno = 0;
  obj = settings_file_load(path, &from_backup);
  check("truncated: backup loaded", obj != NULL && from_backup);
  if (obj)
    json_object_put(obj);

  // 4. A missing main file falls back to the backup
  unlink(path);
  obj = settings_file_load(path, &from_backup);
  check("missing: backup loaded", obj != NULL && from_backup);
  if (obj)
    json_object_put(obj);

  // 5. Neither: NULL and ENOENT
  unlink(bak);
  errno = 0;
  obj = settings_file_load(path, &from_backup);
  check("neither: NULL", obj == NULL && !from_backup);
  check("neither: ENOENT", errno == ENOENT);

  // A main file that exists and does not parse, with no backup: EINVAL
  write_text(path, "{");
  errno = 0;
  obj = settings_file_load(path, &from_backup);
  check("unparsable alone: NULL", obj == NULL);
  check("unparsable alone: EINVAL", errno == EINVAL);
  unlink(path);

  // A good main file is not from the backup
  settings_file_write(path, "{\"a\":3}", 7, NULL);
  obj = settings_file_load(path, &from_backup);
  check("good file loads", obj != NULL && !from_backup);
  if (obj)
    json_object_put(obj);

  // 6. A directory that does not exist: -ENOENT and nothing created
  snprintf(missing, sizeof(missing), "%s/missing/s.json", dir);
  ret = settings_file_write(missing, "{}", 2, NULL);
  check("missing directory: -ENOENT", ret == -ENOENT);
  snprintf(newdir, sizeof(newdir), "%s/missing", dir);
  check("missing directory not created", !exists(newdir));

  // 7. Copying a file that does not parse
  snprintf(bad, sizeof(bad), "%s/bad.json", dir);
  snprintf(dst, sizeof(dst), "%s/dst.json", dir);
  write_text(bad, "{");
  ret = settings_file_copy(bad, dst);
  check("copy of a bad file: -EINVAL", ret == -EINVAL);
  check("copy of a bad file writes nothing", !exists(dst));

  // A good copy
  ret = settings_file_copy(path, dst);
  check("copy of a good file", ret == 0 && a_of(dst) == 3 && mode_of(dst) == 0640);
  ret = settings_file_copy(missing, dst);
  check("copy of a missing file: -ENOENT", ret == -ENOENT);

  // 8. Directory creation
  snprintf(newdir, sizeof(newdir), "%s/new", dir);
  snprintf(newpath, sizeof(newpath), "%s/new/s.json", dir);
  ret = settings_file_dir_ensure(newpath);
  check("dir_ensure creates", ret == 0 && exists(newdir));
  check("dir mode is 0750", mode_of(newdir) == 0750);
  check("dir_ensure again", settings_file_dir_ensure(newpath) == 0);

  // Clean up
  {
    char cmd[400];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (system(cmd) != 0)
      printf("note: could not remove %s\n", dir);
  }

  printf("%d cases, %d failed\n", cases_run, cases_failed);
  return cases_failed ? 1 : 0;
}
