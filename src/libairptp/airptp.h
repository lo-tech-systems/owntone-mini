#ifndef __AIRPTP_H__
#define __AIRPTP_H__

#include <inttypes.h>

/* libairptp supports three modes of operation:
 * - Running a shared, standalone ptp daemon. In this case you will bind the ptp
 *   ports with airptp_daemon_bind() and then start with airptp_daemon_start()
 *   where is_shared is true.
 * - Running a private ptp daemon. You still bind and start (with is_shared
 *   false), but other processes using libairptpd won't be able to find it.
 * - As a library facilitating making requests to a ptp daemon, shared or
 *   private.
 */

struct airptp_handle;

// How the caller should rank a log line. Nearly every line is debugging
// detail; a line worth seeing at an ordinary log level says so
enum airptp_severity
{
  AIRPTP_SEV_INFO = 0,
  AIRPTP_SEV_DEBUG = 1,
};

struct airptp_callbacks
{
  // Optional - set name of thread
  void (*thread_name_set)(const char *name);

  // Debugging
  void (*hexdump)(const char *msg, uint8_t *data, size_t data_len);
  void (*logmsg)(enum airptp_severity severity, const char *fmt, ...);
};

void
airptp_callbacks_register(struct airptp_callbacks *cb);

// Returns a handle if it was possible to bind to port 319 and 320. This
// normally requires root privilies. If node is non-NULL will bind to that
// specific address.
struct airptp_handle *
airptp_daemon_bind(const char *node);

// Starts a PTP daemon. Ports must have been bound already. Starting the daemon
// does not require privileges.
int
airptp_daemon_start(struct airptp_handle *hdl, uint64_t clock_id_seed, bool is_shared);

// Returns a handle if the host is running a compatible airptp daemon.
struct airptp_handle *
airptp_daemon_find(void);

// Statistics on what a peer has sent us since it was added. Timestamps are
// CLOCK_MONOTONIC milliseconds.
struct airptp_peer_stats
{
  uint64_t added_ms;
  uint64_t first_delay_req_ms;   // 0 if none yet
  uint64_t last_delay_req_ms;
  uint32_t delay_req_count;      // Delay_Req and Pdelay_Req together
  uint32_t pdelay_req_count;
  uint32_t signaling_count;

  // What we sent the peer: Sync (not its Follow_Up) and Announce messages
  // that left the socket whole, and sends to it of any message on the peer
  // list that failed or were short
  uint32_t sync_sent;
  uint32_t announce_sent;
  uint32_t send_errors;
};

int
airptp_peer_add(uint32_t *peer_id, const char *addr, struct airptp_handle *hdl);

void
airptp_peer_remove(uint32_t peer_id, struct airptp_handle *hdl);

// Thread-safe and non-blocking. Returns 0 if the peer is known to an
// in-process daemon, -1 otherwise (unknown id, daemon in another process).
int
airptp_peer_stats_get(uint32_t peer_id, struct airptp_peer_stats *stats, struct airptp_handle *hdl);

// Frees ressources (incl. stops daemon if relevant)
void
airptp_end(struct airptp_handle *hdl);

// exit_cb?

int
airptp_clock_id_get(uint64_t *clock_id, struct airptp_handle *hdl);

const char *
airptp_errmsg_get(void);

// By default airptp uses ports 319 and 320 as set by the standard, but for
// testing you can override that here.
void
airptp_ports_override(unsigned short event_port, unsigned short general_port);

#endif // __AIRPTP_H__
