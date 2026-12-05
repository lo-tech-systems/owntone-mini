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

// Checks the gate on retransmit requests, with no daemon and no framework.
// From the top of the source tree:
//
//   cc -std=gnu11 -Wall -Wextra -Werror -o /tmp/rtp_resend_gate_test src/outputs/tests/rtp_resend_gate_test.c
//   /tmp/rtp_resend_gate_test
//
// Exits 0 when every case passes, 1 otherwise. Also run by "make check".

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../rtp_resend_gate.h"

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

// The rows g01 to g05 are one run through the same gate
static void
g01_to_g05_sequence(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));

  check("g01 verdict", rtp_resend_gate_check(&g, 10, 4, 1000, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g01 allowed", allowed, 4);
  check("g01 requests", g.requests, 1);
  check("g01 asked", g.asked, 4);
  check("g01 summary_ms", g.summary_ms, 1000);
  check("g01 sent_in_second", g.sent_in_second, 4);

  check("g02 verdict", rtp_resend_gate_check(&g, 10, 4, 1050, RESEND_PPS_MAX, &allowed), RESEND_DUPLICATE);
  check("g02 allowed", allowed, 0);
  check("g02 suppressed", g.suppressed, 4);
  check("g02 requests", g.requests, 2);

  check("g03 verdict", rtp_resend_gate_check(&g, 10, 4, 1100, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g03 allowed", allowed, 4);

  check("g04 verdict", rtp_resend_gate_check(&g, 10, 5, 1110, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g04 allowed", allowed, 5);

  check("g05 verdict", rtp_resend_gate_check(&g, 11, 4, 1120, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g05 allowed", allowed, 4);
}

static void
g06_cap_partial(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  g.second_start_ms = 1000;
  g.sent_in_second = 240;

  check("g06 verdict", rtp_resend_gate_check(&g, 1, 20, 1200, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g06 allowed", allowed, 10);
  check("g06 suppressed", g.suppressed, 10);
  check("g06 sent_in_second", g.sent_in_second, 250);
}

static void
g07_cap_full(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  g.second_start_ms = 1000;
  g.sent_in_second = 250;

  check("g07 verdict", rtp_resend_gate_check(&g, 1, 7, 1200, RESEND_PPS_MAX, &allowed), RESEND_RATE_CAPPED);
  check("g07 allowed", allowed, 0);
  check("g07 suppressed", g.suppressed, 7);
}

static void
g08_second_rolls(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  g.second_start_ms = 1000;
  g.sent_in_second = 250;

  check("g08 verdict", rtp_resend_gate_check(&g, 1, 7, 2000, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g08 allowed", allowed, 7);
  check("g08 sent_in_second", g.sent_in_second, 7);
  check("g08 second_start", g.second_start_ms, 2000);
}

static void
g09_notes(void)
{
  struct rtp_resend_gate g;

  memset(&g, 0, sizeof(g));
  rtp_resend_gate_note_sent(&g);
  rtp_resend_gate_note_sent(&g);
  rtp_resend_gate_note_sent(&g);
  rtp_resend_gate_note_missing(&g);
  check("g09 resent", g.resent, 3);
  check("g09 out_of_range", g.out_of_range, 1);
}

static void
g10_summary_due(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  check("g10 zeroed never due", rtp_resend_gate_summary_due(&g, 100000), 0);

  rtp_resend_gate_check(&g, 1, 2, 5000, RESEND_PPS_MAX, &allowed);
  rtp_resend_gate_note_sent(&g);
  check("g10 before", rtp_resend_gate_summary_due(&g, 5000 + 9999), 0);
  check("g10 at", rtp_resend_gate_summary_due(&g, 5000 + 10000), 1);

  rtp_resend_gate_summary_reset(&g, 15000);
  check("g10 after reset", rtp_resend_gate_summary_due(&g, 100000), 0);
  check("g10 requests", g.requests, 0);
  check("g10 asked", g.asked, 0);
  check("g10 resent", g.resent, 0);
  check("g10 suppressed", g.suppressed, 0);
  check("g10 out_of_range", g.out_of_range, 0);
  check("g10 summary_ms", g.summary_ms, 15000);
}

static void
g11_wrap(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  check("g11 verdict", rtp_resend_gate_check(&g, 65535, 3, 1000, RESEND_PPS_MAX, &allowed), RESEND_SEND);
  check("g11 allowed", allowed, 3);
}

static void
g12_pps_parameter(void)
{
  struct rtp_resend_gate g;
  int allowed;

  memset(&g, 0, sizeof(g));
  check("g12 verdict", rtp_resend_gate_check(&g, 1, 25, 1000, 10, &allowed), RESEND_SEND);
  check("g12 allowed", allowed, 10);
  check("g12 suppressed", g.suppressed, 15);
}

int
main(void)
{
  g01_to_g05_sequence();
  g06_cap_partial();
  g07_cap_full();
  g08_second_rolls();
  g09_notes();
  g10_summary_due();
  g11_wrap();
  g12_pps_parameter();

  printf("%d checks, %d failed\n", cases_run, cases_failed);

  return cases_failed ? 1 : 0;
}
