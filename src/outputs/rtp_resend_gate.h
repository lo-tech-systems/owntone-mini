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

#ifndef __RTP_RESEND_GATE_H__
#define __RTP_RESEND_GATE_H__

#include <stdint.h>
#include <stdbool.h>

// A gate on a receiver's retransmit requests, shared by the AirPlay 1 and
// AirPlay 2 realtime senders. A receiver on a bad link asks for the same
// packets again and again; answering every request at once adds to the load
// that lost them. A repeat of the last request within a short window is
// refused whole, and resends are capped per second, with what remains of the
// second's allowance granted to a request that would exceed it. The gate
// also counts what was asked, resent and refused for a summary line every
// ten seconds and at the session's end

#define RESEND_DUP_WINDOW_MS   100
#define RESEND_PPS_MAX         250
#define RESEND_SUMMARY_MS      10000

enum rtp_resend_verdict { RESEND_SEND, RESEND_DUPLICATE, RESEND_RATE_CAPPED };

struct rtp_resend_gate
{
  uint16_t last_seq;
  int last_len;
  uint64_t last_ms;             // the last request taken; 0 before the first
  unsigned sent_in_second;
  uint64_t second_start_ms;
  unsigned requests;            // since summary_ms
  unsigned asked;               // packets asked for
  unsigned resent;
  unsigned suppressed;          // packets refused by the gate
  unsigned out_of_range;        // packets asked for but no longer buffered
  uint64_t summary_ms;          // when this summary window began; 0 before the first request
};

static inline enum rtp_resend_verdict
rtp_resend_gate_check(struct rtp_resend_gate *g, uint16_t seq, int len, uint64_t now_ms, unsigned pps_max, int *allowed)
{
  unsigned left;

  if (g->summary_ms == 0)
    g->summary_ms = now_ms;
  g->requests++;
  g->asked += len;
  *allowed = 0;

  if (g->last_ms && now_ms - g->last_ms < RESEND_DUP_WINDOW_MS && seq == g->last_seq && len == g->last_len)
    {
      g->suppressed += len;
      return RESEND_DUPLICATE;
    }

  g->last_seq = seq;
  g->last_len = len;
  g->last_ms = now_ms;

  if (now_ms - g->second_start_ms >= 1000)
    {
      g->second_start_ms = now_ms;
      g->sent_in_second = 0;
    }
  left = pps_max > g->sent_in_second ? pps_max - g->sent_in_second : 0;
  if (left == 0)
    {
      g->suppressed += len;
      return RESEND_RATE_CAPPED;
    }

  *allowed = (int)left < len ? (int)left : len;
  g->sent_in_second += *allowed;
  g->suppressed += len - *allowed;
  return RESEND_SEND;
}

static inline void rtp_resend_gate_note_sent(struct rtp_resend_gate *g) { g->resent++; }
static inline void rtp_resend_gate_note_missing(struct rtp_resend_gate *g) { g->out_of_range++; }

static inline bool
rtp_resend_gate_summary_due(const struct rtp_resend_gate *g, uint64_t now_ms)
{
  return g->requests && now_ms - g->summary_ms >= RESEND_SUMMARY_MS;
}

static inline void
rtp_resend_gate_summary_reset(struct rtp_resend_gate *g, uint64_t now_ms)
{
  g->requests = g->asked = g->resent = g->suppressed = g->out_of_range = 0;
  g->summary_ms = now_ms;
}

#endif /* !__RTP_RESEND_GATE_H__ */
