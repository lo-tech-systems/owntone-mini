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

// Checks the checkpoint ring that bounds the age of a queued byte, with no
// daemon and no framework. From the top of the source tree:
//
//   cc -std=gnu11 -Wall -Wextra -Werror -o /tmp/queue_age_test src/outputs/tests/queue_age_test.c
//   /tmp/queue_age_test
//
// Exits 0 when every case passes, 1 otherwise. Also run by "make check".

#include <stdint.h>
#include <stdio.h>

#include "../queue_age.h"

static int cases_run;
static int cases_failed;

static void
check(const char *what, uint64_t got, uint64_t want)
{
  cases_run++;
  if (got != want)
    {
      cases_failed++;
      printf("FAIL %s: got %llu, want %llu\n", what, (unsigned long long)got, (unsigned long long)want);
    }
}

#define note(q, d, t) queue_age_note(&qa, (q), (d), (t))
#define age(d, t) queue_age_ms(&qa, (d), (t))

// Row 1: nothing queued
static void
test_empty(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  check("1 empty age", age(0, 1000), 0);
  check("1 empty count", qa.count, 0);
}

// Row 2: a note when everything queued has already been drained
static void
test_note_nothing_queued(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  note(100, 100, 0);
  check("2 count", qa.count, 0);
  check("2 age", age(100, 500), 0);
}

// Row 3: one write
static void
test_one_write(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  note(100, 0, 0);
  check("3 count", qa.count, 1);
  check("3 age", age(0, 500), 500);
}

// Row 4: a second write inside the interval writes no checkpoint
static void
test_within_interval(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  note(100, 0, 0);
  note(200, 0, 100);
  check("4 count", qa.count, 1);
  check("4 bytes", qa.cp[0].bytes, 100);
  check("4 age", age(0, 300), 300);
}

// Rows 5 to 8, which continue from one another: one checkpoint per interval,
// the head passing a checkpoint, a full drain, a requeue after the drain
static void
test_interval_drain_requeue(void)
{
  struct queue_age qa;
  int k;

  queue_age_init(&qa);
  for (k = 0; k <= 10; k++)
    note(100 * (k + 1), 0, 100 * k);

  check("5 count", qa.count, 4);
  check("5 at0", qa.cp[0].at_ms, 0);
  check("5 at1", qa.cp[1].at_ms, 300);
  check("5 at2", qa.cp[2].at_ms, 600);
  check("5 at3", qa.cp[3].at_ms, 900);
  check("5 bytes0", qa.cp[0].bytes, 100);
  check("5 bytes1", qa.cp[1].bytes, 400);
  check("5 bytes2", qa.cp[2].bytes, 700);
  check("5 bytes3", qa.cp[3].bytes, 1000);
  check("5 age", age(0, 1000), 1000);

  check("6 age", age(100, 1000), 700);
  check("6 count", qa.count, 3);
  check("6 head bytes", qa.cp[qa.head].bytes, 400);
  check("6 head at", qa.cp[qa.head].at_ms, 300);

  check("7 age", age(1100, 1000), 0);
  check("7 count", qa.count, 0);

  note(1200, 1100, 5000);
  check("8 count", qa.count, 1);
  check("8 head bytes", qa.cp[qa.head].bytes, 1200);
  check("8 head at", qa.cp[qa.head].at_ms, 5000);
  check("8 age", age(1100, 5100), 100);
}

// Rows 9 and 10, which continue from one another: a full ring keeps its
// oldest checkpoint, then the head passes five and a new one wraps
static void
test_full_ring(void)
{
  struct queue_age qa;
  int k;

  queue_age_init(&qa);
  for (k = 0; k < 32; k++)
    note(100 * (k + 1), 0, 250 * k);
  check("9 count before", qa.count, 32);

  note(3300, 0, 8000);
  check("9 count after", qa.count, 32);
  check("9 newest bytes", qa.cp[31].bytes, 3200);
  check("9 newest at", qa.cp[31].at_ms, 7750);
  check("9 age", age(0, 8000), 8000);

  note(3300, 500, 8000);
  check("10 head", qa.head, 5);
  check("10 count", qa.count, 28);
  check("10 wrapped bytes", qa.cp[0].bytes, 3300);
  check("10 wrapped at", qa.cp[0].at_ms, 8000);
  check("10 age", age(500, 8000), 6750);
}

// Row 11: a clock that is behind the checkpoint reads 0
static void
test_clock_behind(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  note(100, 0, 1000);
  check("11 age", age(0, 900), 0);
}

// Row 12: bytes queued inside an interval are not covered until the next note
static void
test_head_not_covered(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  note(100, 0, 0);
  note(200, 0, 100);
  check("12 first age", age(100, 150), 0);
  check("12 first count", qa.count, 0);

  note(300, 100, 250);
  check("12 count", qa.count, 1);
  check("12 head bytes", qa.cp[qa.head].bytes, 300);
  check("12 head at", qa.cp[qa.head].at_ms, 250);
  check("12 second age", age(100, 400), 150);
}

// Row 13: the ring wraps from a high head index
static void
test_wrap_from_high_head(void)
{
  struct queue_age qa;

  queue_age_init(&qa);
  qa.head = 31;
  note(100, 0, 0);
  note(200, 0, 250);
  check("13 count", qa.count, 2);
  check("13 index 31", qa.cp[31].bytes, 100);
  check("13 index 0", qa.cp[0].bytes, 200);
  check("13 age", age(100, 500), 250);
  check("13 head", qa.head, 0);
  check("13 count after", qa.count, 1);
}

int
main(void)
{
  test_empty();
  test_note_nothing_queued();
  test_one_write();
  test_within_interval();
  test_interval_drain_requeue();
  test_full_ring();
  test_clock_behind();
  test_head_not_covered();
  test_wrap_from_high_head();

  printf("queue_age_test: %d cases, %d failed\n", cases_run, cases_failed);
  return cases_failed ? 1 : 0;
}
