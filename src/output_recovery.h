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

#ifndef __OUTPUT_RECOVERY_H__
#define __OUTPUT_RECOVERY_H__

#include <stdint.h>
#include <stdbool.h>

// How a speaker that failed while the player plays is tried again, as a pure
// rule. A speaker on its own gets two quick retries, 2 s and then 3 s after
// the attempt that failed began. Two or more speakers failing within 2 s of
// each other are a cohort: the link is the likely cause, so they share one
// growing gap (2, 5, 10, 30 s) with a jitter of their own, up to six
// retries. The budget starts afresh once the speaker has streamed for 10 s,
// judged at its next failure, or at the user's enable. After the last retry
// the speaker is left to the supervisor. No session, no timer, no logger here

enum output_recovery_state
{
  RECOVERY_IDLE = 0,     // nothing armed, budget not spent
  RECOVERY_WAITING,      // a retry is armed
  RECOVERY_EXHAUSTED,    // retries spent; left to the supervisor until the next enable
};

#define RECOVERY_SINGLE_ATTEMPTS  2
#define RECOVERY_COHORT_GAPS_N    4
#define RECOVERY_COHORT_LEVEL_MAX (RECOVERY_COHORT_GAPS_N - 1)

struct output_recovery_limits
{
  uint32_t single_gaps_ms[RECOVERY_SINGLE_ATTEMPTS];  // {2000, 3000}
  uint32_t cohort_gaps_ms[RECOVERY_COHORT_GAPS_N];    // {2000, 5000, 10000, 30000}
  unsigned cohort_attempts;                           // 6
  uint32_t cohort_window_ms;                          // 2000: failures this close are one event
  uint32_t cohort_reset_ms;                           // 60000: a window this long after the last starts afresh
  uint32_t stable_ms;                                 // 10000: streaming this long earns a fresh budget
};

// Shared by every device: one static in the player
struct output_recovery_cohort
{
  bool armed;                   // a window has fired (two failures) and the reset time has not passed
  unsigned level;               // index into cohort_gaps_ms
  uint64_t window_start_ms;     // 0 before the first failure
  uint64_t window_device_id;    // the speaker whose failure opened the window; its own repeats do not count
  unsigned failures_in_window;
};

// Per device (the player group of struct output_device)
struct output_recovery_dev
{
  enum output_recovery_state state;
  unsigned attempt;             // retries made since the last reset
  bool cohort_member;           // its budget is the cohort's
  uint64_t attempt_started_ms;  // when its latest start or probe began
  uint64_t streaming_since_ms;  // the latest CONNECTED -> STREAMING edge; 0 when consumed or never
  uint64_t due_ms;              // when the armed retry begins (WAITING)
};

struct output_recovery_in
{
  struct output_recovery_dev dev;
  struct output_recovery_cohort cohort;
  uint64_t now_ms;
  uint64_t device_id;           // the jitter seed
  bool eligible;                // reconnects, selected, playing, no PIN pending, not busy
  bool lost;                    // the failure ended an established session (phase CONNECTED or STREAMING)
  const struct output_recovery_limits *limits;
};

struct output_recovery_out
{
  bool retry;                   // arm a retry in delay_ms
  bool exhausted;               // no retry: the budget is spent
  bool cohort;                  // the cohort rule applied
  unsigned level;
  uint64_t gap_ms;              // the gap before jitter
  uint64_t jitter_ms;
  uint64_t delay_ms;            // what to arm
  unsigned attempts_max;        // the n of "(k/n)"
  struct output_recovery_dev dev;              // the device's record after the decision
  struct output_recovery_cohort cohort_after;  // the cohort after it; committed only with retry or exhausted
};

const struct output_recovery_limits *
output_recovery_limits_default(void);

void
output_recovery_on_failure(const struct output_recovery_in *in, struct output_recovery_out *out);

// The user's enable: a fresh budget, nothing armed
static inline void
output_recovery_on_select(struct output_recovery_dev *dev)
{
  dev->state = RECOVERY_IDLE;
  dev->attempt = 0;
  dev->cohort_member = false;
  dev->streaming_since_ms = 0;
  dev->due_ms = 0;
}

// The device went CONNECTED -> STREAMING (not a repeated streaming report)
static inline void
output_recovery_on_streaming_edge(struct output_recovery_dev *dev, uint64_t now_ms)
{
  if (dev->state == RECOVERY_WAITING)
    dev->state = RECOVERY_IDLE;
  dev->streaming_since_ms = now_ms;
  dev->due_ms = 0;
}

// A start or probe began: the armed retry, if that is what began it, has fired
static inline void
output_recovery_on_attempt_begin(struct output_recovery_dev *dev, uint64_t now_ms)
{
  dev->attempt_started_ms = now_ms;
  if (dev->state == RECOVERY_WAITING)
    dev->state = RECOVERY_IDLE;
  dev->due_ms = 0;
}

// An armed retry fired but no start was made, the device was deselected, or
// it failed with nothing to retry. EXHAUSTED stays until the next enable
static inline void
output_recovery_on_idle(struct output_recovery_dev *dev)
{
  if (dev->state == RECOVERY_WAITING)
    dev->state = RECOVERY_IDLE;
  dev->due_ms = 0;
}

// "none", "waiting", "exhausted": the contract's names
const char *
output_recovery_state_name(enum output_recovery_state state);

#endif /* !__OUTPUT_RECOVERY_H__ */
