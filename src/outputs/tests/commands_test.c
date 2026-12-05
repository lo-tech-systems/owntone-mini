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

// Checks the timed synchronous command with real threads and no daemon: a
// command the loop never takes up times out and is never run, one a running
// loop takes up returns its value, and one the loop has started and is still
// waiting on events for is waited for to its end rather than timed out. The
// logger and the mutex helper are replaced by the stubs below. The program is
// listed under check_PROGRAMS and TESTS in src/Makefile.am, so "make check"
// builds and runs it.
//
// Exits 0 when every case passes, 1 otherwise.

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <event2/event.h>
#include <event2/thread.h>

#include "../../commands.h"
#include "../../misc.h"

static int cases_run;
static int cases_failed;

static const char *cur_name;
static bool cur_failed;

#define CHECK(cond) \
  do { \
    if (!(cond)) \
      { \
	printf("FAIL %s: line %d: %s\n", cur_name, __LINE__, #cond); \
	cur_failed = true; \
      } \
  } while (0)

static void
case_begin(const char *name)
{
  cur_name = name;
  cur_failed = false;
}

static void
case_end(void)
{
  cases_run++;
  if (cur_failed)
    cases_failed++;
}


/* ------------------------------- Stubs ------------------------------------ */

void
DPRINTF(int severity, int domain, const char *fmt, ...)
{
}

int
mutex_init(pthread_mutex_t *mutex)
{
  pthread_mutexattr_t attr;
  int err;

  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
  err = pthread_mutex_init(mutex, &attr);
  pthread_mutexattr_destroy(&attr);
  return err;
}


// The commands code aborts through these on an impossible failure
void
log_fatal_err(int domain, const char *func, int line, int err)
{
  printf("fatal: %s line %d: %d\n", func, line, err);
  abort();
}

void
log_fatal_null(int domain, const char *func, int line)
{
  printf("fatal: %s line %d: null\n", func, line);
  abort();
}

/* ------------------------------ Helpers ----------------------------------- */

static long
elapsed_ms(const struct timespec *since)
{
  struct timespec now;

  clock_gettime(CLOCK_MONOTONIC, &now);
  return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

static int func_called;
static struct commands_base *cmdbase;
static struct event_base *evbase;

static enum command_state
set_flag(void *arg, int *retval)
{
  func_called++;
  *retval = 42;
  return COMMAND_END;
}

// Takes 300 ms to finish: pending until a timer ends it
static void
finish_cb(evutil_socket_t fd, short what, void *arg)
{
  commands_exec_end(cmdbase, 7);
}

static enum command_state
wait_for_timer(void *arg, int *retval)
{
  struct timeval tv = { 0, 300000 };
  struct event *ev;

  func_called++;
  ev = evtimer_new(evbase, finish_cb, NULL);
  evtimer_add(ev, &tv);

  // One event to wait for
  *retval = 1;
  return COMMAND_PENDING;
}

static void *
loop_thread(void *arg)
{
  event_base_dispatch(evbase);
  return NULL;
}

static void
loop_stop_cb(evutil_socket_t fd, short what, void *arg)
{
  event_base_loopbreak(evbase);
}


/* -------------------------------- Cases ----------------------------------- */

int
main(void)
{
  struct timespec t0;
  struct timeval tv;
  pthread_t tid;
  int ret = 0;
  int rc;

  evthread_use_pthreads();
  evbase = event_base_new();
  cmdbase = commands_base_new(evbase, NULL);
  if (!evbase || !cmdbase)
    {
      printf("could not set up the event base\n");
      return 1;
    }

  // (a) No loop running: the call times out, func is never run, and the loop
  // is healthy afterwards
  case_begin("times out when the loop does not run");
  clock_gettime(CLOCK_MONOTONIC, &t0);
  rc = commands_exec_sync_timed(cmdbase, set_flag, NULL, NULL, 100, &ret);
  CHECK(rc == COMMANDS_SYNC_TIMEOUT);
  CHECK(elapsed_ms(&t0) >= 90 && elapsed_ms(&t0) < 500);
  CHECK(func_called == 0);
  case_end();

  // The loop now comes to the abandoned command: it frees it and does not run it
  case_begin("the loop skips an abandoned command");
  event_base_loop(evbase, EVLOOP_NONBLOCK);
  CHECK(func_called == 0);
  case_end();

  // (b) A loop running in another thread takes the command up
  case_begin("a running loop returns the value");
  pthread_create(&tid, NULL, loop_thread, NULL);
  ret = 0;
  rc = commands_exec_sync_timed(cmdbase, set_flag, NULL, NULL, 2000, &ret);
  CHECK(rc == 0);
  CHECK(ret == 42);
  CHECK(func_called == 1);
  case_end();

  // (c) A command waiting for its events is waited for, not timed out
  case_begin("a started command is waited for");
  clock_gettime(CLOCK_MONOTONIC, &t0);
  ret = 0;
  rc = commands_exec_sync_timed(cmdbase, wait_for_timer, NULL, NULL, 100, &ret);
  CHECK(rc == 0);
  CHECK(ret == 7);
  CHECK(func_called == 2);
  CHECK(elapsed_ms(&t0) >= 250 && elapsed_ms(&t0) < 2000);
  case_end();

  // The untimed call still works alongside
  case_begin("an untimed call still completes");
  CHECK(commands_exec_sync(cmdbase, set_flag, NULL, NULL) == 42);
  case_end();

  tv.tv_sec = 0;
  tv.tv_usec = 1000;
  event_base_once(evbase, -1, EV_TIMEOUT, loop_stop_cb, NULL, &tv);
  pthread_join(tid, NULL);

  commands_base_free(cmdbase);
  event_base_free(evbase);

  printf("%d cases, %d failed\n", cases_run, cases_failed);
  return cases_failed ? 1 : 0;
}
