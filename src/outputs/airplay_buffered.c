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

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>

#ifdef __linux__
# include <linux/tcp.h>  // struct tcp_info with tcpi_notsent_bytes, which glibc's own header may lack
#endif

#include <event2/event.h>
#include <event2/buffer.h>
#include <gcrypt.h>

#include "airplay_buffered.h"
#include "airplay_limits.h"
#include "queue_age.h"
#include "airplay_crypto.h"
#include "misc.h"
#include "logger.h"

// Buffered-audio (stream type 103) wire format, per block:
//   [uint16 BE total_len][12B header][ciphertext + 16B tag][8B nonce]
// total_len covers everything, including the 2 length bytes themselves.
// Header: bytes 0-3 = (marker << 31) | (seqnum & 0x7fffff), BE
//         bytes 4-7 = rtptime, BE
//         bytes 8-11 = format selector (as given to airplay_buffered_start), BE
// AAD = header bytes 4-11 (rtptime + format selector), 8 bytes.
// Key = shk, first 32 bytes (see AIRPLAY_BUFFERED_KEY_LEN below).

#define AIRPLAY_BUFFERED_KEY_LEN 32
#define AIRPLAY_BUFFERED_HEADER_LEN 12
#define AIRPLAY_BUFFERED_TAG_LEN 16
#define AIRPLAY_BUFFERED_NONCE_LEN 12
#define AIRPLAY_BUFFERED_NONCE_OFFSET 4 // nonce is 4 zero bytes + 8-byte counter
#define AIRPLAY_BUFFERED_NONCE_CLEAR_LEN (AIRPLAY_BUFFERED_NONCE_LEN - AIRPLAY_BUFFERED_NONCE_OFFSET)

// total_len is a uint16, so a single frame's ciphertext+tag can be at most
// this many bytes
#define AIRPLAY_BUFFERED_MAX_PAYLOAD (UINT16_MAX - 2 - AIRPLAY_BUFFERED_HEADER_LEN - AIRPLAY_BUFFERED_TAG_LEN - AIRPLAY_BUFFERED_NONCE_CLEAR_LEN)

// The stream's connection, from the moment the connect is started. Writes are
// only accepted while it is up; a failure anywhere (connect, write, backlog)
// puts it down for good and the owner ends the session.
enum airplay_buffered_link
{
  AIRPLAY_BUFFERED_LINK_CONNECTING = 0,
  AIRPLAY_BUFFERED_LINK_UP,
  AIRPLAY_BUFFERED_LINK_DOWN,
};

struct airplay_buffered_stream
{
  int fd;
  char *name;                 // The receiver, for the log lines
  struct event *connectev;    // One shot: writable when the connect has an outcome, or the timeout
  struct event *writeev;
  struct event *readev;
  struct evbuffer *outbuf;

  gcry_cipher_hd_t cipher_hd;
  uint32_t format_id;
  uint64_t nonce_counter;

  // Bytes ever appended to outbuf. Less what is still in outbuf, it is the
  // bytes handed to the socket; with the ring it bounds how long the oldest
  // queued byte has waited. Read by the log lines only
  uint64_t queued_total;
  struct queue_age age;

  // The backlog this stream may hold before it is failed, see
  // airplay_buffered_limits_set()
  size_t cap_bytes;

  enum airplay_buffered_link link;
  uint64_t connect_start_ms;

  // Told once, when the connect has an outcome. May free the stream.
  airplay_buffered_connect_cb connect_cb;
  void *connect_cb_arg;
};


// Milliseconds on a monotonic clock
static uint64_t
monotonic_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}


/* --------------------------- Framing/queueing -------------------------- */

// Builds one wire block (length prefix + header + ciphertext + tag + nonce)
// and appends it to bs->outbuf. Like airplay.c's packet_encrypt(), the
// per-packet nonce is 4 zero bytes followed by an 8-byte counter copied in
// host byte order (not explicitly byte-swapped); only the header fields
// (seqnum/rtptime/format selector) that go out on the wire are forced BE.
static int
frame_encrypt_and_queue(struct airplay_buffered_stream *bs, const uint8_t *frame, size_t len, uint32_t seqnum, uint32_t rtptime, bool marker)
{
  uint8_t header[AIRPLAY_BUFFERED_HEADER_LEN];
  uint8_t nonce[AIRPLAY_BUFFERED_NONCE_LEN] = { 0 };
  uint8_t tag[AIRPLAY_BUFFERED_TAG_LEN];
  uint8_t *cipher;
  uint8_t len_be[2];
  uint16_t total_len;
  uint32_t seq_field;
  int ret;

  if (len > AIRPLAY_BUFFERED_MAX_PAYLOAD)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay buffered frame too large (%zu bytes)\n", len);
      return -1;
    }

  seq_field = (marker ? 0x80000000 : 0) | (seqnum & 0x7fffff);

  header[0] = (seq_field >> 24) & 0xff;
  header[1] = (seq_field >> 16) & 0xff;
  header[2] = (seq_field >> 8) & 0xff;
  header[3] = seq_field & 0xff;

  header[4] = (rtptime >> 24) & 0xff;
  header[5] = (rtptime >> 16) & 0xff;
  header[6] = (rtptime >> 8) & 0xff;
  header[7] = rtptime & 0xff;

  header[8] = (bs->format_id >> 24) & 0xff;
  header[9] = (bs->format_id >> 16) & 0xff;
  header[10] = (bs->format_id >> 8) & 0xff;
  header[11] = bs->format_id & 0xff;

  // Nonce: 4 zero bytes + 8-byte counter, host byte order (mirrors
  // packet_encrypt() in airplay.c)
  memcpy(nonce + AIRPLAY_BUFFERED_NONCE_OFFSET, &bs->nonce_counter, sizeof(bs->nonce_counter));

  cipher = malloc(len);
  if (!cipher)
    return -1;

  // AAD = rtptime + format selector, i.e. header bytes 4-11
  ret = airplay_crypto_encrypt(cipher, (uint8_t *)frame, len, header + 4, 8, tag, sizeof(tag), nonce, sizeof(nonce), bs->cipher_hd);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not encrypt AirPlay buffered audio frame\n");
      free(cipher);
      return -1;
    }

  bs->nonce_counter++;

  total_len = (uint16_t)(2 + AIRPLAY_BUFFERED_HEADER_LEN + len + AIRPLAY_BUFFERED_TAG_LEN + AIRPLAY_BUFFERED_NONCE_CLEAR_LEN);
  len_be[0] = (total_len >> 8) & 0xff;
  len_be[1] = total_len & 0xff;

  evbuffer_add(bs->outbuf, len_be, sizeof(len_be));
  evbuffer_add(bs->outbuf, header, sizeof(header));
  evbuffer_add(bs->outbuf, cipher, len);
  evbuffer_add(bs->outbuf, tag, sizeof(tag));
  evbuffer_add(bs->outbuf, nonce + AIRPLAY_BUFFERED_NONCE_OFFSET, AIRPLAY_BUFFERED_NONCE_CLEAR_LEN);

  free(cipher);

  return 0;
}


/* -------------------------------- Socket -------------------------------- */

static void
write_cb(int fd, short what, void *arg)
{
  struct airplay_buffered_stream *bs = arg;
  int ret;

  ret = evbuffer_write(bs->outbuf, fd);
  if (ret < 0)
    {
      if (errno == EAGAIN || errno == EINTR)
	{
	  event_add(bs->writeev, NULL);
	  return;
	}

      DPRINTF(E_LOG, L_AIRPLAY, "Write error on AirPlay buffered audio socket: %s\n", strerror(errno));
      bs->link = AIRPLAY_BUFFERED_LINK_DOWN;
      return;
    }

  if (evbuffer_get_length(bs->outbuf) > 0)
    event_add(bs->writeev, NULL);
}


// The buffered data connection is a plain TCP socket the receiver could in
// principle write back on (e.g. to signal flow control or an error), even
// though this module's protocol only requires us to send. We keep a
// persistent read event armed so any such inbound bytes are logged rather
// than silently accumulating unread in the kernel socket buffer; we do not
// parse or act on them since the wire protocol here defines no meaningful
// receiver-to-sender message.
static void
read_cb(int fd, short what, void *arg)
{
  struct airplay_buffered_stream *bs = arg;
  uint8_t buf[512];
  char hex[64 * 3 + 1];
  int ret;
  int i;
  int n;

  ret = recv(fd, buf, sizeof(buf), 0);
  if (ret > 0)
    {
      n = (ret < 64) ? ret : 64;
      hex[0] = '\0';
      for (i = 0; i < n; i++)
	snprintf(hex + i * 3, sizeof(hex) - i * 3, "%02x ", buf[i]);

      DPRINTF(E_LOG, L_AIRPLAY, "Buffered socket INBOUND from receiver: %d bytes: %s\n", ret, hex);
      return;
    }

  // EOF and hard errors must disarm the event. EV_READ is level-triggered, so
  // a closed or errored socket stays permanently readable - a persistent event
  // left armed would re-enter this callback forever, spinning the event loop
  // and flooding the log. Disarming only stops the monitoring; we deliberately
  // do not fail the session, since this monitoring must not change behaviour
  // (the write path decides the session's fate, as it did before).
  if (ret == 0)
    DPRINTF(E_LOG, L_AIRPLAY, "Buffered socket closed by receiver, read monitoring stopped\n");
  else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
    return; // Nothing to read after all - normal on a nonblocking socket
  else
    DPRINTF(E_LOG, L_AIRPLAY, "Buffered socket read error: %s, read monitoring stopped\n", strerror(errno));

  event_del(bs->readev);
}


/* ------------------------------- Interface ------------------------------- */

// The connect has an outcome: the socket became writable, or the wait ran out.
// Reads SO_ERROR to tell success from failure, brings the link up or down, and
// tells the owner last of all, since the owner may free the stream from the
// callback.
static void
connect_event_cb(int fd, short what, void *arg)
{
  struct airplay_buffered_stream *bs = arg;
  airplay_buffered_connect_cb cb = bs->connect_cb;
  void *cb_arg = bs->connect_cb_arg;
  socklen_t len = sizeof(int);
  int error = 0;

  if (what & EV_TIMEOUT)
    DPRINTF(E_LOG, L_AIRPLAY, "Buffered data connection to '%s' not accepted within %d ms\n", bs->name, NET_CONNECT_TIMEOUT_MS);
  else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error)
    DPRINTF(E_LOG, L_AIRPLAY, "Buffered data connection to '%s' failed: %s\n", bs->name, strerror(error ? error : errno));
  else
    {
      bs->link = AIRPLAY_BUFFERED_LINK_UP;

      // Persistent read event, always armed once the link is up, so any
      // unsolicited data the receiver writes back on this socket is logged
      // rather than left to pile up unread (see read_cb() above)
      event_add(bs->readev, NULL);
      DPRINTF(E_DBG, L_AIRPLAY, "Buffered socket read monitoring armed (fd %d)\n", fd);
      DPRINTF(E_INFO, L_AIRPLAY, "Buffered data connection to '%s' established in %u ms (fd %d)\n", bs->name, (unsigned int)(monotonic_ms() - bs->connect_start_ms), fd);
      cb(cb_arg, true);
      return;
    }

  bs->link = AIRPLAY_BUFFERED_LINK_DOWN;
  cb(cb_arg, false);
}

int
airplay_buffered_start(struct airplay_buffered_stream **bs, struct event_base *evbase, const char *name, const char *address, unsigned short data_port, const uint8_t *shk, size_t shk_len, uint32_t format_id, airplay_buffered_connect_cb connect_cb, void *connect_cb_arg)
{
  struct airplay_buffered_stream *stream;
  struct timeval tv = { NET_CONNECT_TIMEOUT_MS / 1000, (NET_CONNECT_TIMEOUT_MS % 1000) * 1000 };
  int fd;

  if (shk_len < AIRPLAY_BUFFERED_KEY_LEN)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay buffered audio shared key too short (%zu bytes)\n", shk_len);
      return -1;
    }

  // Returns at once, with the socket nonblocking and the connect in progress
  fd = net_connect_start(address, data_port, "AirPlay data");
  if (fd < 0)
    return -1;

  CHECK_NULL(L_AIRPLAY, stream = calloc(1, sizeof(struct airplay_buffered_stream)));

  stream->fd = fd;
  stream->format_id = format_id;
  stream->link = AIRPLAY_BUFFERED_LINK_CONNECTING;
  stream->cap_bytes = AIRPLAY_BACKLOG_CAP_FLOOR;
  stream->connect_start_ms = monotonic_ms();
  queue_age_init(&stream->age);
  stream->connect_cb = connect_cb;
  stream->connect_cb_arg = connect_cb_arg;

  CHECK_NULL(L_AIRPLAY, stream->name = strdup(name));

  stream->cipher_hd = airplay_crypto_open(shk, AIRPLAY_BUFFERED_KEY_LEN);
  if (!stream->cipher_hd)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not set up AirPlay buffered audio cipher\n");
      goto error;
    }

  CHECK_NULL(L_AIRPLAY, stream->outbuf = evbuffer_new());

  stream->writeev = event_new(evbase, fd, EV_WRITE, write_cb, stream);
  if (!stream->writeev)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create AirPlay buffered audio write event\n");
      goto error;
    }

  // Armed when the link comes up, see connect_event_cb()
  stream->readev = event_new(evbase, fd, EV_READ | EV_PERSIST, read_cb, stream);
  if (!stream->readev)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create AirPlay buffered audio read event\n");
      goto error;
    }

  // A socket whose connect() already succeeded is writable at once, so it is
  // reported on the next pass of the event loop, like any other outcome
  stream->connectev = event_new(evbase, fd, EV_WRITE, connect_event_cb, stream);
  if (!stream->connectev || event_add(stream->connectev, &tv) < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create AirPlay buffered audio connect event\n");
      goto error;
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Buffered data connection to '%s' started (fd %d)\n", name, fd);

  *bs = stream;
  return 0;

 error:
  if (stream->connectev)
    event_free(stream->connectev);
  if (stream->readev)
    event_free(stream->readev);
  if (stream->writeev)
    event_free(stream->writeev);
  if (stream->outbuf)
    evbuffer_free(stream->outbuf);
  airplay_crypto_close(stream->cipher_hd);
  free(stream->name);
  free(stream);
  close(fd);

  return -1;
}

void
airplay_buffered_limits_set(struct airplay_buffered_stream *bs, size_t cap_bytes, int notsent_lowat)
{
  bs->cap_bytes = cap_bytes > AIRPLAY_BACKLOG_CAP_FLOOR ? cap_bytes : AIRPLAY_BACKLOG_CAP_FLOOR;

#ifdef TCP_NOTSENT_LOWAT
  if (setsockopt(bs->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &notsent_lowat, sizeof(notsent_lowat)) < 0)
    DPRINTF(E_DBG, L_AIRPLAY, "Could not set TCP_NOTSENT_LOWAT on the buffered data socket to '%s': %s\n", bs->name, strerror(errno));
  else
    DPRINTF(E_DBG, L_AIRPLAY, "Buffered data socket to '%s' keeps at most %d unsent bytes in the kernel, backlog cap %zu bytes\n", bs->name, notsent_lowat, bs->cap_bytes);
#else
  (void)notsent_lowat;
#endif
}

int
airplay_buffered_write(struct airplay_buffered_stream *bs, const uint8_t *frame, size_t len, uint32_t seqnum, uint32_t rtptime, bool marker)
{
  size_t before;
  int ret;

  if (!bs || bs->link != AIRPLAY_BUFFERED_LINK_UP)
    return -1;

  // Receiver has stopped draining the socket and the backlog has reached two
  // leads of audio: fail the session rather than hold audio that would arrive
  // late. The caller sees the -1 and tears the session down
  // (deferred_session_failure).
  if (evbuffer_get_length(bs->outbuf) > bs->cap_bytes)
    {
      char diag[160];

      // Read while the link is still up, so the socket can be asked
      airplay_buffered_describe(bs, diag, sizeof(diag));
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay buffered send backlog to '%s' is %zu bytes, over its cap of %zu; receiver not draining, failing session (%s)\n",
	      bs->name, evbuffer_get_length(bs->outbuf), bs->cap_bytes, diag);
      bs->link = AIRPLAY_BUFFERED_LINK_DOWN;
      return -1;
    }

  before = evbuffer_get_length(bs->outbuf);

  ret = frame_encrypt_and_queue(bs, frame, len, seqnum, rtptime, marker);
  if (ret < 0)
    {
      bs->link = AIRPLAY_BUFFERED_LINK_DOWN;
      return -1;
    }

  bs->queued_total += evbuffer_get_length(bs->outbuf) - before;
  queue_age_note(&bs->age, bs->queued_total, bs->queued_total - evbuffer_get_length(bs->outbuf), monotonic_ms());

  event_add(bs->writeev, NULL);

  return 0;
}

size_t
airplay_buffered_pending(struct airplay_buffered_stream *bs)
{
  if (!bs)
    return 0;

  return evbuffer_get_length(bs->outbuf);
}

int
airplay_buffered_tcp_info(struct airplay_buffered_stream *bs, struct airplay_tcp_info *ti)
{
#ifdef TCP_INFO
  struct tcp_info info;
  socklen_t len = sizeof(info);

  if (!bs || bs->link != AIRPLAY_BUFFERED_LINK_UP)
    return -1;

  memset(&info, 0, sizeof(info));
  if (getsockopt(bs->fd, IPPROTO_TCP, TCP_INFO, &info, &len) < 0)
    return -1;

  ti->unacked = info.tcpi_unacked;
  ti->rtt_us = info.tcpi_rtt;
  ti->total_retrans = info.tcpi_total_retrans;
  ti->snd_cwnd = info.tcpi_snd_cwnd;
  // The kernel fills as much of the struct as it knows and says how much
  ti->notsent_known = (len >= offsetof(struct tcp_info, tcpi_notsent_bytes) + sizeof(info.tcpi_notsent_bytes));
  ti->notsent_bytes = ti->notsent_known ? info.tcpi_notsent_bytes : 0;

  return 0;
#else
  (void)bs;
  (void)ti;
  return -1;
#endif
}

uint32_t
airplay_buffered_queue_age_ms(struct airplay_buffered_stream *bs, uint64_t now_ms)
{
  if (!bs)
    return 0;

  return queue_age_ms(&bs->age, bs->queued_total - evbuffer_get_length(bs->outbuf), now_ms);
}

void
airplay_buffered_describe(struct airplay_buffered_stream *bs, char *buf, size_t size)
{
  struct airplay_tcp_info ti;
  char notsent[16];
  uint32_t age_ms;

  age_ms = airplay_buffered_queue_age_ms(bs, monotonic_ms());

  if (airplay_buffered_tcp_info(bs, &ti) < 0)
    {
      snprintf(buf, size, "queue age %" PRIu32 " ms, tcp unavailable", age_ms);
      return;
    }

  if (ti.notsent_known)
    snprintf(notsent, sizeof(notsent), "%" PRIu32, ti.notsent_bytes);
  else
    snprintf(notsent, sizeof(notsent), "n/a");

  snprintf(buf, size, "queue age %" PRIu32 " ms, tcp unacked %" PRIu32 " notsent %s rtt %" PRIu32 " us retrans %" PRIu32 " cwnd %" PRIu32,
           age_ms, ti.unacked, notsent, ti.rtt_us, ti.total_retrans, ti.snd_cwnd);
}

void
airplay_buffered_stop(struct airplay_buffered_stream *bs)
{
  if (!bs)
    return;

  // Free the event before closing the fd it references to avoid a
  // use-after-free/UB window if the event loop is still iterating. The
  // connect event goes first, so that its callback cannot run once the
  // owner has begun to free the stream.
  if (bs->connectev)
    event_free(bs->connectev);
  if (bs->writeev)
    event_free(bs->writeev);
  if (bs->readev)
    event_free(bs->readev);

  if (bs->outbuf)
    evbuffer_free(bs->outbuf);

  airplay_crypto_close(bs->cipher_hd);

  if (bs->fd >= 0)
    close(bs->fd);

  free(bs->name);
  free(bs);
}
