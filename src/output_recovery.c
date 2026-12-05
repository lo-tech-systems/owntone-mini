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

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "output_recovery.h"
#include "output_phase.h"
#include "retry_jitter.h"

static const struct output_recovery_limits limits_default =
{
  .single_gaps_ms = { 2000, 3000 },
  .cohort_gaps_ms = { 2000, 5000, 10000, 30000 },
  .cohort_attempts = 6,
  .cohort_window_ms = 2000,
  .cohort_reset_ms = 60000,
  .stable_ms = 10000,
};

const struct output_recovery_limits *
output_recovery_limits_default(void)
{
  return &limits_default;
}

void
output_recovery_on_failure(const struct output_recovery_in *in, struct output_recovery_out *out)
{
  const struct output_recovery_limits *lim = in->limits;
  struct output_recovery_dev *dev = &out->dev;
  struct output_recovery_cohort *co = &out->cohort_after;
  bool cohort;
  unsigned next;

  memset(out, 0, sizeof(*out));
  *dev = in->dev;
  *co = in->cohort;
  dev->due_ms = 0;

  // The lazy budget reset: 10 s of streaming earned a fresh budget, and the
  // cohort's level drops with it
  if (dev->streaming_since_ms && in->now_ms - dev->streaming_since_ms >= lim->stable_ms)
    {
      dev->attempt = 0;
      dev->cohort_member = false;
      co->armed = false;
      co->level = 0;
    }
  dev->streaming_since_ms = 0;

  if (!in->eligible)
    {
      if (dev->state == RECOVERY_WAITING)
        dev->state = RECOVERY_IDLE;
      return;
    }

  // The cohort window: a new one opens 2 s after the last opened; a window
  // opening with the cohort armed raises its level, unless the reset time
  // has passed, which disarms it
  if (co->window_start_ms == 0 || in->now_ms - co->window_start_ms >= lim->cohort_window_ms)
    {
      if (co->armed && in->now_ms - co->window_start_ms >= lim->cohort_reset_ms)
        {
          co->armed = false;
          co->level = 0;
        }
      else if (co->armed && co->level < RECOVERY_COHORT_LEVEL_MAX)
        co->level++;
      co->window_start_ms = in->now_ms;
      co->window_device_id = in->device_id;
      co->failures_in_window = 1;
    }
  else if (in->device_id != co->window_device_id)
    co->failures_in_window++;   // a speaker failing again by itself is not a second speaker

  if (!co->armed && co->failures_in_window >= 2)
    {
      co->armed = true;
      co->level = 0;
    }
  cohort = co->armed;

  out->attempts_max = cohort ? lim->cohort_attempts : RECOVERY_SINGLE_ATTEMPTS;
  if (dev->attempt >= out->attempts_max)
    {
      dev->state = RECOVERY_EXHAUSTED;
      out->exhausted = true;
      return;
    }

  next = dev->attempt + 1;
  if (cohort)
    {
      out->cohort = true;
      out->level = co->level;
      out->gap_ms = lim->cohort_gaps_ms[co->level];
      out->jitter_ms = retry_jitter_ms(out->gap_ms, in->device_id, next);
    }
  else
    out->gap_ms = lim->single_gaps_ms[next - 1];

  out->delay_ms = output_retry_delay_ms(out->gap_ms + out->jitter_ms, in->now_ms - dev->attempt_started_ms, in->lost);
  out->retry = true;

  dev->attempt = next;
  dev->cohort_member = dev->cohort_member || cohort;
  dev->state = RECOVERY_WAITING;
  dev->due_ms = in->now_ms + out->delay_ms;
}

const char *
output_recovery_state_name(enum output_recovery_state state)
{
  switch (state)
    {
      case RECOVERY_WAITING:   return "waiting";
      case RECOVERY_EXHAUSTED: return "exhausted";
      default:                 return "none";
    }
}
