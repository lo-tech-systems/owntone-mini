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

#ifndef __SDNOTIFY_H__
#define __SDNOTIFY_H__

#include <stdbool.h>
#include <stdint.h>

// Sends one state line ("READY=1", "WATCHDOG=1", "STOPPING=1") to the service
// manager's notification socket named by NOTIFY_SOCKET. Returns 0 when sent,
// 1 when there is no socket (not running under a service manager: a no-op),
// -1 on a send error (errno kept). Keeps no state, so any thread may call it.
int
sdnotify_send(const char *state);

// True when the service manager asked for watchdog pings: WATCHDOG_USEC is set
// and WATCHDOG_PID, if set, names this process. *usec receives the period.
bool
sdnotify_watchdog_wanted(uint64_t *usec);

#endif /* !__SDNOTIFY_H__ */
