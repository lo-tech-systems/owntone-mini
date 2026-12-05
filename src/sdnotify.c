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
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "sdnotify.h"

int
sdnotify_send(const char *state)
{
  struct sockaddr_un addr;
  const char *path;
  socklen_t addrlen;
  size_t len;
  ssize_t n;
  int saved;
  int fd;

  path = getenv("NOTIFY_SOCKET");
  if (!path || path[0] == '\0')
    return 1;

  len = strlen(path);
  if (len >= sizeof(addr.sun_path) || (path[0] != '/' && path[0] != '@'))
    {
      errno = EINVAL;
      return -1;
    }

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, len);

  // A leading '@' names a socket in the abstract namespace
  if (addr.sun_path[0] == '@')
    addr.sun_path[0] = '\0';

  addrlen = offsetof(struct sockaddr_un, sun_path) + len;

  fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;

  n = sendto(fd, state, strlen(state), MSG_NOSIGNAL, (struct sockaddr *)&addr, addrlen);
  saved = errno;
  close(fd);

  if (n < 0)
    {
      errno = saved;
      return -1;
    }

  return 0;
}

bool
sdnotify_watchdog_wanted(uint64_t *usec)
{
  const char *env;
  char *end;
  unsigned long long val;

  env = getenv("WATCHDOG_USEC");
  if (!env || env[0] == '\0')
    return false;

  errno = 0;
  val = strtoull(env, &end, 10);
  if (errno != 0 || *end != '\0' || val == 0)
    return false;

  // The manager names the process it expects pings from
  env = getenv("WATCHDOG_PID");
  if (env && env[0] != '\0')
    {
      unsigned long long pid = strtoull(env, &end, 10);

      if (*end != '\0' || (pid_t)pid != getpid())
	return false;
    }

  *usec = val;
  return true;
}
