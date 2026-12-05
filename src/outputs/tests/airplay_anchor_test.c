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

// Checks the rules of the buffered anchor state machine with no daemon, no
// event loop and no framework. From the top of the source tree:
//
//   cc -std=gnu11 -Wall -Wextra -Werror -I src/outputs -o /tmp/airplay_anchor_test src/outputs/tests/airplay_anchor_test.c src/outputs/airplay_anchor.c
//   /tmp/airplay_anchor_test
//
// Exits 0 when every case passes, 1 otherwise, printing one line per failure
// and a count (with -v, one line per passing case too). The program is also
// listed under check_PROGRAMS and TESTS in src/Makefile.am, so "make check"
// builds and runs it, and a plain "make" or "make install" does not build it.

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../airplay_anchor.h"

#define BUDGET_MS 15000

static int cases_run;
static int cases_failed;

// Print the name of every passing case as well
static bool verbose;

// The case being run, for the failure lines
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
  else if (verbose)
    printf("PASS %s\n", cur_name);
}


/* ----------------------------- Transition rows ---------------------------- */

struct tcase
{
  const char *name;
  enum airplay_anchor_state from;
  enum airplay_anchor_event ev;
  uint64_t ctx_first, ctx_now;
  enum airplay_anchor_hold_reason ctx_reason;
  enum airplay_anchor_hold_reason ctx_held_for;
  int rc;
  enum airplay_anchor_state to;
  unsigned actions;
  uint64_t first;
  uint64_t left;
  enum airplay_anchor_hold_reason reason;
};

#define NONE_R   ANCHOR_HOLD_NONE
#define OWN_R    ANCHOR_HOLD_OWN_AGE
#define SIB_R    ANCHOR_HOLD_SIBLING
#define A_FLUSH  (ANCHOR_ACT_TIMER_DEL | ANCHOR_ACT_LINE_RESET_IF_UNHELD)

static const struct tcase tcases[] =
{
  // name, from, event, ctx first_sent, ctx now, ctx reason, ctx held_for, rc, to, actions, first_sent, budget_left, reason
  { "t01_none_attach",                         ANCHOR_NONE,       ANCHOR_EV_ATTACH,   0, 1000, NONE_R, NONE_R, 0, ANCHOR_PENDING,    0,                                                   0, 0, NONE_R },
  { "t02_none_held",                           ANCHOR_NONE,       ANCHOR_EV_HELD,     0, 1000, NONE_R, OWN_R,  -1, ANCHOR_NONE,      0,                                                   0, 0, NONE_R },
  { "t03_none_sent",                           ANCHOR_NONE,       ANCHOR_EV_SENT,     0, 1000, NONE_R, NONE_R, -1, ANCHOR_NONE,      0,                                                   0, 0, NONE_R },
  { "t04_none_accepted",                       ANCHOR_NONE,       ANCHOR_EV_ACCEPTED, 0, 1000, NONE_R, NONE_R, -1, ANCHOR_NONE,      0,                                                   0, 0, NONE_R },
  { "t05_none_rejected",                       ANCHOR_NONE,       ANCHOR_EV_REJECTED, 0, 1000, NONE_R, NONE_R, -1, ANCHOR_NONE,      0,                                                   0, 0, NONE_R },
  { "t06_none_flush",                          ANCHOR_NONE,       ANCHOR_EV_FLUSH,    0, 1000, NONE_R, NONE_R, -1, ANCHOR_NONE,      0,                                                   0, 0, NONE_R },

  { "t07_pending_attach",                      ANCHOR_PENDING,    ANCHOR_EV_ATTACH,   0, 1000, NONE_R, NONE_R, -1, ANCHOR_PENDING,   0,                                                   0, 0, NONE_R },
  { "t08_pending_held_sibling",                ANCHOR_PENDING,    ANCHOR_EV_HELD,     0, 1000, NONE_R, SIB_R,  0, ANCHOR_PENDING,    0,  0, 0, SIB_R },
  { "t08x_pending_held_no_reason",             ANCHOR_PENDING,    ANCHOR_EV_HELD,     0, 1000, NONE_R, NONE_R, -1, ANCHOR_PENDING,   0,                                                   0, 0, NONE_R },
  { "t09_pending_held_own_age_from_none",      ANCHOR_PENDING,    ANCHOR_EV_HELD,     0, 1000, NONE_R, OWN_R,  0, ANCHOR_PENDING,    0,  0, 0, OWN_R },
  { "t10_pending_held_own_age_keeps_sibling",  ANCHOR_PENDING,    ANCHOR_EV_HELD,     0, 1000, SIB_R,  OWN_R,  0, ANCHOR_PENDING,    0,  0, 0, SIB_R },
  { "t11_pending_sent",                        ANCHOR_PENDING,    ANCHOR_EV_SENT,     0, 1000, OWN_R,  NONE_R, 0, ANCHOR_IN_FLIGHT,  ANCHOR_ACT_MARK_SENT,                                1000, 15000, NONE_R },
  { "t11b_pending_sent_keeps_first",           ANCHOR_PENDING,    ANCHOR_EV_SENT,     400, 1000, OWN_R,  NONE_R, 0, ANCHOR_IN_FLIGHT,  ANCHOR_ACT_MARK_SENT,                                400, 14400, NONE_R },
  { "t12_pending_accepted_ignored",            ANCHOR_PENDING,    ANCHOR_EV_ACCEPTED, 0, 1000,  NONE_R, NONE_R, 0, ANCHOR_PENDING,    ANCHOR_ACT_IGNORED,                                  0, 0,  NONE_R },
  { "t13_pending_rejected_ignored",            ANCHOR_PENDING,    ANCHOR_EV_REJECTED, 0, 1000,  NONE_R, NONE_R, 0, ANCHOR_PENDING,    ANCHOR_ACT_IGNORED,                                  0, 0,  NONE_R },
  { "t14_pending_flush",                       ANCHOR_PENDING,    ANCHOR_EV_FLUSH,    700, 1000,  SIB_R,  NONE_R, 0, ANCHOR_PENDING,    A_FLUSH,                                             0, 0,  NONE_R },

  { "t15_in_flight_attach",                    ANCHOR_IN_FLIGHT,  ANCHOR_EV_ATTACH,   0, 1000, NONE_R, NONE_R, -1, ANCHOR_IN_FLIGHT, 0,                                                   0, 0, NONE_R },
  { "t16_in_flight_held",                      ANCHOR_IN_FLIGHT,  ANCHOR_EV_HELD,     0, 1000, NONE_R, OWN_R,  -1, ANCHOR_IN_FLIGHT, 0,                                                   0, 0, NONE_R },
  { "t17_in_flight_sent",                      ANCHOR_IN_FLIGHT,  ANCHOR_EV_SENT,     0, 1000, NONE_R, NONE_R, -1, ANCHOR_IN_FLIGHT, 0,                                                   0, 0, NONE_R },
  { "t18_in_flight_accepted",                  ANCHOR_IN_FLIGHT,  ANCHOR_EV_ACCEPTED, 1000, 2000,  NONE_R, NONE_R, 0, ANCHOR_CONFIRMED,  ANCHOR_ACT_TIMER_DEL,                                0, 0, NONE_R },
  { "t19_in_flight_rejected_retry",            ANCHOR_IN_FLIGHT,  ANCHOR_EV_REJECTED, 1000, 5000, NONE_R, NONE_R, 0, ANCHOR_RETRY_WAIT, ANCHOR_ACT_TIMER_ARM | ANCHOR_ACT_LINE_DROP_IF_UNHELD, 1000, 11000, NONE_R },
  { "t19b_in_flight_rejected_last_ms",       ANCHOR_IN_FLIGHT,  ANCHOR_EV_REJECTED, 1000, 15999,  NONE_R, NONE_R, 0, ANCHOR_RETRY_WAIT, ANCHOR_ACT_TIMER_ARM | ANCHOR_ACT_LINE_DROP_IF_UNHELD, 1000, 1,  NONE_R },
  { "t20_in_flight_rejected_final",            ANCHOR_IN_FLIGHT,  ANCHOR_EV_REJECTED, 1000, 16000,  NONE_R, NONE_R, 0, ANCHOR_NONE,       ANCHOR_ACT_ABORT,                                    0, 0,  NONE_R },
  { "t20b_in_flight_rejected_far_past",        ANCHOR_IN_FLIGHT,  ANCHOR_EV_REJECTED, 1000, 30000, NONE_R, NONE_R, 0, ANCHOR_NONE,       ANCHOR_ACT_ABORT,                                    0, 0, NONE_R },
  { "t21_in_flight_flush",                     ANCHOR_IN_FLIGHT,  ANCHOR_EV_FLUSH,    1000, 5000,  NONE_R, NONE_R, 0, ANCHOR_PENDING,    A_FLUSH,                                             0, 0,  NONE_R },

  { "t22_retry_wait_attach",                   ANCHOR_RETRY_WAIT, ANCHOR_EV_ATTACH,   0, 1000,  NONE_R, NONE_R, -1, ANCHOR_RETRY_WAIT, 0,                                                  0, 0,  NONE_R },
  { "t23_retry_wait_held",                     ANCHOR_RETRY_WAIT, ANCHOR_EV_HELD,     0, 1000,  NONE_R, OWN_R,  -1, ANCHOR_RETRY_WAIT, 0,                                                  0, 0,  NONE_R },
  { "t24_retry_wait_sent",                     ANCHOR_RETRY_WAIT, ANCHOR_EV_SENT,     1000, 5000,  NONE_R, NONE_R, 0, ANCHOR_IN_FLIGHT,  ANCHOR_ACT_MARK_SENT,                                1000, 11000,  NONE_R },
  { "t25_retry_wait_accepted_ignored",         ANCHOR_RETRY_WAIT, ANCHOR_EV_ACCEPTED, 1000, 5000,  NONE_R, NONE_R, 0, ANCHOR_RETRY_WAIT, ANCHOR_ACT_IGNORED,                                  1000, 11000,  NONE_R },
  { "t26_retry_wait_rejected_ignored",         ANCHOR_RETRY_WAIT, ANCHOR_EV_REJECTED, 1000, 5000,  NONE_R, NONE_R, 0, ANCHOR_RETRY_WAIT, ANCHOR_ACT_IGNORED,                                  1000, 11000,  NONE_R },
  { "t27_retry_wait_flush",                    ANCHOR_RETRY_WAIT, ANCHOR_EV_FLUSH,    1000, 5000,  NONE_R, NONE_R, 0, ANCHOR_PENDING,    A_FLUSH,                                             0, 0,  NONE_R },

  { "t28_confirmed_attach",                    ANCHOR_CONFIRMED,  ANCHOR_EV_ATTACH,   0, 1000, NONE_R, NONE_R, -1, ANCHOR_CONFIRMED, 0,                                                   0, 0, NONE_R },
  { "t29_confirmed_held",                      ANCHOR_CONFIRMED,  ANCHOR_EV_HELD,     0, 1000, NONE_R, OWN_R,  -1, ANCHOR_CONFIRMED, 0,                                                   0, 0, NONE_R },
  { "t30_confirmed_sent",                      ANCHOR_CONFIRMED,  ANCHOR_EV_SENT,     0, 1000, NONE_R, NONE_R, -1, ANCHOR_CONFIRMED, 0,                                                   0, 0, NONE_R },
  { "t31_confirmed_accepted_ignored",          ANCHOR_CONFIRMED,  ANCHOR_EV_ACCEPTED, 1000, 5000, NONE_R, NONE_R, 0, ANCHOR_CONFIRMED,  ANCHOR_ACT_IGNORED,                                  1000, 11000, NONE_R },
  { "t32_confirmed_rejected_ignored",          ANCHOR_CONFIRMED,  ANCHOR_EV_REJECTED, 1000, 5000, NONE_R, NONE_R, 0, ANCHOR_CONFIRMED,  ANCHOR_ACT_IGNORED,                                  1000, 11000, NONE_R },
  { "t33_confirmed_flush",                     ANCHOR_CONFIRMED,  ANCHOR_EV_FLUSH,    1000, 5000, NONE_R, NONE_R, 0, ANCHOR_PENDING,    A_FLUSH,                                             0, 0, NONE_R },
};

static void
run_tcase(const struct tcase *tc)
{
  struct airplay_anchor_ctx ctx;
  struct airplay_anchor_result res;
  int rc;

  case_begin(tc->name);

  ctx.first_sent_ms = tc->ctx_first;
  ctx.now_ms = tc->ctx_now;
  ctx.hold_reason = tc->ctx_reason;
  ctx.held_for = tc->ctx_held_for;

  // Poison the result: the function must fill every field
  memset(&res, 0xa5, sizeof(res));

  rc = airplay_anchor_transition(tc->from, tc->ev, &ctx, BUDGET_MS, &res);

  CHECK(rc == tc->rc);
  CHECK(res.state == tc->to);
  CHECK(res.actions == tc->actions);
  CHECK(res.first_sent_ms == tc->first);
  CHECK(res.budget_left_ms == tc->left);
  CHECK(res.hold_reason == tc->reason);

  case_end();
}


/* --------------------------------- Sweep ---------------------------------- */

// For every state and event: whether the pair is legal, and the states and
// actions a legal result may have. This is written out separately from the
// cases above so that a cell added or changed later is noticed.
#define N_STATES 5
#define N_EVENTS 6

static const bool legal[N_STATES][N_EVENTS] =
{
  // ATTACH HELD   SENT   ACCEPTED REJECTED FLUSH
  { true,  false, false, false,   false,   false },  // NONE
  { false, true,  true,  true,    true,    true  },  // PENDING
  { false, false, false, true,    true,    true  },  // IN_FLIGHT
  { false, false, true,  true,    true,    true  },  // RETRY_WAIT
  { false, false, false, true,    true,    true  },  // CONFIRMED
};

static unsigned
allowed_states(enum airplay_anchor_state from, enum airplay_anchor_event ev)
{
  switch (ev)
    {
      case ANCHOR_EV_ATTACH:
	return 1u << ANCHOR_PENDING;
      case ANCHOR_EV_HELD:
	return 1u << ANCHOR_PENDING;
      case ANCHOR_EV_SENT:
	return 1u << ANCHOR_IN_FLIGHT;
      case ANCHOR_EV_ACCEPTED:
	return (from == ANCHOR_IN_FLIGHT) ? 1u << ANCHOR_CONFIRMED : 1u << from;
      case ANCHOR_EV_REJECTED:
	return (from == ANCHOR_IN_FLIGHT) ? (1u << ANCHOR_RETRY_WAIT) | (1u << ANCHOR_NONE) : 1u << from;
      case ANCHOR_EV_FLUSH:
	return 1u << ANCHOR_PENDING;
    }

  return 0;
}

static unsigned
allowed_actions(enum airplay_anchor_state from, enum airplay_anchor_event ev)
{
  switch (ev)
    {
      case ANCHOR_EV_ATTACH:
      case ANCHOR_EV_HELD:
	return 0;
      case ANCHOR_EV_SENT:
	return ANCHOR_ACT_MARK_SENT;
      case ANCHOR_EV_ACCEPTED:
	return (from == ANCHOR_IN_FLIGHT) ? ANCHOR_ACT_TIMER_DEL : ANCHOR_ACT_IGNORED;
      case ANCHOR_EV_REJECTED:
	return (from == ANCHOR_IN_FLIGHT) ? (ANCHOR_ACT_TIMER_ARM | ANCHOR_ACT_LINE_DROP_IF_UNHELD | ANCHOR_ACT_ABORT) : ANCHOR_ACT_IGNORED;
      case ANCHOR_EV_FLUSH:
	return A_FLUSH;
    }

  return 0;
}

static void
t_sweep_all_cells(void)
{
  static const struct { uint64_t first, now; } clocks[] = { { 1000, 5000 }, { 1000, 20000 } };
  static const enum airplay_anchor_hold_reason reasons[] = { ANCHOR_HOLD_NONE, ANCHOR_HOLD_SIBLING };
  struct airplay_anchor_ctx ctx;
  struct airplay_anchor_result res;
  int from, ev, b, r, rc;

  case_begin("t_sweep_all_cells");

  for (from = 0; from < N_STATES; from++)
    for (ev = 0; ev < N_EVENTS; ev++)
      for (b = 0; b < 2; b++)
	for (r = 0; r < 2; r++)
	  {
	    ctx.first_sent_ms = clocks[b].first;
	    ctx.now_ms = clocks[b].now;
	    ctx.hold_reason = reasons[r];
	    ctx.held_for = ANCHOR_HOLD_OWN_AGE;

	    rc = airplay_anchor_transition(from, ev, &ctx, BUDGET_MS, &res);

	    CHECK((rc == 0) == legal[from][ev]);
	    CHECK(rc == 0 || rc == -1);

	    if (rc != 0)
	      {
		// An illegal pair changes nothing
		CHECK(res.state == (enum airplay_anchor_state)from);
		CHECK(res.actions == 0);
		CHECK(res.first_sent_ms == ctx.first_sent_ms);
		CHECK(res.hold_reason == ctx.hold_reason);
		continue;
	      }

	    CHECK(((1u << res.state) & allowed_states(from, ev)) != 0);
	    CHECK((res.actions & ~allowed_actions(from, ev)) == 0);

	    // The retry timer is armed only on entry to the retry wait
	    CHECK(((res.actions & ANCHOR_ACT_TIMER_ARM) != 0) == (res.state == ANCHOR_RETRY_WAIT && from != ANCHOR_RETRY_WAIT));

	    // The anchor start is cleared, kept, or set to the clock by a send
	    CHECK(res.first_sent_ms == 0 || res.first_sent_ms == ctx.first_sent_ms
		  || (ev == ANCHOR_EV_SENT && res.first_sent_ms == ctx.now_ms));

	    // What is left of the budget never exceeds it
	    CHECK(res.budget_left_ms <= BUDGET_MS);

	    // The anchor start changes only on a send, an answer, a flush or an attach
	    if (!(ev == ANCHOR_EV_SENT || ev == ANCHOR_EV_ACCEPTED || ev == ANCHOR_EV_REJECTED
		  || ev == ANCHOR_EV_FLUSH || ev == ANCHOR_EV_ATTACH))
	      CHECK(res.first_sent_ms == ctx.first_sent_ms);
	  }

  case_end();
}


/* ------------------------------- Predicates ------------------------------- */

static void
p_holds_line(void)
{
  case_begin("p_holds_line");

  CHECK(!airplay_anchor_holds_line(ANCHOR_NONE));
  CHECK(!airplay_anchor_holds_line(ANCHOR_PENDING));
  CHECK(airplay_anchor_holds_line(ANCHOR_IN_FLIGHT));
  CHECK(!airplay_anchor_holds_line(ANCHOR_RETRY_WAIT));
  CHECK(airplay_anchor_holds_line(ANCHOR_CONFIRMED));

  case_end();
}

// Every combination of the five flags and the five anchor states, with the
// expected value worked out on its own: only the one combination of held,
// buffered, streaming, carrying audio, not stopping and accepted pauses
static void
p_pause_due_all(void)
{
  struct airplay_pause_in in;
  unsigned bits;
  int anchor;
  int due_count = 0;
  bool expected;
  bool got;

  case_begin("p_pause_due_all");

  for (bits = 0; bits < 32; bits++)
    for (anchor = ANCHOR_NONE; anchor <= ANCHOR_CONFIRMED; anchor++)
      {
	in.buffered = (bits & 1) != 0;
	in.streaming = (bits & 2) != 0;
	in.held = (bits & 4) != 0;
	in.suppressed = (bits & 8) != 0;
	in.stopping = (bits & 16) != 0;
	in.anchor = anchor;

	expected = (bits == (1 | 2 | 4)) && (anchor == ANCHOR_CONFIRMED);
	got = airplay_anchor_pause_due(&in);
	if (got != expected)
	  printf("FAIL p_pause_due_all: flags 0x%02x anchor %s gave %d\n", bits, airplay_anchor_state_name(anchor), got);
	CHECK(got == expected);
	if (got)
	  due_count++;
      }

  CHECK(due_count == 1);

  case_end();
}

static void
pause_in_base(struct airplay_pause_in *in)
{
  in->buffered = true;
  in->streaming = true;
  in->held = true;
  in->suppressed = false;
  in->stopping = false;
  in->anchor = ANCHOR_CONFIRMED;
}

static void
p_pause_due_named(void)
{
  struct airplay_pause_in in;

  case_begin("p_pause_due_named");

  // Held with its anchor accepted: paused now
  pause_in_base(&in);
  CHECK(airplay_anchor_pause_due(&in));

  // Held while the anchor is out: not yet, the acceptance pauses it
  pause_in_base(&in);
  in.anchor = ANCHOR_IN_FLIGHT;
  CHECK(!airplay_anchor_pause_due(&in));

  // Not held
  pause_in_base(&in);
  in.held = false;
  CHECK(!airplay_anchor_pause_due(&in));

  // Carries no audio (an Apple TV leading its HomePods)
  pause_in_base(&in);
  in.suppressed = true;
  CHECK(!airplay_anchor_pause_due(&in));

  // Stopping
  pause_in_base(&in);
  in.stopping = true;
  CHECK(!airplay_anchor_pause_due(&in));

  // Connected, not streaming
  pause_in_base(&in);
  in.streaming = false;
  CHECK(!airplay_anchor_pause_due(&in));

  // Not buffered
  pause_in_base(&in);
  in.buffered = false;
  CHECK(!airplay_anchor_pause_due(&in));

  // A pending or retrying anchor
  pause_in_base(&in);
  in.anchor = ANCHOR_PENDING;
  CHECK(!airplay_anchor_pause_due(&in));
  in.anchor = ANCHOR_RETRY_WAIT;
  CHECK(!airplay_anchor_pause_due(&in));

  case_end();
}

static void
p_within_hold_in_flight_inside(void)
{
  case_begin("p_within_hold_in_flight_inside");
  CHECK(airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, 1000, 1150, 200));
  CHECK(airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, 1000, 1000, 200));
  case_end();
}

static void
p_within_hold_in_flight_at_bound(void)
{
  case_begin("p_within_hold_in_flight_at_bound");
  CHECK(!airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, 1000, 1200, 200));
  CHECK(!airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, 1000, 1500, 200));
  case_end();
}

static void
p_within_hold_other_states(void)
{
  case_begin("p_within_hold_other_states");
  CHECK(!airplay_anchor_within_hold(ANCHOR_NONE, 1000, 1100, 200));
  CHECK(!airplay_anchor_within_hold(ANCHOR_PENDING, 1000, 1100, 200));
  CHECK(!airplay_anchor_within_hold(ANCHOR_RETRY_WAIT, 1000, 1100, 200));
  CHECK(!airplay_anchor_within_hold(ANCHOR_CONFIRMED, 1000, 1100, 200));
  case_end();
}

static void
p_within_hold_wrap(void)
{
  case_begin("p_within_hold_wrap");
  // Sent just below the largest value, read just after the counter wrapped
  CHECK(airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, UINT64_MAX - 50, 100, 200));
  CHECK(!airplay_anchor_within_hold(ANCHOR_IN_FLIGHT, UINT64_MAX - 50, 200, 200));
  case_end();
}

static void
p_names(void)
{
  case_begin("p_names");
  CHECK(strcmp(airplay_anchor_state_name(ANCHOR_IN_FLIGHT), "IN_FLIGHT") == 0);
  CHECK(strcmp(airplay_anchor_event_name(ANCHOR_EV_REJECTED), "REJECTED") == 0);
  CHECK(strcmp(airplay_anchor_state_name((enum airplay_anchor_state)99), "?") == 0);
  CHECK(strcmp(airplay_anchor_event_name((enum airplay_anchor_event)99), "?") == 0);
  CHECK(ANCHOR_NONE == 0);
  case_end();
}


/* ---------------------------- First anchor hold ---------------------------- */

#define MIN_AGE        1200
#define SIBLING_WAIT   500
#define GROUP_WAIT     2500

static struct airplay_anchor_hold_in
hold_in(uint64_t age)
{
  struct airplay_anchor_hold_in in;

  memset(&in, 0, sizeof(in));
  in.peer_known = true;
  in.own_age_ms = age;

  return in;
}

static void
h_own_age_holds(void)
{
  struct airplay_anchor_hold_in in = hold_in(0);

  case_begin("h_own_age_holds");
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_OWN_AGE);
  in.own_age_ms = MIN_AGE - 1;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_OWN_AGE);

  // Whatever the siblings are doing, and whichever wait applies
  in.sibling_starting = true;
  in.sibling_young = true;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_OWN_AGE);

  // A suppressed session still waits for its own clock peer
  in.suppressed = true;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_OWN_AGE);
  case_end();
}

static void
h_solo_released_past_min_age(void)
{
  struct airplay_anchor_hold_in in = hold_in(MIN_AGE);

  case_begin("h_solo_released_past_min_age");
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = MIN_AGE + 1;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = 60000;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}

static void
h_sibling_starting_holds_to_cap(void)
{
  struct airplay_anchor_hold_in in = hold_in(MIN_AGE);

  case_begin("h_sibling_starting_holds_to_cap");
  in.sibling_starting = true;

  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_SIBLING);
  in.own_age_ms = MIN_AGE + SIBLING_WAIT;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_SIBLING);
  in.own_age_ms = MIN_AGE + GROUP_WAIT - 1;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_SIBLING);

  // Released at the cap, and not before it is reached
  in.own_age_ms = MIN_AGE + GROUP_WAIT;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = MIN_AGE + GROUP_WAIT + 1000;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}

static void
h_young_sibling_holds_to_sibling_wait(void)
{
  struct airplay_anchor_hold_in in = hold_in(MIN_AGE);

  case_begin("h_young_sibling_holds_to_sibling_wait");
  in.sibling_young = true;

  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_SIBLING);
  in.own_age_ms = MIN_AGE + SIBLING_WAIT - 1;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_SIBLING);
  in.own_age_ms = MIN_AGE + SIBLING_WAIT;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);

  // The longer wait of a group's first start holds a young sibling as well
  in.own_age_ms = MIN_AGE + SIBLING_WAIT;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_SIBLING);
  in.own_age_ms = MIN_AGE + GROUP_WAIT;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}

static void
h_no_sibling_waiting_releases(void)
{
  struct airplay_anchor_hold_in in = hold_in(MIN_AGE);

  case_begin("h_no_sibling_waiting_releases");
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = MIN_AGE + 100;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}

static void
h_suppressed_never_waits_for_sibling(void)
{
  struct airplay_anchor_hold_in in = hold_in(MIN_AGE);

  case_begin("h_suppressed_never_waits_for_sibling");
  in.suppressed = true;
  in.sibling_starting = true;
  in.sibling_young = true;

  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = MIN_AGE + 100;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}

static void
h_unknown_peer_released(void)
{
  struct airplay_anchor_hold_in in = hold_in(0);

  case_begin("h_unknown_peer_released");
  in.peer_known = false;
  in.sibling_starting = true;
  in.sibling_young = true;

  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, GROUP_WAIT) == ANCHOR_HOLD_NONE);
  in.own_age_ms = MIN_AGE + 100;
  CHECK(airplay_anchor_start_hold(&in, MIN_AGE, SIBLING_WAIT) == ANCHOR_HOLD_NONE);
  case_end();
}


/* ---------------------------- Scripted sequences --------------------------- */

#define SIM_SESSIONS 4

struct sim_session
{
  enum airplay_anchor_state state;
  uint64_t first_sent;
  enum airplay_anchor_hold_reason reason;
  bool live;
  bool timer_armed;
  uint64_t sent_ms;
  int sends;
};

// Several sessions on one shared line. step() applies a transition the way the
// daemon's writer does and mirrors the timer, the budget, the reason and the
// shared line, so that a sequence can be written as events and expectations.
struct sim
{
  struct sim_session s[SIM_SESSIONS];
  bool line_mapped;
  int line_drops;
  uint64_t budget_ms;
  uint64_t now_ms;
  // A session that must be in a given state after every step, or -1
  int watch_idx;
  enum airplay_anchor_state watch_state;
};

static void
sim_init(struct sim *m, uint64_t budget_ms)
{
  int i;

  memset(m, 0, sizeof(*m));
  m->budget_ms = budget_ms;
  m->now_ms = 1000;
  m->watch_idx = -1;
  for (i = 0; i < SIM_SESSIONS; i++)
    {
      m->s[i].state = ANCHOR_NONE;
      m->s[i].live = true;
    }
}

static void
sim_advance(struct sim *m, uint64_t ms)
{
  m->now_ms += ms;
}

static int
sim_holders(const struct sim *m, int except)
{
  int i, n = 0;

  for (i = 0; i < SIM_SESSIONS; i++)
    {
      if (i == except || !m->s[i].live)
	continue;
      if (airplay_anchor_holds_line(m->s[i].state))
	n++;
    }

  return n;
}

// Returns the action set, or -1 for an illegal event
static int
step(struct sim *m, int idx, enum airplay_anchor_event ev, enum airplay_anchor_hold_reason held_for)
{
  struct sim_session *s = &m->s[idx];
  struct airplay_anchor_ctx ctx;
  struct airplay_anchor_result res;
  int i;

  ctx.first_sent_ms = s->first_sent;
  ctx.now_ms = m->now_ms;
  ctx.hold_reason = s->reason;
  ctx.held_for = held_for;

  if (airplay_anchor_transition(s->state, ev, &ctx, m->budget_ms, &res) < 0)
    {
      CHECK(res.state == s->state);
      CHECK(res.actions == 0);
      return -1;
    }

  // The retry timer is one-shot: a retry is sent because it fired
  if (s->state == ANCHOR_RETRY_WAIT && ev == ANCHOR_EV_SENT)
    s->timer_armed = false;

  s->state = res.state;
  s->first_sent = res.first_sent_ms;
  s->reason = res.hold_reason;

  if (res.actions & ANCHOR_ACT_MARK_SENT)
    {
      s->sent_ms = 0;
      s->sends++;
      // The request builder creates the shared line when it is not mapped
      m->line_mapped = true;
    }
  if (res.actions & ANCHOR_ACT_TIMER_DEL)
    s->timer_armed = false;
  if (res.actions & ANCHOR_ACT_TIMER_ARM)
    s->timer_armed = true;
  if (res.actions & (ANCHOR_ACT_LINE_DROP_IF_UNHELD | ANCHOR_ACT_LINE_RESET_IF_UNHELD))
    {
      if (sim_holders(m, idx) == 0)
	{
	  if (m->line_mapped)
	    m->line_drops++;
	  m->line_mapped = false;
	}
    }

  // The timer is armed if and only if the session waits for a retry
  for (i = 0; i < SIM_SESSIONS; i++)
    CHECK(m->s[i].timer_armed == (m->s[i].state == ANCHOR_RETRY_WAIT));

  CHECK(res.budget_left_ms <= m->budget_ms);

  if (m->watch_idx >= 0)
    CHECK(m->s[m->watch_idx].state == m->watch_state);

  return (int)res.actions;
}

#define STEP(m, i, ev, held) \
  do { if (step((m), (i), (ev), (held)) < 0) { printf("FAIL %s: line %d: illegal event %s in a sequence\n", cur_name, __LINE__, airplay_anchor_event_name(ev)); cur_failed = true; } } while (0)

#define A 0
#define B 1
#define C 2

// Brings a session from attach to an accepted anchor
static void
sim_confirm(struct sim *m, int idx)
{
  STEP(m, idx, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(m, idx, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(m, idx, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
}

static void
s_cold_start_both_accept(void)
{
  struct sim m;

  case_begin("s_cold_start_both_accept");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_HELD, ANCHOR_HOLD_OWN_AGE);
  STEP(&m, B, ANCHOR_EV_HELD, ANCHOR_HOLD_OWN_AGE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(m.s[B].state == ANCHOR_CONFIRMED);
  CHECK(m.line_mapped);
  CHECK(m.s[A].first_sent == 0);
  CHECK(m.s[B].first_sent == 0);
  CHECK(m.line_drops == 0);

  case_end();
}

static void
s_rejection_while_sibling_in_flight_keeps_line(void)
{
  struct sim m;

  case_begin("s_rejection_while_sibling_in_flight_keeps_line");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_RETRY_WAIT);
  CHECK(m.s[A].timer_armed);
  CHECK(m.line_mapped);

  STEP(&m, B, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(m.s[B].state == ANCHOR_CONFIRMED);
  CHECK(m.line_drops == 0);
  CHECK(m.line_mapped);

  case_end();
}

static void
s_both_rejected(void)
{
  struct sim m;

  case_begin("s_both_rejected");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  // B still holds the line, so it is kept
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);

  // A waits for its retry and holds nothing, so the line is dropped
  STEP(&m, B, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(!m.line_mapped);
  CHECK(m.line_drops == 1);

  // The next send creates it again
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(m.s[B].state == ANCHOR_CONFIRMED);
  CHECK(m.line_mapped);

  case_end();
}

static void
s_retry_budget_exhausted(void)
{
  struct sim m;
  int ret;

  case_begin("s_retry_budget_exhausted");
  sim_init(&m, 3000);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].first_sent == 1000);
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].first_sent == 1000);

  sim_advance(&m, 1500);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].first_sent == 1000);
  // Still within the budget: 1500 ms after the first send
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].state == ANCHOR_RETRY_WAIT);

  sim_advance(&m, 1500);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  ret = step(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(ret >= 0 && (ret & ANCHOR_ACT_ABORT));
  CHECK(m.s[A].state == ANCHOR_NONE);
  CHECK(!m.s[A].timer_armed);
  CHECK(m.s[A].sends == 3);
  CHECK(m.s[A].first_sent == 0);

  case_end();
}

static void
s_answer_after_flush_ignored(void)
{
  struct sim m;
  int ret;

  case_begin("s_answer_after_flush_ignored");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_PENDING);
  CHECK(!m.s[A].timer_armed);
  // Nobody else holds the line, so the flush reset it
  CHECK(!m.line_mapped);

  ret = step(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  CHECK(ret >= 0 && (ret & ANCHOR_ACT_IGNORED));
  CHECK(m.s[A].state == ANCHOR_PENDING);

  ret = step(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(ret >= 0 && (ret & ANCHOR_ACT_IGNORED));
  CHECK(m.s[A].state == ANCHOR_PENDING);
  CHECK(m.s[A].first_sent == 0);

  case_end();
}

static void
s_flush_while_in_flight_with_confirmed_sibling(void)
{
  struct sim m;

  case_begin("s_flush_while_in_flight_with_confirmed_sibling");
  sim_init(&m, BUDGET_MS);

  sim_confirm(&m, A);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  STEP(&m, B, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.s[B].state == ANCHOR_PENDING);
  CHECK(m.line_mapped);

  // B is pending and holds nothing
  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].state == ANCHOR_PENDING);
  CHECK(!m.line_mapped);

  case_end();
}

static void
s_offset_flush_with_sibling_in_flight_keeps_line(void)
{
  struct sim m;

  case_begin("s_offset_flush_with_sibling_in_flight_keeps_line");
  sim_init(&m, BUDGET_MS);

  sim_confirm(&m, A);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);
  CHECK(m.line_drops == 0);

  STEP(&m, B, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(m.s[B].state == ANCHOR_CONFIRMED);
  CHECK(m.line_mapped);
  CHECK(m.line_drops == 0);

  case_end();
}

static void
s_flush_in_retry_wait_cancels_timer(void)
{
  struct sim m;

  case_begin("s_flush_in_retry_wait_cancels_timer");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].timer_armed);

  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].state == ANCHOR_PENDING);
  CHECK(!m.s[A].timer_armed);
  // A flush closes the anchor, so its budget starts afresh with the next send
  CHECK(m.s[A].first_sent == 0);

  case_end();
}

static void
s_failed_session_never_holds(void)
{
  struct sim m;

  case_begin("s_failed_session_never_holds");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  // B fails: no event, the session just stops counting
  m.s[B].live = false;

  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(!m.line_mapped);

  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);

  // B is still in flight as far as its own state goes, but does not hold the line
  CHECK(m.s[B].state == ANCHOR_IN_FLIGHT);
  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(!m.line_mapped);

  case_end();
}

static void
s_hold_bound_expiry(void)
{
  struct sim m;

  case_begin("s_hold_bound_expiry");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  m.s[A].sent_ms = 1000;

  CHECK(airplay_anchor_within_hold(m.s[A].state, m.s[A].sent_ms, 1150, 200));
  CHECK(!airplay_anchor_within_hold(m.s[A].state, m.s[A].sent_ms, 1200, 200));

  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  CHECK(!airplay_anchor_within_hold(m.s[A].state, m.s[A].sent_ms, 1250, 200));
  CHECK(airplay_anchor_holds_line(m.s[A].state));

  case_end();
}

static void
s_held_reason_sticky(void)
{
  struct sim m;

  case_begin("s_held_reason_sticky");
  sim_init(&m, BUDGET_MS);

  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].reason == ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_HELD, ANCHOR_HOLD_OWN_AGE);
  CHECK(m.s[A].reason == ANCHOR_HOLD_OWN_AGE);
  STEP(&m, A, ANCHOR_EV_HELD, ANCHOR_HOLD_SIBLING);
  CHECK(m.s[A].reason == ANCHOR_HOLD_SIBLING);
  STEP(&m, A, ANCHOR_EV_HELD, ANCHOR_HOLD_OWN_AGE);
  CHECK(m.s[A].reason == ANCHOR_HOLD_SIBLING);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].reason == ANCHOR_HOLD_NONE);

  STEP(&m, B, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_HELD, ANCHOR_HOLD_SIBLING);
  CHECK(m.s[B].reason == ANCHOR_HOLD_SIBLING);
  STEP(&m, B, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.s[B].reason == ANCHOR_HOLD_NONE);

  case_end();
}

static void
s_misattributed_answer_chain(void)
{
  struct sim m;
  int ret;

  case_begin("s_misattributed_answer_chain");
  sim_init(&m, BUDGET_MS);

  // An anchor is overtaken by a flush, a new anchor is sent, and the old
  // anchor's late rejection is taken for the new anchor's
  STEP(&m, A, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);
  CHECK(m.s[A].state == ANCHOR_RETRY_WAIT);
  CHECK(m.s[A].timer_armed);

  // The real answer to the new anchor is ignored
  ret = step(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  CHECK(ret >= 0 && (ret & ANCHOR_ACT_IGNORED));

  // The retry is sent and accepted
  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  // step() has checked after every event that the timer was armed only in the
  // retry wait, so a confirmed session never has a retry pending
  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(!m.s[A].timer_armed);

  case_end();
}

static void
s_group_pause_resume(void)
{
  struct sim m;

  case_begin("s_group_pause_resume");
  sim_init(&m, BUDGET_MS);

  sim_confirm(&m, A);
  sim_confirm(&m, B);

  STEP(&m, A, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);
  STEP(&m, B, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  CHECK(!m.line_mapped);

  STEP(&m, A, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  CHECK(m.line_mapped);
  STEP(&m, B, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, A, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);
  STEP(&m, B, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[A].state == ANCHOR_CONFIRMED);
  CHECK(m.s[B].state == ANCHOR_CONFIRMED);
  CHECK(m.line_mapped);

  case_end();
}

static void
s_join_while_playing(void)
{
  struct sim m;

  case_begin("s_join_while_playing");
  sim_init(&m, BUDGET_MS);

  sim_confirm(&m, A);
  m.watch_idx = A;
  m.watch_state = ANCHOR_CONFIRMED;
  m.line_drops = 0;

  STEP(&m, C, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
  STEP(&m, C, ANCHOR_EV_HELD, ANCHOR_HOLD_OWN_AGE);
  STEP(&m, C, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);
  STEP(&m, C, ANCHOR_EV_ACCEPTED, ANCHOR_HOLD_NONE);

  CHECK(m.s[C].state == ANCHOR_CONFIRMED);
  CHECK(m.line_mapped);
  CHECK(m.line_drops == 0);

  case_end();
}


int
main(int argc, char **argv)
{
  size_t i;

  verbose = (argc > 1 && strcmp(argv[1], "-v") == 0);

  for (i = 0; i < sizeof(tcases) / sizeof(tcases[0]); i++)
    run_tcase(&tcases[i]);

  t_sweep_all_cells();

  p_holds_line();
  p_pause_due_all();
  p_pause_due_named();
  p_within_hold_in_flight_inside();
  p_within_hold_in_flight_at_bound();
  p_within_hold_other_states();
  p_within_hold_wrap();
  p_names();

  h_own_age_holds();
  h_solo_released_past_min_age();
  h_sibling_starting_holds_to_cap();
  h_young_sibling_holds_to_sibling_wait();
  h_no_sibling_waiting_releases();
  h_suppressed_never_waits_for_sibling();
  h_unknown_peer_released();

  s_cold_start_both_accept();
  s_rejection_while_sibling_in_flight_keeps_line();
  s_both_rejected();
  s_retry_budget_exhausted();
  s_answer_after_flush_ignored();
  s_flush_while_in_flight_with_confirmed_sibling();
  s_offset_flush_with_sibling_in_flight_keeps_line();
  s_flush_in_retry_wait_cancels_timer();
  s_failed_session_never_holds();
  s_hold_bound_expiry();
  s_held_reason_sticky();
  s_misattributed_answer_chain();
  s_group_pause_resume();
  s_join_while_playing();

  printf("%d cases, %d failed\n", cases_run, cases_failed);

  return cases_failed ? 1 : 0;
}
