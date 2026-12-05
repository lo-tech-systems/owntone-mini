/* Part of owntone-mini, derived from OwnTone (GPL v2 or later, see COPYING).
 * Modified for owntone-mini. Modifications Copyright (C) 2026 James Pearce */

#ifndef __PTPD_H__
#define __PTPD_H__

uint64_t
ptpd_clock_id_get(void);

int
ptpd_slave_add(uint32_t *slave_id, const char *addr);

// Why the latest failed call on the calling thread failed, for example
// ptpd_slave_add(). Never NULL.
const char *
ptpd_errmsg_get(void);

void
ptpd_slave_remove(uint32_t slave_id);

// What a slave has sent our ptp service since it was added, and what our
// service sent it: Sync and Announce messages, and sends that failed.
// Timestamps are CLOCK_MONOTONIC milliseconds, first_delay_req_ms is 0 until a
// delay request has arrived.
struct ptpd_peer_stats
{
  uint64_t added_ms;
  uint64_t first_delay_req_ms;
  uint64_t last_delay_req_ms;
  uint32_t delay_req_count;
  uint32_t pdelay_req_count;
  uint32_t signaling_count;
  uint32_t sync_sent;
  uint32_t announce_sent;
  uint32_t send_errors;
};

// Never blocks, safe to call from any thread. Returns -1 if the slave is not
// known or its statistics are not available.
int
ptpd_peer_stats_get(uint32_t slave_id, struct ptpd_peer_stats *stats);

// Looks for a shared airptpd daemon. If not found, binds priviliged ports 319
// and 320, so must be called before the server drops priviliges.
int
ptpd_find_or_bind(void);

int
ptpd_init(uint64_t clock_id_seed);

void
ptpd_deinit(void);

// Reads CLOCK_MONOTONIC, since that is the timescale libairptp distributes
// as PTP grandmaster (see src/libairptp/src/ptp_msg_handle.c). *frac is the
// fraction of a second as a 2^64 fixed-point value.
int
ptpd_network_time_get(uint64_t *secs, uint64_t *frac);

#endif /* !__PTPD_H__ */
