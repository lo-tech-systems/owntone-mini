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

// Checks the limits a buffered stream keeps on what it holds, with no daemon
// and no framework. From the top of the source tree:
//
//   cc -std=gnu11 -Wall -Wextra -Werror -o /tmp/airplay_limits_test src/outputs/tests/airplay_limits_test.c
//   /tmp/airplay_limits_test
//
// Exits 0 when every case passes, 1 otherwise. Also run by "make check".

#include <stdint.h>
#include <stdio.h>

#include "../airplay_limits.h"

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
l01_rate_alac24(void)
{
  check("l01 alac24", airplay_format_bytes_per_ms(21), 288);
}

static void
l02_rate_aac(void)
{
  check("l02 aac 23", airplay_format_bytes_per_ms(23), 48);
  check("l02 aac 22", airplay_format_bytes_per_ms(22), 48);
}

static void
l03_rate_surround(void)
{
  check("l03 surround", airplay_format_bytes_per_ms(39), 96);
}

static void
l04_rate_unknown(void)
{
  check("l04 unknown 0", airplay_format_bytes_per_ms(0), 48);
  check("l04 unknown 7", airplay_format_bytes_per_ms(7), 48);
}

static void
l05_lowat_alac24(void)
{
  check("l05 lowat alac24", airplay_notsent_lowat(288), 72000);
}

static void
l06_lowat_aac_floor(void)
{
  check("l06 lowat aac", airplay_notsent_lowat(48), 16384);
}

static void
l07_lowat_surround(void)
{
  check("l07 lowat surround", airplay_notsent_lowat(96), 24000);
}

static void
l08_lowat_floor_edge(void)
{
  check("l08 lowat 65", airplay_notsent_lowat(65), 16384);
  check("l08 lowat 66", airplay_notsent_lowat(66), 16500);
}

static void
l09_cap_default_lead_alac24(void)
{
  check("l09 cap", airplay_backlog_cap_bytes(2250, 288), 1296000);
}

static void
l10_cap_default_lead_aac_floor(void)
{
  check("l10 cap", airplay_backlog_cap_bytes(2250, 48), 262144);
}

static void
l11_cap_short_lead_floor(void)
{
  check("l11 cap", airplay_backlog_cap_bytes(300, 288), 262144);
}

static void
l12_cap_long_lead_surround(void)
{
  check("l12 cap", airplay_backlog_cap_bytes(3500, 96), 672000);
}

static void
l13_cap_floor_edge(void)
{
  check("l13 cap 455", airplay_backlog_cap_bytes(455, 288), 262144);
  check("l13 cap 456", airplay_backlog_cap_bytes(456, 288), 262656);
}

static void
l14_cap_max_lead_alac24(void)
{
  check("l14 cap", airplay_backlog_cap_bytes(3500, 288), 2016000);
}

int
main(void)
{
  l01_rate_alac24();
  l02_rate_aac();
  l03_rate_surround();
  l04_rate_unknown();
  l05_lowat_alac24();
  l06_lowat_aac_floor();
  l07_lowat_surround();
  l08_lowat_floor_edge();
  l09_cap_default_lead_alac24();
  l10_cap_default_lead_aac_floor();
  l11_cap_short_lead_floor();
  l12_cap_long_lead_surround();
  l13_cap_floor_edge();
  l14_cap_max_lead_alac24();

  printf("%d checks, %d failed\n", cases_run, cases_failed);

  return cases_failed ? 1 : 0;
}
