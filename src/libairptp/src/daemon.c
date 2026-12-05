/*
MIT License

Copyright (c) 2026 OwnTone

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>

// For shm_open
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>

#include "airptp_internal.h"
#include "ptp_definitions.h"
#include "ptp_msg_handle.h"

#define DAEMON_INTERVAL_SECS_SHM_UPDATE 5
// A gap in a peer's Delay_Req longer than this ends its probe streak
#define DAEMON_PROBE_STREAK_GAP_MS 3000
// How long a probing peer may keep announcing its own grandmaster before it is
// logged as not following our clock (a following one stops within ~0.4 s)
#define DAEMON_OWN_GM_SPAN_MS 5000

struct daemon_start_result
{
  enum airptp_error retval;
  const char *errmsg;
  struct airptp_daemon_info daemon_info;
};

static struct timeval daemon_send_announce_tv =
{
  .tv_sec = AIRPTP_INTERVAL_MS_ANNOUNCE / 1000,
  .tv_usec = (AIRPTP_INTERVAL_MS_ANNOUNCE % 1000) * 1000
};
static struct timeval daemon_send_signaling_tv =
{
  .tv_sec = AIRPTP_INTERVAL_MS_SIGNALING / 1000,
  .tv_usec = (AIRPTP_INTERVAL_MS_SIGNALING % 1000) * 1000
};
static struct timeval daemon_send_sync_tv =
{
  .tv_sec = AIRPTP_INTERVAL_MS_SYNC / 1000,
  .tv_usec = (AIRPTP_INTERVAL_MS_SYNC % 1000) * 1000
};
static struct timeval daemon_shm_update_tv =
{
  .tv_sec = DAEMON_INTERVAL_SECS_SHM_UPDATE,
  .tv_usec = 0
};

static void
daemon_info_fill(struct airptp_daemon_info *info, uint64_t clock_id, struct airptp_service *event_svc, struct airptp_service *general_svc)
{
  info->version_major = AIRPTP_SHM_STRUCTS_VERSION_MAJOR;
  info->version_minor = AIRPTP_SHM_STRUCTS_VERSION_MINOR;
  info->clock_id = clock_id;
  // Wall clock on purpose: this stamp is part of the shared-memory layout that
  // another process may read (airptp_daemon_find()), and a step of the clock
  // only delays that process finding the daemon
  info->ts = time(NULL);
  info->event_port = event_svc->port;
  info->general_port = general_svc->port;
  info->ipv4_enabled = (event_svc->socket.fd4 >= 0 && general_svc->socket.fd4 >= 0);
  info->ipv6_enabled = (event_svc->socket.fd6 >= 0 && general_svc->socket.fd6 >= 0);
}

static void
daemon_shm_destroy(struct airptp_daemon_info *shm, int fd)
{
  if (shm != MAP_FAILED)
    munmap(shm, sizeof(struct airptp_daemon_info));
  if (fd >= 0)
    close(fd);
  shm_unlink(AIRPTP_SHM_NAME);
}

static int
daemon_shm_create(struct airptp_daemon_info **shm, uint64_t clock_id, struct airptp_service *event_svc, struct airptp_service *general_svc)
{
  struct airptp_daemon_info *info = MAP_FAILED;
  int fd;
  int ret;

  shm_unlink(AIRPTP_SHM_NAME);

  fd = shm_open(AIRPTP_SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0644);
  if (fd < 0)
    goto error;

  ret = ftruncate(fd, sizeof(struct airptp_daemon_info));
  if (ret < 0)
    goto error;

  info = mmap(NULL, sizeof(struct airptp_daemon_info), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (info == MAP_FAILED)
    goto error;

  daemon_info_fill(info, clock_id, event_svc, general_svc);

  *shm = info;

  return fd;

 error:
  daemon_shm_destroy(info, fd);
  return -1;   
}

static void
service_stop(struct airptp_service *svc)
{
  if (svc->ev4)
    event_free(svc->ev4);
  if (svc->ev6)
    event_free(svc->ev6);

  svc->ev4 = NULL;
  svc->ev6 = NULL;
}

static int
service_start(struct airptp_service *svc, event_callback_fn cb, struct airptp_daemon *daemon)
{
  if (svc->socket.fd4 >= 0) {
    svc->ev4 = event_new(daemon->evbase, svc->socket.fd4, EV_READ | EV_PERSIST, cb, daemon);
    if (!svc->ev4)
      goto error;

    event_add(svc->ev4, NULL);
  }

  if (svc->socket.fd6 >= 0) {
    svc->ev6 = event_new(daemon->evbase, svc->socket.fd6, EV_READ | EV_PERSIST, cb, daemon);
    if (!svc->ev6)
      goto error;

    event_add(svc->ev6, NULL);
  }

  return 0;

 error:
  service_stop(svc);
  return -1;
}


/* ------------------------------ Peer handling ----------------------------- */

static uint64_t
now_ms(void)
{  return utils_now_ms();}

static void
peer_stats_slot_free(struct airptp_daemon *daemon, struct airptp_peer *peer)
{
  if (peer->stats_slot < 0)
    return;

  atomic_store_explicit(&daemon->peer_stats[peer->stats_slot].id, 0, memory_order_release);
}

static void
peer_clear(struct airptp_peer *peer)
{
  memset(peer, 0, sizeof(struct airptp_peer));
}

static void
peers_prune(struct airptp_daemon *daemon)
{
  struct airptp_peer *peer;
  int i;
  int n_pruned;

  for (i = 0, n_pruned = 0; i < daemon->num_peers; i++)
    {
      peer = &daemon->peers[i];
      if (!peer->is_active)
	{
	  airptp_logmsg(AIRPTP_SEV_DEBUG, "Removing inactive peer with id %" PRIu32, peer->id);
	  peer_stats_slot_free(daemon, peer);
	  peer_clear(peer);
	  n_pruned++;
	  continue;
	}

      if (n_pruned > 0)
	daemon->peers[i - n_pruned] = *peer;
    }

  daemon->num_peers -= n_pruned;
}

// Counts what the peer sends us. Atomic stores only, since the statistics are
// read from other threads without locking.
static void
peer_stats_update(struct airptp_daemon *daemon, struct airptp_peer *peer, uint8_t msg_type)
{
  struct airptp_peer_stats_slot *slot;
  uint64_t now;
  uint32_t count;

  if (peer->stats_slot < 0)
    return;

  slot = &daemon->peer_stats[peer->stats_slot];

  if (msg_type == PTP_MSGTYPE_SIGNALING) {
    count = atomic_load_explicit(&slot->signaling_count, memory_order_relaxed);
    atomic_store_explicit(&slot->signaling_count, count + 1, memory_order_relaxed);
    return;
  }

  if (msg_type != PTP_MSGTYPE_DELAY_REQ && msg_type != PTP_MSGTYPE_PDELAY_REQ)
    return;

  now = now_ms();
  atomic_store_explicit(&slot->last_delay_req_ms, now, memory_order_relaxed);
  if (atomic_load_explicit(&slot->first_delay_req_ms, memory_order_relaxed) == 0)
    atomic_store_explicit(&slot->first_delay_req_ms, now, memory_order_relaxed);

  if (msg_type == PTP_MSGTYPE_PDELAY_REQ) {
    count = atomic_load_explicit(&slot->pdelay_req_count, memory_order_relaxed);
    atomic_store_explicit(&slot->pdelay_req_count, count + 1, memory_order_relaxed);
  }

  // The reader keys on this count, so it is raised last
  count = atomic_load_explicit(&slot->delay_req_count, memory_order_relaxed);
  atomic_store_explicit(&slot->delay_req_count, count + 1, memory_order_release);
}

// Counts what we sent the peer: a Sync or an Announce that left the socket
// whole, or a send of any message that failed or was short. Daemon thread,
// atomic stores, as peer_stats_update()
void
daemon_peer_sent(struct airptp_daemon *daemon, struct airptp_peer *peer, uint8_t msg_type, bool ok)
{
  struct airptp_peer_stats_slot *slot;
  _Atomic uint32_t *counter;
  uint32_t count;

  if (peer->stats_slot < 0)
    return;

  slot = &daemon->peer_stats[peer->stats_slot];

  if (!ok)
    counter = &slot->send_errors;
  else if (msg_type == PTP_MSGTYPE_SYNC)
    counter = &slot->sync_sent;
  else if (msg_type == PTP_MSGTYPE_ANNOUNCE)
    counter = &slot->announce_sent;
  else
    return;

  count = atomic_load_explicit(counter, memory_order_relaxed);
  atomic_store_explicit(counter, count + 1, memory_order_relaxed);
}

static void
peer_probe_update(struct airptp_peer *peer, uint8_t msg_type)
{
  uint64_t now;

  if (msg_type != PTP_MSGTYPE_DELAY_REQ && msg_type != PTP_MSGTYPE_PDELAY_REQ)
    return;

  now = now_ms();
  if (peer->probe_last_ms == 0 || now - peer->probe_last_ms > DAEMON_PROBE_STREAK_GAP_MS) {
    peer->probe_streak_ms = now;
    peer->own_gm_ms = 0;
    peer->own_gm_noted = false;
  }
  peer->probe_last_ms = now;
}

static void
peer_seen_update(struct airptp_daemon *daemon, union utils_net_sockaddr *peer_addr, socklen_t peer_addrlen, uint8_t msg_type)
{
  int i;

  for (i = 0; i < daemon->num_peers; i++) {
    if (utils_net_address_is_same(peer_addr, &daemon->peers[i].naddr)) {
      daemon->peers[i].last_seen = now_ms();
      peer_stats_update(daemon, &daemon->peers[i], msg_type);
      peer_probe_update(&daemon->peers[i], msg_type);
      break;
    }
  }
}

// A receiver that takes our clock announces a grandmaster of its own only in
// the first moments of a session. One that still does so while it has been
// probing our clock for DAEMON_OWN_GM_SPAN_MS measures our clock without
// following it, so it plays on its own clock or stays silent. Logged once per
// probe streak, nothing acts on it.
void
daemon_peer_announce(struct airptp_daemon *daemon, union utils_net_sockaddr *peer_addr, uint64_t sender_clock_id, uint64_t gm_clock_id)
{
  struct airptp_peer *peer;
  struct airptp_peer_stats_slot *slot;
  uint32_t delay_req_count = 0, sync_sent = 0, announce_sent = 0, send_errors = 0;
  char straddr[64];
  uint64_t now;
  int i;

  if (gm_clock_id == daemon->clock_id)
    return;

  for (i = 0, peer = NULL; i < daemon->num_peers; i++) {
    if (utils_net_address_is_same(peer_addr, &daemon->peers[i].naddr)) {
      peer = &daemon->peers[i];
      break;
    }
  }

  // Only within a live streak: an Announce outside one says nothing about a
  // receiver measuring our clock
  now = now_ms();
  if (!peer || peer->own_gm_noted || peer->probe_last_ms == 0 || now - peer->probe_last_ms > DAEMON_PROBE_STREAK_GAP_MS)
    return;

  if (peer->own_gm_ms == 0) {
    peer->own_gm_ms = now;
    return;
  }

  if (now - peer->own_gm_ms < DAEMON_OWN_GM_SPAN_MS)
    return;

  peer->own_gm_noted = true;
  utils_net_address_get(straddr, sizeof(straddr), &peer->naddr);
  if (peer->stats_slot >= 0) {
    slot = &daemon->peer_stats[peer->stats_slot];
    delay_req_count = atomic_load_explicit(&slot->delay_req_count, memory_order_relaxed);
    sync_sent = atomic_load_explicit(&slot->sync_sent, memory_order_relaxed);
    announce_sent = atomic_load_explicit(&slot->announce_sent, memory_order_relaxed);
    send_errors = atomic_load_explicit(&slot->send_errors, memory_order_relaxed);
  }
  airptp_logmsg(AIRPTP_SEV_INFO, "PTP peer %s probes our clock (for %" PRIu64 " ms) but keeps announcing grandmaster %" PRIx64 " (sender %" PRIx64 ", ours %" PRIx64 "), so it is not following our clock: %" PRIu32 " delay requests from it, %" PRIu32 " Sync and %" PRIu32 " Announce sent to it, %" PRIu32 " send errors",
    straddr, now - peer->probe_streak_ms, gm_clock_id, sender_clock_id, daemon->clock_id, delay_req_count, sync_sent, announce_sent, send_errors);
}

static bool
peer_exists(struct airptp_daemon *daemon, struct airptp_peer *peer)
{
  int i;

  for (i = 0; i < daemon->num_peers; i++) {
    if (peer->id == daemon->peers[i].id)
      return true;
  }

  return false;
}

int
daemon_peer_add(struct airptp_daemon *daemon, struct airptp_peer *peer)
{
  struct airptp_peer_stats_slot *slot;
  char straddr[64];
  uint32_t scope_id;
  int i;

  // Clean up dead peers
  peers_prune(daemon);

  utils_net_address_get(straddr, sizeof(straddr), &peer->naddr);

  if (daemon->num_peers >= AIRPTP_MAX_PEERS) {
    airptp_logmsg(AIRPTP_SEV_DEBUG, "Max number of PTP peers reached (num_peers %d), can't add %s", daemon->num_peers, straddr);
    return -1;
  }

  if (peer_exists(daemon, peer)) {
    airptp_logmsg(AIRPTP_SEV_DEBUG, "PTP peer %s already in list, num_peers %d", straddr, daemon->num_peers);
    return -1;
  }

  peer->last_seen = now_ms();
  peer->is_active = true;

  // The slot is filled in before its id is published, so a reader that sees
  // the id sees a zeroed slot
  peer->stats_slot = -1;
  for (i = 0; peer->id != 0 && i < AIRPTP_MAX_PEERS; i++) {
    slot = &daemon->peer_stats[i];
    if (atomic_load_explicit(&slot->id, memory_order_relaxed) != 0)
      continue;

    atomic_store_explicit(&slot->added_ms, now_ms(), memory_order_relaxed);
    atomic_store_explicit(&slot->first_delay_req_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->last_delay_req_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->delay_req_count, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->pdelay_req_count, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->signaling_count, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->sync_sent, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->announce_sent, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->send_errors, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->id, peer->id, memory_order_release);
    peer->stats_slot = i;
    break;
  }

  memcpy(&daemon->peers[daemon->num_peers], peer, sizeof(struct airptp_peer));
  daemon->num_peers++;

  // Trigger announce and signaling immediately
  event_active(daemon->send_announce_timer, 0, 0);
  event_active(daemon->send_signaling_timer, 0, 0);

  // We should send sync's at specific interval, so if already running don't
  // disturb the rhythm. I.e. only trigger if not running already.
  if (!event_pending(daemon->send_sync_timer, EV_TIMEOUT, NULL))
    event_add(daemon->send_sync_timer, &daemon_send_sync_tv);

  scope_id = (peer->naddr.sa.sa_family == AF_INET6) ? peer->naddr.sin6.sin6_scope_id : 0;
  airptp_logmsg(AIRPTP_SEV_DEBUG, "Added peer id %" PRIu32 ", address %s, scope id %u, num_peers %d", peer->id, straddr, scope_id, daemon->num_peers);
  return 0;
}

int
daemon_peer_del(struct airptp_daemon *daemon, struct airptp_peer *peer)
{
  uint32_t peer_id = peer->id;
  bool found;
  int i;

  for (i = 0, found = false; i < daemon->num_peers; i++)
    {
      peer = &daemon->peers[i];
      if (!found && (peer_id == peer->id))
	{
	  peer_stats_slot_free(daemon, peer);
	  peer_clear(peer);
	  found = true;
	  continue;
	}

      // Make sure the list is sequential
      if (found)
	daemon->peers[i - 1] = *peer;
    }

  if (!found) {
    airptp_logmsg(AIRPTP_SEV_DEBUG, "Can't remove PTP peer, not in our list");
    return -1;
  }

  daemon->num_peers--;
  airptp_logmsg(AIRPTP_SEV_DEBUG, "Removed peer id %" PRIu32 ", num_peers %d", peer_id, daemon->num_peers);
  return 0;
}


/* ------------------------------ Event handling ---------------------------- */

static void
send_announce_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;

  if (daemon->num_peers == 0)
    return; // Don't reschedule

  ptp_msg_announce_send(daemon);

  event_add(daemon->send_announce_timer, &daemon_send_announce_tv);
}

static void
send_signaling_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;

  if (daemon->num_peers == 0)
    return; // Don't reschedule

  ptp_msg_signaling_send(daemon);

  event_add(daemon->send_signaling_timer, &daemon_send_signaling_tv);
}

static void
send_sync_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;

  if (daemon->num_peers == 0)
    return; // Don't reschedule

  ptp_msg_sync_send(daemon);

  event_add(daemon->send_sync_timer, &daemon_send_sync_tv);
}

static void
incoming_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;
  union utils_net_sockaddr peer_addr;
  socklen_t peer_addrlen = sizeof(peer_addr);
  uint8_t req[1024];
  ssize_t len;

  // Shouldn't be necessary, but silences scan-build complaint about sa_family
  // possibly being garbage after recvfrom()
  peer_addr.sa.sa_family = AF_UNSPEC;

  len = recvfrom(fd, req, sizeof(req), 0, &peer_addr.sa, &peer_addrlen);
  if (len <= 0 || peer_addr.sa.sa_family == AF_UNSPEC)
    {
      if (len < 0)
	airptp_logmsg(AIRPTP_SEV_DEBUG, "Service read error: %s", strerror(errno));
      return;
    }

  peer_seen_update(daemon, &peer_addr, peer_addrlen, req[0] & 0x0F);

  ptp_msg_handle(daemon, req, len, &peer_addr, peer_addrlen);
}

static void
shm_update_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;

  daemon->info->ts = time(NULL);

  event_add(daemon->shm_update_timer, &daemon_shm_update_tv);
}

// Daemon thread
static void
loop_start_signal(enum airptp_error retval, const char *errmsg, int start_fd, struct airptp_daemon_info *info)
{
  struct daemon_start_result start_result = { .retval = retval, .errmsg = errmsg };
  int ret;

  if (info)
    memcpy(&start_result.daemon_info, info, sizeof(struct airptp_daemon_info));

  ret = write(start_fd, &start_result, sizeof(start_result));
  if (ret != sizeof(start_result))
    airptp_logmsg(AIRPTP_SEV_DEBUG, "Error writing thread start result");
}

// Parent thread
static enum airptp_error
loop_start_wait(const char **errmsg, int start_fd, struct airptp_daemon_info *info)
{
  struct daemon_start_result start_result;
  int ret;

  ret = read(start_fd, &start_result, sizeof(start_result));
  if (ret != sizeof(start_result)) {
    start_result.retval = AIRPTP_ERR_INTERNAL;
    start_result.errmsg = "Error reading thread start result";
  }

  memcpy(info, &start_result.daemon_info, sizeof(struct airptp_daemon_info));

  *errmsg = start_result.errmsg;
  return start_result.retval;
}

static void
start_stop_cb(int fd, short what, void *arg)
{
  struct airptp_daemon *daemon = arg;
  char buf[1];

  if (what != EV_READ) {
    airptp_logmsg(AIRPTP_SEV_DEBUG, "Starting airptp event loop");
    loop_start_signal(AIRPTP_OK, NULL, daemon->start_pipe[1], daemon->info);
    event_add(daemon->start_stop_ev, NULL);
  } else {
    airptp_logmsg(AIRPTP_SEV_DEBUG, "Stopping airptp event loop");
    if (read(fd, buf, 1) < 0)
      airptp_logmsg(AIRPTP_SEV_DEBUG, "Unexpected error from start_stop_cb read");

    event_base_loopbreak(daemon->evbase);
  }
}


/* ------------------------------- Main loop -------------------------------- */

// Runs a PTP clock daemon either shared (with a shared mem interface) or
// private
static void *
run(void *arg)
{
  struct airptp_daemon *daemon = arg;
  struct airptp_daemon_info info = { 0 };
  struct timeval now = { 0 };
  int shm_fd = -1;
  int ret;

  airptp_callbacks_register(&daemon->cb);
  airptp_thread_name_set("libairptp");

  ret = service_start(&daemon->event_svc, incoming_cb, daemon);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating ptp event service");

  ret = service_start(&daemon->general_svc, incoming_cb, daemon);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating ptp general service");

  daemon->start_stop_ev = event_new(daemon->evbase, daemon->exit_pipe[0], EV_READ, start_stop_cb, daemon);
  if (!daemon->start_stop_ev)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating loop start stop event");
  event_add(daemon->start_stop_ev, &now);

  daemon->send_announce_timer = evtimer_new(daemon->evbase, send_announce_cb, daemon);
  daemon->send_signaling_timer = evtimer_new(daemon->evbase, send_signaling_cb, daemon);
  daemon->send_sync_timer = evtimer_new(daemon->evbase, send_sync_cb, daemon);
  if (!daemon->send_announce_timer || !daemon->send_signaling_timer || !daemon->send_sync_timer)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating ptp timers");

  if (daemon->is_shared) {
    shm_fd = daemon_shm_create(&daemon->info, daemon->clock_id, &daemon->event_svc, &daemon->general_svc);
    if (shm_fd < 0)
      RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating shared memory");

    daemon->shm_update_timer = evtimer_new(daemon->evbase, shm_update_cb, daemon);
    if (!daemon->shm_update_timer)
      RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error creating shared memory update timer");
    event_add(daemon->shm_update_timer, &daemon_shm_update_tv);
  } else {
    daemon_info_fill(&info, daemon->clock_id, &daemon->event_svc, &daemon->general_svc);
    daemon->info = &info;
  }

  event_base_dispatch(daemon->evbase);

 error:
  if (daemon->shm_update_timer)
    event_free(daemon->shm_update_timer);
  if (daemon->send_announce_timer)
    event_free(daemon->send_announce_timer);
  if (daemon->send_signaling_timer)
    event_free(daemon->send_signaling_timer);
  if (daemon->send_sync_timer)
    event_free(daemon->send_sync_timer);
  if (daemon->start_stop_ev)
    event_free(daemon->start_stop_ev);
  if (daemon->is_shared)
    daemon_shm_destroy(daemon->info, shm_fd);
  service_stop(&daemon->general_svc);
  service_stop(&daemon->event_svc);

  // Initialization error before event loop dispatch, tell our parent
  if (ret != 0)
    loop_start_signal(ret, airptp_errmsg, daemon->start_pipe[1], NULL);

  pthread_exit(NULL);
}

static void
daemon_cleanup(struct airptp_daemon *daemon)
{
  if (daemon->start_pipe[0] > 0)
    close(daemon->start_pipe[0]);
  if (daemon->start_pipe[1] > 0)
    close(daemon->start_pipe[1]);
  if (daemon->exit_pipe[0] > 0)
    close(daemon->exit_pipe[0]);
  if (daemon->exit_pipe[1] > 0)
    close(daemon->exit_pipe[1]);
  if (daemon->evbase)
    event_base_free(daemon->evbase);
}

enum airptp_error
daemon_start(struct airptp_daemon *daemon, struct airptp_daemon_info *info, bool is_shared, uint64_t clock_id, struct airptp_callbacks cb)
{
  int ret;

  ret = ptp_msg_handle_init();
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Message handler failed to initialize");

  ret = pipe(daemon->exit_pipe);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Couldn't create daemon exit pipe");

  evutil_make_socket_nonblocking(daemon->exit_pipe[0]);
  evutil_make_socket_nonblocking(daemon->exit_pipe[1]);

  ret = pipe(daemon->start_pipe);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Couldn't create daemon start pipe");

  daemon->info = MAP_FAILED;
  daemon->is_shared = is_shared;
  daemon->clock_id = clock_id;
  daemon->cb = cb;

  daemon->evbase = event_base_new();
  if (!daemon->evbase)
    RETURN_ERROR(AIRPTP_ERR_OOM, "Out of memory");

  ret = pthread_create(&daemon->tid, NULL, run, daemon);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error spawning daemon thread");

  ret = loop_start_wait(&airptp_errmsg, daemon->start_pipe[0], info);
  if (ret < 0)
    RETURN_ERROR(ret, airptp_errmsg);

  daemon->is_running = true;

  return AIRPTP_OK;

 error:
  daemon_cleanup(daemon);
  return ret;
}

enum airptp_error
daemon_stop(struct airptp_daemon *daemon)
{
  char byte = 1;
  int ret = AIRPTP_OK;

  if (!daemon->is_running)
    return AIRPTP_OK; // No-op

  ret = write(daemon->exit_pipe[1], &byte, 1);
  if (ret < 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error writing to exit pipe");

  ret = pthread_join(daemon->tid, NULL);
  if (ret != 0)
    RETURN_ERROR(AIRPTP_ERR_INTERNAL, "Error joining daemon thread");

 error:
  daemon_cleanup(daemon);
  return ret;
}
