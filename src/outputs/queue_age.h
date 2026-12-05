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

#ifndef __QUEUE_AGE_H__
#define __QUEUE_AGE_H__

#include <stdint.h>

// A ring of checkpoints "by at_ms, bytes bytes in total had been queued", so
// the age of the oldest byte still in a send queue can be bounded from below
// without allocating. The caller keeps two running totals: bytes ever queued
// and bytes ever handed on; the head of the queue is byte number drained.
#define QUEUE_AGE_CHECKPOINTS 32
#define QUEUE_AGE_INTERVAL_MS 250

struct queue_age_checkpoint
{
  uint64_t bytes;  // Bytes ever queued when the checkpoint was written
  uint64_t at_ms;  // When it was written
};

struct queue_age
{
  struct queue_age_checkpoint cp[QUEUE_AGE_CHECKPOINTS];
  unsigned head;   // Index of the oldest live checkpoint
  unsigned count;  // Live checkpoints, from head onwards, wrapping
};

static inline void
queue_age_init(struct queue_age *qa)
{
  qa->head = 0;
  qa->count = 0;
}

// Drops the checkpoints the queue head has passed. A checkpoint covers the
// head byte while its bytes count exceeds what has been drained
static inline void
queue_age_retire(struct queue_age *qa, uint64_t drained_total)
{
  while (qa->count > 0 && qa->cp[qa->head].bytes <= drained_total)
    {
      qa->head = (qa->head + 1) % QUEUE_AGE_CHECKPOINTS;
      qa->count--;
    }
}

// Call after bytes were queued. Writes a checkpoint when none is live, or
// when the newest is QUEUE_AGE_INTERVAL_MS old; writes nothing while the ring
// is full of live checkpoints (the oldest stays, so the age keeps growing)
static inline void
queue_age_note(struct queue_age *qa, uint64_t queued_total, uint64_t drained_total, uint64_t now_ms)
{
  struct queue_age_checkpoint *newest;
  unsigned idx;

  queue_age_retire(qa, drained_total);

  if (queued_total <= drained_total)
    return;

  if (qa->count > 0)
    {
      newest = &qa->cp[(qa->head + qa->count - 1) % QUEUE_AGE_CHECKPOINTS];
      if (now_ms - newest->at_ms < QUEUE_AGE_INTERVAL_MS)
	return;
      if (qa->count == QUEUE_AGE_CHECKPOINTS)
	return;
    }

  idx = (qa->head + qa->count) % QUEUE_AGE_CHECKPOINTS;
  qa->cp[idx].bytes = queued_total;
  qa->cp[idx].at_ms = now_ms;
  qa->count++;
}

// Lower bound on how long the oldest byte still queued has waited: now minus
// the time of the oldest live checkpoint. 0 when nothing is queued, when no
// checkpoint covers the head yet (bytes queued less than an interval after
// the newest checkpoint, until the next note), or when the clock is behind
static inline uint32_t
queue_age_ms(struct queue_age *qa, uint64_t drained_total, uint64_t now_ms)
{
  queue_age_retire(qa, drained_total);

  if (qa->count == 0 || now_ms < qa->cp[qa->head].at_ms)
    return 0;

  return (uint32_t)(now_ms - qa->cp[qa->head].at_ms);
}

#endif /* !__QUEUE_AGE_H__ */
