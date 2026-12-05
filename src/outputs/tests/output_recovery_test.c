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

// Checks the rule that retries a speaker that failed while the player plays,
// with no daemon and no framework: the single and the cohort back-off, the
// budget and its reset, the jitter and the state helpers, then two stories of
// speakers failing over and over. From the top of the source tree:
//
//   cc -std=gnu11 -Wall -Wextra -Werror -o /tmp/output_recovery_test src/outputs/tests/output_recovery_test.c src/output_recovery.c
//   /tmp/output_recovery_test
//
// Exits 0 when every case passes, 1 otherwise. Also run by "make check".

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../output_recovery.h"
#include "../../retry_jitter.h"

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

static void
check_true(const char *what, bool cond)
{
  cases_run++;
  if (!cond)
    {
      cases_failed++;
      printf("FAIL %s\n", what);
    }
}

static void
check_str(const char *what, const char *got, const char *want)
{
  cases_run++;
  if (strcmp(got, want) != 0)
    {
      cases_failed++;
      printf("FAIL %s: got '%s', want '%s'\n", what, got, want);
    }
}

// An input with everything eligible, a session that was lost, and the defaults
static struct output_recovery_in
make_in(uint64_t now_ms, uint64_t id)
{
  struct output_recovery_in in;

  memset(&in, 0, sizeof(in));
  in.now_ms = now_ms;
  in.device_id = id;
  in.eligible = true;
  in.lost = true;
  in.limits = output_recovery_limits_default();
  return in;
}

static void
r01_single_first_lost(void)
{
  struct output_recovery_in in = make_in(10000, 1);
  struct output_recovery_out out;

  output_recovery_on_failure(&in, &out);
  check_true("r01 retry", out.retry);
  check_true("r01 !cohort", !out.cohort);
  check("r01 gap", out.gap_ms, 2000);
  check("r01 jitter", out.jitter_ms, 0);
  check("r01 delay", out.delay_ms, 2000);
  check("r01 max", out.attempts_max, 2);
  check("r01 state", out.dev.state, RECOVERY_WAITING);
  check("r01 attempt", out.dev.attempt, 1);
  check("r01 due", out.dev.due_ms, 12000);
  check("r01 window", out.cohort_after.window_start_ms, 10000);
  check("r01 failures", out.cohort_after.failures_in_window, 1);
  check_true("r01 !armed", !out.cohort_after.armed);
}

static void
r02_single_second_from_attempt(void)
{
  struct output_recovery_in in = make_in(12500, 1);
  struct output_recovery_out out;

  in.dev.attempt = 1;
  in.dev.attempt_started_ms = 12000;
  in.cohort.window_start_ms = 10000;
  in.cohort.failures_in_window = 1;
  in.lost = false;

  output_recovery_on_failure(&in, &out);
  check_true("r02 retry", out.retry);
  check("r02 gap", out.gap_ms, 3000);
  check("r02 delay", out.delay_ms, 2500);
  check("r02 window", out.cohort_after.window_start_ms, 12500);
  check("r02 failures", out.cohort_after.failures_in_window, 1);
  check_true("r02 !armed", !out.cohort_after.armed);
}

static void
r03_single_exhausted(void)
{
  struct output_recovery_in in = make_in(20000, 1);
  struct output_recovery_out out;

  in.dev.attempt = 2;

  output_recovery_on_failure(&in, &out);
  check_true("r03 !retry", !out.retry);
  check_true("r03 exhausted", out.exhausted);
  check("r03 state", out.dev.state, RECOVERY_EXHAUSTED);
}

static void
r04_not_eligible(void)
{
  struct output_recovery_in in = make_in(20000, 1);
  struct output_recovery_out out;

  in.dev.state = RECOVERY_WAITING;
  in.dev.attempt = 1;
  in.eligible = false;

  output_recovery_on_failure(&in, &out);
  check_true("r04 !retry", !out.retry);
  check_true("r04 !exhausted", !out.exhausted);
  check("r04 state", out.dev.state, RECOVERY_IDLE);
  check("r04 attempt", out.dev.attempt, 1);
  check_true("r04 cohort unchanged", memcmp(&out.cohort_after, &in.cohort, sizeof(in.cohort)) == 0);
}

static void
r05_not_eligible_counts_nothing(void)
{
  struct output_recovery_in in = make_in(10100, 1);
  struct output_recovery_out out;

  in.cohort.window_start_ms = 10000;
  in.cohort.failures_in_window = 1;
  in.eligible = false;

  output_recovery_on_failure(&in, &out);
  check("r05 failures", out.cohort_after.failures_in_window, 1);
}

static void
r06_cohort_fires(void)
{
  struct output_recovery_in in = make_in(10300, 99);
  struct output_recovery_out out;

  in.cohort.window_start_ms = 10000;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r06 retry", out.retry);
  check_true("r06 cohort", out.cohort);
  check("r06 level", out.level, 0);
  check("r06 gap", out.gap_ms, 2000);
  check_true("r06 jitter range", out.jitter_ms <= 500);
  check("r06 delay", out.delay_ms, 2000 + out.jitter_ms);
  check("r06 max", out.attempts_max, 6);
  check_true("r06 armed", out.cohort_after.armed);
  check("r06 failures", out.cohort_after.failures_in_window, 2);
  check("r06 after level", out.cohort_after.level, 0);
}

static void
r07_cohort_second_window_rises(void)
{
  struct output_recovery_in in = make_in(12400, 99);
  struct output_recovery_out out;

  in.cohort.armed = true;
  in.cohort.window_start_ms = 10000;
  in.cohort.failures_in_window = 2;
  in.dev.attempt = 1;
  in.dev.attempt_started_ms = 12000;

  output_recovery_on_failure(&in, &out);
  check_true("r07 cohort", out.cohort);
  check("r07 level", out.level, 1);
  check("r07 gap", out.gap_ms, 5000);
  check_true("r07 jitter range", out.jitter_ms <= 1250);
  check("r07 window", out.cohort_after.window_start_ms, 12400);
  check("r07 failures", out.cohort_after.failures_in_window, 1);
  check("r07 after level", out.cohort_after.level, 1);
}

static void
r08_cohort_same_window_no_second_rise(void)
{
  struct output_recovery_in in = make_in(12700, 99);
  struct output_recovery_out out;

  in.cohort.armed = true;
  in.cohort.level = 1;
  in.cohort.window_start_ms = 12400;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check("r08 level", out.level, 1);
  check("r08 failures", out.cohort_after.failures_in_window, 2);
}

static void
r09_cohort_levels_cap(void)
{
  static const uint64_t times[] = { 12400, 17500, 28000, 59000, 90000 };
  static const unsigned levels[] = { 1, 2, 3, 3, 3 };
  struct output_recovery_cohort co;
  size_t i;

  memset(&co, 0, sizeof(co));
  co.armed = true;
  co.window_start_ms = 10000;
  co.failures_in_window = 2;

  for (i = 0; i < sizeof(times) / sizeof(times[0]); i++)
    {
      struct output_recovery_in in = make_in(times[i], 99);
      struct output_recovery_out out;

      in.cohort = co;
      output_recovery_on_failure(&in, &out);
      check("r09 level", out.level, levels[i]);
      co = out.cohort_after;
    }
}

static void
r10_cohort_reset_after_60s(void)
{
  struct output_recovery_in in = make_in(70000, 99);
  struct output_recovery_out out;

  in.cohort.armed = true;
  in.cohort.level = 3;
  in.cohort.window_start_ms = 10000;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r10 !cohort", !out.cohort);
  check("r10 gap", out.gap_ms, 2000);
  check_true("r10 !armed", !out.cohort_after.armed);
  check("r10 level", out.cohort_after.level, 0);
  check("r10 window", out.cohort_after.window_start_ms, 70000);
  check("r10 failures", out.cohort_after.failures_in_window, 1);
}

static void
r11_cohort_member_keeps_six(void)
{
  struct output_recovery_in in = make_in(50000, 99);
  struct output_recovery_out out;

  in.dev.attempt = 2;
  in.dev.cohort_member = true;
  in.cohort.armed = true;
  in.cohort.level = 1;
  in.cohort.window_start_ms = 50000 - 500;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r11 retry", out.retry);
  check("r11 attempt", out.dev.attempt, 3);
  check("r11 max", out.attempts_max, 6);
}

static void
r12_cohort_exhausted(void)
{
  struct output_recovery_in in = make_in(50000, 99);
  struct output_recovery_out out;

  in.dev.attempt = 6;
  in.dev.cohort_member = true;
  in.cohort.armed = true;
  in.cohort.window_start_ms = 50000 - 500;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r12 exhausted", out.exhausted);
  check("r12 state", out.dev.state, RECOVERY_EXHAUSTED);
}

static void
r13_single_then_cohort_extends(void)
{
  struct output_recovery_in in = make_in(50000, 99);
  struct output_recovery_out out;

  in.dev.attempt = 2;
  in.cohort.armed = true;
  in.cohort.level = 2;
  in.cohort.window_start_ms = 50000 - 500;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r13 retry", out.retry);
  check("r13 max", out.attempts_max, 6);
  check("r13 attempt", out.dev.attempt, 3);
  check_true("r13 member", out.dev.cohort_member);
}

static void
r14_stable_reset(void)
{
  struct output_recovery_in in = make_in(20000, 99);
  struct output_recovery_out out;

  in.dev.attempt = 2;
  in.dev.streaming_since_ms = 10000;
  in.cohort.armed = true;
  in.cohort.level = 2;
  in.cohort.window_start_ms = 15000;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r14 retry", out.retry);
  check("r14 attempt", out.dev.attempt, 1);
  check_true("r14 !cohort", !out.cohort);
  check("r14 gap", out.gap_ms, 2000);
  check_true("r14 !armed", !out.cohort_after.armed);
  check("r14 level", out.cohort_after.level, 0);
  check("r14 window", out.cohort_after.window_start_ms, 20000);
  check("r14 failures", out.cohort_after.failures_in_window, 1);
  check("r14 streaming since", out.dev.streaming_since_ms, 0);
}

static void
r15_stable_not_reached(void)
{
  struct output_recovery_in in = make_in(19999, 99);
  struct output_recovery_out out;

  in.dev.attempt = 2;
  in.dev.streaming_since_ms = 10000;

  output_recovery_on_failure(&in, &out);
  check_true("r15 exhausted", out.exhausted);
  check("r15 streaming since", out.dev.streaming_since_ms, 0);
}

static void
r16_jitter_bounds(void)
{
  uint64_t sum = 0;
  uint64_t id;
  unsigned n;
  bool in_range = true;

  for (id = 1; id <= 1000; id++)
    for (n = 1; n <= 6; n++)
      {
        uint64_t j = retry_jitter_ms(30000, id, n);

        if (j > 7500)
          in_range = false;
        if (n == 1)
          sum += j;
      }

  check_true("r16 range", in_range);
  check_true("r16 mean", sum / 1000 >= 3350 && sum / 1000 <= 4150);
}

static void
r17_jitter_deterministic(void)
{
  unsigned n;
  bool differs = false;

  check("r17 same", retry_jitter_permyriad(42, 3), retry_jitter_permyriad(42, 3));
  for (n = 1; n <= 6; n++)
    if (retry_jitter_permyriad(42, n) != retry_jitter_permyriad(43, n))
      differs = true;
  check_true("r17 differs by id", differs);
}

static void
r18_delay_lost_whole_gap(void)
{
  struct output_recovery_in in = make_in(100000, 7);
  struct output_recovery_out out;

  in.cohort.window_start_ms = 100000 - 300;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r18 cohort", out.cohort);
  check("r18 delay", out.delay_ms, 2000 + out.jitter_ms);
}

static void
r19_delay_from_attempt(void)
{
  struct output_recovery_in in = make_in(100000, 7);
  struct output_recovery_out out;

  in.lost = false;
  in.dev.attempt_started_ms = 100000 - 1500;

  output_recovery_on_failure(&in, &out);
  check("r19 delay", out.delay_ms, 500);
}

static void
r20_delay_passed(void)
{
  struct output_recovery_in in = make_in(100000, 7);
  struct output_recovery_out out;

  in.lost = false;
  in.dev.attempt_started_ms = 100000 - 5000;

  output_recovery_on_failure(&in, &out);
  check_true("r20 retry", out.retry);
  check("r20 delay", out.delay_ms, 0);
}

static void
r21_on_select(void)
{
  struct output_recovery_dev dev;

  memset(&dev, 0, sizeof(dev));
  dev.state = RECOVERY_EXHAUSTED;
  dev.attempt = 6;
  dev.cohort_member = true;
  dev.streaming_since_ms = 9;
  dev.due_ms = 5;

  output_recovery_on_select(&dev);
  check("r21 state", dev.state, RECOVERY_IDLE);
  check("r21 attempt", dev.attempt, 0);
  check_true("r21 !member", !dev.cohort_member);
  check("r21 streaming since", dev.streaming_since_ms, 0);
  check("r21 due", dev.due_ms, 0);
}

static void
r22_on_streaming_edge(void)
{
  struct output_recovery_dev dev;

  memset(&dev, 0, sizeof(dev));
  dev.state = RECOVERY_WAITING;
  dev.due_ms = 5;
  output_recovery_on_streaming_edge(&dev, 3000);
  check("r22 state", dev.state, RECOVERY_IDLE);
  check("r22 streaming since", dev.streaming_since_ms, 3000);
  check("r22 due", dev.due_ms, 0);

  memset(&dev, 0, sizeof(dev));
  dev.state = RECOVERY_EXHAUSTED;
  output_recovery_on_streaming_edge(&dev, 3000);
  check("r22 exhausted stays", dev.state, RECOVERY_EXHAUSTED);
  check("r22 exhausted streaming since", dev.streaming_since_ms, 3000);
}

static void
r23_on_attempt_begin(void)
{
  struct output_recovery_dev dev;

  memset(&dev, 0, sizeof(dev));
  dev.state = RECOVERY_WAITING;
  dev.due_ms = 5;
  output_recovery_on_attempt_begin(&dev, 777);
  check("r23 state", dev.state, RECOVERY_IDLE);
  check("r23 started", dev.attempt_started_ms, 777);
  check("r23 due", dev.due_ms, 0);

  output_recovery_on_attempt_begin(&dev, 778);
  check("r23 idle stays", dev.state, RECOVERY_IDLE);

  dev.state = RECOVERY_EXHAUSTED;
  output_recovery_on_attempt_begin(&dev, 779);
  check("r23 exhausted stays", dev.state, RECOVERY_EXHAUSTED);
}

static void
r24_on_idle(void)
{
  struct output_recovery_dev dev;

  memset(&dev, 0, sizeof(dev));
  dev.state = RECOVERY_WAITING;
  dev.due_ms = 5;
  output_recovery_on_idle(&dev);
  check("r24 state", dev.state, RECOVERY_IDLE);
  check("r24 due", dev.due_ms, 0);

  output_recovery_on_idle(&dev);
  check("r24 idle stays", dev.state, RECOVERY_IDLE);

  dev.state = RECOVERY_EXHAUSTED;
  output_recovery_on_idle(&dev);
  check("r24 exhausted stays", dev.state, RECOVERY_EXHAUSTED);
}

static void
r25_state_names(void)
{
  check_str("r25 idle", output_recovery_state_name(RECOVERY_IDLE), "none");
  check_str("r25 waiting", output_recovery_state_name(RECOVERY_WAITING), "waiting");
  check_str("r25 exhausted", output_recovery_state_name(RECOVERY_EXHAUSTED), "exhausted");
}

// Two speakers failing 300 ms apart, every retry failing 2000 ms after it began
static void
r26_story_cohort(void)
{
  struct sim_dev
  {
    uint64_t id;
    struct output_recovery_dev dev;
    uint64_t next_fail_ms;   // 0 when done
    uint64_t first_fail_ms;
    uint64_t done_ms;
    bool first;
    bool exhausted;
    unsigned failures;
    bool cohort_seen;
    unsigned max_seen;
  } d[2];
  struct output_recovery_cohort co;
  int guard;

  memset(d, 0, sizeof(d));
  memset(&co, 0, sizeof(co));
  d[0].id = 1;
  d[1].id = 2;
  d[0].next_fail_ms = d[0].first_fail_ms = 10000;
  d[1].next_fail_ms = d[1].first_fail_ms = 10300;
  d[0].first = d[1].first = true;

  for (guard = 0; guard < 100; guard++)
    {
      struct output_recovery_in in;
      struct output_recovery_out out;
      struct sim_dev *s;
      int i;

      // The earliest failure still pending
      s = NULL;
      for (i = 0; i < 2; i++)
        if (d[i].next_fail_ms && (!s || d[i].next_fail_ms < s->next_fail_ms))
          s = &d[i];
      if (!s)
        break;

      in = make_in(s->next_fail_ms, s->id);
      in.dev = s->dev;
      in.cohort = co;
      in.lost = s->first;
      s->first = false;
      s->failures++;

      output_recovery_on_failure(&in, &out);
      s->dev = out.dev;
      co = out.cohort_after;
      if (out.attempts_max > s->max_seen)
        s->max_seen = out.attempts_max;

      if (s->failures == 1)
        {
          check_true(s == &d[0] ? "r26 A first single" : "r26 B first cohort", s == &d[0] ? !out.cohort : out.cohort);
          if (s == &d[0])
            check("r26 A first delay", out.delay_ms, 2000);
          else
            check("r26 B first delay", out.delay_ms, 2000 + out.jitter_ms);
        }
      else if (s->failures == 2 && s == &d[0])
        check_true("r26 A second is cohort", out.cohort);

      if (out.retry)
        {
          uint64_t due = s->dev.due_ms;

          output_recovery_on_attempt_begin(&s->dev, due);
          s->next_fail_ms = due + 2000;
        }
      else
        {
          s->next_fail_ms = 0;
          s->exhausted = out.exhausted;
          s->done_ms = in.now_ms;
        }
    }

  for (guard = 0; guard < 2; guard++)
    {
      uint64_t elapsed = d[guard].done_ms - d[guard].first_fail_ms;

      check_true("r26 exhausted", d[guard].exhausted);
      check("r26 max", d[guard].max_seen, 6);
      check("r26 failures", d[guard].failures, 7);
      check_true("r26 elapsed", elapsed >= 109000 && elapsed <= 136000);
    }
}

static void
r27_story_s14(void)
{
  struct output_recovery_in in = make_in(10000, 5);
  struct output_recovery_out out;

  output_recovery_on_failure(&in, &out);
  check("r27 first attempt", out.dev.attempt, 1);

  output_recovery_on_attempt_begin(&out.dev, 12000);
  output_recovery_on_streaming_edge(&out.dev, 13000);

  in = make_in(24000, 5);
  in.dev = out.dev;
  in.cohort = out.cohort_after;
  output_recovery_on_failure(&in, &out);
  check("r27 attempt again", out.dev.attempt, 1);
  check("r27 max", out.attempts_max, 2);
}

static void
r28_story_s14_short(void)
{
  struct output_recovery_in in = make_in(10000, 5);
  struct output_recovery_out out;

  output_recovery_on_failure(&in, &out);
  output_recovery_on_attempt_begin(&out.dev, 12000);
  output_recovery_on_streaming_edge(&out.dev, 13000);

  in = make_in(22000, 5);
  in.dev = out.dev;
  in.cohort = out.cohort_after;
  output_recovery_on_failure(&in, &out);
  check("r28 attempt", out.dev.attempt, 2);
  check("r28 max", out.attempts_max, 2);
}

// A speaker that fails again within the window that its own failure opened is
// not a second speaker: no cohort
static void
r29_same_speaker_twice_in_window(void)
{
  struct output_recovery_in in = make_in(11999, 7);
  struct output_recovery_out out;

  in.dev.attempt = 1;
  in.dev.attempt_started_ms = 11990;
  in.lost = false;
  in.cohort.window_start_ms = 10000;
  in.cohort.window_device_id = 7;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r29 retry", out.retry);
  check_true("r29 !cohort", !out.cohort);
  check("r29 gap", out.gap_ms, 3000);
  check("r29 max", out.attempts_max, 2);
  check("r29 failures", out.cohort_after.failures_in_window, 1);
  check_true("r29 !armed", !out.cohort_after.armed);

  // The same window, another speaker: now it is a cohort
  in = make_in(11999, 8);
  in.cohort.window_start_ms = 10000;
  in.cohort.window_device_id = 7;
  in.cohort.failures_in_window = 1;

  output_recovery_on_failure(&in, &out);
  check_true("r29 other cohort", out.cohort);
  check("r29 other failures", out.cohort_after.failures_in_window, 2);
}

int
main(void)
{
  r01_single_first_lost();
  r02_single_second_from_attempt();
  r03_single_exhausted();
  r04_not_eligible();
  r05_not_eligible_counts_nothing();
  r06_cohort_fires();
  r07_cohort_second_window_rises();
  r08_cohort_same_window_no_second_rise();
  r09_cohort_levels_cap();
  r10_cohort_reset_after_60s();
  r11_cohort_member_keeps_six();
  r12_cohort_exhausted();
  r13_single_then_cohort_extends();
  r14_stable_reset();
  r15_stable_not_reached();
  r16_jitter_bounds();
  r17_jitter_deterministic();
  r18_delay_lost_whole_gap();
  r19_delay_from_attempt();
  r20_delay_passed();
  r21_on_select();
  r22_on_streaming_edge();
  r23_on_attempt_begin();
  r24_on_idle();
  r25_state_names();
  r26_story_cohort();
  r27_story_s14();
  r28_story_s14_short();
  r29_same_speaker_twice_in_window();

  printf("%d checks, %d failed\n", cases_run, cases_failed);

  return cases_failed ? 1 : 0;
}
