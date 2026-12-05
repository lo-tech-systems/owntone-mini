/*
 * Copyright (C) 2020-2026 Espen Jürgensen <espenjurgensen@gmail.com>
 *
 * Modified for owntone-mini. Modifications Copyright (C) 2026 James Pearce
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
#include <unistd.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <time.h>
#include <strings.h>
#include <sys/utsname.h>
#include <pthread.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#include <event2/event.h>
#include <event2/buffer.h>
#include <gcrypt.h>

#include "plist_wrap.h"

#include "evrtsp/evrtsp.h"
#include "conffile.h"
#include "logger.h"
#include "mdns.h"
#include "misc.h"
#include "player.h"
#include "db.h"
#include "artwork.h"
#include "dmap_common.h"
#include "rtp_common.h"
#include "transcode.h"
#include "ptpd.h"
#include "worker.h"
#include "outputs.h"

#include "airplay_events.h"
#include "airplay_buffered.h"
#include "airplay_anchor.h"
#include "airplay_common.h"
#include "airplay_limits.h"
#include "rtp_resend_gate.h"
#include "airplay_encoder.h"
#include "airplay_crypto.h"
#include "airplay_mrp.h"
#include "pair_ap/pair.h"

/* List of TODO's for AirPlay 2
 *
 * inplace encryption
 * latency needs different handling
 * support ipv6, e.g. in SETPEERS
 *
 */

// Airplay 2 has a gazallion parameters, many of them unknown to us. With the
// below it is possible to easily try different variations.
#define AIRPLAY_USE_STREAMID                 0
#define AIRPLAY_USE_PAIRING_TRANSIENT        1
#define AIRPLAY_USE_AUTH_SETUP               0

// Full traffic dumps in the log in debug mode
#define AIRPLAY_DUMP_TRAFFIC                 0

#define AIRPLAY_QUALITY_SAMPLE_RATE_DEFAULT     44100
#define AIRPLAY_QUALITY_BITS_PER_SAMPLE_DEFAULT 16
#define AIRPLAY_QUALITY_CHANNELS_DEFAULT        2

// AirTunes v2 number of samples per packet
// Probably using this value because 44100/352 and 48000/352 has good 32 byte
// alignment, which improves performance of some encoders
#define AIRPLAY_SAMPLES_PER_PACKET              352

// 0x60 Real Time Audio, 0x67 Buffered
#define AIRPLAY_RTP_PAYLOADTYPE                 0x60

// Quoting shairport-sync's rtp.c:
// The value of 11025 (0.25 seconds) is a guess based on the "Audio-Latency"
// parameter returned by an AE. Sigh, it would be nice to have a published
// protocol...
#define AIRPLAY_AUDIO_LATENCY_MS                250

// For transient pairing the key_len will be 64 bytes, but only 32 are used for
// audio payload encryption. For normal pairing the key is 32 bytes.
#define AIRPLAY_AUDIO_KEY_LEN 32

// How many RTP packets to buffer for retransmission
#define AIRPLAY_PACKET_BUFFER_SIZE    1000

#define AIRPLAY_BUFFERED_SPF                 1024
// Samples per frame for the ALAC 48k/24 profile. ALAC decoders are
// initialised from a magic cookie carrying frameLength=352 - the classic ALAC
// frame size - not the larger frame size a generic encoder would default to,
// which a receiver's ALAC decoder will not recognise. Must match
// settings->frame_size in transcode.c's XCODE_ALAC48K_24_STEREO.
#define AIRPLAY_BUFFERED_SPF_ALAC24          352
// RTP SSRC for buffered ALAC 48k/24. Receivers select their decoder for the
// buffered stream from the SSRC field rather than negotiation alone, so the
// codec has to be stamped into it. owntone otherwise leaves the PTP session's
// SSRC at 0, which receivers tolerate for AAC but not for ALAC.
#define AIRPLAY_SSRC_ID_ALAC48K_24          0x15000000
// Implied by the format ids (the buffered SETUP carries no explicit "sr");
// this is the timescale of the buffered rtptime and the anchor's rtpTime.
#define AIRPLAY_BUFFERED_SAMPLE_RATE         48000
// SETUP(stream) audioFormat is a 64-bit bitmask in which the bufferStream
// format ids are BIT POSITIONS (same convention as the receiver's advertised
// capability mask), so the field value is 1 << format id.
#define AIRPLAY_BUFFERED_AUDIOFORMAT(format_id) (UINT64_C(1) << (format_id))
// RTP "type" value for SETUP(stream) when using the buffered transport (see
// the AIRPLAY_RTP_PAYLOADTYPE comment above: 0x60 real time, 0x67 buffered)
#define AIRPLAY_BUFFERED_RTP_TYPE             0x67
// Timing constants of the anchor and start paths, and what each must stay
// above or below. Change one only with the others in view.
//
//   constant                         value    relation
//   ANCHOR_MIN_PEER_AGE_MS           1200     an anchor rejected at a peer age
//                                             at or above this means the
//                                             premise of the age gate is wrong
//   ANCHOR_SIBLING_WAIT_MS           500      above the stagger between group
//                                             members' pairing (one job at a
//                                             time, so about one pairing
//                                             computation plus the hand-off);
//                                             if too short the second member
//                                             is anchored about one join slack
//                                             after the first
//   ANCHOR_GROUP_START_WAIT_MS       2500     how long past ANCHOR_MIN_PEER_AGE_MS
//                                             a member waits for another
//                                             member's speaker that was still
//                                             being started; not below
//                                             ANCHOR_SIBLING_WAIT_MS
//   ANCHOR_HOLD_MAX_MS               200      below ANCHOR_MIN_AHEAD_MS and
//                                             below the join slack; costs that
//                                             much cushion on every group start
//   ANCHOR_MIN_AHEAD_MS              500      floor for a derived point; above
//                                             ANCHOR_HOLD_MAX_MS, and not above
//                                             ANCHOR_RETRY_WAIT_MS
//   ANCHOR_RETRY_WAIT_MS             500      within anchor_budget_ms (default
//                                             15 s) of the first send; each
//                                             retry re-derives its point, so
//                                             the wait stays well below the
//                                             anchor lead (the output buffer
//                                             duration)
//   JOIN_SLACK_FRAMES                48       above the anchor round trip plus
//                                             ANCHOR_HOLD_MAX_MS
//   PAIR_COMPUTE_TIMEOUT_SEC         10       below the RTSP read timeout
//   START_TIMEOUT_SEC                2        connect and each request up to
//                                             pairing; kept off SETUP, whose
//                                             timeout would clear the keys
//   FLUSH_TIMEOUT_SEC                4        a flush a player command waits
//                                             for
//
// In order: ANCHOR_HOLD_MAX_MS < ANCHOR_MIN_AHEAD_MS, ANCHOR_MIN_AHEAD_MS <=
// ANCHOR_RETRY_WAIT_MS, ANCHOR_RETRY_WAIT_MS < the anchor lead, and
// ANCHOR_HOLD_MAX_MS < the time JOIN_SLACK_FRAMES represents. Also
// ANCHOR_SIBLING_WAIT_MS <= ANCHOR_GROUP_START_WAIT_MS.
//
// The *_SLOW_MS and *_WARN_MS thresholds (here, in outputs.c and below) only
// decide at which level a duration is logged.
//
// Some receivers reject a SETRATEANCHORTIME in-band (RTSP 200 with a nonzero
// plist status) when it is placed before their clock has locked onto our PTP
// timeline; the anchor is retried for a time budget from its first send, then
// the session is failed outright. Audio queued in the meantime is simply held
// by the receiver, so streaming state is unaffected while a retry is pending.
// The wait is short so a receiver is anchored soon after its clock locks.
#define AIRPLAY_BUFFERED_ANCHOR_RETRY_WAIT_MS 500
// A receiver often rejects an anchor sent soon after it became our clock
// peer, so the first anchor of a session is held until the peer is this old.
// The members of a group are released together once the youngest is old
// enough, but none waits longer than the sibling wait for another.
#define AIRPLAY_BUFFERED_ANCHOR_MIN_PEER_AGE_MS 1200
#define AIRPLAY_BUFFERED_ANCHOR_SIBLING_WAIT_MS 500
// A member of a stereo group that finds a sibling still being set up (or between
// start retries) is held this much longer past its own clock-peer age, so that
// both are delivered the same first frame. Costs at most this much extra
// silence at a pair's first start, and only when one member is slow
#define AIRPLAY_BUFFERED_ANCHOR_GROUP_START_WAIT_MS 2500
// A session joining an already-anchored master session gets an anchor this
// many frames past the current write head, and delivery to it is held until
// the write head reaches that point - so its first delivered frame matches
// its anchor exactly. Must comfortably exceed the anchor request/response
// round trip; 48 frames is about 1s at 1024 spf / 48kHz, but only about 352 ms
// for the kinds with 352 samples per frame, where it only just exceeds the
// bound on how long an unanswered anchor holds the write head.
#define AIRPLAY_BUFFERED_JOIN_SLACK_FRAMES    48
// How long an unanswered anchor may hold the shared write head back. After
// this the head moves on, so a receiver that is slow to answer cannot stall
// delivery to the others; it is delivered from wherever the head is when it
// does answer.
#define AIRPLAY_BUFFERED_ANCHOR_HOLD_MAX_MS   200
// Requested send queue size of the realtime data socket, in bytes
#define AIRPLAY_DATA_SNDBUF_SIZE              (1 << 20)
// An anchor derived from an unheld stored mapping must name a time at least
// this far ahead, or the receiver would be asked to play in the past
#define AIRPLAY_BUFFERED_ANCHOR_MIN_AHEAD_MS  500

// Admission weights per buffered kind, in abstract units against the budget
// encoder_budget_compute() sets (4 on a two-core small-core board at
// 700 MHz, 6 at 1 GHz). The 5.1 decode upmix (surround filter plus 6-channel
// AAC) dominates measured CPU. Stereo AAC was measured at a third to a half
// of one small core at 700 MHz, about ten times ALAC24, yet one AAC beside
// the ALAC24 master a pair uses is about half of one core of two, so it
// keeps the default cost: a dearer AAC would refuse that pairing on the
// slower board.
#define ENCODER_COST_SURROUND_UPMIX 6
#define ENCODER_COST_AAC_STEREO     2   // AAC stereo at 48 or 44.1 kHz
#define ENCODER_COST_DEFAULT        2   // ALAC24, static pan

static int
encoder_cost_for_kind(enum airplay_buffered_kind kind)
{
  switch (kind)
    {
      case AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX:
	return ENCODER_COST_SURROUND_UPMIX;
      case AIRPLAY_BUFFERED_KIND_AAC_STEREO:
      case AIRPLAY_BUFFERED_KIND_AAC44_STEREO:
	return ENCODER_COST_AAC_STEREO;
      default:
	return ENCODER_COST_DEFAULT;
    }
}

#define AIRPLAY_MD_DELAY_STARTUP      15360
#define AIRPLAY_MD_DELAY_SWITCH       (AIRPLAY_MD_DELAY_STARTUP * 2)
#define AIRPLAY_MD_WANTS_TEXT         (1 << 0)
#define AIRPLAY_MD_WANTS_ARTWORK      (1 << 1)
#define AIRPLAY_MD_WANTS_PROGRESS     (1 << 2)
#define AIRPLAY_MD_WANTS_NOWPLAYING   (1 << 3)

// ATV4 and Homepod disconnect for reasons that are not clear, but sending them
// progress metadata at regular intervals reduces the problem. The below
// interval was determined via testing, see:
// https://github.com/owntone/owntone-server/issues/734#issuecomment-622959334
// A session is in trouble while its anchor is unanswered or waiting to be
// retried, or while the oldest byte in its buffered send queue is this old:
// the link is not carrying the stream, so the heavy metadata pushes are kept
// off the control connection until it is. On a healthy link the queue age is
// a few milliseconds at most (the kernel holds the first quarter second)
#define AIRPLAY_TROUBLE_QUEUE_AGE_MS  1000
#define AIRPLAY_KEEP_ALIVE_INTERVAL   25

// How long a stop waits for the answer to its TEARDOWN before the session is
// closed anyway
#define AIRPLAY_TEARDOWN_WAIT_MS      1500

// Building and queueing one request on the player thread takes this long (in
// milliseconds) or more before it is logged at info rather than debug level
#define AIRPLAY_REQUEST_BUILD_SLOW_MS 5

// A speaker is started once: a failure is reported at once and the player
// decides whether and when to try again. That includes the transient
// pair-setup that HomePod stereo pairs sporadically reject shortly after a
// TEARDOWN, which the player's retry a few seconds later gets past.

// While a speaker is being started, the connection and each request up to
// pairing give up after this long; a receiver on the LAN answers within a
// fraction of it, and the player tries again a few seconds later if it is not
// there. A playback flush, which a player command waits for, has the longer
// limit
#define AIRPLAY_START_TIMEOUT_SEC     2
#define AIRPLAY_FLUSH_TIMEOUT_SEC     4

// How long a sequence may stay suspended while its pairing request is being
// computed elsewhere. Shorter than the RTSP read timeout, so we give up first
// and with a message that names the cause.
#define AIRPLAY_PAIR_COMPUTE_TIMEOUT_SEC 10

// How long after a receiver is added as our clock peer the number of delay
// requests it has sent is logged, see ptp_report_cb()
#define AIRPLAY_PTP_REPORT_DELAY_SEC  3

// This is an arbitrary value which just needs to be kept in sync with the config
#define AIRPLAY_CONFIG_MAX_VOLUME     11

/* Keep in sync with const char *airplay_devtype */
enum airplay_devtype {
  AIRPLAY_DEV_APEX2_80211N,
  AIRPLAY_DEV_APEX3_80211N,
  AIRPLAY_DEV_APPLETV,
  AIRPLAY_DEV_APPLETV4,
  AIRPLAY_DEV_HOMEPOD,
  AIRPLAY_DEV_OTHER,
};

// Session is starting up
#define AIRPLAY_STATE_F_STARTUP    (1 << 13)
// Streaming is up (connection established)
#define AIRPLAY_STATE_F_CONNECTED  (1 << 14)
// Couldn't start device
#define AIRPLAY_STATE_F_FAILED     (1 << 15)

enum airplay_state {
  // Device is stopped (no session)
  AIRPLAY_STATE_STOPPED   = 0,
  // Session startup
  AIRPLAY_STATE_INFO      = AIRPLAY_STATE_F_STARTUP | 0x01,
  AIRPLAY_STATE_ENCRYPTED = AIRPLAY_STATE_F_STARTUP | 0x02,
  AIRPLAY_STATE_SETUP     = AIRPLAY_STATE_F_STARTUP | 0x03,
  AIRPLAY_STATE_RECORD    = AIRPLAY_STATE_F_STARTUP | 0x04,
  // Session established
  // - streaming ready (RECORD sent and acked, connection established)
  // - commands (SET_PARAMETER) are possible
  AIRPLAY_STATE_CONNECTED = AIRPLAY_STATE_F_CONNECTED | 0x01,
  // Media data is being sent
  AIRPLAY_STATE_STREAMING = AIRPLAY_STATE_F_CONNECTED | 0x02,
  // Session teardown in progress (-> going to STOPPED state)
  AIRPLAY_STATE_TEARDOWN  = AIRPLAY_STATE_F_CONNECTED | 0x03,
  // Session is failed, couldn't startup or error occurred
  AIRPLAY_STATE_FAILED    = AIRPLAY_STATE_F_FAILED | 0x01,
  // Pending PIN or password
  AIRPLAY_STATE_AUTH      = AIRPLAY_STATE_F_FAILED | 0x02,
};

enum airplay_seq_type
{
  // Returned by a response handler that has handed work to another thread, or
  // is waiting for an event. The sequence is parked on the session until
  // sequence_resume() is called.
  AIRPLAY_SEQ_SUSPEND = -2,
  AIRPLAY_SEQ_ABORT = -1,
  AIRPLAY_SEQ_START,
  AIRPLAY_SEQ_START_PLAYBACK,
  AIRPLAY_SEQ_PROBE,
  AIRPLAY_SEQ_FLUSH,
  AIRPLAY_SEQ_STOP,
  AIRPLAY_SEQ_FAILURE,
  AIRPLAY_SEQ_PIN_START,
  AIRPLAY_SEQ_SEND_VOLUME,
  AIRPLAY_SEQ_SEND_TEXT,
  AIRPLAY_SEQ_SEND_PROGRESS,
  AIRPLAY_SEQ_SEND_ARTWORK,
  // Combined updateMRNowPlayingInfo + updateMRPlaybackState push (MediaRemote
  // "replace" - full metadata + artwork, forced/dedup'd state). Started from
  // airplay_metadata_send_generic() alongside (not instead of) the legacy
  // DAAP text/artwork sends.
  AIRPLAY_SEQ_SEND_NOWPLAYING,
  // Timeline-only updateMRNowPlayingInfo ("update" mergePolicy) + a forced
  // updateMRPlaybackState push. Used for pause/resume, where a bare state
  // flip alone would leave the receiver's extrapolated position wrong.
  AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS,
  AIRPLAY_SEQ_PAIR_SETUP,
  AIRPLAY_SEQ_PAIR_VERIFY,
  AIRPLAY_SEQ_PAIR_TRANSIENT,
  AIRPLAY_SEQ_FEEDBACK,
  AIRPLAY_SEQ_SEND_ANCHOR,
  AIRPLAY_SEQ_FLUSH_BUFFERED,
  AIRPLAY_SEQ_FLUSH_OFFSET,
  AIRPLAY_SEQ_FLUSH_RESUME,
  // A rate 0 SETRATEANCHORTIME that pauses a held session in place
  AIRPLAY_SEQ_PAUSE_ANCHOR,
  AIRPLAY_SEQ_CONTINUE, // Must be last element
};

// From https://openairplay.github.io/airplay-spec/status_flags.html
enum airplay_status_flags
{
  AIRPLAY_FLAG_PROBLEM_DETECTED               = (1 << 0),
  AIRPLAY_FLAG_NOT_CONFIGURED                 = (1 << 1),
  AIRPLAY_FLAG_AUDIO_CABLE_ATTACHED           = (1 << 2),
  AIRPLAY_FLAG_PIN_REQUIRED                   = (1 << 3),
  AIRPLAY_FLAG_SUPPORTS_FROM_CLOUD            = (1 << 6),
  AIRPLAY_FLAG_PASSWORD_REQUIRED              = (1 << 7),
  AIRPLAY_FLAG_ONE_TIME_PAIRING_REQUIRED      = (1 << 9),
  AIRPLAY_FLAG_SETUP_HK_ACCESS_CTRL           = (1 << 10),
  AIRPLAY_FLAG_SUPPORTS_RELAY                 = (1 << 11),
  AIRPLAY_FLAG_SILENT_PRIMARY                 = (1 << 12),
  AIRPLAY_FLAG_TIGHT_SYNC_IS_GRP_LEADER       = (1 << 13),
  AIRPLAY_FLAG_TIGHT_SYNC_BUDDY_NOT_REACHABLE = (1 << 14),
  AIRPLAY_FLAG_IS_APPLE_MUSIC_SUBSCRIBER      = (1 << 15),
  AIRPLAY_FLAG_CLOUD_LIBRARY_ON               = (1 << 16),
  AIRPLAY_FLAG_RECEIVER_IS_BUSY               = (1 << 17),
};

// Info about the device, which is not required by the player, only internally
// True when a device may be offered/accept a 5.1 surround output mode.
// Surround is limited to a standalone Apple TV: not a member of a HomePod
// stereo pair, and not the visible leader of a HomePod-behind-Apple-TV proxy
// group (those groups play through their HomePod members, not the ATV
// itself). Used both when selecting a session's buffered kind and when
// reporting supported_modes to the API.
static bool
airplay_device_allows_surround(struct output_device *device);

// bufferStream format id a given buffered kind streams. AIRPLAY_BUFFERED_KIND_NONE
// has no meaningful format id (session isn't buffered); callers only use this
// once wants_buffered_kind/buffered_mode has already excluded that case.
static uint32_t
buffered_format_id_for_kind(enum airplay_buffered_kind kind)
{
  switch (kind)
    {
      case AIRPLAY_BUFFERED_KIND_ALAC24:          return AIRPLAY_FORMAT_ID_ALAC48K_24_STEREO;
      case AIRPLAY_BUFFERED_KIND_SURROUND_STEREO:
      case AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX:  return AIRPLAY_FORMAT_ID_AAC_51;
      case AIRPLAY_BUFFERED_KIND_AAC44_STEREO:    return AIRPLAY_FORMAT_ID_AAC44K_STEREO;
      case AIRPLAY_BUFFERED_KIND_AAC_STEREO:
      case AIRPLAY_BUFFERED_KIND_NONE:
      default:                                    return AIRPLAY_FORMAT_ID_AAC_STEREO;
    }
}

struct airplay_extra
{
  enum airplay_devtype devtype;

  char *mdns_name;
  char *gid;
  char *gpn;
  char *tsid;

  uint16_t wanted_metadata;
  bool supports_auth_setup;
  bool supports_encryption;
  bool use_ptp;
  bool gcgl;
  bool igl;
  // The speaker's remote_commands setting, see session->remote_commands
  bool remote_commands;
  // Advertises SupportsSetPeersExtendedMessage (features bit 52), see
  // setpeersx_wanted()
  bool supports_setpeersx;
  // The receiver is Shairport Sync (its TXT model), see anchor_no_clock()
  bool shairport;
};

struct airplay_master_session
{
  struct evbuffer *input_buffer;
  uint32_t input_buffer_samples;

  // ALAC encoder and buffer for encoded data. Realtime ams only - a buffered
  // ams leaves these NULL, encoding runs on its dedicated thread instead (see
  // encoder below).
  struct encode_ctx *encode_ctx;
  struct evbuffer *encoded_buffer;

  // Non-NULL iff buffered_kind != AIRPLAY_BUFFERED_KIND_NONE. Owns the encode
  // context and PCM/frame queues for this ams; runs on its own thread.
  struct airplay_encoder *encoder;
  // An encoder failure is logged once; the ams lives for a few more ticks
  // until the deferred session teardown frees it. Its sessions are ended on
  // every tick while the encoder is failed, so a session that connects later
  // is ended too.
  bool encoder_failure_handled;

  struct rtp_session *rtp_session;

  struct rtcp_timestamp cur_stamp;

  uint8_t *rawbuf;
  size_t rawbuf_size;
  uint32_t samples_per_packet;

  // Session characteristics
  struct media_quality quality;
  bool use_ptp;

  // Number of samples that we tell the output to buffer (this will mean that
  // the position that we send in the sync packages are offset by this amount
  // compared to the rtptimes of the corresponding RTP packages we are sending)
  uint32_t output_buffer_samples;

  // Buffered AirPlay 2 (type 103) transport. When buffered is set, encode_ctx
  // above is one of the buffered encode profiles (not realtime ALAC) and
  // packets are framed via buffered_seqnum/buffered_rtptime and handed to
  // airplay_buffered_write() instead of rtp_session/rtp_packet_next
  // (rtp_session is still created and used for input quality subscription and
  // metadata rtptime calculations). buffered_kind selects which profile.
  bool buffered;
  enum airplay_buffered_kind buffered_kind;
  // Samples per buffered frame for this ams's encoder: AIRPLAY_BUFFERED_SPF
  // for every profile except ALAC24, which uses AIRPLAY_BUFFERED_SPF_ALAC24.
  // Set once in master_session_make() and used everywhere buffered_rtptime/
  // buffered_seqnum advance by one frame.
  uint32_t buffered_spf;
  // rtptime/anchor timescale, matches the format's sample rate (44100 for
  // format 22, else AIRPLAY_BUFFERED_SAMPLE_RATE)
  uint32_t buffered_sample_rate;
  uint32_t buffered_seqnum;
  uint32_t buffered_rtptime;
  bool buffered_marker_pending;
  // Shared rtptime->networkTime mapping. The first anchor computed for any
  // session on this ams stores its (rtpTime, networkTime) point; anchors for
  // sessions joining later are DERIVED from it (same line, rate=1), so every
  // receiver places a given rtptime at the same wall-clock instant. Invalidated
  // by FLUSHBUFFERED when no other session holds the line (playback resumes at
  // a new wall time), by a rejected anchor when no other session holds the
  // line (the retry must pick a fresh future time), and when a derived point
  // is less than AIRPLAY_BUFFERED_ANCHOR_MIN_AHEAD_MS ahead and no other
  // session holds the line.
  bool buffered_anchor_mapped;
  uint32_t buffered_anchor_map_rtptime;
  uint64_t buffered_anchor_map_secs;
  uint64_t buffered_anchor_map_frac;

  struct airplay_master_session *next;
};

struct airplay_session
{
  uint64_t device_id;
  int callback_id;

  // Unique for the life of the process, assigned in session_make(). Work that
  // leaves the player thread refers to the session by this and looks it up
  // again on return.
  uint64_t serial;

  // NULL until the receiver's /info answer has decided which kind it gets,
  // see session_master_attach(). A session that only probes or prompts for a
  // PIN never gets one.
  struct airplay_master_session *master_session;

  // Timing protocol of the receiver, from its advertisement. Copied here at
  // session creation so it is known before the master session exists.
  bool use_ptp;

  struct evrtsp_connection *ctrl;

  enum airplay_state state;

  enum airplay_seq_type next_seq;

  uint64_t statusflags;
  uint16_t wanted_metadata;
  // Copy of extra->devtype (session_make()), needed to gate the MediaRemote
  // now-playing path (Apple TV class receivers only) at dispatch time,
  // where only the session - not the device's airplay_extra - is in scope.
  enum airplay_devtype devtype;

  // Per-session MediaRemote (MRP) state, allocated in session_make() when
  // wanted_metadata carries AIRPLAY_MD_WANTS_NOWPLAYING, freed in
  // session_free(). NULL for every receiver that doesn't advertise
  // MetadataFeatures_3 - all MRP send paths must guard on this.
  struct airplay_mrp *mrp;

  // Set for a speaker whose own transport buttons (for example Pause) should
  // be reported back to us. Such a speaker only sends them to a sender that
  // describes itself the way an iPhone does, so the session SETUP carries the
  // iPhone's sender keys (setup_sender_keys_add()) and the MediaRemote command
  // table is sent as in buffered mode. On for every speaker that does not
  // advertise SupportsHangdogRemoteControl (bit 58), unless the speaker's
  // remote_commands setting is false.
  bool remote_commands;

  // The device belongs to a HomePod group led by an Apple TV. Such a session
  // keeps its own group UUID and is not described as a multi-select sender,
  // so the HomePods go on advertising the Apple TV's group
  bool tv_proxy_member;

  bool req_has_auth;
  bool supports_auth_setup;
  bool supports_encryption;

  struct event *deferredev;
  struct event *stopev;

  // The contexts of the requests queued on the control connection, so a
  // session freed with requests still queued frees their contexts too (the
  // connection drops them without calling back)
  struct airplay_seq_ctx *seq_ctxs;

  // The player has asked this session to stop. Set once, never cleared:
  // every way the session can end from here reports STOPPED, and answers to
  // requests other than the TEARDOWN are not acted on
  bool stopping;

  // When the TEARDOWN or a pause in place was sent (monotonic ms), for the
  // answer time in the log; 0 when none is out
  uint64_t ctrl_sent_ms;

  int reqs_in_flight;
  int cseq;

  uint32_t session_id;
  // Names the buffered stream's data connection in SETUP(stream). Kept
  // separate from session_id because that one also forms session_url, and
  // because this field carries a full signed 64-bit value.
  int64_t stream_connection_id;
  char session_url[128];
  char session_uuid[37];

  char group_uuid[37];
  // Always false for a generated group_uuid; reserved for a future stereo-pair
  // group id override.
  bool group_contains_leader;

  // Set when a request failed for a reason that is definitely NOT
  // authentication (the device replied, we could not use the reply). Stops
  // start_failure() from discarding perfectly good pairing keys.
  bool protocol_error;

  // Set once a response has been received over the encrypted control
  // channel, meaning the pairing keys have been proven for this connection.
  bool encrypted_ok;

  // Why the session failed, as far as a failure site could tell; the first
  // reason recorded is kept (see session_fail_reason). answered is set once
  // the receiver has answered any request on this session, so a request that
  // then goes unanswered is a timeout rather than an unreachable receiver.
  // pin_attempt marks a session that pairs with a PIN the user gave
  enum output_failure_reason fail_reason;
  bool answered;
  bool pin_attempt;

  // The start was ended because its device is no longer wanted: the keys
  // are kept and it is not tried again
  bool start_cancelled;

  // Set for a capability probe (GET /info only, session torn down right
  // after). Distinguishes a probe from a real activation in the shared
  // /info handler, which must not run buffered admission/ams selection for
  // a session that is about to disappear anyway.
  bool probing;

  // Set for a background (auto-triggered) capability probe. Such a probe only
  // reads the format list and must not drive any pairing/auth handshake or set
  // auth state on the device - otherwise merely discovering a device that wants
  // pairing (e.g. an Apple TV) would prompt for a PIN or flag it as needing
  // authentication. A user-initiated probe leaves this false and pairs as normal.
  bool passive_probe;

  char *realm;
  char *nonce;
  const char *password;

  char *devname;
  char *address;
  int family;

  union net_sockaddr naddr;

  // The level sent when the device has gone: the level due when the session
  // was made, then the last level put on the wire. Nothing else reads it.
  int volume;

  // device->offset_ms in samples (user config for correction of static
  // amplifier or DSP delays). Realtime transport only - buffered sessions
  // apply offset_ms below in the time domain instead, so no sample-rate
  // conversion is involved there.
  int offset_samples;
  // Snapshot of device->offset_ms, applied to this session's anchor time
  // (see anchor_offset_apply). Kept per-session so a payload build never
  // needs the device struct.
  int offset_ms;

  char *local_v4_address;
  char *local_v6_address;
  char local_mac_address[18];

  unsigned short data_port;
  unsigned short control_port;
  unsigned short events_port;

  // Buffered AirPlay 2 (type 103) transport. wants_buffered_kind is the
  // provisional decision, derived in session_make() from the device's
  // selected output mode (and the global buffered_audio_enabled switch under
  // "auto", and the standalone-ATV gate for the two surround modes);
  // device_supports_buffered reflects the /info capability gate
  // (response_handler_info_generic); buffered_mode is the final decision, made
  // in session_master_attach(), which is what everything downstream (SETUP payload, write
  // path, flush) acts on.
  enum airplay_buffered_kind wants_buffered_kind;
  // bufferStream format id this session will stream when buffered: 23 (AAC-LC
  // stereo), 21 (ALAC 48k/24 stereo) or 39 (5.1, either surround kind) -
  // derived from wants_buffered_kind, see buffered_format_id_for_kind().
  uint32_t buffered_format_id;
  bool device_supports_buffered;
  bool buffered_mode;
  // TV proxy leader whose HomePod followers render the audio: keep RTSP
  // control, anchor, SETPEERS, MRP and volume, but never write a frame to the
  // buffered data connection (see buffered_frame_send). Copied from
  // device->tv_proxy_audio_suppress in airplay_device_start().
  bool audio_suppressed;
  // The receiver paused itself and the supervisor asked for it to be held:
  // no frames are written to it, and a connected session is not promoted,
  // until the hold ends (see airplay_device_hold_set)
  bool held;
  // A resume flush is out: the session stays held until it is answered, and a
  // second resume in the meantime would flush and re-anchor it twice
  bool resume_in_flight;
  // The elapsed time told to the receiver while held (seconds), so a paused
  // stream is not shown moving on; negative when not held
  double held_elapsed_s;
  // The anchor of a buffered session, see airplay_anchor.h for the states and
  // the rules. Only anchor_event() writes these fields and arms or
  // deletes the retry timer.
  enum airplay_anchor_state anchor_state;
  // Why a pending anchor was held back by the write tick, for the line logged
  // when it is released
  enum airplay_anchor_hold_reason anchor_hold_reason;
  // When the unanswered anchor was sent, for how long it may hold the shared
  // write head and for the answer latency in the log
  uint64_t anchor_sent_ms;
  // Rejected anchors are retried from this timer while the budget from the
  // first send lasts; budget_left_ms is what the latest answer left, for its log line
  struct event *anchorev;
  uint64_t anchor_first_sent_ms;
  uint64_t anchor_budget_ms;
  uint64_t anchor_budget_left_ms;
  // Set once the unanswered anchor has been held against the write head for
  // the longest allowed time, so that is only logged once per anchor
  bool anchor_hold_given_up;
  // The receiver's PTP statistics as they were when the latest anchor request
  // was built, for the log line when the answer arrives
  bool anchor_sent_stats_valid;
  struct ptpd_peer_stats anchor_sent_stats;
  // Set once a speaker of the same group was found still being started while
  // this session's anchor was due, so that the session then also waits for that
  // speaker's clock peer to mature. Cleared when the anchor is sent
  bool anchor_sibling_waited;
  // Set once session_streaming_report() has told the player
  // OUTPUT_STATE_STREAMING, so it is reported once per CONNECTED->STREAMING
  // transition: a flush moves the player's device back to connected, and the
  // next start of audio must report streaming again
  bool streaming_reported;
  // The rtptime named by this session's anchor - delivery starts exactly at
  // this frame (see the gate in buffered_frame_send). Equals the write head
  // for a first/frozen anchor, or a slightly-future join point when joining
  // an already-anchored master session.
  uint32_t buffered_start_rtptime;
  unsigned short buffered_data_port;
  struct airplay_buffered_stream *buffered;

  // One-shot timer that re-asserts NowPlayingInfo ~5s after each
  // track-change push (see np_reassert_cb() for the full rationale).
  struct event *np_reassert_ev;

  // One-shot timer that follows up a track-change push with artwork ~1s
  // later (see np_artwork_cb() for the full rationale).
  struct event *np_artwork_ev;
  // Light control traffic: a metadata push skipped while the session was in
  // trouble is owed and sent once the trouble ends; metadata_light says the
  // "light control traffic" line has been logged for the open episode
  bool metadata_stale;
  bool metadata_light;

  // The gate on a realtime session's retransmit requests, see rtp_resend_gate.h
  struct rtp_resend_gate resend_gate;

  /* Pairing, see pair.h */
  enum pair_type pair_type;
  struct pair_cipher_context *control_cipher_ctx;
  struct pair_verify_context *pair_verify_ctx;
  struct pair_setup_context *pair_setup_ctx;

  // A sequence parked by a response handler that returned AIRPLAY_SEQ_SUSPEND,
  // continued by sequence_resume(). Freed with the session.
  struct airplay_seq_ctx *suspended_seq_ctx;
  // Request body prepared elsewhere for the next payload_make
  uint8_t *pair_setup_body;
  size_t pair_setup_body_len;
  // Bounds how long a suspended sequence may wait for its result
  struct event *pairev;

  uint8_t shared_secret[64];
  size_t shared_secret_len; // 32 or 64, see AIRPLAY_AUDIO_KEY_LEN for comment

  gcry_cipher_hd_t packet_cipher_hd;

  int server_fd;

  // Packets the data socket would not take because its send queue was full
  unsigned int send_dropped;
  uint64_t send_drop_log_ms;

  struct airplay_service *timing_svc;
  struct airplay_service *control_svc;

  uint32_t ptpd_slave_id;
  // Monotonic time in ms at which the receiver was added as a clock peer, 0
  // if it has not been
  uint64_t ptpd_peer_added_ms;

  // Copy of extra->supports_setpeersx, for the airplay_setpeers setting
  bool supports_setpeersx;
  // Set once the receiver has accepted SETPEERSX, so the bare SETPEERS that
  // follows it in the start sequence is skipped
  bool setpeersx_accepted;
  // The peer list request last sent ("SETPEERSX" or "SETPEERS"), NULL until
  // one is, for the clock report
  const char *setpeers_sent;
  // Why SETPEERSX was not sent, for the log, see setpeersx_wanted()
  const char *setpeersx_skipped_why;
  // One-shot timer that logs how many delay requests the receiver sent in
  // its first seconds as our clock peer (see ptp_report_cb())
  struct event *ptp_report_ev;

  struct airplay_session *next;
};

struct airplay_metadata
{
  struct evbuffer *metadata;
  struct evbuffer *artwork;
  int artwork_fmt;
};

struct airplay_service
{
  struct net_socket socket;
  unsigned short port;
  struct event *ev4;
  struct event *ev6;
};

/* NTP timestamp definitions */
#define FRAC             4294967296. /* 2^32 as a double */
#define NTP_EPOCH_DELTA  0x83aa7e80  /* 2208988800 - that's 1970 - 1900 in seconds */

// TODO move to rtp_common
struct ntp_stamp
{
  uint32_t sec;
  uint32_t frac;
};


/* --------------------------- SEQUENCE DEFINITIONS ------------------------- */

struct airplay_seq_definition
{
  enum airplay_seq_type seq_type;

  // Called when a sequence ends, successfully or not. Shoulds also, if
  // required, take care of notifying  player and free the session.
  void (*on_success)(struct airplay_session *session);
  void (*on_error)(struct airplay_session *session);
};

struct airplay_seq_request
{
  enum airplay_seq_type seq_type;
  const char *name; // Name of request (for logging)
  enum evrtsp_cmd_type rtsp_type;
  int (*payload_make)(struct evrtsp_request *req, struct airplay_session *session, void *arg);
  enum airplay_seq_type (*response_handler)(struct evrtsp_request *req, struct airplay_session *session);
  const char *content_type;
  const char *uri;
  bool proceed_on_rtsp_not_ok; // If true return code != RTSP_OK will not abort the sequence
};

struct airplay_seq_ctx
{
  struct airplay_seq_request *cur_request;
  void (*on_success)(struct airplay_session *session);
  void (*on_error)(struct airplay_session *session);
  struct airplay_session *session;
  void *payload_make_arg;
  const char *log_caller;
  // On session->seq_ctxs exactly while evrtsp holds this context's request.
  // It leaves the list when evrtsp hands the request back (answer or
  // failure), before any callback that may free the session runs, so a
  // context is freed exactly once
  struct airplay_seq_ctx *next;
};


/* ------------------------------ MISC GLOBALS ------------------------------ */

#if AIRPLAY_USE_AUTH_SETUP
static const uint8_t airplay_auth_setup_pubkey[] =
  "\x59\x02\xed\xe9\x0d\x4e\xf2\xbd\x4c\xb6\x8a\x63\x30\x03\x82\x07"
  "\xa9\x4d\xbd\x50\xd8\xaa\x46\x5b\x5d\x8c\x01\x2a\x0c\x7e\x1d\x4e";
#endif

struct features_type_map
{
  uint32_t bit;
  char *name;
};

// List of features announced by AirPlay 2 speakers
// Credit @invano, see https://emanuelecozzi.net/docs/airplay2
static const struct features_type_map features_map[] =
  {
    { 0, "SupportsAirPlayVideoV1" },
    { 1, "SupportsAirPlayPhoto" },
    { 5, "SupportsAirPlaySlideshow" },
    { 7, "SupportsAirPlayScreen" },
    { 9, "SupportsAirPlayAudio" },
    { 11, "AudioRedunant" },
    { 14, "Authentication_4" }, // FairPlay authentication
    { 15, "MetadataFeatures_0" }, // Send artwork image to receiver
    { 16, "MetadataFeatures_1" }, // Send track progress status to receiver
    { 17, "MetadataFeatures_2" }, // Send NowPlaying info via DAAP
    { 18, "AudioFormats_0" },
    { 19, "AudioFormats_1" },
    { 20, "AudioFormats_2" },
    { 21, "AudioFormats_3" },
    { 23, "Authentication_1" }, // RSA authentication (NA)
    { 26, "Authentication_8" }, // 26 || 51, MFi authentication
    { 27, "SupportsLegacyPairing" },
    { 30, "HasUnifiedAdvertiserInfo" },
    { 32, "IsCarPlay" },
    { 32, "SupportsVolume" }, // !32
    { 33, "SupportsAirPlayVideoPlayQueue" },
    { 34, "SupportsAirPlayFromCloud" }, // 34 && flags_6_SupportsAirPlayFromCloud
    { 35, "SupportsTLS_PSK" },
    { 38, "SupportsUnifiedMediaControl" },
    { 40, "SupportsBufferedAudio" }, // srcvers >= 354.54.6 && 40
    { 41, "SupportsPTP" }, // srcvers >= 366 && 41
    { 42, "SupportsScreenMultiCodec" },
    { 43, "SupportsSystemPairing" },
    { 44, "IsAPValeriaScreenSender" },
    { 46, "SupportsHKPairingAndAccessControl" },
    { 48, "SupportsCoreUtilsPairingAndEncryption" }, // 38 || 46 || 43 || 48
    { 49, "SupportsAirPlayVideoV2" },
    { 50, "MetadataFeatures_3" }, // Send NowPlaying info via bplist
    { 51, "SupportsUnifiedPairSetupAndMFi" },
    { 52, "SupportsSetPeersExtendedMessage" },
    { 54, "SupportsAPSync" },
    { 55, "SupportsWoL" }, // 55 || 56
    { 56, "SupportsWoL" }, // 55 || 56
    { 58, "SupportsHangdogRemoteControl" }, // ((isAppleTV || isAppleAudioAccessory) && 58) || (isThirdPartyTV && flags_10)
    { 59, "SupportsAudioStreamConnectionSetup" }, // 59 && !disableStreamConnectionSetup
    { 60, "SupportsAudioMediaDataControl" }, // 59 && 60 && !disableMediaDataControl
    { 61, "SupportsRFC2198Redundancy" },
  };

/* Keep in sync with enum airplay_devtype */
static const char *airplay_devtype[] =
{
  "AirPort Express 2 - 802.11n",
  "AirPort Express 3 - 802.11n",
  "AppleTV",
  "AppleTV4",
  "HomePod",
  "Other",
};

/* Struct with default quality levels */
static struct media_quality airplay_quality_default =
{
  AIRPLAY_QUALITY_SAMPLE_RATE_DEFAULT,
  AIRPLAY_QUALITY_BITS_PER_SAMPLE_DEFAULT,
  AIRPLAY_QUALITY_CHANNELS_DEFAULT
};

/* From player.c */
extern struct event_base *evbase_player;

/* AirTunes v2 time synchronization */
static struct airplay_service airplay_timing_svc;

/* AirTunes v2 playback synchronization / control */
static struct airplay_service airplay_control_svc;

/* Metadata */
static struct output_metadata *airplay_cur_metadata;

/* Keep-alive timer - hack for ATV's with tvOS 10 */
static struct event *keep_alive_timer;
static struct timeval keep_alive_tv = { AIRPLAY_KEEP_ALIVE_INTERVAL, 0 };

/* Sessions */
static struct airplay_master_session *airplay_master_sessions;
static struct airplay_session *airplay_sessions;
// Player thread only
static uint64_t airplay_session_serial_next = 1;

// Encoder admission control (buffered ams only). in_use is charged/released
// on the player thread only, one unit of work at a time, so no lock is
// needed. budget is set once in airplay_init() from the CPU-capability
// score, unless a positive buffered_encoder_budget config override applies.
static int encoder_cost_in_use;
static int encoder_cost_budget;
// Set (and cleared) inside master_session_make() so the caller of a NULL
// return can tell an admission rejection apart from any other setup failure,
// without master_session_make needing a device pointer just for this.
static bool encoder_budget_rejected;
// Player thread only. Set when the module is shut down, see master_session_free()
static bool airplay_shutting_down;

/* Our own device ID, name and user agent. The two strings are owned copies:
 * see the note where they are set in airplay_init(). */
static uint64_t airplay_device_id;
static char *airplay_client_name;
static char *airplay_user_agent;

/* Precision Time Protocol */
static char airplay_ptp_clock_uuid[37];
static bool airplay_ptp_is_disabled;

// Receivers that refused SETPEERSX, by device id, so their later sessions
// send the bare SETPEERS straight away. Kept until the process ends. Player
// thread only
#define AIRPLAY_SETPEERSX_REFUSED_MAX 32
static uint64_t airplay_setpeersx_refused[AIRPLAY_SETPEERSX_REFUSED_MAX];
static int airplay_setpeersx_refused_count;

// Tracks the last-logged address/port/features per AirPlay device id, so
// a re-resolve of an already-known device (e.g. an Avahi TTL refresh) does
// not re-log "Adding AirPlay device" at E_INFO on every mDNS callback pass.
// Runs on the mDNS/main thread only (single-threaded callback), so the
// static cache needs no locking.
#define AIRPLAY_SEEN_DEVICES_MAX 32

struct airplay_seen_device
{
  uint64_t id;
  int family;
  char *address;
  int port;
  char *features;
  bool valid;
};

static struct airplay_seen_device airplay_seen_devices[AIRPLAY_SEEN_DEVICES_MAX];

// Forwards
static int
airplay_device_start(struct output_device *device, int callback_id);
static int
airplay_device_probe(struct output_device *device, int callback_id);
static int
airplay_device_capability_probe(struct output_device *device);
static void
sequence_start(enum airplay_seq_type seq_type, struct airplay_session *session, void *arg, const char *log_caller);
static void
sequence_continue(struct airplay_seq_ctx *seq_ctx);
static void
sequence_resume(struct airplay_session *session, bool ok);
static void
pair_job_timeout_cb(int fd, short what, void *arg);
static void
pair_jobs_dispatch(void);
static int
master_session_anchor_holders(struct airplay_master_session *ams, struct airplay_session *except);
static bool
master_session_has_confirmed_anchor(struct airplay_master_session *ams);
static unsigned
anchor_event(struct airplay_session *session, enum airplay_anchor_event ev, enum airplay_anchor_hold_reason held_for);


/* ------------------------------- MISC HELPERS ----------------------------- */

static inline int
alac_encode(struct evbuffer *evbuf, struct encode_ctx *encode_ctx, uint8_t *rawbuf, size_t rawbuf_size, int nsamples, struct media_quality *quality)
{
  transcode_frame *frame;
  int len;

  frame = transcode_frame_new(rawbuf, rawbuf_size, nsamples, quality);
  if (!frame)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not convert raw PCM to frame (bufsize=%zu)\n", rawbuf_size);
      return -1;
    }

  len = transcode_encode(evbuf, encode_ctx, frame, 0);
  transcode_frame_free(frame);
  if (len < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not ALAC encode frame\n");
      return -1;
    }

  return len;
}

// AirTunes v2 time synchronization helpers
static inline void
timespec_to_ntp(struct timespec *ts, struct ntp_stamp *ns)
{
  // Seconds since NTP Epoch (1900-01-01)
  ns->sec = ts->tv_sec + NTP_EPOCH_DELTA;

  ns->frac = (uint32_t)((double)ts->tv_nsec * 1e-9 * FRAC);
}

/*
static inline void
ntp_to_timespec(struct ntp_stamp *ns, struct timespec *ts)
{
  // Seconds since Unix Epoch (1970-01-01)
  ts->tv_sec = ns->sec - NTP_EPOCH_DELTA;

  ts->tv_nsec = (long)((double)ns->frac / (1e-9 * FRAC));
}
*/

static inline int
timing_get_clock_ntp(struct ntp_stamp *ns)
{
  struct timespec ts;
  int ret;

  ret = clock_gettime(CLOCK_MONOTONIC, &ts);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Couldn't get clock: %s\n", strerror(errno));

      return -1;
    }

  timespec_to_ntp(&ts, ns);

  return 0;
}

// Milliseconds on the same clock as the timestamps in ptpd_peer_stats
static uint64_t
monotonic_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Microseconds of cpu time used by the calling thread so far
static uint64_t
thread_cpu_us(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// Converts uint64t libhash -> AA:BB:CC:DD:EE:FF:11:22
static void
device_id_colon_make(char *id_str, int size, uint64_t id)
{
  int r, w;

  snprintf(id_str, size, "%016" PRIX64, id);

  for (r = strlen(id_str) - 1, w = size - 2; r != w; r--, w--)
    {
      id_str[w] = id_str[r];
      if (r % 2 == 0)
        {
	  w--;
	  id_str[w] = ':';
	}
    }

  id_str[size - 1] = 0; // Zero terminate
}

// Converts AA:BB:CC:DD:EE:FF -> AABBCCDDEEFF -> uint64 id
static int
device_id_colon_parse(uint64_t *id, const char *id_str)
{
  char *s;
  char *ptr;
  int ret;

  CHECK_NULL(L_AIRPLAY, s = calloc(1, strlen(id_str) + 1));

  for (ptr = s; *id_str != '\0'; id_str++)
    {
      if (*id_str == ':')
	continue;

      *ptr = *id_str;
      ptr++;
    }

  ret = safe_hextou64(s, id);
  free(s);

  return ret;
}

static int
device_id_find_byname(uint64_t *id, const char *name)
{
  struct output_device *device;
  struct airplay_extra *extra;

  for (device = outputs_list(); device; device = device->next)
    {
      if (device->type != OUTPUT_TYPE_AIRPLAY)
	continue;

      extra = device->extra_device_info;
      if (strcmp(name, extra->mdns_name) == 0)
	break;
    }

  if (!device)
    return -1;

  *id = device->id;
  return 0;
}


/* --------------------- Helpers for sending RTSP requests ------------------ */

static int
auth_header_add(struct evrtsp_request *req, const char *password, const char *realm, const char *nonce, const char *method, const char *uri)
{
  const char *hash_fmt = "%02x";
  const char *username = "";
  char ha1[33] = { 0 };
  char ha2[33] = { 0 };
  char ebuf[64];
  char auth[256];
  uint8_t *hash_bytes;
  size_t hashlen;
  gcry_md_hd_t hd;
  gpg_error_t gc_err;
  int i;
  int ret;

  if (!password)
    password = "";

  gc_err = gcry_md_open(&hd, GCRY_MD_MD5, 0);
  if (gc_err != GPG_ERR_NO_ERROR)
    {
      gpg_strerror_r(gc_err, ebuf, sizeof(ebuf));
      DPRINTF(E_LOG, L_AIRPLAY, "Could not open MD5: %s\n", ebuf);
      return -1;
    }

  hashlen = gcry_md_get_algo_dlen(GCRY_MD_MD5);

  /* HA 1 */
  gcry_md_write(hd, username, strlen(username));
  gcry_md_write(hd, ":", 1);
  gcry_md_write(hd, realm, strlen(realm));
  gcry_md_write(hd, ":", 1);
  gcry_md_write(hd, password, strlen(password));

  hash_bytes = gcry_md_read(hd, GCRY_MD_MD5);
  if (!hash_bytes)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not read MD5 hash\n");
      return -1;
    }

  for (i = 0; i < hashlen; i++)
    sprintf(ha1 + (2 * i), hash_fmt, hash_bytes[i]);

  /* RESET */
  gcry_md_reset(hd);

  /* HA 2 */
  gcry_md_write(hd, method, strlen(method));
  gcry_md_write(hd, ":", 1);
  gcry_md_write(hd, uri, strlen(uri));

  hash_bytes = gcry_md_read(hd, GCRY_MD_MD5);
  if (!hash_bytes)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not read MD5 hash\n");
      return -1;
    }

  for (i = 0; i < hashlen; i++)
    sprintf(ha2 + (2 * i), hash_fmt, hash_bytes[i]);

  /* RESET */
  gcry_md_reset(hd);

  /* Final value */
  gcry_md_write(hd, ha1, 32);
  gcry_md_write(hd, ":", 1);
  gcry_md_write(hd, nonce, strlen(nonce));
  gcry_md_write(hd, ":", 1);
  gcry_md_write(hd, ha2, 32);

  hash_bytes = gcry_md_read(hd, GCRY_MD_MD5);
  if (!hash_bytes)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not read MD5 hash\n");
      return -1;
    }

  for (i = 0; i < hashlen; i++)
    sprintf(ha1 + (2 * i), hash_fmt, hash_bytes[i]);

  gcry_md_close(hd);

  /* Build header */
  ret = snprintf(auth, sizeof(auth), "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"",
		 username, realm, nonce, uri, ha1);
  if ((ret < 0) || (ret >= sizeof(auth)))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Authorization value header exceeds buffer size\n");
      return -1;
    }

  evrtsp_add_header(req->output_headers, "Authorization", auth);

  DPRINTF(E_SPAM, L_AIRPLAY, "Authorization header: %s\n", auth);

  return 0;
}

static int
auth_header_parse(struct airplay_session *session, struct evrtsp_request *req)
{
  const char *param;
  char *auth = NULL;
  char *token;
  char *ptr;

  if (session->realm)
    {
      free(session->realm);
      session->realm = NULL;
    }

  if (session->nonce)
    {
      free(session->nonce);
      session->nonce = NULL;
    }

  param = evrtsp_find_header(req->input_headers, "WWW-Authenticate");
  if (!param)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "WWW-Authenticate header not found\n");
      goto error;
    }

  DPRINTF(E_DBG, L_AIRPLAY, "WWW-Authenticate: %s\n", param);

  if (strncmp(param, "Digest ", strlen("Digest ")) != 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Unsupported authentication method: %s\n", param);
      goto error;
    }

  auth = strdup(param);
  if (!auth)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Out of memory for WWW-Authenticate header copy\n");
      goto error;
    }

  token = strchr(auth, ' ');
  if (!token)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Unexpected WWW-Authenticate auth\n");
      goto error;
    }

  token++;

  token = strtok_r(token, " =", &ptr);
  while (token)
    {
      if (strcmp(token, "realm") == 0)
	{
	  token = strtok_r(NULL, "=\"", &ptr);
	  if (!token)
	    break;

	  session->realm = strdup(token);
	}
      else if (strcmp(token, "nonce") == 0)
	{
	  token = strtok_r(NULL, "=\"", &ptr);
	  if (!token)
	    break;

	  session->nonce = strdup(token);
	}

      token = strtok_r(NULL, " =", &ptr);
    }

  if (!session->realm || !session->nonce)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not find realm/nonce in WWW-Authenticate header\n");

      if (session->realm)
	{
	  free(session->realm);
	  session->realm = NULL;
	}

      if (session->nonce)
	{
	  free(session->nonce);
	  session->nonce = NULL;
	}

      goto error;
    }

  DPRINTF(E_SPAM, L_AIRPLAY, "Found realm: [%s], nonce: [%s]\n", session->realm, session->nonce);

  free(auth);
  return 0;

 error:
  free(auth);
  return -1;
}


static int
request_headers_add(struct evrtsp_request *req, struct airplay_session *session, enum evrtsp_cmd_type req_method)
{
  char buf[64];
  const char *method;
  const char *url;
  int ret;

  snprintf(buf, sizeof(buf), "%d", session->cseq);
  evrtsp_add_header(req->output_headers, "CSeq", buf);

  session->cseq++;

  evrtsp_add_header(req->output_headers, "User-Agent", airplay_user_agent);
  evrtsp_add_header(req->output_headers, "X-Apple-Client-Name", airplay_client_name);

  // If we have a realm + nonce it means that the device told us in the reply to
  // SETUP that www authentication with password is required
  if (session->realm && session->nonce)
    {
      method = evrtsp_method(req_method);
      url = (req_method == EVRTSP_REQ_OPTIONS) ? "*" : session->session_url;

      ret = auth_header_add(req, session->password, session->realm, session->nonce, method, url);
      if (ret < 0)
	return -1;

      session->req_has_auth = 1;
    }

  snprintf(buf, sizeof(buf), "%" PRIX64, libhash);
  evrtsp_add_header(req->output_headers, "Client-Instance", buf);
  evrtsp_add_header(req->output_headers, "DACP-ID", buf);

  // We set Active-Remote as 32 bit unsigned decimal, as at least my device
  // can't handle any larger. Must be aligned with volume_byactiveremote().
  snprintf(buf, sizeof(buf), "%" PRIu32, (uint32_t)session->device_id);
  evrtsp_add_header(req->output_headers, "Active-Remote", buf);

#if AIRPLAY_USE_STREAMID
  evrtsp_add_header(req->output_headers, "X-Apple-StreamID", "1");
#endif

  /* Content-Length added automatically by evrtsp */

  return 0;
}

static void
metadata_rtptimes_get(uint32_t *start, uint32_t *display, uint32_t *pos, uint32_t *end, struct airplay_master_session *ams, struct output_metadata *metadata)
{
  struct rtp_session *rtp_session = ams->rtp_session;
  // All the calculations with long ints to avoid surprises
  int64_t sample_rate;
  int64_t diff_ms;
  int64_t elapsed_ms;
  int64_t elapsed_samples;
  int64_t len_samples;

  sample_rate = rtp_session->quality.sample_rate;

  // First calculate the rtptime that streaming of this item started:
  // - at time metadata->pts the elapsed time was metadata->pos_ms
  // - the time is now ams->cur_stamp.ts and the position is ams->cur_stamp.pos
  // -> time since item started is elapsed_ms = metadata->pos_ms + (ams->cur_stamp.ts - metadata->pts)
  // -> start must then be start = ams->cur_stamp.pos - elapsed_ms * sample_rate;
  diff_ms         = (ams->cur_stamp.ts.tv_sec - metadata->pts.tv_sec) * 1000L + (ams->cur_stamp.ts.tv_nsec - metadata->pts.tv_nsec) / 1000000L;
  elapsed_ms      = (int64_t)metadata->pos_ms + diff_ms;
  elapsed_samples = elapsed_ms * sample_rate / 1000;
  *start          = ams->cur_stamp.pos - elapsed_samples;

/*  DPRINTF(E_DBG, L_AIRPLAY, "pos_ms=%u, len_ms=%u, startup=%d, metadata.pts=%ld.%09ld, player.ts=%ld.%09ld, diff_ms=%" PRIi64 ", elapsed_ms=%" PRIi64 "\n",
    metadata->pos_ms, metadata->len_ms, metadata->startup, metadata->pts.tv_sec, metadata->pts.tv_nsec, ams->cur_stamp.ts.tv_sec, ams->cur_stamp.ts.tv_nsec, diff_ms, elapsed_ms);
*/
  // Here's the deal with progress values:
  // - display is always start minus a delay
  //    -> delay x1 if streaming is starting for this device (joining or not)
  //    -> delay x2 if stream is switching to a new song
  //    TODO what if we are just sending a keep_alive?
  // - pos is the RTP time of the first sample for this song for this device
  //    -> start of song
  //    -> start of song + offset if device is joining in the middle of a song,
  //       or getting out of a pause or seeking
  // - end is the RTP time of the last sample for this song
  len_samples     = (int64_t)metadata->len_ms * sample_rate / 1000;
  *display        = metadata->startup ? *start - AIRPLAY_MD_DELAY_STARTUP : *start - AIRPLAY_MD_DELAY_SWITCH;
  *pos            = MAX(ams->cur_stamp.pos, *start);
  *end            = len_samples ? *start + len_samples : *pos;

  DPRINTF(E_SPAM, L_AIRPLAY, "start=%u, display=%u, pos=%u, end=%u, rtp_session.pos=%u, cur_stamp.pos=%u\n",
    *start, *display, *pos, *end, rtp_session->pos, ams->cur_stamp.pos);
}

static int
rtpinfo_header_add(struct evrtsp_request *req, struct airplay_session *session, struct output_metadata *metadata)
{
  uint32_t start;
  uint32_t display;
  uint32_t pos;
  uint32_t end;
  char rtpinfo[32];
  int ret;

  metadata_rtptimes_get(&start, &display, &pos, &end, session->master_session, metadata);

  ret = snprintf(rtpinfo, sizeof(rtpinfo), "rtptime=%u", start);
  if ((ret < 0) || (ret >= sizeof(rtpinfo)))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "RTP-Info too big for buffer while sending metadata\n");
      return -1;
    }

  evrtsp_add_header(req->output_headers, "RTP-Info", rtpinfo);
  return 0;
}

static int
rtsp_cipher(struct evbuffer *outbuf, struct evbuffer *inbuf, void *arg, int encrypt)
{
  struct airplay_session *session = arg;
  uint8_t *in;
  size_t in_len;
  uint8_t *out = NULL;
  size_t out_len = 0;
  ssize_t processed;

  in = evbuffer_pullup(inbuf, -1);
  in_len = evbuffer_get_length(inbuf);

  if (encrypt)
    {
#if AIRPLAY_DUMP_TRAFFIC
      if (in_len < 4096)
	DHEXDUMP(E_DBG, L_AIRPLAY, in, in_len, "Encrypting outgoing request\n");
      else
	DPRINTF(E_DBG, L_AIRPLAY, "Encrypting outgoing request (size %zu)\n", in_len);
#endif

      processed = pair_encrypt(&out, &out_len, in, in_len, session->control_cipher_ctx);
      if (processed < 0)
	goto error;
    }
  else
    {
      processed = pair_decrypt(&out, &out_len, in, in_len, session->control_cipher_ctx);
      if (processed < 0)
	goto error;

#if AIRPLAY_DUMP_TRAFFIC
      if (out_len < 4096)
	DHEXDUMP(E_DBG, L_AIRPLAY, out, out_len, "Decrypted incoming response\n");
      else
	DPRINTF(E_DBG, L_AIRPLAY, "Decrypted incoming response (size %zu)\n", out_len);
#endif
    }

  evbuffer_drain(inbuf, processed);
  evbuffer_add(outbuf, out, out_len);
  // evbuffer_add() copies; the cipher output is ours to free
  free(out);

  return 0;

 error:
  DPRINTF(E_LOG, L_AIRPLAY, "Error while %s (len=%zu): %s\n", encrypt ? "encrypting" : "decrypting", in_len, pair_cipher_errmsg(session->control_cipher_ctx));

  return -1;
}


/* ------------------------------ Session handling -------------------------- */

// Records why the session is failing; a reason already recorded is kept, since
// the first failure is the cause and what follows is its consequence
static void
session_fail_reason(struct airplay_session *session, enum output_failure_reason reason)
{
  if (session->fail_reason == OUTPUT_FAILURE_NONE)
    session->fail_reason = reason;
}

// Writes the reason that goes with the state being reported to the device:
// FAILED and PASSWORD carry one, every other state clears it
static void
session_reason_write(struct airplay_session *session, enum output_device_state state)
{
  struct output_device *device;

  device = outputs_device_get(session->device_id);
  if (!device)
    return;

  if (state == OUTPUT_STATE_FAILED || state == OUTPUT_STATE_PASSWORD)
    device->last_failure = output_failure_reported(session->fail_reason, state == OUTPUT_STATE_PASSWORD, session->pin_attempt);
  else
    device->last_failure = OUTPUT_FAILURE_NONE;
}

// Maps our internal state to the generic output state and then makes a callback
// to the player to tell that state
static void
session_status(struct airplay_session *session)
{
  enum output_device_state state;

  // A stop that is waiting to run, or a TEARDOWN that is out, makes its own
  // report once the session is closed. A reply that lands in the meantime,
  // such as to a late volume or flush request, must not make that report
  // early with the session still alive, so its callback is kept. A failure
  // has no connected state and still reports
  if ((session->state & AIRPLAY_STATE_F_CONNECTED)
      && (session->state == AIRPLAY_STATE_TEARDOWN || event_pending(session->stopev, EV_TIMEOUT, NULL)))
    {
      DPRINTF(E_DBG, L_AIRPLAY, "Not reporting '%s' while its session is stopped\n", session->devname);
      return;
    }

  switch (session->state)
    {
      case AIRPLAY_STATE_AUTH:
	state = OUTPUT_STATE_PASSWORD;
	break;
      case AIRPLAY_STATE_FAILED:
	state = OUTPUT_STATE_FAILED;
	break;
      case AIRPLAY_STATE_STOPPED:
	state = OUTPUT_STATE_STOPPED;
	break;
      case AIRPLAY_STATE_INFO ... AIRPLAY_STATE_RECORD:
	state = OUTPUT_STATE_STARTUP;
	break;
      case AIRPLAY_STATE_CONNECTED:
	state = OUTPUT_STATE_CONNECTED;
	break;
      case AIRPLAY_STATE_STREAMING:
	// A buffered receiver plays nothing until its anchor is accepted, so
	// until then a report from another answer (a level, a flush) says
	// connected
	state = (session->buffered_mode && !session->streaming_reported) ? OUTPUT_STATE_CONNECTED : OUTPUT_STATE_STREAMING;
	break;
      default:
	DPRINTF(E_LOG, L_AIRPLAY, "Bug! Unhandled state in session_status(): %d\n", session->state);
	state = OUTPUT_STATE_FAILED;
    }

  // Only a report the player hears changes the device's reason, so a
  // background capability probe leaves it alone
  if (session->callback_id >= 0)
    session_reason_write(session, state);

  outputs_cb(session->callback_id, session->device_id, state);
  session->callback_id = -1;
}

// Reports OUTPUT_STATE_STREAMING to the player once per CONNECTED->STREAMING
// transition, when audio is actually flowing: for a realtime session on the first write in
// STREAMING state, for a buffered session once the receiver has accepted
// the SETRATEANCHORTIME anchor. Deferred until the player has registered a
// callback, so it is re-checked on every write.
static void
session_streaming_report(struct airplay_session *session)
{
  if (session->streaming_reported || session->state != AIRPLAY_STATE_STREAMING)
    return;
  if (session->buffered_mode && session->anchor_state != ANCHOR_CONFIRMED)
    return;
  if (session->callback_id < 0)
    return;

  session->streaming_reported = true;
  session_status(session);
}

// Re-sends the level when the wire does not carry the level due now: a level
// change, a mute or an unmute made while the session was still starting is not
// sent then (airplay_set_volume_one() drops it because the session is not yet
// connected), and the start's own level row was built before it. Called once
// per CONNECTED->STREAMING transition, so the wire is put right as soon as
// audio starts flowing. The sequence completes through session_status(), which
// hands any registered player callback the current state, the same as the
// streaming report does.
static void
session_volume_resync(struct airplay_session *session)
{
  struct output_device *device;

  device = outputs_device_get(session->device_id);
  if (!device || !outputs_device_wire_stale(device))
    return;

  DPRINTF(E_INFO, L_AIRPLAY, "Level on the wire for '%s' is stale (sent %d, due %d), re-sending\n",
          session->devname, device->volume_sent, outputs_device_level_due(device));

  // payload_make_set_volume() decides the level and records it
  sequence_start(AIRPLAY_SEQ_SEND_VOLUME, session, NULL, "volume_resync");
}

static void
master_session_free(struct airplay_master_session *ams)
{
  if (!ams)
    return;

  // Release the admission charge exactly once, here. master_session_make()
  // only assigns buffered_kind on the success path (after the charge), so an
  // ams freed on an error path was never charged and this is a no-op for it.
  if (ams->buffered_kind != AIRPLAY_BUFFERED_KIND_NONE)
    {
      int cost = encoder_cost_for_kind(ams->buffered_kind);
      encoder_cost_in_use -= cost;
    }

  // At shutdown wait for the encoder so nothing of ours runs after the logger
  // is gone; otherwise let it finish on its own, the player must not wait for
  // it. Nothing here uses the encoder's state, the encoder thread owns it.
  airplay_encoder_stop(&ams->encoder, airplay_shutting_down);

  outputs_quality_unsubscribe(&ams->rtp_session->quality);
  rtp_session_free(ams->rtp_session);

  transcode_encode_cleanup(&ams->encode_ctx);

  if (ams->input_buffer)
    evbuffer_free(ams->input_buffer);
  if (ams->encoded_buffer)
    evbuffer_free(ams->encoded_buffer);

  free(ams->rawbuf);
  free(ams);
}

static void
master_session_cleanup(struct airplay_master_session *ams)
{
  struct airplay_master_session *s;
  struct airplay_session *session;

  // First check if any other session is using the master session
  for (session = airplay_sessions; session; session=session->next)
    {
      if (session->master_session == ams)
	return;
    }

  if (ams == airplay_master_sessions)
    airplay_master_sessions = airplay_master_sessions->next;
  else
    {
      for (s = airplay_master_sessions; s && (s->next != ams); s = s->next)
	; /* EMPTY */

      if (!s)
	DPRINTF(E_WARN, L_AIRPLAY, "WARNING: struct airplay_master_session not found in list; BUG!\n");
      else
	s->next = ams->next;
    }

  master_session_free(ams);
}

static struct airplay_master_session *
master_session_make(struct media_quality *quality, bool use_ptp, enum airplay_buffered_kind kind)
{
  struct airplay_master_session *ams;
  struct media_quality buffered_quality;
  uint64_t buffer_duration_ms;
  bool buffered = (kind != AIRPLAY_BUFFERED_KIND_NONE);
  bool alac24 = (kind == AIRPLAY_BUFFERED_KIND_ALAC24);
  bool aac48k = (kind == AIRPLAY_BUFFERED_KIND_AAC_STEREO || kind == AIRPLAY_BUFFERED_KIND_SURROUND_STEREO
                 || kind == AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX);
  enum transcode_profile profile;
  struct transcode_encode_setup_args encode_args;
  uint64_t clock_id;
  uint64_t start_ms;
  char name[16];
  int ret;
  int cost = 0;    // set below when buffered; neutral default keeps gcc happy
  int budget = 0;  // across the two separate "if (buffered)" blocks in this function

  // For the ALAC 48k/24 profile and the 48k AAC buffered kinds (AAC stereo,
  // surround stereo, surround upmix) the session subscribes at 48k instead of
  // the device default, so a 44.1k pipe reaches the encoder without a second,
  // encoder-side resample - the 44.1->48 conversion (if any) happens once, in
  // this outputs.c subscription, and a 48k pipe reaches the encoder with zero
  // rate conversion at all. ALAC24 additionally subscribes at 32-bit so a
  // >16-bit source reaches the encoder without truncation; the AAC kinds stay
  // at 16-bit since AAC-LC gains nothing from a higher input depth. 16-bit
  // sources arrive converted/zero-padded by the player, same audible result
  // as before. Must be set before the reuse check below so equality compares
  // the real subscription quality. AAC44_STEREO is the intentional
  // 44.1k-only fallback for receivers that don't support 48k AAC and is
  // deliberately excluded here - it always resamples to 44.1k regardless of
  // pipe rate (see ams->buffered_sample_rate below).
  if (alac24 || aac48k)
    {
      memset(&buffered_quality, 0, sizeof(buffered_quality));
      buffered_quality.sample_rate = 48000;
      buffered_quality.bits_per_sample = alac24 ? 32 : 16;
      buffered_quality.channels = 2;
      quality = &buffered_quality;
    }

  encoder_budget_rejected = false;

  // First check if we already have a suitable session. One whose encoder has
  // failed is on its way out with its sessions and must not take a new one.
  for (ams = airplay_master_sessions; ams; ams = ams->next)
    {
      if (quality_is_equal(quality, &ams->rtp_session->quality) && use_ptp == ams->use_ptp
          && kind == ams->buffered_kind
          && !(ams->encoder && airplay_encoder_failed(ams->encoder)))
	return ams;
    }

  // Admission control: reject before anything is allocated. Charge happens
  // later, only on the success path (see ams->buffered_kind assignment
  // below); release happens solely in master_session_free(). A positive
  // buffered_encoder_budget config override replaces the computed budget for
  // this check only - re-read every time so a runtime change takes effect on
  // the next activation without a restart.
  if (buffered)
    {
      cost = encoder_cost_for_kind(kind);
      budget = config_get_int("buffered_encoder_budget", 0);
      if (budget <= 0)
        budget = encoder_cost_budget;

      if (encoder_cost_in_use + cost > budget)
        {
          DPRINTF(E_LOG, L_AIRPLAY, "Refusing new buffered output (kind %d, cost %d): encoder budget exhausted (%d/%d in use)\n",
                  kind, cost, encoder_cost_in_use, budget);
          encoder_budget_rejected = true;
          return NULL;
        }
    }

  // Each buffered kind uses its own fixed-format encode profile instead of
  // realtime ALAC; everything else about master session creation (input
  // quality subscribe, rawbuf sized for AIRPLAY_SAMPLES_PER_PACKET input
  // samples, rtp_session) is unchanged - the rtp_session is kept for input
  // quality subscription and metadata rtptime calculations, buffered packets
  // don't use rtp_packet_next.
  switch (kind)
    {
      case AIRPLAY_BUFFERED_KIND_ALAC24:           profile = XCODE_ALAC48K_24_STEREO; break;
      case AIRPLAY_BUFFERED_KIND_SURROUND_STEREO:  profile = XCODE_AAC48K_51_STEREO;  break;
      case AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX:   profile = XCODE_AAC48K_51_DECODE;  break;
      case AIRPLAY_BUFFERED_KIND_AAC_STEREO:       profile = XCODE_AAC48K_STEREO;     break;
      case AIRPLAY_BUFFERED_KIND_NONE:
      default:                                     profile = XCODE_ALAC;              break;
    }
  encode_args = (struct transcode_encode_setup_args){ .profile = profile, .quality = quality };

  // Let's create a master session
  ret = outputs_quality_subscribe(quality);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not subscribe to required audio quality (%d/%d/%d)\n", quality->sample_rate, quality->bits_per_sample, quality->channels);
      return NULL;
    }

  CHECK_NULL(L_AIRPLAY, ams = calloc(1, sizeof(struct airplay_master_session)));

  clock_id = use_ptp ? ptpd_clock_id_get() : 0;

  ams->rtp_session = rtp_session_new(quality, AIRPLAY_PACKET_BUFFER_SIZE, 0, clock_id);
  if (!ams->rtp_session)
    {
      goto error;
    }

  // Buffered receivers select their decoder from the RTP SSRC (see
  // AIRPLAY_SSRC_ID_ALAC48K_24). rtp_session_new() leaves ssrc_id 0 on PTP
  // sessions, which is fine for AAC but means ALAC frames are never decoded.
  if (alac24)
    ams->rtp_session->ssrc_id = AIRPLAY_SSRC_ID_ALAC48K_24;

  start_ms = monotonic_ms();

  if (buffered)
    {
      // The encode context and its PCM/frame queues live on the encoder's own
      // thread from here on; the ams never touches them directly.
      if (airplay_encoder_start(&ams->encoder, kind, quality) < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Will not be able to stream AirPlay 2, could not start buffered encoder (kind %d)\n", kind);
	  goto error;
	}
    }
  else
    {
      encode_args.src_ctx = transcode_decode_setup_raw(alac24 ? XCODE_PCM32 : XCODE_PCM16, quality);
      if (!encode_args.src_ctx)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not create decoding context\n");
	  goto error;
	}

      ams->encode_ctx = transcode_encode_setup(encode_args);
      transcode_decode_cleanup(&encode_args.src_ctx);
      if (!ams->encode_ctx)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Will not be able to stream AirPlay 2, ffmpeg has no ALAC encoder\n");
	  goto error;
	}
    }

  snprintf(name, sizeof(name), "kind %d", kind);
  outputs_step_time_log(L_AIRPLAY, "Encoder setup", name, start_ms);

  buffer_duration_ms = outputs_buffer_duration_ms_get();
  if (buffer_duration_ms <= AIRPLAY_AUDIO_LATENCY_MS)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Configuration of start_buffer_ms must be higher than min latency (%d)\n", AIRPLAY_AUDIO_LATENCY_MS);
      goto error;
    }

  ams->quality = *quality;
  ams->use_ptp = use_ptp;
  ams->samples_per_packet = AIRPLAY_SAMPLES_PER_PACKET;
  ams->rawbuf_size = STOB(ams->samples_per_packet, quality->bits_per_sample, quality->channels);
  ams->output_buffer_samples = (buffer_duration_ms - AIRPLAY_AUDIO_LATENCY_MS) * quality->sample_rate / 1000;

  ams->buffered = buffered;
  ams->buffered_kind = kind;
  if (buffered)
    {
      encoder_cost_in_use += cost;
      DPRINTF(E_INFO, L_AIRPLAY, "Buffered encoder (kind %d, cost %d) admitted: %d/%d in use\n", kind, cost, encoder_cost_in_use, budget);
    }
  ams->buffered_spf = alac24 ? AIRPLAY_BUFFERED_SPF_ALAC24 : AIRPLAY_BUFFERED_SPF;
  ams->buffered_sample_rate = (kind == AIRPLAY_BUFFERED_KIND_AAC44_STEREO) ? 44100 : AIRPLAY_BUFFERED_SAMPLE_RATE;
  // The buffered stream begins at a randomized RTP timestamp
  // and sequence number rather than zero (RFC 3550), so the encrypted stream
  // does not start from a predictable point. The sequence number is carried in
  // 23 bits on the wire (see the & 0x7fffff mask at its use sites).
  if (buffered)
    {
      uint32_t rnd_seqnum;
      gcry_randomize(&ams->buffered_rtptime, sizeof(ams->buffered_rtptime), GCRY_STRONG_RANDOM);
      gcry_randomize(&rnd_seqnum, sizeof(rnd_seqnum), GCRY_STRONG_RANDOM);
      ams->buffered_seqnum = rnd_seqnum & 0x7fffff;
    }
  else
    {
      ams->buffered_seqnum = 0;
      ams->buffered_rtptime = 0;
    }
  ams->buffered_marker_pending = true;
  ams->buffered_anchor_mapped = false;

  if (!buffered)
    {
      CHECK_NULL(L_AIRPLAY, ams->rawbuf = malloc(ams->rawbuf_size));
      CHECK_NULL(L_AIRPLAY, ams->input_buffer = evbuffer_new());
      CHECK_NULL(L_AIRPLAY, ams->encoded_buffer = evbuffer_new());
    }

  ams->next = airplay_master_sessions;
  airplay_master_sessions = ams;

  return ams;

 error:
  master_session_free(ams);
  return NULL;
}

static void
session_free(struct airplay_session *session)
{
  struct airplay_seq_ctx *seq_ctx;

  if (!session)
    return;

  if (session->master_session)
    master_session_cleanup(session->master_session);

  if (session->ctrl)
    {
      evrtsp_connection_set_closecb(session->ctrl, NULL, NULL);
      evrtsp_connection_free(session->ctrl);
    }

  // The connection has dropped its queued requests without calling back, so
  // their contexts are freed here. A parked context has no request queued and
  // is not on this list
  while ((seq_ctx = session->seq_ctxs))
    {
      session->seq_ctxs = seq_ctx->next;
      free(seq_ctx);
    }

  if (session->deferredev)
    event_free(session->deferredev);

  if (session->stopev)
    event_free(session->stopev);

  if (session->anchorev)
    event_free(session->anchorev);

  if (session->np_reassert_ev)
    event_free(session->np_reassert_ev);

  if (session->np_artwork_ev)
    event_free(session->np_artwork_ev);

  if (session->pairev)
    event_free(session->pairev);

  if (session->ptp_report_ev)
    event_free(session->ptp_report_ev);

  airplay_buffered_stop(session->buffered);

  if (session->server_fd >= 0)
    close(session->server_fd);

  if (session->ptpd_slave_id > 0)
    ptpd_slave_remove(session->ptpd_slave_id);

  airplay_crypto_close(session->packet_cipher_hd);

  pair_setup_free(session->pair_setup_ctx);
  pair_verify_free(session->pair_verify_ctx);
  pair_cipher_free(session->control_cipher_ctx);

  free(session->suspended_seq_ctx);
  free(session->pair_setup_body);

  free(session->local_v4_address);
  free(session->local_v6_address);
  free(session->realm);
  free(session->nonce);
  free(session->address);
  free(session->devname);

  airplay_mrp_free(session->mrp);

  free(session);
}

static void
resend_summary_log(struct airplay_session *session, uint64_t now_ms);

static void
session_cleanup(struct airplay_session *session)
{
  struct airplay_session *s;

  if (session == airplay_sessions)
    airplay_sessions = airplay_sessions->next;
  else
    {
      for (s = airplay_sessions; s && (s->next != session); s = s->next)
	; /* EMPTY */

      if (!s)
	DPRINTF(E_WARN, L_AIRPLAY, "WARNING: struct airplay_session not found in list; BUG!\n");
      else
	s->next = session->next;
    }

  outputs_device_session_remove(session->device_id, session);

  if (session->resend_gate.requests)
    resend_summary_log(session, monotonic_ms());

  session_free(session);
}

static void
session_failure(struct airplay_session *session)
{
  // Session failed, let our user know. A session the player was stopping
  // reports the stop it asked for, however it ended
  if (session->stopping)
    session->state = AIRPLAY_STATE_STOPPED;
  else if (session->state != AIRPLAY_STATE_AUTH)
    session->state = AIRPLAY_STATE_FAILED;

  session_status(session);

  session_cleanup(session);
}

static void
deferred_session_failure_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;

  DPRINTF(E_DBG, L_AIRPLAY, "Cleaning up failed session (deferred) on device '%s'\n", session->devname);
  session_failure(session);
}

static void
deferred_session_failure(struct airplay_session *session)
{
  struct timeval tv;

  if (session->stopping)
    session->state = AIRPLAY_STATE_STOPPED;
  else if (session->state != AIRPLAY_STATE_AUTH)
    session->state = AIRPLAY_STATE_FAILED;

  evutil_timerclear(&tv);
  evtimer_add(session->deferredev, &tv);
}

static int
airplay_metadata_send_generic(struct airplay_session *session, struct output_metadata *metadata, bool only_progress);

// Whether the session is in trouble for the control-traffic rule, see
// AIRPLAY_TROUBLE_QUEUE_AGE_MS
static bool
session_in_trouble(struct airplay_session *session, uint64_t now_ms)
{
  if (session->anchor_state == ANCHOR_IN_FLIGHT || session->anchor_state == ANCHOR_RETRY_WAIT)
    return true;

  return session->buffered && airplay_buffered_queue_age_ms(session->buffered, now_ms) >= AIRPLAY_TROUBLE_QUEUE_AGE_MS;
}

// A heavy push is about to be made: true when it must be skipped, in which
// case it is owed
static bool
metadata_push_skipped(struct airplay_session *session)
{
  if (!session_in_trouble(session, monotonic_ms()))
    return false;

  session->metadata_stale = true;
  if (!session->metadata_light)
    {
      session->metadata_light = true;
      DPRINTF(E_INFO, L_AIRPLAY, "Light control traffic to '%s' while its stream is in trouble\n", session->devname);
    }
  return true;
}

// The trouble may be over: sends the push that was owed, once
static void
metadata_trouble_ended(struct airplay_session *session, uint64_t now_ms)
{
  if (!session->metadata_light || session_in_trouble(session, now_ms))
    return;

  session->metadata_light = false;
  if (!session->metadata_stale)
    return;

  session->metadata_stale = false;
  if (!airplay_cur_metadata || !(session->state & AIRPLAY_STATE_F_CONNECTED) || !session->wanted_metadata)
    return;

  DPRINTF(E_DBG, L_AIRPLAY, "Sending the metadata '%s' missed while in trouble\n", session->devname);
  airplay_metadata_send_generic(session, airplay_cur_metadata, false);
}

// Fires ~5s after a track-change NowPlayingInfo push and sends the same
// payload again, built fresh from airplay_cur_metadata at request time, so a
// track change during the wait re-asserts the NEW track, which is always
// correct by construction (a stale fire cannot happen).
//
// Rationale: the receiver has been observed accepting a valid, size-compliant
// artwork push without ever rendering it -- no RTSP error, no re-request, and
// the drop is not sticky (the next normal push displays fine). Since only one
// NowPlayingInfo push happens per track, that single silent drop otherwise
// means a blank cover for the whole track. This one-shot re-assert bounds
// that blank window; the slower keep-alive re-push (see
// airplay_metadata_keep_alive_send()) is the fallback for a drop it also
// misses.
static void
np_reassert_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;

  if (!(session->state & AIRPLAY_STATE_F_CONNECTED))
    return;
  if (!(session->wanted_metadata & AIRPLAY_MD_WANTS_NOWPLAYING) || !session->mrp || !airplay_cur_metadata)
    return;
  if (metadata_push_skipped(session))
    return;

  // Re-assert as a full-body mergePolicy "update" with the canonical
  // identifier -- a push the receiver fails to process leaves the current
  // display untouched (no wipe), one it processes fills a blank. Artwork is
  // always included by this point (the ~1s artwork follow-up has long since
  // fired for any normal track).
  session->mrp->omit_artwork = false;
  session->mrp->merge_update = true;
  sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING, session, airplay_cur_metadata, "POST /command (NowPlayingInfo reassert)");
}

// Fires ~1s after a track-change NowPlayingInfo push and re-sends the full
// body -- this time including artwork -- under mergePolicy "update" with the
// same UniqueIdentifier, rebuilt fresh from airplay_cur_metadata at request
// time (so a track change during the wait targets the new track and is
// always correct by construction, same as np_reassert_cb()).
//
// Rationale: the receiver creates the now-playing item and binds artwork to
// it asynchronously. A single "replace" push carrying both the item and its
// artwork races the item's creation against the artwork bind, and has been
// observed intermittently losing the artwork as a result. Establishing the
// item/play state first and pushing the artwork shortly after avoids that
// race, per observed receiver behaviour. The existing ~5s re-assert and
// keep-alive re-push (see np_reassert_cb()) are unaffected and remain as
// unconditional backstops on top of this.
static void
np_artwork_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;

  if (!(session->state & AIRPLAY_STATE_F_CONNECTED))
    return;
  if (!(session->wanted_metadata & AIRPLAY_MD_WANTS_NOWPLAYING) || !session->mrp || !airplay_cur_metadata)
    return;
  if (metadata_push_skipped(session))
    return;

  session->mrp->omit_artwork = false;
  session->mrp->merge_update = true;
  sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING, session, airplay_cur_metadata, "POST /command (NowPlayingInfo artwork)");
}

// Retries a SETRATEANCHORTIME that the receiver rejected (see
// response_handler_send_anchor). If the session was flushed or torn down
// while the timer was pending, the anchor is no longer waiting for a retry and
// this one must not fire a stale request.
static void
anchor_retry_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;

  if (session->state != AIRPLAY_STATE_STREAMING || !session->buffered_mode || session->anchor_state != ANCHOR_RETRY_WAIT)
    return;

  sequence_start(AIRPLAY_SEQ_SEND_ANCHOR, session, NULL, "anchor_retry");
}

// Logs how many delay requests the receiver sent us in its first seconds as
// our clock peer. A receiver that follows our clock sends them within a
// second or so, one that ignores it sends none, so the line shows whether the
// peer list it was given (SETPEERSX or SETPEERS) worked. Armed when the
// receiver is added as a clock peer; freed with the session, so it cannot
// fire after the session has gone.
static void
ptp_report_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;
  struct ptpd_peer_stats stats;
  const char *method = session->setpeers_sent ? session->setpeers_sent : "no peer list yet";

  if (session->ptpd_slave_id == 0 || ptpd_peer_stats_get(session->ptpd_slave_id, &stats) < 0)
    {
      DPRINTF(E_INFO, L_AIRPLAY, "PTP: no clock statistics for '%s' (via %s)\n", session->devname, method);
      return;
    }

  DPRINTF(E_INFO, L_AIRPLAY, "PTP: '%s' sent %" PRIu32 " delay requests in the first %d s (via %s)\n",
          session->devname, stats.delay_req_count, AIRPLAY_PTP_REPORT_DELAY_SEC, method);
}

static void
rtsp_close_cb(struct evrtsp_connection *evcon, void *arg)
{
  struct airplay_session *session = arg;

  DPRINTF(E_LOG, L_AIRPLAY, "Device '%s' closed RTSP connection\n", session->devname);

  deferred_session_failure(session);
}

static void
session_success(struct airplay_session *session)
{
  session_status(session);

  session_cleanup(session);
}

// A stop asked for by the player, run from the session's stop timer so the
// backend never calls back inside airplay_device_stop(). A connected or
// streaming session is ended on the receiver with a TEARDOWN, which lets a
// HomePod hand its controls back at once, and is closed when the TEARDOWN is
// answered or when AIRPLAY_TEARDOWN_WAIT_MS has passed, whichever is first:
// the same timer fires a second time for the latter. A session that is still
// starting has nothing to end on the receiver and is closed at once.
static void
deferred_session_stop_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;
  struct timeval tv = { AIRPLAY_TEARDOWN_WAIT_MS / 1000, (AIRPLAY_TEARDOWN_WAIT_MS % 1000) * 1000 };

  // Second firing: the TEARDOWN below was not answered in time
  if (session->state == AIRPLAY_STATE_TEARDOWN)
    {
      DPRINTF(E_WARN, L_AIRPLAY, "No answer to TEARDOWN from '%s' in %d ms, closing\n", session->devname, AIRPLAY_TEARDOWN_WAIT_MS);
      session->state = AIRPLAY_STATE_STOPPED;
      session_success(session);
      return;
    }

  // The wait is armed first: a request that fails at once frees the session,
  // and this event with it
  if (session->state == AIRPLAY_STATE_CONNECTED || session->state == AIRPLAY_STATE_STREAMING)
    {
      DPRINTF(E_INFO, L_AIRPLAY, "Stopping '%s' with a TEARDOWN\n", session->devname);
      evtimer_add(session->stopev, &tv);
      sequence_start(AIRPLAY_SEQ_STOP, session, NULL, "stop");
      return;
    }

  // Still starting: nothing to end on the receiver
  DPRINTF(E_DBG, L_AIRPLAY, "Closing session (deferred stop, no TEARDOWN) on device '%s'\n", session->devname);
  session->state = AIRPLAY_STATE_STOPPED;
  session_success(session);
}

static void
session_connected(struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_CONNECTED;

  // The report clears the device's failure reason
  session_status(session);
}

static void
session_pair_success(struct airplay_session *session)
{
  if (session->next_seq != AIRPLAY_SEQ_CONTINUE)
    {
      sequence_start(session->next_seq, session, NULL, "pair_success");
      session->next_seq = AIRPLAY_SEQ_CONTINUE;
      return;
    }

  session_success(session);
}

// Defense-in-depth: this function formats device->name and the chosen device
// address (device->v4_address or device->v6_address) into several DPRINTFs
// and passes the address to evrtsp_connection_new(). Those fields are only
// safe to touch on the player thread, and this function must only be reached
// from there (see airplay_buffered_capability_probe_deferred_cb()). Snapshot
// name/address once, up front, and use the copies throughout: this insulates
// the function against any future caller that breaks the threading contract,
// and keeps the in-place '%<intf>' splitting for IPv6 scope ids from
// mutating device->v6_address itself.
static int
session_connection_setup(struct airplay_session *session, struct output_device *device, int family)
{
  char *name = NULL;
  char *address = NULL;
  char *intf;
  unsigned short port;
  int ret;

  session->naddr.ss.ss_family = family;

  switch (family)
    {
      case AF_INET:
	if (!device->v4_address)
	  return -1;

	name = safe_strdup(device->name);
	address = strdup(device->v4_address);
	port = device->v4_port;

	ret = inet_pton(AF_INET, address, &session->naddr.sin.sin_addr);
	break;

      case AF_INET6:
	if (!device->v6_address || device->v6_disabled)
	  return -1;

	name = safe_strdup(device->name);
	address = strdup(device->v6_address);
	port = device->v6_port;

	intf = strchr(address, '%');
	if (intf)
	  *intf = '\0';

	ret = inet_pton(AF_INET6, address, &session->naddr.sin6.sin6_addr);

	if (intf)
	  {
	    *intf = '%';

	    intf++;

	    session->naddr.sin6.sin6_scope_id = if_nametoindex(intf);
	    if (session->naddr.sin6.sin6_scope_id == 0)
	      {
		DPRINTF(E_LOG, L_AIRPLAY, "Could not find interface %s\n", intf);

		ret = -1;
		break;
	      }
	  }

	break;

      default:
	return -1;
    }

  if (ret <= 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Device '%s' has invalid address (%s) for %s\n", name, address, (family == AF_INET) ? "ipv4" : "ipv6");
      free(name);
      free(address);
      return -1;
    }

  session->ctrl = evrtsp_connection_new(address, port);
  if (!session->ctrl)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create control connection to '%s' (%s)\n", name, address);
      free(name);
      free(address);
      return -1;
    }

  evrtsp_connection_set_base(session->ctrl, evbase_player);

  free(name);
  session->address = address; // Ownership transferred - already a private copy
  session->family = family;

  return 0;
}

static int
session_cipher_setup(struct airplay_session *session, const uint8_t *key, size_t key_len)
{
  struct pair_cipher_context *control_cipher_ctx = NULL;
  gcry_cipher_hd_t packet_cipher_hd = NULL;

  // For transient pairing the key_len will be 64 bytes, and session->shared_secret is 32 bytes
  if (key_len < AIRPLAY_AUDIO_KEY_LEN || key_len > sizeof(session->shared_secret))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Ciphering setup error: Unexpected key length (%zu)\n", key_len);
      goto error;
    }

  session->shared_secret_len = key_len;
  memcpy(session->shared_secret, key, key_len);

  control_cipher_ctx = pair_cipher_new(session->pair_type, 0, key, key_len);
  if (!control_cipher_ctx)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create control ciphering context\n");
      goto error;
    }

  packet_cipher_hd = airplay_crypto_open(session->shared_secret, AIRPLAY_AUDIO_KEY_LEN);
  if (!packet_cipher_hd)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create packet ciphering handle\n");
      goto error;
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Ciphering setup of '%s' completed succesfully, now using encrypted mode\n", session->devname);

  session->state = AIRPLAY_STATE_ENCRYPTED;
  session->control_cipher_ctx = control_cipher_ctx;
  session->packet_cipher_hd = packet_cipher_hd;

  evrtsp_connection_set_ciphercb(session->ctrl, rtsp_cipher, session);

  return 0;

 error:
  pair_cipher_free(control_cipher_ctx);
  airplay_crypto_close(packet_cipher_hd);
  return -1;
}

// The members of a stereo pair share one group UUID, as an iPhone gives one to
// everything it plays to; anything else gets its own. Runs when a session's
// /info answer arrives, so a member whose session has no UUID yet is skipped.
// The UUID is kept on the device, so the outputs can tell the pair advertising
// our group from one advertising another sender's
static void
session_group_uuid_set(struct airplay_session *session)
{
  struct output_device *device;
  struct output_device *other;
  struct airplay_session *s;
  const char *group_id;
  const char *other_group_id;

  device = outputs_device_get(session->device_id);
  group_id = device ? outputs_device_group_id(device) : NULL;

  if (group_id && !session->tv_proxy_member)
    {
      for (s = airplay_sessions; s; s = s->next)
	{
	  if (s == session || s->group_uuid[0] == '\0' || s->tv_proxy_member)
	    continue;

	  other = outputs_device_get(s->device_id);
	  other_group_id = other ? outputs_device_group_id(other) : NULL;
	  if (other_group_id && strcmp(other_group_id, group_id) == 0)
	    {
	      snprintf(session->group_uuid, sizeof(session->group_uuid), "%s", s->group_uuid);
	      DPRINTF(E_INFO, L_AIRPLAY, "'%s' shares group UUID %s with '%s'\n", session->devname, session->group_uuid, s->devname);
	      goto out;
	    }
	}
    }

  uuid_make(session->group_uuid);

 out:
  if (device)
    snprintf(device->issued_gid, sizeof(device->issued_gid), "%s", session->group_uuid);
}

static int
session_ids_set(struct airplay_session *session)
{
  char *address = NULL;
  char *intf;
  char ifname[64];
  uint8_t mac[6];
  unsigned short port;
  int family;
  int ret;

  // Determine local address, needed for session URL
  evrtsp_connection_get_local_address(session->ctrl, &address, &port, &family);
  if (!address || (port == 0))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not determine local v4 address\n");
      goto error;
    }

  intf = strchr(address, '%');
  if (intf)
    {
      *intf = '\0';
      intf++;
    }
  else
    {
      ret = net_if_get(ifname, sizeof(ifname), address);
      intf = (ret < 0) ? NULL : ifname;
    }

  ret = net_mac_get(mac, sizeof(mac), intf);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not determine local MAC address\n");
      goto error;
    }

  ret = snprintf(session->local_mac_address, sizeof(session->local_mac_address), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  if ((ret < 0) || (ret >= sizeof(session->local_mac_address)))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Session URL length exceeds 127 characters\n");
      goto error;
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Local address: %s port %d, if %s, mac %s\n", address, port, intf, session->local_mac_address);

  // Session UUID, ID and session URL
  uuid_make(session->session_uuid);
  session_group_uuid_set(session);

  gcry_randomize(&session->session_id, sizeof(session->session_id), GCRY_STRONG_RANDOM);
  gcry_randomize(&session->stream_connection_id, sizeof(session->stream_connection_id), GCRY_STRONG_RANDOM);

  ret = snprintf(session->session_url, sizeof(session->session_url), (family == AF_INET) ? "rtsp://%s/%u" : "rtsp://[%s]/%u", address, session->session_id);
  if ((ret < 0) || (ret >= sizeof(session->session_url)))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Session URL length exceeds 127 characters\n");
      goto error;
    }

  if (family == AF_INET)
    session->local_v4_address = address;
  else
    session->local_v6_address = address;

  return 0;

 error:
  free(address);
  return -1;
}

static struct airplay_session *
session_find_by_address(union net_sockaddr *peer_addr)
{
  struct airplay_session *session;
  uint32_t *addr_ptr;
  int family = peer_addr->sa.sa_family;

  for (session = airplay_sessions; session; session = session->next)
    {
      if (family == session->family)
	{
	  if (family == AF_INET && peer_addr->sin.sin_addr.s_addr == session->naddr.sin.sin_addr.s_addr)
	    break;

	  if (family == AF_INET6 && IN6_ARE_ADDR_EQUAL(&peer_addr->sin6.sin6_addr, &session->naddr.sin6.sin6_addr))
	    break;
	}
      else if (family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&peer_addr->sin6.sin6_addr))
	{
	  // ipv4 mapped to ipv6 consists of 16 bytes/4 words: 0x00000000 0x00000000 0x0000ffff 0x[IPv4]
	  addr_ptr = (uint32_t *)(&peer_addr->sin6.sin6_addr);
	  if (addr_ptr[3] == session->naddr.sin.sin_addr.s_addr)
	    break;
	}
    }

  return session;
}

static struct airplay_session *
session_make(struct output_device *device, int callback_id)
{
  struct airplay_session *session;
  struct airplay_extra *extra;
  int ret;

  extra = device->extra_device_info;

  CHECK_NULL(L_AIRPLAY, session = calloc(1, sizeof(struct airplay_session)));
  CHECK_NULL(L_AIRPLAY, session->deferredev = evtimer_new(evbase_player, deferred_session_failure_cb, session));
  CHECK_NULL(L_AIRPLAY, session->stopev = evtimer_new(evbase_player, deferred_session_stop_cb, session));
  CHECK_NULL(L_AIRPLAY, session->anchorev = evtimer_new(evbase_player, anchor_retry_cb, session));
  CHECK_NULL(L_AIRPLAY, session->np_reassert_ev = evtimer_new(evbase_player, np_reassert_cb, session));
  CHECK_NULL(L_AIRPLAY, session->np_artwork_ev = evtimer_new(evbase_player, np_artwork_cb, session));
  CHECK_NULL(L_AIRPLAY, session->pairev = evtimer_new(evbase_player, pair_job_timeout_cb, session));
  CHECK_NULL(L_AIRPLAY, session->ptp_report_ev = evtimer_new(evbase_player, ptp_report_cb, session));

  session->serial = airplay_session_serial_next++;


  session->devname = strdup(device->name);
  // So a session made for a silent device whose record goes before the start
  // row is built still sends 0
  session->volume = outputs_device_level_due(device);
  session->offset_samples = device->offset_ms * device->quality.sample_rate / 1000;
  session->offset_ms = device->offset_ms;

  session->state = AIRPLAY_STATE_STOPPED;
  session->reqs_in_flight = 0;
  session->cseq = 1;

  session->device_id = device->id;
  session->callback_id = callback_id;

  session->server_fd = -1;
  session->held_elapsed_s = -1.0;

  session->password = device->password;

  session->supports_auth_setup = extra->supports_auth_setup;
  session->wanted_metadata = extra->wanted_metadata;
  session->supports_encryption = extra->supports_encryption;
  session->devtype = extra->devtype;
  session->remote_commands = extra->remote_commands;
  session->tv_proxy_member = outputs_device_is_tv_proxy_group(device);
  session->supports_setpeersx = extra->supports_setpeersx;

  // MRP state is only needed for receivers the wanted_metadata gate above
  // (feature bit 50 + config) actually turned on for.
  if (session->wanted_metadata & AIRPLAY_MD_WANTS_NOWPLAYING)
    {
      session->mrp = airplay_mrp_new();
      DPRINTF(E_INFO, L_AIRPLAY, "'%s' gets the now-playing channel (it advertises it)\n", session->devname);
    }

  // Buffered AirPlay 2 opt-in, derived from the device's selected output
  // mode. wants_buffered_kind is what response_handler_info_generic() checks
  // to decide whether to attempt the buffered transport at all, and which
  // profile to request if so. A surround mode selected on a device that
  // doesn't pass the standalone-ATV gate simply leaves the kind at NONE, i.e.
  // falls through to the realtime path with no error.
  {
    enum output_mode mode = device->preferred_mode;
    enum airplay_buffered_kind kind = AIRPLAY_BUFFERED_KIND_NONE;

    if (mode == OUTPUT_MODE_AIRPLAY2_BUFFERED)
      kind = AIRPLAY_BUFFERED_KIND_AAC_STEREO;
    else if (mode == OUTPUT_MODE_AIRPLAY2_BUFFERED_24)
      kind = AIRPLAY_BUFFERED_KIND_ALAC24;
    else if (mode == OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO && airplay_device_allows_surround(device))
      kind = AIRPLAY_BUFFERED_KIND_SURROUND_STEREO;
    else if (mode == OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX && airplay_device_allows_surround(device))
      kind = AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX;

    // Under "auto", the global buffered-audio switch opts an AirPlay 2 device
    // into the buffered transport only once it has advertised an actual AAC
    // bufferStream format (learned via GET /info, reflected in supported_modes).
    // A device that only sets the SupportsBufferedAudio flag (mDNS bit 40) but
    // lists no concrete format is NOT driven over buffered - the realtime path
    // is used instead, since such a device may not play a buffered stream
    // reliably. Explicit selections are never
    // influenced by the switch; surround is never selected implicitly under
    // "auto".
    if (mode == OUTPUT_MODE_AUTO && config_get_bool("buffered_audio_enabled", true)
        && outputs_device_buffered_capable(device))
      {
        // The uncompressed-audio preference extends to the buffered
        // transport: a receiver that advertises the lossless ALAC
        // bufferStream gets it instead of AAC. ALAC is also about ten times
        // cheaper to encode than stereo AAC on a small core; AAC's only
        // advantage is bandwidth. Receivers without it keep AAC rather than
        // falling to the realtime path.
        if (config_get_bool("uncompressed_alac", false)
            && (device->buffered_modes & OUTPUT_MODE_AIRPLAY2_BUFFERED_24))
          kind = AIRPLAY_BUFFERED_KIND_ALAC24;
        else
          kind = AIRPLAY_BUFFERED_KIND_AAC_STEREO;
      }

    session->wants_buffered_kind = kind;
  }
  session->buffered_mode = false;
  session->buffered_format_id = buffered_format_id_for_kind(session->wants_buffered_kind);

  session->next_seq = AIRPLAY_SEQ_CONTINUE;
  session->timing_svc = &airplay_timing_svc;
  session->control_svc = &airplay_control_svc;

  ret = session_connection_setup(session, device, AF_INET6);
  if (ret < 0)
    {
      ret = session_connection_setup(session, device, AF_INET);
      if (ret < 0)
	goto error;
    }

  // The master session is attached once the receiver's /info answer has
  // decided which kind it gets, see session_master_attach()
  session->use_ptp = extra->use_ptp;

  DPRINTF(E_DBG, L_AIRPLAY, "Session group UUID for '%s': %s (source=generated)\n",
          session->devname, session->group_uuid);

  // Attach to list of sessions
  session->next = airplay_sessions;
  airplay_sessions = session;

  // rs is now the official device session
  outputs_device_session_add(device->id, session);

  return session;

 error:
  session_free(session);

  return NULL;
}


/* ----------------------------- Metadata handling -------------------------- */

static void
airplay_metadata_free(struct airplay_metadata *rmd)
{
  if (!rmd)
    return;

  if (rmd->metadata)
    evbuffer_free(rmd->metadata);
  if (rmd->artwork)
    evbuffer_free(rmd->artwork);

  free(rmd);
}

static void
airplay_metadata_purge(void)
{
  if (!airplay_cur_metadata)
    return;

  airplay_metadata_free(airplay_cur_metadata->priv);
  free(airplay_cur_metadata);
  airplay_cur_metadata = NULL;
}

// *** Thread: worker ***
static void *
airplay_metadata_prepare(struct output_metadata *metadata)
{
  struct db_queue_item *queue_item;
  struct airplay_metadata *rmd;
  struct evbuffer *tmp;
  int ret;

  queue_item = db_queue_fetch_byitemid(metadata->item_id);
  if (!queue_item)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not fetch queue item\n");
      return NULL;
    }

  CHECK_NULL(L_AIRPLAY, rmd = calloc(1, sizeof(struct airplay_metadata)));
  CHECK_NULL(L_AIRPLAY, rmd->artwork = evbuffer_new());
  CHECK_NULL(L_AIRPLAY, rmd->metadata = evbuffer_new());
  CHECK_NULL(L_AIRPLAY, tmp = evbuffer_new());

  ret = artwork_get_by_queue_item_id(rmd->artwork, queue_item->id, ART_DEFAULT_WIDTH, ART_DEFAULT_HEIGHT, 0);
  if (ret < 0)
    {
      DPRINTF(E_INFO, L_AIRPLAY, "Failed to retrieve artwork for file '%s'; no artwork will be sent\n", queue_item->path);
      evbuffer_free(rmd->artwork);
      rmd->artwork = NULL;
    }

  rmd->artwork_fmt = ret;

  ret = dmap_encode_queue_metadata(rmd->metadata, tmp, queue_item);
  evbuffer_free(tmp);
  free_queue_item(queue_item, 0);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not encode file metadata; metadata will not be sent\n");
      airplay_metadata_free(rmd);
      return NULL;
    }

  return rmd;
}

static int
airplay_metadata_send_generic(struct airplay_session *session, struct output_metadata *metadata, bool only_progress)
{
  struct airplay_metadata *rmd = metadata->priv;

  // A progress-only send is a few bytes and is always made
  if (!only_progress && metadata_push_skipped(session))
    return 0;

  if (session->wanted_metadata & AIRPLAY_MD_WANTS_PROGRESS)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "SET_PARAMETER (progress): Sending SET_PARAMETER (progress) to '%s'\n",
              session->devname);
      sequence_start(AIRPLAY_SEQ_SEND_PROGRESS, session, metadata, "SET_PARAMETER (progress)");
    }

  if (!only_progress && (session->wanted_metadata & AIRPLAY_MD_WANTS_TEXT))
    {
      DPRINTF(E_DBG, L_AIRPLAY, "SET_PARAMETER (text): Sending SET_PARAMETER (text) to '%s'\n",
              session->devname);
      sequence_start(AIRPLAY_SEQ_SEND_TEXT, session, metadata, "SET_PARAMETER (text)");
    }

  if (!only_progress && (session->wanted_metadata & AIRPLAY_MD_WANTS_ARTWORK) && rmd->artwork)
    sequence_start(AIRPLAY_SEQ_SEND_ARTWORK, session, metadata, "SET_PARAMETER (artwork)");

  // MediaRemote: a combined replace-policy NowPlayingInfo + PlaybackState
  // push, additive to (not a replacement for) the legacy DAAP text/artwork
  // sends above.
  if (!only_progress && (session->wanted_metadata & AIRPLAY_MD_WANTS_NOWPLAYING) && session->mrp)
    {
      // Track-change push: establish the item and play state first, WITHOUT
      // artwork keys, under mergePolicy "replace". The artwork follows in a
      // separate push ~1s later (see np_artwork_cb()) -- the receiver binds
      // artwork to the now-playing item asynchronously, and a single push
      // carrying both races the item's creation against the artwork bind,
      // per observed receiver behaviour.
      session->mrp->omit_artwork = true;
      session->mrp->merge_update = false;
      sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING, session, metadata, "POST /command (NowPlayingInfo)");

      // Arm the one-shot ~5s re-assert for this push (see np_reassert_cb()
      // for why). Re-arming replaces any pending timer, so rapid track
      // changes collapse to a single re-assert of the newest track.
      if (session->np_reassert_ev)
	{
	  struct timeval np_tv = { 5, 0 };
	  evtimer_add(session->np_reassert_ev, &np_tv);
	}

      // Arm the one-shot ~1s artwork follow-up for this push (see
      // np_artwork_cb() for why). Re-arming replaces any pending timer, so
      // rapid track changes collapse to a single artwork push for the
      // newest track.
      if (session->np_artwork_ev)
	{
	  struct timeval np_art_tv = { 1, 0 };
	  evtimer_add(session->np_artwork_ev, &np_art_tv);
	}
    }

  return 0;
}

static int
airplay_metadata_startup_send(struct airplay_session *session)
{
  if (!session->wanted_metadata || !airplay_cur_metadata)
    return 0;

  airplay_cur_metadata->startup = true;

  return airplay_metadata_send_generic(session, airplay_cur_metadata, false);
}

static void
airplay_metadata_keep_alive_send(struct airplay_session *session)
{
  sequence_start(AIRPLAY_SEQ_FEEDBACK, session, NULL, "keep_alive");

  // Deliberate fallback re-assert of NowPlayingInfo on every keep-alive tick,
  // piggybacked on the feedback request that already happens at this cadence
  // (currently ~25s). The receiver gives no render acknowledgement for a
  // NowPlayingInfo push, so there is no way to detect the silent-drop failure
  // mode described in np_reassert_cb() other than re-asserting; this slow,
  // unconditional re-push is the backstop for a drop that survives the ~5s
  // one-shot re-assert. Kept intentionally simple (no drop detection) because
  // the cost is one extra push per interval against a session that is already
  // idling.
  if ((session->wanted_metadata & AIRPLAY_MD_WANTS_NOWPLAYING) && session->mrp && airplay_cur_metadata
      && !metadata_push_skipped(session))
    {
      // Full-body "update" merge, same as the 5s re-assert.
      session->mrp->omit_artwork = false;
      session->mrp->merge_update = true;
      sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING, session, airplay_cur_metadata, "POST /command (NowPlayingInfo keepalive)");
      session->metadata_stale = false;
    }
}

static void
airplay_metadata_send(struct output_metadata *metadata)
{
  struct airplay_session *session;
  struct airplay_session *next;
  uint64_t start_ms;
  char name[24];
  int count = 0;
  int ret;

  // Replace the current metadata BEFORE dispatching any sequences. The
  // MediaRemote sequences are multi-row, so their later payloads are built
  // asynchronously (after RTSP round-trips) and read airplay_cur_metadata
  // at build time rather than holding the pointer they were dispatched
  // with - the previous metadata object may be long freed by then. Swapping
  // first means the global is always either NULL or alive when a deferred
  // payload builder runs. The legacy single-row sequences build their
  // payload synchronously from the argument below, so the swap order does
  // not affect them.
  airplay_metadata_purge();
  airplay_cur_metadata = metadata;

  start_ms = monotonic_ms();

  for (session = airplay_sessions; session; session = next)
    {
      next = session->next;

      if (!(session->state & AIRPLAY_STATE_F_CONNECTED) || !session->wanted_metadata)
	continue;

      ret = airplay_metadata_send_generic(session, metadata, false);
      if (ret < 0)
	{
	  session_failure(session);
	  continue;
	}

      count++;
    }

  snprintf(name, sizeof(name), "%d sessions", count);
  outputs_step_time_log(L_AIRPLAY, "Metadata burst", name, start_ms);
}


/* ------------------------------ Volume handling --------------------------- */

static int
volume_max_get(const char *name)
{
  int max_volume = AIRPLAY_CONFIG_MAX_VOLUME;
  cfg_t *airplay;

  airplay = cfg_gettsec(cfg, "airplay", name);
  if (airplay)
    max_volume = cfg_getint(airplay, "max_volume");

  // 0 means max_volume is not set in the config (the settings backend returns
  // 0 for missing keys), so use the default without complaining
  if (max_volume == 0)
    return AIRPLAY_CONFIG_MAX_VOLUME;

  if ((max_volume < 1) || (max_volume > AIRPLAY_CONFIG_MAX_VOLUME))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Config has bad max_volume (%d) for device '%s', using default instead\n", max_volume, name);
      return AIRPLAY_CONFIG_MAX_VOLUME;
    }

  return max_volume;
}

static float
airplay_volume_from_pct(int volume, const char *name)
{
  float airplay_volume;
  int max_volume;

  max_volume = volume_max_get(name);

  /* RAOP volume
   *  -144.0 is off; volume 0 sends it so "muted" really is silent (the
   *  bottom of the dial is otherwise only -30dB, clearly audible)
   *  1 - 100 maps into -30.0 - 0 (scaled by max_volume)
   */
  if (volume == 0)
    airplay_volume = -144.0;
  else if (volume > 0 && volume <= 100)
    airplay_volume = -30.0 + ((float)max_volume * (float)volume * 30.0) / (100.0 * AIRPLAY_CONFIG_MAX_VOLUME);
  else
    airplay_volume = -144.0;

  return airplay_volume;
}

static int
airplay_volume_to_pct(struct output_device *device, const char *volstr)
{
  float airplay_volume;
  float volume;
  int max_volume;
  char *end;

  airplay_volume = strtof(volstr, &end);

  // A zero with a sign ('-0.000000') is full volume, so only a string with no
  // number in it is invalid
  if (end == volstr || airplay_volume > 0.0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay device volume is invalid: '%s'\n", volstr);
      return -1;
    }

  if (airplay_volume <= -30.0)
    {
      return 0; // -144.0 is muted
    }

  max_volume = volume_max_get(device->name);

/*
  This is an attempt at scaling the input volume that didn't really work for all
  speakers (e.g. my Sony), but I'm leaving it here in case it should be a config
  option some time

  // If the input volume is -25 and we are playing at -20, then we only want the
  // resulting volume to be -25 if there is no volume scaling. If the scaling is
  // set to say 20% then we want the resulting volume to be -21, i.e. 20% of the
  // change. Expressed as an equation:
  //   a_r = a_0 + m/M * (a_i - a_0)     - where a_0 is the current airplay volume, a_i is the input and a_r is the scaled result
  //
  // Since current volume (device->volume) is measured on the 0-100 scale, and the
  // result of this func should also be on that scale, we have the following two
  // relationships (the first is also found in _from_pct() above):
  //   a_0 = -30 + m/M * 30/100 * v_0    - where v_0 is device->volume
  //   v_r = M/m * 100 * (1 + a_r / 30)  - converts a_r to v_r which is [0-100]
  //
  // Solving these three equations gives this:
  volume_base = 100.0 * (1.0 + airplay_volume / 30.0);
  volume = (float)device->volume * (1.0 - (float)max_volume/AIRPLAY_CONFIG_MAX_VOLUME) + volume_base;

*/
  // RAOP volume: -144.0 is off, -30.0 - 0 scaled by max_volume maps to 0 - 100
  // Rounded to the nearest step, so the level converts back to what the device
  // reported, and never below 1: 0 is sent as -144.0 (off), and anything above
  // -30.0 is a level the device still plays at
  volume = (100.0 * (airplay_volume / 30.0 + 1.0) * AIRPLAY_CONFIG_MAX_VOLUME / (float)max_volume);
  return MAX(1, MIN(100, (int)(volume + 0.5)));
}

/* Volume in [0 - 100] */
static int
airplay_set_volume_one(struct output_device *device, int callback_id)
{
  struct airplay_session *session = device->session;

  if (!session || !(session->state & AIRPLAY_STATE_F_CONNECTED))
    return 0;

  // payload_make_set_volume() decides the level and records it
  session->callback_id = callback_id;

  sequence_start(AIRPLAY_SEQ_SEND_VOLUME, session, NULL, "set_volume_one");

  return 1;
}

// Applies a changed device->offset_ms to a live session. Realtime sessions
// just refresh the cached sample offset - the next sync packet
// (packets_sync_send) carries the new mapping, no wire request needed.
// Buffered sessions need their receive buffer invalidated before they honour
// a new anchor time (receivers accept but ignore a mid-stream anchor while
// the frame flow is continuous), so they get a per-session flush + re-anchor
// (see response_handler_flush_offset). A buffered session that has not
// confirmed its anchor yet needs no request here - the pending anchor
// machinery sends one with the fresh value.
static int
airplay_set_offset_one(struct output_device *device)
{
  struct airplay_session *session = device->session;

  if (!session)
    return 0;

  session->offset_ms = device->offset_ms;

  DPRINTF(E_DBG, L_AIRPLAY, "Refreshing live offset for '%s' to %d ms (%s)\n",
          device->name, device->offset_ms, session->buffered_mode ? "buffered flush + re-anchor" : "realtime sync");

  if (session->buffered_mode)
    {
      if (session->state == AIRPLAY_STATE_STREAMING && session->anchor_state == ANCHOR_CONFIRMED)
	sequence_start(AIRPLAY_SEQ_FLUSH_OFFSET, session, NULL, "offset");
      return 0;
    }

  session->offset_samples = device->offset_ms * device->quality.sample_rate / 1000;

  return 0;
}

static void
airplay_keep_alive_timer_cb(int fd, short what, void *arg)
{
  struct airplay_session *session;
  uint64_t start_ms;
  char name[24];
  int count = 0;

  if (!airplay_sessions)
    {
      event_del(keep_alive_timer);
      return;
    }

  start_ms = monotonic_ms();

  for (session = airplay_sessions; session; session = session->next)
    {
      if (!(session->state & AIRPLAY_STATE_F_CONNECTED))
	continue;

      airplay_metadata_keep_alive_send(session);
      count++;
    }

  snprintf(name, sizeof(name), "%d sessions", count);
  outputs_step_time_log(L_AIRPLAY, "Keep-alive", name, start_ms);

  evtimer_add(keep_alive_timer, &keep_alive_tv);
}


/* -------------------- Creation and sending of RTP packets  ---------------- */

static int
packet_encrypt(uint8_t **out, size_t *out_len, struct rtp_packet *pkt, struct airplay_session *session)
{
  uint8_t authtag[16];
  uint8_t nonce[12] = { 0 };
  int nonce_offset = 4;
  uint8_t *write_ptr;
  int ret;

  // Alloc so authtag and nonce can be appended
  *out_len = pkt->data_len + sizeof(authtag) + sizeof(nonce) - nonce_offset;
  *out = malloc(*out_len);
  write_ptr = *out;

  // Using seqnum as nonce not very secure, but means that when we resend
  // packets they will be identical to the original
  memcpy(nonce + nonce_offset, &pkt->seqnum, sizeof(pkt->seqnum));

  // The RTP header is not encrypted
  memcpy(write_ptr, pkt->header, pkt->header_len);
  write_ptr = *out + pkt->header_len;

  // Timestamp and SSRC are used as AAD = pkt->header + 4, len 8
  ret = airplay_crypto_encrypt(write_ptr, pkt->payload, pkt->payload_len, pkt->header + 4, 8, authtag, sizeof(authtag), nonce, sizeof(nonce), session->packet_cipher_hd);
  if (ret < 0)
    {
      free(*out);
      return -1;
    }

  write_ptr += pkt->payload_len;
  memcpy(write_ptr, authtag, sizeof(authtag));
  write_ptr += sizeof(authtag);
  memcpy(write_ptr, nonce + nonce_offset, sizeof(nonce) - nonce_offset);

  return 0;
}

// The data socket is non-blocking, so a full send queue (a stalled network link)
// costs the packet to this receiver, as if it had been lost on the wire, instead
// of holding up the player thread. Reports at most once a second.
static void
packet_drop_note(struct airplay_session *session)
{
  uint64_t now_ms = outputs_monotonic_ms();

  session->send_dropped++;
  if (now_ms - session->send_drop_log_ms < 1000)
    return;

  DPRINTF(E_WARN, L_AIRPLAY, "Send queue full for '%s', dropped %u packets\n", session->devname, session->send_dropped);

  session->send_dropped = 0;
  session->send_drop_log_ms = now_ms;
}

static int
packet_send(struct airplay_session *session, struct rtp_packet *pkt)
{
  uint8_t *buf;
  size_t buf_len;
  ssize_t sent;
  int ret;
  int err;

  if (!session)
    return -1;

  if (session->supports_encryption)
    {
      ret = packet_encrypt(&buf, &buf_len, pkt, session);
      if (ret < 0)
	return -1;

      sent = send(session->server_fd, buf, buf_len, 0);
      err = errno;
      free(buf);
    }
  else
    {
      buf = pkt->data;
      buf_len = pkt->data_len;
      sent = send(session->server_fd, buf, buf_len, 0);
      err = errno;
    }

  if (sent < 0)
    {
      if (err == EAGAIN || err == EWOULDBLOCK)
	{
	  packet_drop_note(session);
	  return -1;
	}

      DPRINTF(E_LOG, L_AIRPLAY, "Send error for '%s': %s\n", session->devname, strerror(err));

      // Can't free it right away, it would make the ->next in the calling
      // master_session and session loops invalid
      deferred_session_failure(session);
      return -1;
    }
  else if (sent != buf_len)
    {
      DPRINTF(E_WARN, L_AIRPLAY, "Partial send (%zd) for '%s'\n", sent, session->devname);
      return -1;
    }

/*
  DPRINTF(E_DBG, L_AIRPLAY, "RTP PACKET seqnum %u, rtptime %u, payload 0x%x, pktbuf_s %zu\n",
    session->master_session->rtp_session->seqnum,
    session->master_session->rtp_session->pos,
    pkt->header[1],
    session->master_session->rtp_session->pktbuf_len
    );
*/

  return 0;
}

static void
control_packet_send(struct airplay_session *session, struct rtp_packet *pkt)
{
  socklen_t addrlen;
  int fd;
  int ret;

  switch (session->family)
    {
      case AF_INET:
	session->naddr.sin.sin_port = htons(session->control_port);
	addrlen = sizeof(session->naddr.sin);
	fd = session->control_svc->socket.fd4;
	break;

      case AF_INET6:
	session->naddr.sin6.sin6_port = htons(session->control_port);
	addrlen = sizeof(session->naddr.sin6);
	fd = session->control_svc->socket.fd6;
	break;

      default:
	DPRINTF(E_WARN, L_AIRPLAY, "Unknown family %d\n", session->family);
	return;
    }

  ret = sendto(fd, pkt->data, pkt->data_len, 0, &session->naddr.sa, addrlen);
  if (ret < 0)
    DPRINTF(E_LOG, L_AIRPLAY, "Could not send playback sync to device '%s': %s\n", session->devname, strerror(errno));
}

// One line per RESEND_SUMMARY_MS of retransmit requests, and one for the rest
// when the session ends, so a receiver that asks for a lot shows up at info
// level without a line per request
static void
resend_summary_log(struct airplay_session *session, uint64_t now_ms)
{
  struct rtp_resend_gate *g = &session->resend_gate;
  unsigned int secs = (unsigned int)((now_ms - g->summary_ms + 999) / 1000);

  DPRINTF(E_INFO, L_AIRPLAY, "Retransmit requests from '%s' in the last %u s: %u requests for %u packets, %u resent, %u suppressed, %u no longer buffered\n",
          session->devname, secs, g->requests, g->asked, g->resent, g->suppressed, g->out_of_range);

  rtp_resend_gate_summary_reset(g, now_ms);
}

static void
packets_resend(struct airplay_session *session, uint16_t seqnum, int len)
{
  struct rtp_session *rtp_session;
  struct rtp_packet *pkt;
  enum rtp_resend_verdict verdict;
  uint64_t now_ms = monotonic_ms();
  uint16_t s;
  int allowed;
  int i;
  bool pkt_missing = false;

  if (!session->master_session)
    return;

  rtp_session = session->master_session->rtp_session;

  DPRINTF(E_DBG, L_AIRPLAY, "Got retransmit request from '%s': seqnum %" PRIu16 " (len %d), next RTP session seqnum %" PRIu16 " (len %zu)\n",
    session->devname, seqnum, len, rtp_session->seqnum, rtp_session->pktbuf_len);

  verdict = rtp_resend_gate_check(&session->resend_gate, seqnum, len, now_ms, RESEND_PPS_MAX, &allowed);
  if (verdict != RESEND_SEND)
    DPRINTF(E_DBG, L_AIRPLAY, "Retransmit request from '%s' for seqnum %" PRIu16 " (len %d) ignored: %s\n",
            session->devname, seqnum, len, verdict == RESEND_DUPLICATE ? "repeat within 100 ms" : "over 250 packets this second");

  // Seems iOS returns 80 d6 00 01 bd 0d 00 00 over control when the packet is
  // not in buffer. And also  resends over control, which my amp doesn't
  // understand, since it keeps asking.
  // Example of resend over control (bd0d=seqnum 48397):
  // 0x000000: 80 d6 00 ee 80 60 bd 0d b4 04 4e c0 00 00 00 00 .....`....N.....
  // 0x000010: 99 cf 26 e3 fa a0 ed da 57 50 82 c8 be 1b 81 9e ..&.....WP......
  // 0x000020: a4 a5 c5 3c 07 83 71 21 e2 91 89 6a 81 bb b0 d3 ...<..q!...j....
  // 0x000030: f4 0e 5c 7f 84 14 1f 0d e6 63 83 26 7d b3 95 24 ..\......c.&}..$
  // 0x000040: 0d 52 11 ef a5 fb 6f 9d 86 8e 69 28 79 0e 73 5b .R....o...i(y.s[
  // 0x000050: 46 1f 04 2d 6b 7e 7f 1d 1e a6 46 04 7b f8 e3 80 F..-k~....F.{...
  // 0x000060: 85 ff 11 4f f2 b5 de f7 cf 0f 7e 4b 55 e5 7b 25 ...O......~KU.{%
  // 0x000070: 13 9a 5f c3 4e f4 9d d1 f5 cb...

  // Note that seqnum may wrap around, so we don't use it for counting
  for (i = 0, s = seqnum; i < allowed; i++, s++)
    {
      pkt = rtp_packet_get(rtp_session, s);
      if (pkt)
	{
	  if (packet_send(session, pkt) == 0)
	    rtp_resend_gate_note_sent(&session->resend_gate);
	}
      else
	{
	  pkt_missing = true;
	  rtp_resend_gate_note_missing(&session->resend_gate);
	}
    }

  if (pkt_missing)
    DPRINTF(E_WARN, L_AIRPLAY, "Device '%s' retransmit request for seqnum %" PRIu16 " (len %d) is outside buffer range (next seqnum %" PRIu16 ", len %zu)\n",
      session->devname, seqnum, len, rtp_session->seqnum, rtp_session->pktbuf_len);

  if (rtp_resend_gate_summary_due(&session->resend_gate, now_ms))
    resend_summary_log(session, now_ms);
}

static int
packets_send(struct airplay_master_session *ams)
{
  struct rtp_packet *pkt;
  struct airplay_session *session;
  int len;

  len = alac_encode(ams->encoded_buffer, ams->encode_ctx, ams->rawbuf, ams->rawbuf_size, ams->samples_per_packet, &ams->quality);
  if (len < 0)
    return -1;

  pkt = rtp_packet_next(ams->rtp_session, len, ams->samples_per_packet, AIRPLAY_RTP_PAYLOADTYPE);

  evbuffer_remove(ams->encoded_buffer, pkt->payload, pkt->payload_len);

  for (session = airplay_sessions; session; session = session->next)
    {
      if (session->master_session != ams)
	continue;

      // Device just joined
      if (session->state == AIRPLAY_STATE_CONNECTED)
	{
	  pkt->header[1] |= RTP_MARKER_BIT; // Set marker bit, value becomes 0xe0
	  packet_send(session, pkt);
	  pkt->header[1] &= ~RTP_MARKER_BIT; // Clear marker bit
	}
      else if (session->state == AIRPLAY_STATE_STREAMING)
	{
	  packet_send(session, pkt);
	}
    }

  // Commits packet to retransmit buffer, and prepares the session for the next packet
  rtp_packet_commit(ams->rtp_session, pkt);

  return 0;
}

// True for a buffered session on the given master session that is connected or
// streaming. A session that has failed or is being torn down keeps its anchor
// state until it is freed, but it no longer plays. Callers add their own
// conditions (an excluded session, an audio-suppressed one, the anchor state).
static bool
session_is_live_buffered(const struct airplay_session *session, const struct airplay_master_session *ams)
{
  return session->master_session == ams && session->buffered_mode &&
         (session->state == AIRPLAY_STATE_CONNECTED || session->state == AIRPLAY_STATE_STREAMING);
}

// Buffered AirPlay 2 (type 103) counterpart to packets_send(). There is no
// retransmit buffer and no rtp_packet_next/RTP header for the buffered
// transport; framing uses ams->buffered_seqnum/buffered_rtptime directly.
// Sends ONE encoded buffered frame (already extracted into buf) to every
// ready session on the ams, advancing seqnum/rtptime by exactly one frame.
// The caller splits a multi-frame encode result into individual calls, since
// one encode pass can produce more than one frame.
static int
buffered_frame_send(struct airplay_master_session *ams, uint8_t *buf, int len)
{
  struct airplay_session *session;
  uint64_t now_ms = 0;
  bool wrote = false;
  bool gated = false;
  bool origin_hold = false;
  int ret;
  // While the head is still at the origin of the shared line, work out whether
  // a session whose anchor names the origin is still unanswered and within its
  // hold. The head has not moved, so no frame has been delivered on this line.
  if (ams->buffered_anchor_mapped && ams->buffered_rtptime == ams->buffered_anchor_map_rtptime)
    {
      for (session = airplay_sessions; session; session = session->next)
	{
	  if (!session_is_live_buffered(session, ams) || session->audio_suppressed)
	    continue;

	  if (session->anchor_state != ANCHOR_IN_FLIGHT || session->buffered_start_rtptime != ams->buffered_anchor_map_rtptime)
	    continue;

	  if (!now_ms)
	    now_ms = monotonic_ms();

	  if (airplay_anchor_within_hold(session->anchor_state, session->anchor_sent_ms, now_ms, AIRPLAY_BUFFERED_ANCHOR_HOLD_MAX_MS))
	    {
	      origin_hold = true;
	      break;
	    }
	}
    }

  for (session = airplay_sessions; session; session = session->next)
    {
      if (!session_is_live_buffered(session, ams))
	continue;

      // TV proxy leader kept for control only: never deliver, never freeze the
      // shared counters for it, never consume the marker on its behalf
      if (session->audio_suppressed)
	continue;

      // The receiver's decode chain doesn't start until it accepts a rate=1
      // anchor, and audio received before it has processed one is simply
      // discarded rather than queued - the sender's job is to hold off
      // delivering anything until the anchor is confirmed accepted, so the
      // first delivered frame's rtptime lands exactly on the anchor's
      // rtpTime. The counters are frozen below while holding. Delivery to a
      // confirmed session may also wait at the origin for siblings within
      // their hold (see origin_hold below).
      if (session->anchor_state != ANCHOR_CONFIRMED)
	{
	  // Only a fresh anchor, which names the head as its first frame, needs
	  // the head held while it is unanswered. The session whose anchor
	  // defines the shared line keeps it held even if a sibling's derived
	  // anchor has been accepted first, or the head would pass its first
	  // frame. Any other unanswered anchor is a join point ahead of the head
	  // once a sibling is confirmed, and holds nothing. A session waiting out
	  // an anchor retry has nothing outstanding and holds nothing either.
	  // The hold is bounded: once the anchor has been unanswered for the
	  // longest allowed time the head moves on, and the session is
	  // delivered from wherever the head is if it is accepted afterwards.
	  if (session->anchor_state == ANCHOR_IN_FLIGHT &&
	      ((ams->buffered_anchor_mapped && session->buffered_start_rtptime == ams->buffered_anchor_map_rtptime) ||
	       !master_session_has_confirmed_anchor(ams)))
	    {
	      if (!now_ms)
		now_ms = monotonic_ms();

	      if (airplay_anchor_within_hold(session->anchor_state, session->anchor_sent_ms, now_ms, AIRPLAY_BUFFERED_ANCHOR_HOLD_MAX_MS))
		gated = true;
	      else if (!session->anchor_hold_given_up)
		{
		  session->anchor_hold_given_up = true;
		  DPRINTF(E_LOG, L_AIRPLAY, "Anchor for '%s' unanswered after %" PRIu64 " ms, no longer holding the write head\n",
		          session->devname, now_ms - session->anchor_sent_ms);
		}
	    }
	  continue;
	}

      // A held receiver has paused itself and would stop reading once its
      // buffer is full, which fails the session on the send backlog cap. It is
      // sent nothing, and freezes nothing: the head moves on in real time and
      // the resume flush and anchor rejoin it there.
      if (session->held)
	continue;

      // At a group's first start every session named the line's origin frame,
      // and the head has not moved from it, so nothing has been delivered on
      // this line yet. A confirmed session waits, with the counters frozen,
      // for the others still within their hold, so that all of them are
      // delivered the origin frame on the same call.
      if (origin_hold && session->buffered_start_rtptime == ams->buffered_anchor_map_rtptime)
	{
	  gated = true;
	  continue;
	}

      // A session that joined an already-anchored ams has an anchor naming a
      // slightly-future frame (see AIRPLAY_BUFFERED_JOIN_SLACK_FRAMES); hold
      // delivery until the write head reaches it so the first delivered frame
      // matches the anchor exactly. NOT counted as gated: the counters must
      // keep advancing (frozen counters would never reach the join point).
      if ((int32_t)(ams->buffered_rtptime - session->buffered_start_rtptime) < 0)
	continue;

      if (ams->buffered_rtptime == session->buffered_start_rtptime)
	DPRINTF(E_INFO, L_AIRPLAY, "Anchor point reached for '%s': delivering from seq %u, rtptime %u\n",
	        session->devname, ams->buffered_seqnum & 0x7fffff, ams->buffered_rtptime);

      ret = airplay_buffered_write(session->buffered, buf, len, ams->buffered_seqnum & 0x7fffff, ams->buffered_rtptime, true);
      if (ret < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Error writing buffered frame to '%s'\n", session->devname);

	  // Can't free it right away, it would make the ->next in this loop
	  // and the calling ams loop in airplay_write() invalid
	  deferred_session_failure(session);
	  continue;
	}

      if (ams->buffered_marker_pending)
	DPRINTF(E_INFO, L_AIRPLAY, "First buffered frame to '%s': seq %u, rtptime %u, len %d\n",
	        session->devname, ams->buffered_seqnum & 0x7fffff, ams->buffered_rtptime, len);
      else if ((ams->buffered_seqnum % 250) == 0)
	{
	  if (logger_wants(E_DBG, L_AIRPLAY))
	    {
	      char diag[160];

	      airplay_buffered_describe(session->buffered, diag, sizeof(diag));
	      DPRINTF(E_DBG, L_AIRPLAY, "Buffered stream to '%s': seq %u, rtptime %u, send queue %zu bytes, %s\n",
	              session->devname, ams->buffered_seqnum & 0x7fffff, ams->buffered_rtptime, airplay_buffered_pending(session->buffered), diag);
	    }

	  // The link may have drained since a push was skipped: this is the
	  // cheapest place to notice, and it costs a clock read only while a
	  // push is owed
	  if (session->metadata_light)
	    metadata_trouble_ended(session, monotonic_ms());
	}

      wrote = true;
    }

  // Only a frame actually delivered consumes the marker: the counters advance
  // even while no session is ready to receive (e.g. during negotiation), and
  // the marker bit must land on the first frame the receiver really gets
  if (wrote)
    ams->buffered_marker_pending = false;

  // While an in-flight anchor names the line origin, or no sibling is
  // confirmed, the counters freeze at the anchor's rtpTime
  // (payload_make_send_anchor anchors at the write head), so the first frame
  // delivered after acceptance carries exactly the rtptime the receiver was
  // told to wait for. The frame content produced while frozen is dropped (a
  // few tens of ms at stream start). The freeze lasts at most
  // AIRPLAY_BUFFERED_ANCHOR_HOLD_MAX_MS; after that the head moves on and a
  // late receiver is delivered from wherever the head is. If another session
  // on the same ams is already streaming, delivery to it takes priority and
  // the waiting session loses the frames instead.
  if (gated && !wrote)
    return 0;

  ams->buffered_seqnum++;
  ams->buffered_rtptime += ams->buffered_spf;

  return 0;
}

// Overview of rtptimes as they should be when starting a stream, and assuming
// the first rtptime (pos) is 88200:
//   sync pkt:  cur_pos = 0, rtptime = 88200
//   audio pkt: rtptime = 88200
//   RECORD:    rtptime = 88200
//   SET_PARAMETER text/artwork:
//              rtptime = 88200
//   SET_PARAMETER progress:
//              progress = 72840/~88200/[len]
static inline void
timestamp_set(struct airplay_master_session *ams, struct timespec ts)
{
  uint32_t pending_samples;

  // The last write from the player had a timestamp which has been passed to
  // this function as ts. This is the player clock, which is more precise than
  // the actual clock because it gives us a calculated time reference, which is
  // independent of how busy the thread is. We save that here, we need this for
  // reference when sending sync packets and progress.
  ams->cur_stamp.ts = ts;

  // So what rtptime should be playing, i.e. coming out of the speaker, at time
  // ts (which is normally "now")? Let's calculate by example:
  //   - we started playback with a rtptime (pos) of X
  //   - up until time ts we have received a 1000 samples from the player
  //   - ams->output_buffer_samples is configured to 400 samples
  //   -> we should be playing rtptime X + 600
  //
  // So how do we measure samples received from player? We know that from the
  // pos, which says how much has been sent to the device, and from ams->input_buffer,
  // which is the unsent stuff being buffered:
  //   - received = (pos - X) + ams->input_buffer_samples
  //
  // This means the rtptime is computed as:
  //   - rtptime = X + received - ams->output_buffer_samples
  //   -> rtptime = X + (pos - X) + ams->input_buffer_samples - ams->out_buffer_samples
  //   -> rtptime = pos + ams->input_buffer_samples - ams->output_buffer_samples
  //
  // A buffered ams has no input_buffer (unsent PCM sits in the encoder's
  // in-queue instead), so its pending count comes from there.
  pending_samples = ams->encoder ? airplay_encoder_pending_samples(ams->encoder) : ams->input_buffer_samples;

  ams->cur_stamp.pos = ams->rtp_session->pos + pending_samples - ams->output_buffer_samples;
}

static void
packets_sync_send(struct airplay_master_session *ams)
{
  struct rtp_packet *sync_pkt;
  struct rtcp_timestamp cur_stamp;
  struct airplay_session *session;
  struct timespec ts;
  bool is_sync_time;

  // Check if it is time send a sync packet to sessions that are already running
  is_sync_time = rtp_sync_is_time(ams->rtp_session);

  // Just used for logging, the clock shouldn't be too far from ams->cur_stamp.ts
  clock_gettime(CLOCK_MONOTONIC, &ts);

  for (session = airplay_sessions; session; session = session->next)
    {
      if (session->master_session != ams)
	continue;

      cur_stamp = ams->cur_stamp;

      // Apply user configured offset
      cur_stamp.pos -= session->offset_samples;

      // A device has joined and should get an init sync packet
      if (session->state == AIRPLAY_STATE_CONNECTED)
	{
	  sync_pkt = rtp_sync_packet_next(ams->rtp_session, cur_stamp, 0x90);
	  control_packet_send(session, sync_pkt);

	  DPRINTF(E_DBG, L_AIRPLAY, "Start sync packet sent to '%s': offset=%d, cur_pos=%" PRIu32 ", cur_ts=%ld.%09ld, clock=%ld.%09ld, rtptime=%" PRIu32 ", timing=%s\n",
	    session->devname, session->offset_samples, cur_stamp.pos, (long)cur_stamp.ts.tv_sec, (long)cur_stamp.ts.tv_nsec, (long)ts.tv_sec, (long)ts.tv_nsec,
	    ams->rtp_session->pos, ams->use_ptp ? "PTP" : "NTP");
	}
      else if (is_sync_time && session->state == AIRPLAY_STATE_STREAMING)
	{
	  sync_pkt = rtp_sync_packet_next(ams->rtp_session, cur_stamp, 0x80);
	  control_packet_send(session, sync_pkt);
	}
    }
}


/* ------------------------- Time and control service ----------------------- */

static void
service_stop(struct airplay_service *svc)
{
  if (svc->ev4)
    event_free(svc->ev4);
  if (svc->ev6)
    event_free(svc->ev6);

  svc->ev4 = NULL;
  svc->ev6 = NULL;

  net_socket_close(&svc->socket);

  svc->port = 0;
}

static int
service_start(struct airplay_service *svc, event_callback_fn cb, unsigned short port, const char *log_service_name)
{
  int ret;

  memset(svc, 0, sizeof(struct airplay_service));

  svc->socket.fd4 = -1;
  svc->socket.fd6 = -1;

  ret = net_bind(&svc->socket, &port, SOCK_DGRAM, log_service_name);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not start '%s' service\n", log_service_name);
      goto error;
    }

  if (svc->socket.fd4 >= 0) {
    svc->ev4 = event_new(evbase_player, svc->socket.fd4, EV_READ | EV_PERSIST, cb, svc);
    if (!svc->ev4)
      goto error;

    event_add(svc->ev4, NULL);
  }

  if (svc->socket.fd6 >= 0) {
    svc->ev6 = event_new(evbase_player, svc->socket.fd6, EV_READ | EV_PERSIST, cb, svc);
    if (!svc->ev6)
      goto error;

    event_add(svc->ev6, NULL);
  }

  svc->port = port;

  return 0;

 error:
  service_stop(svc);
  return -1;
}

static void
timing_svc_cb(int fd, short what, void *arg)
{
  union net_sockaddr peer_addr;
  socklen_t peer_addrlen = sizeof(peer_addr);
  char address[INET6_ADDRSTRLEN];
  uint8_t req[32];
  uint8_t res[32];
  struct ntp_stamp recv_stamp;
  struct ntp_stamp xmit_stamp;
  int ret;

  ret = timing_get_clock_ntp(&recv_stamp);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Couldn't get receive timestamp\n");
      return;
    }

  peer_addrlen = sizeof(peer_addr);
  ret = recvfrom(fd, req, sizeof(req), 0, &peer_addr.sa, &peer_addrlen);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Error reading timing request: %s\n", strerror(errno));
      return;
    }

  if (ret != 32)
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_WARN, L_AIRPLAY, "Got timing request from %s with size %d\n", address, ret);
      return;
    }

  if ((req[0] != 0x80) || (req[1] != 0xd2))
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_WARN, L_AIRPLAY, "Packet header from %s doesn't match timing request (got 0x%02x%02x, expected 0x80d2)\n", address, req[0], req[1]);
      return;
    }

  memset(res, 0, sizeof(res));

  /* Header */
  res[0] = 0x80;
  res[1] = 0xd3;
  res[2] = req[2];

  /* Copy client timestamp */
  memcpy(res + 8, req + 24, 8);

  /* Receive timestamp */
  recv_stamp.sec = htobe32(recv_stamp.sec);
  recv_stamp.frac = htobe32(recv_stamp.frac);
  memcpy(res + 16, &recv_stamp.sec, 4);
  memcpy(res + 20, &recv_stamp.frac, 4);

  /* Transmit timestamp */
  ret = timing_get_clock_ntp(&xmit_stamp);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Couldn't get transmit timestamp, falling back to receive timestamp\n");

      /* Still better than failing altogether
       * recv/xmit are close enough that it shouldn't matter much
       */
      memcpy(res + 24, &recv_stamp.sec, 4);
      memcpy(res + 28, &recv_stamp.frac, 4);
    }
  else
    {
      xmit_stamp.sec = htobe32(xmit_stamp.sec);
      xmit_stamp.frac = htobe32(xmit_stamp.frac);
      memcpy(res + 24, &xmit_stamp.sec, 4);
      memcpy(res + 28, &xmit_stamp.frac, 4);
    }

  ret = sendto(fd, res, sizeof(res), 0, &peer_addr.sa, peer_addrlen);
  if (ret < 0)
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_LOG, L_AIRPLAY, "Could not send timing reply to %s: %s\n", address, strerror(errno));
      return;
    }
}

static void
control_svc_cb(int fd, short what, void *arg)
{
  union net_sockaddr peer_addr = { 0 };
  socklen_t peer_addrlen = sizeof(peer_addr);
  char address[INET6_ADDRSTRLEN];
  struct airplay_session *session;
  uint8_t req[8];
  uint16_t seq_start;
  uint16_t seq_len;
  int ret;

  ret = recvfrom(fd, req, sizeof(req), 0, &peer_addr.sa, &peer_addrlen);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Error reading control request: %s\n", strerror(errno));
      return;
    }

  if (ret != 8)
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_WARN, L_AIRPLAY, "Got control request from %s with size %d\n", address, ret);
      return;
    }

  if ((req[0] != 0x80) || (req[1] != 0xd5))
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_WARN, L_AIRPLAY, "Packet header from %s doesn't match retransmit request (got 0x%02x%02x, expected 0x80d5)\n", address, req[0], req[1]);
      return;
    }

  session = session_find_by_address(&peer_addr);
  if (!session)
    {
      net_address_get(address, sizeof(address), &peer_addr);
      DPRINTF(E_WARN, L_AIRPLAY, "Control request from %s; not a AirPlay client\n", address);
      return;
    }

  memcpy(&seq_start, req + 4, 2);
  memcpy(&seq_len, req + 6, 2);

  seq_start = be16toh(seq_start);
  seq_len = be16toh(seq_len);

  packets_resend(session, seq_start, seq_len);
}


/* -------------------- Handlers for sending RTSP requests ------------------ */

static int
payload_make_flush(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct airplay_master_session *ams = session->master_session;
  char buf[64];
  int ret;

  /* Restart sequence */
  ret = snprintf(buf, sizeof(buf), "seq=%" PRIu16 ";rtptime=%u", ams->rtp_session->seqnum, ams->rtp_session->pos);
  if ((ret < 0) || (ret >= sizeof(buf)))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "RTP-Info too big for buffer in FLUSH request\n");
      return -1;
    }
  evrtsp_add_header(req->output_headers, "RTP-Info", buf);

  return 0;
}

// Buffered AirPlay 2 (type 103) counterpart to FLUSH. Invalidates the
// receiver's current anchor (see response_handler_flush_buffered): playback
// resumes at a new wall time, so a fresh SETRATEANCHORTIME must follow before
// any more audio is written.
static int
payload_make_flush_buffered(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct airplay_master_session *ams = session->master_session;
  plist_t root;
  uint8_t *data;
  size_t len;
  uint32_t flush_until_seq;
  int ret;

  flush_until_seq = ams->buffered_seqnum & 0x7fffff;

  root = plist_new_dict();
  wplist_dict_add_uint(root, "flushUntilSeq", flush_until_seq);
  wplist_dict_add_uint(root, "flushUntilTS", ams->buffered_rtptime);

  DPRINTF(E_DBG, L_AIRPLAY, "FLUSHBUFFERED payload for '%s': flushUntilSeq=%u, flushUntilTS=%u\n",
          session->devname, flush_until_seq, ams->buffered_rtptime);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// Buffered receivers expect the MediaRemote command table and audio-mode POST
// before rendering: an empty updateMRSupportedCommands and a POST /audioMode
// {audioMode: "default"} bracket SETUP(stream). The command table also goes to
// a speaker with remote_commands set, which only reports its own buttons to a
// sender that has published one. Skipped otherwise.
static int
payload_make_command_supported_commands(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  plist_t params;
  uint8_t *data;
  size_t len;
  int ret;

  if (!session->buffered_mode && !session->remote_commands)
    return 1; // Skip this request in the sequence

  params = plist_new_dict();
  plist_dict_set_item(params, "mrSupportedCommandsFromSender", plist_new_array());

  root = plist_new_dict();
  wplist_dict_add_string(root, "type", "updateMRSupportedCommands");
  plist_dict_set_item(root, "params", params);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// The full MediaRemote command table, sent right after the empty one above.
// mrSupportedCommandsFromSender is an array of serialized CommandInfo binary
// plists: {kCommandInfoCommandKey: <MRMediaRemoteCommand id>,
// kCommandInfoEnabledKey: true}. A MediaRemote-centric receiver may gate
// rendering on the sender publishing a usable command table. The per-command
// options are omitted, which is still a valid CommandInfo. Sent when the empty
// table above is.
static int
payload_make_command_supported_commands_full(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  static const uint32_t command_ids[] = {
      0x61bd, 0x61bc, 0x95, 0x87, 0x86, 0x84, 0x83, 0x82, 0x81, 0x80, 0x7f,
      0x7d, 0x7a, 0x1a, 0x19, 0x18, 0x16, 0x15, 0x13, 0x12, 0x11, 0x0a, 0x0b,
      0x08, 0x09, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00,
  };
  plist_t root;
  plist_t params;
  plist_t commands;
  plist_t cmdinfo;
  uint8_t *blob;
  size_t blob_len;
  uint8_t *data;
  size_t len;
  int i;
  int ret;

  if (!session->buffered_mode && !session->remote_commands)
    return 1; // Skip this request in the sequence

  commands = plist_new_array();
  for (i = 0; i < ARRAY_SIZE(command_ids); i++)
    {
      cmdinfo = plist_new_dict();
      wplist_dict_add_uint(cmdinfo, "kCommandInfoCommandKey", command_ids[i]);
      wplist_dict_add_bool(cmdinfo, "kCommandInfoEnabledKey", true);

      ret = wplist_to_bin(&blob, &blob_len, cmdinfo);
      plist_free(cmdinfo);
      if (ret < 0)
	{
	  plist_free(commands);
	  return -1;
	}

      plist_array_append_item(commands, plist_new_data((const char *)blob, blob_len));
      free(blob);
    }

  params = plist_new_dict();
  plist_dict_set_item(params, "mrSupportedCommandsFromSender", commands);

  root = plist_new_dict();
  wplist_dict_add_string(root, "type", "updateMRSupportedCommands");
  plist_dict_set_item(root, "params", params);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// POST /audioMode after SETUP(stream). Buffered receivers expect this before
// rendering. Buffered mode only - skipped otherwise.
static int
payload_make_audio_mode(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  uint8_t *data;
  size_t len;
  int ret;

  if (!session->buffered_mode)
    return 1; // Skip this request in the sequence

  root = plist_new_dict();
  wplist_dict_add_string(root, "audioMode", "default");

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// Applies a session's configured offset to the network time transmitted in
// its anchor. Positive offset_ms plays the receiver later, negative earlier,
// mirroring the realtime transport's sync-packet bias. Biasing the time
// rather than rtpTime keeps the anchor naming exactly the frame the session's
// delivery is aligned to, in both offset directions. 18446744073709551 is
// floor(2^64 / 1000), i.e. frac units per 1ms; carry/borrow detected via
// unsigned wrap.
static void
anchor_offset_apply(uint64_t *secs, uint64_t *frac, int offset_ms)
{
  uint64_t magnitude_ms = (uint64_t)((offset_ms < 0) ? -offset_ms : offset_ms);
  uint64_t frac_delta = (magnitude_ms % 1000) * (uint64_t)18446744073709551ULL;
  uint64_t frac_before = *frac;

  if (offset_ms > 0)
    {
      *secs += magnitude_ms / 1000;
      *frac += frac_delta;
      if (*frac < frac_before)
	(*secs)++;
    }
  else if (offset_ms < 0)
    {
      *secs -= magnitude_ms / 1000;
      *frac -= frac_delta;
      if (*frac > frac_before)
	(*secs)--;
    }
}

// Puts a SETRATEANCHORTIME body for the given network time, frame and rate on
// the request.
//
// frac and the timeline ID can exceed INT64_MAX (the timeline ID always
// does - libairptp's clock ids start 0xFFFF). plist_new_uint() would then
// emit them as 16-byte bplist integers; these fields must be serialized as
// 8-byte signed ints or some receivers reject the anchor. Force the 8-byte
// encoding via the signed-int path; the receiver reads the bits back as
// uint64.
static int
anchor_body_add(struct evrtsp_request *req, uint64_t secs, uint64_t frac, uint32_t rtptime, int rate)
{
  plist_t root;
  uint8_t *data;
  size_t len;
  int ret;

  root = plist_new_dict();
  wplist_dict_add_uint(root, "networkTimeSecs", secs);
  wplist_dict_add_int(root, "networkTimeFrac", (int64_t)frac);
  wplist_dict_add_int(root, "networkTimeTimelineID", (int64_t)ptpd_clock_id_get());
  wplist_dict_add_uint(root, "networkTimeFlags", 0);
  wplist_dict_add_uint(root, "rtpTime", rtptime);
  wplist_dict_add_uint(root, "rate", rate);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// The receiver's decode chain doesn't start until it gets a rate=1 anchor -
// audio queued before that point is simply held, so it is fine to start
// writing buffered packets right after SETUP without waiting for this to
// complete. Timescale is CLOCK_MONOTONIC (see ptpd_network_time_get()). The
// first anchor on a master session points a lead time into the future (the
// start_buffer_ms setting - this becomes the receiver's cushion) and stores
// the (rtpTime, networkTime) point in the ams; anchors for sessions joining
// the same ams later are derived from that stored point so all receivers
// share one rtptime->networkTime mapping (multi-room sync).
static int
payload_make_send_anchor(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct airplay_master_session *ams = session->master_session;
  uint64_t secs;
  uint64_t frac;
  uint64_t frac_before;
  uint64_t now_secs;
  uint64_t now_frac;
  int64_t ahead_ms;
  uint32_t anchor_rtptime;
  uint64_t lead_ms;
  uint32_t delta;
  bool shared_head = false;
  int ret;

  // Nobody is waiting for the answer to a request built with no anchor owed
  if (session->anchor_state != ANCHOR_PENDING && session->anchor_state != ANCHOR_RETRY_WAIT)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Bug! Anchor request for '%s' built with no anchor owed (state %s)\n",
              session->devname, airplay_anchor_state_name(session->anchor_state));
      return 1; // Skip the request, the sequence completes with nothing sent
    }

  if (ams->buffered_anchor_mapped)
    {
      // A session joining an already-anchored master session. Its counters
      // are NOT frozen (another session is live), so anchoring at the
      // current write head would name a frame this session never gets
      // delivered - the head moves on while the anchor is in flight. Name a
      // slightly-future frame instead and hold delivery until the write head
      // reaches it (see the buffered_start_rtptime gate in
      // buffered_frame_send), so the first delivered frame matches exactly.
      //
      // The exception is a group's first start: the line exists, no session
      // has confirmed an anchor and the head has not moved from the line's
      // origin, so the counters are still frozen at the origin. Every session
      // is then given the origin frame itself, with no slack, so they all
      // start on the same frame.
      if (!master_session_has_confirmed_anchor(ams) && ams->buffered_rtptime == ams->buffered_anchor_map_rtptime)
	{
	  anchor_rtptime = ams->buffered_rtptime;
	  shared_head = true;
	}
      else
	anchor_rtptime = ams->buffered_rtptime + AIRPLAY_BUFFERED_JOIN_SLACK_FRAMES * ams->buffered_spf;

      // Extend the stored mapping to the anchor frame: rtptime advances at
      // ams->buffered_sample_rate per networkTime second (rate=1).
      // UINT64_MAX / rate is floor(2^64 / rate), i.e. frac units per sample
      // (note UINT64_MAX/48000 == 384307168202282, preserving the existing
      // 48kHz behaviour); detect carry into secs via unsigned overflow.
      delta = anchor_rtptime - ams->buffered_anchor_map_rtptime;
      secs = ams->buffered_anchor_map_secs + delta / ams->buffered_sample_rate;
      frac_before = ams->buffered_anchor_map_frac;
      frac = frac_before + (uint64_t)(delta % ams->buffered_sample_rate) * (UINT64_MAX / ams->buffered_sample_rate);
      if (frac < frac_before)
	secs++;

      // If no other session holds the mapping and the point it gives has all
      // but passed (the retries outlasted the lead), it is of no use: drop it
      // and compute a fresh one below. A mapping some other session holds is
      // never dropped here, or that session would play on a forgotten line.
      if (!master_session_anchor_holders(ams, session) && ptpd_network_time_get(&now_secs, &now_frac) == 0)
	{
	  ahead_ms = ((int64_t)secs - (int64_t)now_secs) * 1000 + (int64_t)((frac >> 32) * 1000 >> 32) - (int64_t)((now_frac >> 32) * 1000 >> 32);
	  if (ahead_ms < AIRPLAY_BUFFERED_ANCHOR_MIN_AHEAD_MS)
	    {
	      DPRINTF(E_LOG, L_AIRPLAY, "Shared timing for '%s' is stale (%" PRIi64 " ms ahead), computing a fresh anchor\n", session->devname, ahead_ms);
	      ams->buffered_anchor_mapped = false;
	      shared_head = false;
	    }
	}
    }

  if (!ams->buffered_anchor_mapped)
    {
      ret = ptpd_network_time_get(&secs, &frac);
      if (ret < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not read network time for anchor to '%s'\n", session->devname);
	  return -1;
	}

      // First anchor on this ams: the counters are frozen until it is
      // accepted, so the write head is exactly the first delivered frame
      anchor_rtptime = ams->buffered_rtptime;

      // Add the lead. frac is a 2^64 fixed-point fraction of a second;
      // 18446744073709551 is floor(2^64 / 1000), i.e. frac units per 1ms.
      // Whole seconds go into secs directly - the ms-to-frac product
      // overflows uint64 for lead_ms >= 1000. Detect carry via unsigned
      // overflow.
      lead_ms = outputs_buffer_duration_ms_get();
      secs += lead_ms / 1000;
      frac_before = frac;
      frac += (lead_ms % 1000) * (uint64_t)18446744073709551ULL;
      if (frac < frac_before)
	secs++;

      ams->buffered_anchor_mapped = true;
      ams->buffered_anchor_map_rtptime = anchor_rtptime;
      ams->buffered_anchor_map_secs = secs;
      ams->buffered_anchor_map_frac = frac;
    }

  session->buffered_start_rtptime = anchor_rtptime;

  // Per-session static-latency correction. The mapping stored on the ams
  // stays unbiased (it is the shared multi-room truth); only the time
  // transmitted to this receiver is shifted.
  anchor_offset_apply(&secs, &frac, session->offset_ms);

  DPRINTF(E_DBG, L_AIRPLAY, "SETRATEANCHORTIME payload for '%s': networkTimeSecs=%" PRIu64 ", networkTimeFrac=%" PRIu64 ", networkTimeTimelineID=%" PRIu64 ", rtpTime=%u (%s), rate=1\n",
          session->devname, secs, frac, ptpd_clock_id_get(), anchor_rtptime,
          shared_head ? "shared write head" : anchor_rtptime == session->master_session->buffered_rtptime ? "write head" : "join point");

  // The anchor names exactly the first frame this session will be delivered
  // (see anchor_rtptime above) - the strictest reading of the anchor-then-data
  // ordering, and safe against receivers discarding audio received before the
  // anchor or stalling on a missing anchor frame.
  ret = anchor_body_add(req, secs, frac, anchor_rtptime, 1);
  if (ret < 0)
    return -1;

  // What the receiver's PTP peer had sent us when this anchor left
  session->anchor_sent_stats_valid = (ptpd_peer_stats_get(session->ptpd_slave_id, &session->anchor_sent_stats) == 0);

  // The request is written as soon as this returns
  anchor_event(session, ANCHOR_EV_SENT, ANCHOR_HOLD_NONE);

  return 0;
}

// Pauses a held session in place: a rate 0 anchor at the frame the receiver
// is playing now, from the shared mapping and shifted by the session's offset
// in the same way as a rate 1 anchor. The receiver keeps its buffer; the
// anchor state is left alone, and the hold ends with a flush and a new anchor
static int
payload_make_pause_anchor(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct airplay_master_session *ams = session->master_session;
  uint64_t now_secs;
  uint64_t now_frac;
  int64_t since_ns;
  uint32_t rtptime;

  if (!ams || !ams->buffered_anchor_mapped)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "No pause in place for '%s': no shared timing\n", session->devname);
      return 1; // Skipped, the sequence completes with nothing sent
    }

  if (ptpd_network_time_get(&now_secs, &now_frac) < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not read network time for the pause of '%s'\n", session->devname);
      return -1;
    }

  // How far the receiver is into the shared line now: the time since the
  // mapping's point, less the session's offset, since the receiver plays each
  // frame that much later
  since_ns = ((int64_t)now_secs - (int64_t)ams->buffered_anchor_map_secs) * 1000000000LL
             + (int64_t)(((now_frac >> 32) * 1000000000ULL) >> 32)
             - (int64_t)(((ams->buffered_anchor_map_frac >> 32) * 1000000000ULL) >> 32)
             - (int64_t)session->offset_ms * 1000000LL;

  // Whole seconds and the rest apart, so a line that has run for days does
  // not overflow; rtpTime wraps as the receiver expects
  rtptime = ams->buffered_anchor_map_rtptime;
  if (since_ns > 0)
    rtptime += (uint32_t)((since_ns / 1000000000LL) * (int64_t)ams->buffered_sample_rate
                          + (since_ns % 1000000000LL) * (int64_t)ams->buffered_sample_rate / 1000000000LL);

  if (anchor_body_add(req, now_secs, now_frac, rtptime, 0) < 0)
    return -1;

  DPRINTF(E_INFO, L_AIRPLAY, "Pausing '%s' in place at rtpTime %u (%" PRIi64 " ms into the line)\n",
          session->devname, rtptime, since_ns / 1000000);

  session->ctrl_sent_ms = monotonic_ms();
  return 0;
}

// Sending an empty plist seems to mean close connection. At least according to
// shairport-sync handle_teardown_2(). iOS seems to send first a teardown with
// stream (to close that), then with an empty plist.
static int
payload_make_teardown(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  uint8_t *data;
  size_t len;
  int ret;

  // Normally we update status when we get the response, but teardown is an
  // exception because we want to stop writing to the device immediately
  session->state = AIRPLAY_STATE_TEARDOWN;
  session->ctrl_sent_ms = monotonic_ms();

  // stream = plist_new_dict();
  // wplist_dict_add_uint(stream, "streamID", 0); // Do we have a stream ID?
  // wplist_dict_add_uint(stream, "type", AIRPLAY_RTP_PAYLOADTYPE);
  // streams = plist_new_array();
  // plist_array_append_item(streams, stream);

  root = plist_new_dict();
  // plist_dict_set_item(root, "streams", streams);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

static int
payload_make_set_volume(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct output_device *device;
  float raop_volume;
  char volstr[32];
  int ret;

  // The level due on the wire, recorded as sent: 0 while the device is silent,
  // its own level otherwise. It may have changed since the session was made,
  // typically because a client sets the volume right after enabling the output
  // while the handshake is still running. With the device gone, the level last
  // put on the wire is sent again and nothing is recorded.
  device = outputs_device_get(session->device_id);
  if (device)
    session->volume = outputs_device_level_to_send(device);

  raop_volume = airplay_volume_from_pct(session->volume, session->devname);

  /* Don't let locales get in the way here */
  /* We use -%d and -(int)raop_volume so -0.3 won't become 0.3 */
  snprintf(volstr, sizeof(volstr), "-%d.%06d", -(int)raop_volume, -(int)(1000000.0 * (raop_volume - (int)raop_volume)));

  if (device && session->volume != device->volume)
    DPRINTF(E_INFO, L_AIRPLAY, "Sending volume %s (%d) to '%s' (silent, keeping %d)\n", volstr, session->volume, session->devname, device->volume);
  else
    DPRINTF(E_INFO, L_AIRPLAY, "Sending volume %s (%d) to '%s'\n", volstr, session->volume, session->devname);

  ret = evbuffer_add_printf(req->output_buffer, "volume: %s\r\n", volstr);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Out of memory for SET_PARAMETER payload (volume)\n");
      return -1;
    }

  return 0;
}

static int
payload_make_send_progress(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct output_metadata *metadata = arg;
  uint32_t start;
  uint32_t display;
  uint32_t pos;
  uint32_t end;
  int ret;

  metadata_rtptimes_get(&start, &display, &pos, &end, session->master_session, metadata);

  ret = evbuffer_add_printf(req->output_buffer, "progress: %u/%u/%u\r\n", display, pos, end);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not build progress string for sending\n");
      return -1;
    }

  ret = rtpinfo_header_add(req, session, metadata);
  if (ret < 0)
    return -1;

  return 0;
}

static int
payload_make_send_artwork(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct output_metadata *metadata = arg;
  struct airplay_metadata *rmd = metadata->priv;
  char *ctype;
  uint8_t *buf;
  size_t len;
  int ret;

  switch (rmd->artwork_fmt)
    {
      case ART_FMT_PNG:
	ctype = "image/png";
	break;

      case ART_FMT_JPEG:
	ctype = "image/jpeg";
	break;

      default:
	DPRINTF(E_LOG, L_AIRPLAY, "Unsupported artwork format %d\n", rmd->artwork_fmt);
	return -1;
    }

  buf = evbuffer_pullup(rmd->artwork, -1);
  len = evbuffer_get_length(rmd->artwork);

  ret = evbuffer_add(req->output_buffer, buf, len);
  if (ret != 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not copy artwork for sending\n");
      return -1;
    }

  ret = rtpinfo_header_add(req, session, metadata);
  if (ret < 0)
    return -1;

  evrtsp_add_header(req->output_headers, "Content-Type", ctype);

  return 0;
}

static int
payload_make_send_text(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct output_metadata *metadata = arg;
  struct airplay_metadata *rmd = metadata->priv;
  uint8_t *buf;
  size_t len;
  int ret;

  buf = evbuffer_pullup(rmd->metadata, -1);
  len = evbuffer_get_length(rmd->metadata);

  ret = evbuffer_add(req->output_buffer, buf, len);
  if (ret != 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not copy metadata for sending\n");
      return -1;
    }

  ret = rtpinfo_header_add(req, session, metadata);
  if (ret < 0)
    return -1;

  return 0;
}

// Sends DEVICE_INFO, gated so it only ever goes out once per session and
// always ahead of every other MRP message (it is the first row of
// AIRPLAY_SEQ_SEND_NOWPLAYING). devname is the
// sender's own advertised name; the dacp id is the exact string
// request_headers_add() already places in the DACP-ID header (derived from
// the process-wide libhash, formatted the same way).
static int
payload_make_deviceinfo(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  char dacp_id[17];
  int ret;

  if (!session->mrp || session->mrp->device_info_sent)
    return 1; // Skip: already sent, or receiver isn't gated into MediaRemote

  snprintf(dacp_id, sizeof(dacp_id), "%" PRIX64, libhash);

  ret = airplay_mrp_deviceinfo_make(req->output_buffer, session->mrp, session->devname, session->session_uuid, session->group_uuid, dacp_id);
  if (ret < 0)
    return -1;

  session->mrp->device_info_sent = true;

  return 0;
}

// The full MediaRemote (MRP) command table, sent once per session as part of
// the extended-registration burst. This is
// deliberately a SEPARATE builder from payload_make_command_supported_commands_full:
// that one is buffered-mode-only and uses a different, larger id space (its
// command_ids[] holds values like 0x61bd that aren't part of the
// MRMediaRemoteCommand enum this table uses) - reusing or extending it would
// either break the buffered path's existing behaviour or send the wrong ids
// on this one. Gated on session->mrp->registered so it fires exactly once,
// regardless of buffered_mode.
static int
payload_make_mrp_supported_commands(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  static const struct
  {
    uint32_t id;
    bool enabled;
    int opts; // 0 none, 1 shuffle, 2 repeat, 3 scrub, 4 empty-intervals
  } commands[] = {
      { 26, true,  1 },
      { 25, true,  2 },
      { 24, true,  3 },
      { 18, false, 4 },
      { 17, false, 4 },
      { 10, true,  0 },
      { 11, true,  0 },
      { 8,  true,  0 },
      { 9,  true,  0 },
      { 5,  true,  0 },
      { 4,  true,  0 },
      { 3,  true,  0 },
      { 2,  true,  0 },
      { 1,  true,  0 },
      { 0,  true,  0 },
  };
  plist_t root;
  plist_t params;
  plist_t commands_arr;
  plist_t cmdinfo;
  plist_t options;
  uint8_t *blob;
  size_t blob_len;
  uint8_t *data;
  size_t len;
  unsigned int i;
  int ret;

  if (!session->mrp || session->mrp->registered)
    return 1; // Skip: already registered, or receiver isn't gated into MediaRemote

  commands_arr = plist_new_array();
  for (i = 0; i < ARRAY_SIZE(commands); i++)
    {
      cmdinfo = plist_new_dict();
      wplist_dict_add_uint(cmdinfo, "kCommandInfoCommandKey", commands[i].id);
      wplist_dict_add_bool(cmdinfo, "kCommandInfoEnabledKey", commands[i].enabled);

      options = NULL;
      switch (commands[i].opts)
	{
	  case 1:
	    options = plist_new_dict();
	    wplist_dict_add_uint(options, "kMRMediaRemoteCommandInfoShuffleMode", 1);
	    break;

	  case 2:
	    options = plist_new_dict();
	    wplist_dict_add_uint(options, "kMRMediaRemoteCommandInfoRepeatMode", 1);
	    break;

	  case 3:
	    options = plist_new_dict();
	    wplist_dict_add_bool(options, "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey", false);
	    wplist_dict_add_bool(options, "kMRMediaRemoteCommandInfoSupportsReferencePosition", false);
	    break;

	  case 4:
	    options = plist_new_dict();
	    plist_dict_set_item(options, "kMRMediaRemoteCommandInfoPreferredIntervalsKey", plist_new_array());
	    break;

	  default:
	    break;
	}

      if (options)
	plist_dict_set_item(cmdinfo, "kCommandInfoOptionsKey", options);

      ret = wplist_to_bin(&blob, &blob_len, cmdinfo);
      plist_free(cmdinfo);
      if (ret < 0)
	{
	  plist_free(commands_arr);
	  return -1;
	}

      plist_array_append_item(commands_arr, plist_new_data((const char *)blob, blob_len));
      free(blob);
    }

  params = plist_new_dict();
  plist_dict_set_item(params, "mrSupportedCommandsFromSender", commands_arr);

  root = plist_new_dict();
  wplist_dict_add_string(root, "type", "updateMRSupportedCommands");
  plist_dict_set_item(root, "params", params);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);
  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// Sends updateMRNowPlayingClient, the tail of the extended-registration
// burst. Gated on mrp->registered so it fires exactly once; the builder
// itself sets mrp->registered on success (see airplay_mrp_nowplaying_client_make).
static int
payload_make_nowplaying_client(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  if (!session->mrp || session->mrp->registered)
    return 1;

  return airplay_mrp_nowplaying_client_make(req->output_buffer, session->mrp, session->devname);
}

// Wall-clock ElapsedTime (seconds) for a metadata push: metadata->pos_ms was
// correct as of metadata->pts (CLOCK_MONOTONIC), so add however much
// monotonic time has passed since then. This is deliberately NOT
// metadata_rtptimes_get() - that returns rtptime units for the legacy RTSP
// progress header, not the wall-clock seconds MediaRemote wants.
static double
airplay_mrp_elapsed_s(struct output_metadata *metadata)
{
  struct timespec now;
  int64_t diff_ms;

  clock_gettime(CLOCK_MONOTONIC, &now);

  diff_ms = (now.tv_sec - metadata->pts.tv_sec) * 1000L + (now.tv_nsec - metadata->pts.tv_nsec) / 1000000L;

  return ((double)metadata->pos_ms + (double)diff_ms) / 1000.0;
}

// The elapsed time to tell a receiver: the frozen one while its session is
// held, otherwise the live position
static double
session_mrp_elapsed_s(struct airplay_session *session, struct output_metadata *metadata)
{
  if (session->held && session->held_elapsed_s >= 0.0)
    return session->held_elapsed_s;

  return airplay_mrp_elapsed_s(metadata);
}

// Builds the "replace" updateMRNowPlayingInfo body: full metadata + artwork
// (bytes ride EVERY replace push - the receiver does not cache artwork
// across replaces) + timeline. Fetches the queue item directly rather than
// going through the DMAP encoder/rmd->metadata, which only carries the
// fields the legacy DAAP path needs.
static int
payload_make_nowplaying(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  // Deliberately NOT the sequence's payload_make_arg: this builder can run
  // asynchronously (rows after the first execute from response callbacks),
  // by which time the metadata object the sequence was dispatched with may
  // already have been purged. airplay_cur_metadata is always either NULL or
  // alive on this thread, and airplay_metadata_send() swaps it before
  // dispatching, so reading it at build time is both safe and freshest.
  struct output_metadata *metadata = airplay_cur_metadata;
  struct airplay_metadata *rmd;
  struct db_queue_item *queue_item;
  const uint8_t *artwork;
  size_t artwork_len;
  const char *artwork_mime;
  double duration_s;
  int ret;

  if (!session->mrp || !metadata)
    return 1; // Skip: receiver isn't gated into the MediaRemote path

  rmd = metadata->priv;

  queue_item = db_queue_fetch_byitemid(metadata->item_id);
  if (!queue_item)
    {
      // Skip rather than abort: a failed metadata lookup must never tear
      // down an otherwise healthy audio session over a cosmetic push.
      DPRINTF(E_LOG, L_AIRPLAY, "Could not fetch queue item for NowPlayingInfo\n");
      return 1;
    }

  duration_s = queue_item->song_length ? (queue_item->song_length / 1000.0) : 0.0;

  artwork = NULL;
  artwork_len = 0;
  artwork_mime = NULL;
  if (rmd && rmd->artwork)
    {
      // Same format -> content-type mapping as payload_make_send_artwork();
      // an unsupported/unknown format just omits artwork rather than
      // aborting the whole NowPlayingInfo push.
      switch (rmd->artwork_fmt)
	{
	  case ART_FMT_PNG:
	    artwork_mime = "image/png";
	    break;

	  case ART_FMT_JPEG:
	    artwork_mime = "image/jpeg";
	    break;

	  default:
	    DPRINTF(E_LOG, L_AIRPLAY, "Unsupported artwork format %d for NowPlayingInfo\n", rmd->artwork_fmt);
	    break;
	}

      if (artwork_mime)
	{
	  artwork = evbuffer_pullup(rmd->artwork, -1);
	  artwork_len = evbuffer_get_length(rmd->artwork);
	}
    }

  ret = airplay_mrp_nowplaying_make(req->output_buffer, session->mrp, queue_item->id,
      queue_item->title, queue_item->artist, queue_item->album,
      duration_s, session_mrp_elapsed_s(session, metadata), !session->mrp->paused,
      artwork, artwork_len, artwork_mime, false);

  free_queue_item(queue_item, 0);

  return ret;
}

// Builds the timeline-only ("update" mergePolicy) updateMRNowPlayingInfo
// body used for pause/resume: ElapsedTime/PlaybackRate/DefaultPlaybackRate/
// Timestamp only, no metadata or artwork keys (re-asserting those was
// observed to trigger a receiver re-render).
static int
payload_make_nowplaying_update(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  // See payload_make_nowplaying() for why this reads airplay_cur_metadata
  // rather than the sequence's payload_make_arg.
  struct output_metadata *metadata = airplay_cur_metadata;

  if (!session->mrp || !metadata)
    return 1;

  return airplay_mrp_nowplaying_make(req->output_buffer, session->mrp, 0,
      NULL, NULL, NULL, 0.0, session_mrp_elapsed_s(session, metadata), !session->mrp->paused,
      NULL, 0, NULL, true);
}

// Builds updateMRPlaybackState, deduplicated against the last value actually
// sent (mrp->last_playback_state starts at 0, which is not a valid state, so
// the first push of a session is always forced through).
static int
payload_make_playback_state(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  int state;

  if (!session->mrp)
    return 1;

  state = session->mrp->paused ? AIRPLAY_MRP_STATE_PAUSED : AIRPLAY_MRP_STATE_PLAYING;
  if (state == session->mrp->last_playback_state)
    return 1; // Skip: no change since the last push

  return airplay_mrp_playback_state_make(req->output_buffer, session->mrp, state);
}


/*
Audio formats

Bit 	Value 	Type
2 	0x4 	PCM/8000/16/1
3 	0x8 	PCM/8000/16/2
4 	0x10 	PCM/16000/16/1
5 	0x20 	PCM/16000/16/2
6 	0x40 	PCM/24000/16/1
7 	0x80 	PCM/24000/16/2
8 	0x100 	PCM/32000/16/1
9 	0x200 	PCM/32000/16/2
10 	0x400 	PCM/44100/16/1
11 	0x800 	PCM/44100/16/2
12 	0x1000 	PCM/44100/24/1
13 	0x2000 	PCM/44100/24/2
14 	0x4000 	PCM/48000/16/1
15 	0x8000 	PCM/48000/16/2
16 	0x10000 	PCM/48000/24/1
17 	0x20000 	PCM/48000/24/2
18 	0x40000 	ALAC/44100/16/2
19 	0x80000 	ALAC/44100/24/2
20 	0x100000 	ALAC/48000/16/2
21 	0x200000 	ALAC/48000/24/2
22 	0x400000 	AAC-LC/44100/2
23 	0x800000 	AAC-LC/48000/2
24 	0x1000000 	AAC-ELD/44100/2
25 	0x2000000 	AAC-ELD/48000/2
26 	0x4000000 	AAC-ELD/16000/1
27 	0x8000000 	AAC-ELD/24000/1
28 	0x10000000 	OPUS/16000/1
29 	0x20000000 	OPUS/24000/1
30 	0x40000000 	OPUS/48000/1
31 	0x80000000 	AAC-ELD/44100/1
32 	0x100000000 	AAC-ELD/48000/1
*/
static int
payload_make_setup_stream(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  plist_t streams;
  plist_t stream;
  uint8_t *data;
  size_t len;
  int ret;

  stream = plist_new_dict();

  if (session->buffered_mode)
    {
      // Compression type: 1 LPCM, 2 ALAC, 4 AAC-LC, 8 AAC-ELD. The ALAC 48k/24
      // profile (format 21) is ct=2, same as the realtime ALAC stream below;
      // the AAC-LC stereo profile (format 23) is ct=4.
      unsigned int buffered_ct = (session->buffered_format_id == AIRPLAY_FORMAT_ID_ALAC48K_24_STEREO) ? 2 : 4;

      wplist_dict_add_uint(stream, "audioFormat", AIRPLAY_BUFFERED_AUDIOFORMAT(session->buffered_format_id)); // 1 << format id, see comment on the #define
      wplist_dict_add_uint(stream, "audioFormatIndex", session->buffered_format_id);
      wplist_dict_add_string(stream, "audioMode", "default");
      wplist_dict_add_uint(stream, "ct", buffered_ct);
      wplist_dict_add_data(stream, "shk", session->shared_secret, AIRPLAY_AUDIO_KEY_LEN);
      wplist_dict_add_uint(stream, "spf", session->master_session->buffered_spf); // frames per packet
      wplist_dict_add_uint(stream, "type", AIRPLAY_BUFFERED_RTP_TYPE); // RTP type, 0x60 = 96 real time, 0x67 = 103 buffered

      // streamConnections tells the receiver how to key the buffered data
      // connection; streamConnectionKeyUseStreamEncryptionKey=true means "use
      // the shk key already handed over above" rather than some other key
      // exchange. Some receivers require this to be present even though the
      // effect is the same as the implicit default.
      plist_t stream_connections = plist_new_dict();
      plist_t stream_connection_rtp = plist_new_dict();
      wplist_dict_add_bool(stream_connection_rtp, "streamConnectionKeyUseStreamEncryptionKey", true);
      plist_dict_set_item(stream_connections, "streamConnectionTypeRTP", stream_connection_rtp);
      plist_dict_set_item(stream, "streamConnections", stream_connections);

      wplist_dict_add_bool(stream, "supportsDynamicStreamID", true);
      wplist_dict_add_string(stream, "clientID", "com.apple.Music");
      // A full signed 64-bit value is expected here, not the 32-bit session id
      wplist_dict_add_int(stream, "streamConnectionID", session->stream_connection_id);

      DPRINTF(E_DBG, L_AIRPLAY,
              "SETUP(stream) payload for '%s': audioFormat=%" PRIu64 ", audioFormatIndex=%u, ct=%u, spf=%u, type=%u (buffered), supportsDynamicStreamID=1, clientID=com.apple.Music, streamConnectionID=%" PRId64 ", streamConnections=RTP/useStreamEncryptionKey\n",
              session->devname, (uint64_t)AIRPLAY_BUFFERED_AUDIOFORMAT(session->buffered_format_id), (unsigned)session->buffered_format_id,
              buffered_ct, (unsigned)session->master_session->buffered_spf,
              (unsigned)AIRPLAY_BUFFERED_RTP_TYPE, session->stream_connection_id);
    }
  else
    {
      // latencyMin/latencyMax are expressed in samples at the session's own
      // sample rate (250ms/2000ms respectively), not a fixed 44.1k constant -
      // at the realtime default of 44100 these come out to the traditional
      // 11025/88200; a session subscribed at 48000 gets 12000/96000.
      uint32_t sample_rate = session->master_session->quality.sample_rate;
      uint32_t latency_min = 250 * sample_rate / 1000;
      uint32_t latency_max = 2000 * sample_rate / 1000;

      wplist_dict_add_uint(stream, "audioFormat", 262144); // 0x40000 ALAC/44100/16/2
      wplist_dict_add_string(stream, "audioMode", "default");
      wplist_dict_add_uint(stream, "controlPort", session->control_svc->port);
      wplist_dict_add_uint(stream, "ct", 2); // Compression type, 1 LPCM, 2 ALAC, 4 AAC-LC, 8 AAC-ELD
      wplist_dict_add_bool(stream, "isMedia", true); // ?
      wplist_dict_add_uint(stream, "latencyMax", latency_max); // TODO how do these latencys work?
      wplist_dict_add_uint(stream, "latencyMin", latency_min); // AIRPLAY_AUDIO_LATENCY_MS in samples, see comment in rtp_sync_packet_next()
      wplist_dict_add_data(stream, "shk", session->shared_secret, AIRPLAY_AUDIO_KEY_LEN);
      wplist_dict_add_uint(stream, "spf", AIRPLAY_SAMPLES_PER_PACKET); // frames per packet
      wplist_dict_add_uint(stream, "sr", AIRPLAY_QUALITY_SAMPLE_RATE_DEFAULT); // sample rate
      wplist_dict_add_uint(stream, "type", AIRPLAY_RTP_PAYLOADTYPE); // RTP type, 0x60 = 96 real time, 103 buffered
      wplist_dict_add_bool(stream, "supportsDynamicStreamID", false);
      wplist_dict_add_uint(stream, "streamConnectionID", session->session_id); // Hopefully fine since we have one stream per session

      DPRINTF(E_DBG, L_AIRPLAY,
              "SETUP(stream) payload for '%s': audioFormat=%u, controlPort=%u, latencyMin=%u, latencyMax=%u, spf=%u, sr=%u, type=%u (realtime), supportsDynamicStreamID=%u, streamConnectionID=%u\n",
              session->devname, 262144U, session->control_svc->port, latency_min, latency_max,
              AIRPLAY_SAMPLES_PER_PACKET, AIRPLAY_QUALITY_SAMPLE_RATE_DEFAULT,
              AIRPLAY_RTP_PAYLOADTYPE, 0U, session->session_id);
    }

  streams = plist_new_array();
  plist_array_append_item(streams, stream);

  root = plist_new_dict();
  plist_dict_set_item(root, "streams", streams);
  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

// Mysterious empty request, but iOS sends it
static int
payload_make_record(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  return 0;
}

// One timing peer of a SETPEERSX list. Our own entry also gets a ClockID,
// added by the caller.
static plist_t
setpeersx_peer_make(const char *id, plist_t addresses)
{
  plist_t peer;

  peer = plist_new_dict();
  wplist_dict_add_string(peer, "ID", id);
  wplist_dict_add_uint(peer, "DeviceType", 0);
  wplist_dict_add_bool(peer, "SupportsClockPortMatchingOverride", false);
  plist_dict_set_item(peer, "Addresses", addresses);

  return peer;
}

// A receiver's entry in a SETPEERSX list, under an ID made up for it
static plist_t
setpeersx_receiver_make(const char *address)
{
  plist_t addresses;
  char id[37];

  uuid_make(id);

  addresses = plist_new_array();
  plist_array_append_item(addresses, plist_new_string(address));

  return setpeersx_peer_make(id, addresses);
}

// Appends the receiver addresses of the OTHER members of this session's stereo
// pair to the SETPEERS array, or with extended set, an entry for each to the
// SETPEERSX array. Each member of a pair must know about its
// sibling so the two speakers form a PTP mesh and phase-lock to each other
// rather than only to our clock, which keeps their stereo image aligned.
// owntone drives a pair as one session per member (both live in
// airplay_sessions at once); siblings are matched by shared normalized device
// group id, which is equal for both members and NULL for ungrouped devices, so
// the ATV and solo devices are unaffected. Returns the number appended.
static int
setpeers_add_group_members(plist_t array, struct airplay_session *session, bool extended)
{
  struct output_device *device;
  struct output_device *other;
  struct airplay_session *s;
  const char *group_id;
  const char *other_group_id;
  int count = 0;

  device = outputs_device_get(session->device_id);
  if (!device)
    return 0;

  group_id = outputs_device_group_id(device);
  if (!group_id)
    return 0; // Not part of a stereo pair

  for (s = airplay_sessions; s; s = s->next)
    {
      if (s == session || !s->address)
	continue;

      other = outputs_device_get(s->device_id);
      if (!other)
	continue;

      other_group_id = outputs_device_group_id(other);
      if (!other_group_id || strcmp(other_group_id, group_id) != 0)
	continue; // Different pair, or not grouped

      if (extended)
	plist_array_append_item(array, setpeersx_receiver_make(s->address));
      else
	plist_array_append_item(array, plist_new_string(s->address));
      count++;
    }

  return count;
}

static bool
setpeersx_refused_get(uint64_t device_id)
{
  int i;

  for (i = 0; i < airplay_setpeersx_refused_count; i++)
    {
      if (airplay_setpeersx_refused[i] == device_id)
	return true;
    }

  return false;
}

static void
setpeersx_refused_set(uint64_t device_id)
{
  if (setpeersx_refused_get(device_id) || airplay_setpeersx_refused_count >= AIRPLAY_SETPEERSX_REFUSED_MAX)
    return;

  airplay_setpeersx_refused[airplay_setpeersx_refused_count] = device_id;
  airplay_setpeersx_refused_count++;
}

// Apple receivers on current firmware ignore our clock after a bare SETPEERS
// and keep announcing their own; they take ours from SETPEERSX, the form
// Apple's own senders use. A receiver says whether it takes it with features
// bit 52 (SupportsSetPeersExtendedMessage). The airplay_setpeers setting
// decides who gets it: "auto" (receivers that advertise the bit), "all"
// (every receiver that uses PTP) or "off" (none). A receiver that has refused
// it is sent SETPEERS. Read on every start, so a change applies to the next
// session. Sets *why to the reason when SETPEERSX is not wanted.
static bool
setpeersx_wanted(struct airplay_session *session, const char **why)
{
  char value[16];

  if (setpeersx_refused_get(session->device_id))
    {
      *why = "it refused SETPEERSX earlier";
      return false;
    }

  config_get_str_copy("airplay_setpeers", "auto", value, sizeof(value));

  if (strcmp(value, "all") == 0)
    return true;

  if (strcmp(value, "off") == 0)
    {
      *why = "airplay_setpeers is off";
      return false;
    }

  if (strcmp(value, "auto") != 0)
    DPRINTF(E_WARN, L_AIRPLAY, "Unknown airplay_setpeers '%s', using 'auto'\n", value);

  if (!session->supports_setpeersx)
    {
      *why = "it does not advertise SETPEERSX support";
      return false;
    }

  return true;
}

// Sent instead of SETPEERS when setpeersx_wanted() says so (see
// response_handler_setpeersx() for a refusal). The list has our own entry,
// with the ID, clock and addresses of our SETUP timingPeerInfo, then the
// receiver's and, on a stereo pair, the other member's.
static int
payload_make_setpeersx(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  plist_t addresses;
  plist_t peer;
  const char *why = NULL;
  uint8_t *data;
  size_t len;
  int ret;
  int peers;

  if (!session->use_ptp)
    return 1; // Skip to next request

  if (!setpeersx_wanted(session, &why))
    {
      session->setpeersx_skipped_why = why;
      return 1; // SETPEERS is sent instead
    }

  addresses = plist_new_array();
  if (session->local_v4_address)
    plist_array_append_item(addresses, plist_new_string(session->local_v4_address));
  if (session->local_v6_address)
    plist_array_append_item(addresses, plist_new_string(session->local_v6_address));

  peer = setpeersx_peer_make(airplay_ptp_clock_uuid, addresses);
  wplist_dict_add_int(peer, "ClockID", (int64_t)ptpd_clock_id_get()); // Signed, as in SETUP

  root = plist_new_array();
  plist_array_append_item(root, peer);
  plist_array_append_item(root, setpeersx_receiver_make(session->address));

  peers = setpeers_add_group_members(root, session, true);
  if (peers > 0)
    DPRINTF(E_INFO, L_AIRPLAY, "SETPEERSX for '%s': added %d stereo-pair peer(s) for cross-clock sync\n",
            session->devname, peers);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  DPRINTF(E_INFO, L_AIRPLAY, "Sending SETPEERSX to '%s'\n", session->devname);
  session->setpeers_sent = "SETPEERSX";

  return 0;
}

static int
payload_make_setpeers(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  uint8_t *data;
  size_t len;
  int ret;
  int peers;

  if (!session->use_ptp)
    return 1; // Skip to next request

  if (session->setpeersx_accepted)
    return 1; // The receiver has its peers from SETPEERSX

  plist_t root;

  root = plist_new_array();

  // The PTP timing-peer list: the receiver's own address first, then ours.
  // Some receivers appear to need their own address in
  // this list to fully join the timing group and render, so include it.
  plist_array_append_item(root, plist_new_string(session->address));
  if (session->local_v4_address)
    plist_array_append_item(root, plist_new_string(session->local_v4_address));
  if (session->local_v6_address)
    plist_array_append_item(root, plist_new_string(session->local_v6_address));

  // On a stereo pair, also list the other member(s) so the two speakers form
  // a PTP mesh and phase-align to each other, not only to us.
  peers = setpeers_add_group_members(root, session, false);
  if (peers > 0)
    DPRINTF(E_INFO, L_AIRPLAY, "SETPEERS for '%s': added %d stereo-pair peer address(es) for cross-clock sync\n",
            session->devname, peers);

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  DPRINTF(E_INFO, L_AIRPLAY, "Sending SETPEERS to '%s' (%s)\n", session->devname,
          session->setpeersx_skipped_why ? session->setpeersx_skipped_why : "SETPEERSX not sent");
  session->setpeers_sent = "SETPEERS";

  return 0;
}

// The keys an iPhone adds to its session SETUP to describe itself as a sender.
// senderSupportsRelay is the one that says the sender takes commands from the
// receiver; the others are sent with it as an iPhone does, with the iPhone's
// values. sourceVersion is the AirPlay version from our User-Agent, when it
// has one. Only for a speaker with remote_commands set.
//
// A receiver that gets the now-playing channel gets senderSupportsRelay and
// isMultiSelectAirPlay: without them iOS (Home, Control Center) does not find
// our playback on a HomePod or control it, although the HomePod takes the
// now-playing messages. The members of a stereo pair then advertise the group
// we give them instead of their pair's, so a pair's members share one group
// UUID (see session_group_uuid_set) and the outputs keep the pair's last
// leader while they advertise it. The HomePods behind an Apple TV get
// senderSupportsRelay alone, as they must go on advertising the Apple TV's
// group.
static void
setup_sender_keys_add(plist_t root, struct airplay_session *session)
{
  const char *ua_prefix = "AirPlay/";

  if (!session->remote_commands)
    {
      if (session->mrp)
	{
	  wplist_dict_add_bool(root, "senderSupportsRelay", true);
	  if (!session->tv_proxy_member)
	    wplist_dict_add_bool(root, "isMultiSelectAirPlay", true);
	}
      return;
    }

  wplist_dict_add_bool(root, "senderSupportsRelay", true);
  wplist_dict_add_bool(root, "isMultiSelectAirPlay", true);
  wplist_dict_add_bool(root, "statsCollectionEnabled", false);
  wplist_dict_add_string(root, "model", "iPhone14,2");
  wplist_dict_add_string(root, "osName", "iPhone OS");
  wplist_dict_add_string(root, "osVersion", "26.5");
  wplist_dict_add_string(root, "osBuildVersion", "23F77");

  if (airplay_user_agent && strncmp(airplay_user_agent, ua_prefix, strlen(ua_prefix)) == 0)
    wplist_dict_add_string(root, "sourceVersion", airplay_user_agent + strlen(ua_prefix));
}

// For the SETUP debug lines: which sender keys setup_sender_keys_add() added
static const char *
setup_sender_keys_desc(struct airplay_session *session)
{
  if (session->remote_commands)
    return "all";

  if (!session->mrp)
    return "none";

  return session->tv_proxy_member ? "relay only" : "relay, multi-select";
}

static int
payload_make_setup_session_ntp(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  char device_id_colon[24];
  uint8_t *data;
  size_t len;
  int ret;

  device_id_colon_make(device_id_colon, sizeof(device_id_colon), airplay_device_id);

  root = plist_new_dict();
  wplist_dict_add_string(root, "deviceID", device_id_colon);
  wplist_dict_add_string(root, "sessionUUID", session->session_uuid);
  wplist_dict_add_uint(root, "timingPort", session->timing_svc->port);
  wplist_dict_add_string(root, "timingProtocol", "NTP"); // If set to "None" then an ATV4 will not respond to stream SETUP request
  setup_sender_keys_add(root, session);

  DPRINTF(E_DBG, L_AIRPLAY,
          "SETUP(session/NTP) payload for '%s': deviceID=%s, sessionUUID=%s, timingPort=%u, timingProtocol=NTP, sender keys %s\n",
          session->devname, device_id_colon, session->session_uuid, session->timing_svc->port,
          setup_sender_keys_desc(session));

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

static int
payload_make_setup_session_ptp(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  plist_t root;
  plist_t addresses;
  plist_t timingpeerinfo;
  plist_t timingpeerlist;
  char device_id_colon[24];
  uint8_t *data;
  size_t len;
  int ret;

  device_id_colon_make(device_id_colon, sizeof(device_id_colon), airplay_device_id);

  addresses = plist_new_array();
  if (session->local_v4_address)
    plist_array_append_item(addresses, plist_new_string(session->local_v4_address));
  if (session->local_v6_address)
    plist_array_append_item(addresses, plist_new_string(session->local_v6_address));

  timingpeerinfo = plist_new_dict();
  wplist_dict_add_string(timingpeerinfo, "ID", airplay_ptp_clock_uuid); // iOS sends a UUID, but where does it come from?
  wplist_dict_add_uint(timingpeerinfo, "DeviceType", 0);
  wplist_dict_add_int(timingpeerinfo, "ClockID", (int64_t)ptpd_clock_id_get()); // ClockID in plist is signed, so e.g. 0xf842885f71750008 -> -557733460333756408
  // iOS sends true; only set for buffered sessions to keep the realtime
  // path byte-identical to the existing behavior.
  wplist_dict_add_bool(timingpeerinfo, "SupportsClockPortMatchingOverride", session->buffered_mode);
  plist_dict_set_item(timingpeerinfo, "Addresses", addresses);

  timingpeerlist = plist_new_array();
  plist_array_append_item(timingpeerlist, plist_copy(timingpeerinfo));

  root = plist_new_dict();
  wplist_dict_add_string(root, "name", airplay_client_name);
  wplist_dict_add_string(root, "deviceID", device_id_colon);
  wplist_dict_add_string(root, "sessionUUID", session->session_uuid);
  wplist_dict_add_string(root, "timingProtocol", "PTP"); // If set to "None" then an ATV4 will not respond to stream SETUP request
  wplist_dict_add_string(root, "macAddress", session->local_mac_address);

  wplist_dict_add_string(root, "groupUUID", session->group_uuid);
  wplist_dict_add_bool(root, "groupContainsGroupLeader", session->group_contains_leader); // Always false: group_uuid is always a generated per-session UUID

  plist_dict_set_item(root, "timingPeerInfo", timingpeerinfo);
  plist_dict_set_item(root, "timingPeerList", timingpeerlist);

  setup_sender_keys_add(root, session);

  DPRINTF(E_DBG, L_AIRPLAY,
          "SETUP(session/PTP) payload for '%s': deviceID=%s, sessionUUID=%s, timingProtocol=PTP, macAddress=%s, groupUUID=%s, groupContainsGroupLeader=%u, sender keys %s\n",
          session->devname, device_id_colon, session->session_uuid,
          session->local_mac_address, session->group_uuid, (unsigned)session->group_contains_leader,
          setup_sender_keys_desc(session));

  ret = wplist_to_bin(&data, &len, root);
  plist_free(root);

  if (ret < 0)
    return -1;

  evbuffer_add(req->output_buffer, data, len);
  free(data);

  return 0;
}

static int
payload_make_setup_session(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  if (!session->use_ptp)
    return payload_make_setup_session_ntp(req, session, arg);

  return payload_make_setup_session_ptp(req, session, arg);
}

/*
The purpose of auth-setup is to authenticate the device and to exchange keys
for encryption. We don't do that, but some AirPlay 2 speakers (Sonos beam,
Airport Express fw 7.8) require this step anyway, otherwise we get a 403 to
our ANNOUNCE. So we do it with a flag for no encryption, and without actually
authenticating the device.

What we send is a single byte with the no-encryption flag (0x01) followed by a
fixed Curve25519 public key. We don't use a private key, so no keys are
exchanged, and we don't read or check the device's reply. No authentication or
encryption takes place.
This is currently compiled out (AIRPLAY_USE_AUTH_SETUP is 0).
*/

#if AIRPLAY_USE_AUTH_SETUP
static int
payload_make_auth_setup(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  if (!session->supports_auth_setup)
    return 1; // skip this request

  // Flag for no encryption. 0x10 may mean encryption.
  evbuffer_add(req->output_buffer, "\x01", 1);

  evbuffer_add(req->output_buffer, airplay_auth_setup_pubkey, sizeof(airplay_auth_setup_pubkey) - 1);

  return 0;
}
#endif

/* airplay2-receiver says this about X-Apple-HKP:
 Values 0,2,3,4,6 seen.
 0 = Unauth. When Ft48TransientPairing and Ft43SystemPairing are absent
 2 = (pair-setup complete, pair-verify starts)
 3 = SystemPairing (with Ft43SystemPairing)
 4 = Transient
 6 = HomeKit
 7 = HomeKit (administration)
 */
static int
payload_make_pin_start(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  DPRINTF(E_LOG, L_AIRPLAY, "Starting device pairing for '%s', go to the web interface and enter PIN\n", session->devname);

  if (session->pair_type == PAIR_CLIENT_HOMEKIT_NORMAL)
    evrtsp_add_header(req->output_headers, "X-Apple-HKP", "3");
  else if (session->pair_type == PAIR_CLIENT_HOMEKIT_TRANSIENT)
    evrtsp_add_header(req->output_headers, "X-Apple-HKP", "4");

  return 0;
}

static void
pair_headers_add(struct evrtsp_request *req, struct airplay_session *session)
{
  // Required!!
  if (session->pair_type == PAIR_CLIENT_HOMEKIT_NORMAL)
    evrtsp_add_header(req->output_headers, "X-Apple-HKP", "3");
  else if (session->pair_type == PAIR_CLIENT_HOMEKIT_TRANSIENT)
    evrtsp_add_header(req->output_headers, "X-Apple-HKP", "4");
}

static int
payload_make_pair_generic(int step, struct evrtsp_request *req, struct airplay_session *session)
{
  uint8_t *body;
  size_t len;
  const char *errmsg;
  uint64_t start_ms;

  start_ms = monotonic_ms();

  switch (step)
    {
      case 1:
	body    = pair_setup_request1(&len, session->pair_setup_ctx);
	errmsg  = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 2:
	body    = pair_setup_request2(&len, session->pair_setup_ctx);
	errmsg  = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 3:
	body    = pair_setup_request3(&len, session->pair_setup_ctx);
	errmsg  = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 4:
	body    = pair_verify_request1(&len, session->pair_verify_ctx);
	errmsg  = pair_verify_errmsg(session->pair_verify_ctx);
	break;
      case 5:
	body    = pair_verify_request2(&len, session->pair_verify_ctx);
	errmsg  = pair_verify_errmsg(session->pair_verify_ctx);
	break;
      default:
	body    = NULL;
	errmsg  = "Bug! Bad step number";
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Verification step %d request for '%s' built in %u ms\n", step, session->devname, (unsigned int)(monotonic_ms() - start_ms));

  if (!body)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Verification step %d request error: %s\n", step, errmsg);
      return -1;
    }

  evbuffer_add(req->output_buffer, body, len);
  free(body);

  pair_headers_add(req, session);

  return 0;
}

static int
payload_make_pair_setup1(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  const char *pin = arg;
  char device_id_hex[16 + 1];

  if (!pin && session->password)
    pin = session->password; // For password based authentication

  if (pin)
    session->pair_type = PAIR_CLIENT_HOMEKIT_NORMAL;

  snprintf(device_id_hex, sizeof(device_id_hex), "%016" PRIX64, airplay_device_id);

  session->pair_setup_ctx = pair_setup_new(session->pair_type, pin, NULL, NULL, device_id_hex);
  if (!session->pair_setup_ctx)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Out of memory for verification setup context\n");
      return -1;
    }

  // Only PIN/password pairing means the user has something to enter. Transient
  // pairing must not enter AUTH state: HomePods sporadically reject transient
  // pair-setup right after a TEARDOWN, and if the session is in AUTH state that
  // soft failure is reported as OUTPUT_STATE_PASSWORD, making clients prompt
  // for a PIN that does not exist.
  if (session->pair_type == PAIR_CLIENT_HOMEKIT_NORMAL)
    session->state = AIRPLAY_STATE_AUTH;

  return payload_make_pair_generic(1, req, session);
}

static int
payload_make_pair_setup2(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  // Built while the sequence was suspended, see pair_job_run()
  if (!session->pair_setup_body)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Bug! No prepared pair setup 2 body for '%s'\n", session->devname);
      return -1;
    }

  evbuffer_add(req->output_buffer, session->pair_setup_body, session->pair_setup_body_len);
  free(session->pair_setup_body);
  session->pair_setup_body = NULL;

  pair_headers_add(req, session);

  return 0;
}

static int
payload_make_pair_setup3(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  return payload_make_pair_generic(3, req, session);
}

static int
payload_make_pair_verify1(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  struct output_device *device;
  char device_id_hex[16 + 1];

  device = outputs_device_get(session->device_id);
  if (!device)
    return -1;

  snprintf(device_id_hex, sizeof(device_id_hex), "%016" PRIX64, airplay_device_id);

  session->pair_verify_ctx = pair_verify_new(session->pair_type, device->auth_key, NULL, NULL, device_id_hex);
  if (!session->pair_verify_ctx)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Couldn't create verification verify context (invalid auth key?)\n");
      return -1;
    }

  return payload_make_pair_generic(4, req, session);
}

static int
payload_make_pair_verify2(struct evrtsp_request *req, struct airplay_session *session, void *arg)
{
  return payload_make_pair_generic(5, req, session);
}


/* ------------------------------ Session startup --------------------------- */

static void
start_failure(struct airplay_session *session)
{
  struct output_device *device;

  device = outputs_device_get(session->device_id);
  if (!device)
    {
      session_failure(session);
      return;
    }

  // If our key was incorrect, or the device reset its pairings, then this
  // function was called because the encrypted request (SETUP) timed out.
  //
  // But not every start failure is an auth failure. If the receiver answered
  // us and we simply could not use the answer, the keys are fine and throwing
  // them away is actively harmful: the device drops to requires_auth and the
  // user is sent chasing PIN prompts on a speaker that was never unpaired.
  // Only clear the keys when the failure could plausibly BE an auth failure.
  if (session->start_cancelled)
    {
      DPRINTF(E_INFO, L_AIRPLAY, "Keeping '%s' pairing keys: its start was cancelled\n", session->devname);
    }
  else if (device->auth_key && !session->protocol_error)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Clearing '%s' pairing keys, you need to pair again\n", session->devname);

      free(device->auth_key);
      device->auth_key = NULL;
      device->requires_auth = 1;
    }
  else if (session->protocol_error)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Keeping '%s' pairing keys: the device answered, we could not use the reply\n", session->devname);
    }

  session_failure(session);
}

// The data connection the receiver offered in its SETUP answer has an outcome.
// The start sequence was parked waiting for it; it goes on to the next request,
// or ends the way a failed SETUP ends it. A data port that does not answer is
// not an authentication failure, so the pairing keys are kept.
static void
buffered_connect_cb(void *arg, bool connected)
{
  struct airplay_session *session = arg;

  if (connected)
    {
      sequence_resume(session, true);
      return;
    }

  DPRINTF(E_LOG, L_AIRPLAY, "Could not connect to the data port of '%s', ending the session\n", session->devname);
  session->protocol_error = true;
  sequence_resume(session, false); // May free the session, no use of it after this
}

static void
start_retry_impl(struct airplay_session *session, enum airplay_seq_type seq_type)
{
  struct output_device *device;
  int callback_id = session->callback_id;

  device = outputs_device_get(session->device_id);
  if (!device)
    {
      session_failure(session);
      return;
    }

  // A start that is no longer wanted is not tried again, on any address
  if (session->start_cancelled)
    {
      session_failure(session);
      return;
    }

  // Some devices don't seem to work with ipv6, so if the error wasn't a hard
  // failure (bad password) we fall back to ipv4 and flag device as bad for ipv6.
  // Only do this one-shot fallback when this was an ipv6 attempt that can
  // actually fall back to a distinct ipv4 endpoint. v6_disabled is sticky
  // (survives session recreation and mDNS re-advertisement), so the fallback is
  // strictly one-shot per device and can never spin.
  if (session->family == AF_INET6 && !(session->state & AIRPLAY_STATE_F_FAILED)
      && !device->v6_disabled && device->v4_address)
    {
      // This flag is permanent and will not be overwritten by mdns advertisements
      device->v6_disabled = 1;

      // Drop session, try again with ipv4
      session_cleanup(session);
      if (seq_type == AIRPLAY_SEQ_PROBE)
        airplay_device_probe(device, callback_id);
      else
        airplay_device_start(device, callback_id);
      return;
    }

  // Anything else, a hard failure (a bad password) or a soft one (connection
  // refused, GET /info negative, a timeout, a transient pair-setup rejected),
  // is reported at once, and the player decides whether to try again
  session_failure(session);
}

static void
start_retry(struct airplay_session *session)
{
  start_retry_impl(session, AIRPLAY_SEQ_START);
}

static void
probe_retry(struct airplay_session *session)
{
  start_retry_impl(session, AIRPLAY_SEQ_PROBE);
}


/* ---------------------------- RTSP response handlers ---------------------- */

static enum airplay_seq_type
response_handler_pin_start(struct evrtsp_request *req, struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_AUTH;

  return AIRPLAY_SEQ_CONTINUE; // TODO before we reported failure since device is locked
}

static enum airplay_seq_type
response_handler_record(struct evrtsp_request *req, struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_RECORD;

  return AIRPLAY_SEQ_CONTINUE;
}

static enum airplay_seq_type
response_handler_setup_stream(struct evrtsp_request *req, struct airplay_session *session)
{
  plist_t response;
  plist_t streams;
  plist_t stream;
  plist_t stream_connections;
  plist_t stream_connection_rtp;
  plist_t item;
  uint64_t uintval;
  int flags;
  int sndbuf;
  unsigned rate;
  int ret;

  DPRINTF(E_INFO, L_AIRPLAY, "Setting up AirPlay session %u to %s [transport: AirPlay 2, intended: %s]\n",
          session->session_id, session->address,
          session->wants_buffered_kind != AIRPLAY_BUFFERED_KIND_NONE ? "buffered" : "realtime");

  ret = wplist_from_evbuf(&response, req->input_buffer);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not parse plist from '%s'\n", session->devname);
      return AIRPLAY_SEQ_ABORT;
    }

  streams = plist_dict_get_item(response, "streams");
  if (!streams)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not find streams item in response from '%s'\n", session->devname);
      goto error;
    }

  stream = plist_array_get_item(streams, 0);
  if (!stream)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not find stream item in response from '%s'\n", session->devname);
      goto error;
    }

  item = plist_dict_get_item(stream, "controlPort");
  if (item)
    {
      plist_get_uint_val(item, &uintval);
      session->control_port = uintval;
    }

  if (session->buffered_mode)
    {
      // A receiver that honours the streamConnections dict we sent in
      // SETUP(stream) answers in kind: the data port comes back as
      // streamConnections.streamConnectionTypeRTP.streamConnectionKeyPort
      // rather than as a flat dataPort. Prefer that, and fall back to
      // dataPort for receivers that ignore streamConnections.
      stream_connections = plist_dict_get_item(stream, "streamConnections");
      if (stream_connections)
	{
	  stream_connection_rtp = plist_dict_get_item(stream_connections, "streamConnectionTypeRTP");
	  if (stream_connection_rtp)
	    {
	      item = plist_dict_get_item(stream_connection_rtp, "streamConnectionKeyPort");
	      if (item)
		{
		  plist_get_uint_val(item, &uintval);
		  session->buffered_data_port = uintval;
		  DPRINTF(E_DBG, L_AIRPLAY, "Buffered data port from streamConnections for '%s': %u\n",
		          session->devname, session->buffered_data_port);
		}
	    }
	}

      if (session->buffered_data_port == 0)
	{
	  item = plist_dict_get_item(stream, "dataPort");
	  if (item)
	    {
	      plist_get_uint_val(item, &uintval);
	      session->buffered_data_port = uintval;
	    }
	}

      if (session->buffered_data_port == 0)
	{
	  // A missing data port means the receiver answered but we cannot use
	  // the reply; this is not an auth failure, so pairing keys are kept
	  // (see session->protocol_error and start_failure()).
	  session->protocol_error = true;
	  DPRINTF(E_LOG, L_AIRPLAY, "Missing data port in buffered SETUP reply from '%s'\n", session->devname);
	  goto error;
	}

      DPRINTF(E_DBG, L_AIRPLAY, "Negotiated buffered streaming session; ports d=%u c=%u e=%u\n", session->buffered_data_port, session->control_port, session->events_port);

      // The data connection is made on the event loop, and the start waits
      // for it there: the next request leaves once the receiver has accepted
      // the connection, as it always has, and nothing here waits for the
      // receiver.
      ret = airplay_buffered_start(&session->buffered, evbase_player, session->devname, session->address, session->buffered_data_port,
                                    session->shared_secret, session->shared_secret_len, session->buffered_format_id << 24,
                                    buffered_connect_cb, session);
      if (ret < 0)
	{
	  // The receiver answered, our socket did not; the keys are fine
	  session->protocol_error = true;
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not start the data connection to '%s'\n", session->devname);
	  goto error;
	}

      // What the stream may hold: a backlog of two leads at the format's rate,
      // and about a quarter of a second unsent in the kernel
      rate = airplay_format_bytes_per_ms(session->buffered_format_id);
      airplay_buffered_limits_set(session->buffered,
                                  airplay_backlog_cap_bytes((uint32_t)outputs_buffer_duration_ms_get(), rate),
                                  airplay_notsent_lowat(rate));

      session->state = AIRPLAY_STATE_SETUP;

      plist_free(response);
      return AIRPLAY_SEQ_SUSPEND;
    }
  else
    {
      item = plist_dict_get_item(stream, "dataPort");
      if (item)
	{
	  plist_get_uint_val(item, &uintval);
	  session->data_port = uintval;
	}

      if (session->data_port == 0 || session->control_port == 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Missing port number in reply from '%s' (d=%u, c=%u)\n", session->devname, session->data_port, session->control_port);
	  goto error;
	}

      DPRINTF(E_DBG, L_AIRPLAY, "Negotiated UDP streaming session; ports d=%u c=%u e=%u\n", session->data_port, session->control_port, session->events_port);

      session->server_fd = net_connect(session->address, session->data_port, SOCK_DGRAM, "AirPlay data");
      if (session->server_fd < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not connect to data port of '%s'\n", session->devname);
	  goto error;
	}

      // net_connect() leaves the socket blocking, but a blocking send would
      // hold up the player thread whenever the network link is stalled
      flags = fcntl(session->server_fd, F_GETFL, 0);
      if (flags < 0 || fcntl(session->server_fd, F_SETFL, flags | O_NONBLOCK) < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not set data socket of '%s' non-blocking: %s\n", session->devname, strerror(errno));
	  goto error;
	}

      // Room for the burst of packets sent when the player catches up after a
      // delay, so that the burst is not dropped here. Best effort: the kernel
      // caps the size, and a smaller queue only means dropping sooner.
      sndbuf = AIRPLAY_DATA_SNDBUF_SIZE;
      setsockopt(session->server_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    }

  session->state = AIRPLAY_STATE_SETUP;

  plist_free(response);
  return AIRPLAY_SEQ_CONTINUE;

 error:
  plist_free(response);
  return AIRPLAY_SEQ_ABORT;
}

static enum airplay_seq_type
response_handler_volume_start(struct evrtsp_request *req, struct airplay_session *session)
{
  int ret;

  ret = airplay_metadata_startup_send(session);
  if (ret < 0)
    return AIRPLAY_SEQ_ABORT;

  return AIRPLAY_SEQ_CONTINUE;
}

static int
handle_timingpeerinfo(uint32_t *slave_id, plist_t response, const char *local_v4_address, const char *local_v6_address)
{
  int family = local_v6_address ? AF_INET6 : AF_INET;
  plist_t item;
  plist_t peer_addresses;
  plist_t peer_address;
  const char *ptr;
  union net_sockaddr naddr;
  char peer_straddress[128];
  char ifname[32];
  char *response_str;
  int ret;
  int i;

  item = plist_dict_get_item(response, "timingPeerInfo");
  if (!item)
    goto error;

  peer_addresses = plist_dict_get_item(item, "Addresses");
  if (!peer_addresses)
    goto error;

  // Walk through addresses to get one from the right family
  for (i = 0; (peer_address = plist_array_get_item(peer_addresses, i)); i++)
    {
      ptr = plist_get_string_ptr(peer_address, NULL);
      if (!ptr)
	continue;

      DPRINTF(E_SPAM, L_AIRPLAY, "Checking timing peer '%s'\n", ptr);

      // If address is ipv6 and ipv6 is not enabled, this will return -1
      ret = net_sockaddr_get(&naddr, ptr, 0);
      if (ret < 0 || naddr.sa.sa_family != family)
	continue;

      // Append %ifname to a link-local (fe80) ipv6 address, because libairptpd
      // needs it to send there. Any other address is used as it is, since the
      // address lookup refuses a scope on an address that is not link-local.
      if (family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&naddr.sin6.sin6_addr))
	{
	  if (net_if_get(ifname, sizeof(ifname), local_v6_address) < 0)
	    continue;

	  snprintf(peer_straddress, sizeof(peer_straddress), "%s%%%s", ptr, ifname);
	}
      else
	snprintf(peer_straddress, sizeof(peer_straddress), "%s", ptr);

      // Just add the first good address
      ret = ptpd_slave_add(slave_id, peer_straddress);
      if (ret == 0)
	return 0;

      DPRINTF(E_WARN, L_AIRPLAY, "Could not add timing peer '%s' (%s), trying the next address\n", peer_straddress, ptpd_errmsg_get());
    }

 error:
  response_str = wplist_to_xml(response);
  DPRINTF(E_LOG, L_AIRPLAY, "Error reading speaker's timing peer info (%s, %s):\n%s\n", local_v4_address, local_v6_address, response_str);
  free(response_str);
  return -1;
}

static enum airplay_seq_type
response_handler_setup_session(struct evrtsp_request *req, struct airplay_session *session)
{
  struct timeval ptp_report_tv = { AIRPLAY_PTP_REPORT_DELAY_SEC, 0 };
  plist_t response;
  plist_t item;
  uint64_t uintval;
  struct output_device *row;
  int ret;
  if (req->response_code == RTSP_UNAUTHORIZED)
    {
      if (session->req_has_auth)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Bad or missing password for device '%s' (%s)\n", session->devname, session->address);
	  return AIRPLAY_SEQ_ABORT;
	}

      // We haven't tried authenticating yet, so save realm and nonce from the
      // received WWW-Authenticate header and trigger a re-run with auth header
      ret = auth_header_parse(session, req);
      if (ret < 0)
	return AIRPLAY_SEQ_ABORT;

      return AIRPLAY_SEQ_START_PLAYBACK;
    }
  else if (req->response_code != RTSP_OK)
    {
      DPRINTF(E_WARN, L_AIRPLAY, "Unexpected reply to SETUP (session) from '%s'\n", session->devname);
      return AIRPLAY_SEQ_ABORT;
    }

  ret = wplist_from_evbuf(&response, req->input_buffer);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not parse plist from '%s'\n", session->devname);
      return AIRPLAY_SEQ_ABORT;
    }

  item = plist_dict_get_item(response, "eventPort");
  if (item)
    {
      plist_get_uint_val(item, &uintval);
      session->events_port = uintval;
    }

  if (session->events_port == 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "SETUP reply is missing event port\n");
      goto error;
    }

  // Reverse connection, used to receive playback events from device. It is made
  // by the events thread, nothing here waits for it
  // A command is reported under the output row that stands for the device, which
  // is not the device itself for a hidden HomePod or the second speaker of a pair
  row = outputs_device_get(session->device_id);
  row = row ? outputs_device_row(row) : NULL;
  ret = airplay_events_listen(session->devname, session->device_id, row ? row->id : session->device_id,
                              row ? outputs_device_display_name(row) : session->devname, session->address, session->events_port, session->shared_secret, session->shared_secret_len);
  if (ret < 0)
    {
      DPRINTF(E_WARN, L_AIRPLAY, "Could not hand over the events connection to '%s' (port %u), proceeding anyway\n", session->devname, session->events_port);
    }

  if (session->use_ptp)
    {
      ret = handle_timingpeerinfo(&session->ptpd_slave_id, response, session->local_v4_address, session->local_v6_address);
      if (ret < 0)
	goto error;

      session->ptpd_peer_added_ms = monotonic_ms();

      evtimer_add(session->ptp_report_ev, &ptp_report_tv);
    }

  plist_free(response);
  return AIRPLAY_SEQ_CONTINUE;

 error:
  plist_free(response);
  return AIRPLAY_SEQ_ABORT;
}

// Runs with proceed_on_rtsp_not_ok, so a refusal never ends the start. A
// receiver that refuses SETPEERSX, with an RTSP error or a nonzero status in
// its answer, is remembered and sent SETPEERS from then on, starting with the
// SETPEERS row that follows this one. A receiver that accepts it is not sent
// SETPEERS.
static enum airplay_seq_type
response_handler_setpeersx(struct evrtsp_request *req, struct airplay_session *session)
{
  plist_t response = NULL;
  plist_t item;
  int64_t inband_status = 0;

  if (evbuffer_get_length(req->input_buffer) > 0 && wplist_from_evbuf(&response, req->input_buffer) == 0)
    {
      item = (plist_get_node_type(response) == PLIST_DICT) ? plist_dict_get_item(response, "status") : NULL;
      if (item)
	plist_get_int_val(item, &inband_status);
      plist_free(response);
    }

  if (req->response_code == RTSP_OK && inband_status == 0)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "SETPEERSX accepted by '%s'\n", session->devname);
      session->setpeersx_accepted = true;
      return AIRPLAY_SEQ_CONTINUE;
    }

  if (req->response_code != RTSP_OK)
    DPRINTF(E_WARN, L_AIRPLAY, "'%s' refused SETPEERSX (status %d), using SETPEERS\n", session->devname, req->response_code);
  else
    DPRINTF(E_WARN, L_AIRPLAY, "'%s' refused SETPEERSX (status %d, in-band %" PRIi64 "), using SETPEERS\n", session->devname, req->response_code, inband_status);

  setpeersx_refused_set(session->device_id);
  session->setpeersx_skipped_why = "it refused SETPEERSX";

  return AIRPLAY_SEQ_CONTINUE;
}

static enum airplay_seq_type
response_handler_flush(struct evrtsp_request *req, struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_CONNECTED;
  return AIRPLAY_SEQ_CONTINUE;
}

// A FLUSHBUFFERED invalidates the receiver's anchor, so a fresh
// SETRATEANCHORTIME must be sent before playback resumes; the flush event puts
// the anchor back to pending and airplay_write() sends it on the next
// CONNECTED->STREAMING transition.
static enum airplay_seq_type
response_handler_flush_buffered(struct evrtsp_request *req, struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_CONNECTED;
  anchor_event(session, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  return AIRPLAY_SEQ_CONTINUE;
}

static bool
master_session_has_confirmed_anchor(struct airplay_master_session *ams)
{
  struct airplay_session *session;

  for (session = airplay_sessions; session; session = session->next)
    {
      if (session_is_live_buffered(session, ams) && session->anchor_state == ANCHOR_CONFIRMED)
	return true;
    }

  return false;
}

// Number of sessions other than the given one that hold the master session's
// shared rtptime-to-network-time line: connected or streaming buffered
// sessions whose anchor on it is confirmed or still awaiting the receiver's
// answer. A session that is gone, failed or torn down holds nothing.
static int
master_session_anchor_holders(struct airplay_master_session *ams, struct airplay_session *except)
{
  struct airplay_session *session;
  int holders = 0;

  for (session = airplay_sessions; session; session = session->next)
    {
      if (session == except || !session_is_live_buffered(session, ams))
	continue;

      if (airplay_anchor_holds_line(session->anchor_state))
	holders++;
    }

  return holders;
}

// The one writer of a session's anchor state. Applies a transition of the state
// machine in airplay_anchor.h and every side effect it calls for: the retry
// timer, the time budget, the send time, the hold qualifier, and the shared
// line when the event says so. The actions the caller must take itself (end
// the session, ignore an answer) are returned. An event that is not legal in
// the current state is logged and changes nothing, which cannot happen if
// every caller tests the state first. Runs on the player thread only.
static unsigned
anchor_event(struct airplay_session *session, enum airplay_anchor_event ev, enum airplay_anchor_hold_reason held_for)
{
  struct timeval retry_tv = { AIRPLAY_BUFFERED_ANCHOR_RETRY_WAIT_MS / 1000, (AIRPLAY_BUFFERED_ANCHOR_RETRY_WAIT_MS % 1000) * 1000 };
  struct airplay_anchor_ctx ctx;
  struct airplay_anchor_result res;
  struct airplay_master_session *ams;
  int holders;

  // The budget is read when an anchor begins its life: a new session or a flush
  if (ev == ANCHOR_EV_ATTACH || ev == ANCHOR_EV_FLUSH)
    session->anchor_budget_ms = config_get_int_ranged("anchor_budget_ms", 15000, 3000, 60000);

  ctx.first_sent_ms = session->anchor_first_sent_ms;
  ctx.now_ms = monotonic_ms();
  ctx.hold_reason = session->anchor_hold_reason;
  ctx.held_for = held_for;

  if (airplay_anchor_transition(session->anchor_state, ev, &ctx, session->anchor_budget_ms, &res) < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Bug! Anchor event %s in state %s for '%s', ignored\n",
              airplay_anchor_event_name(ev), airplay_anchor_state_name(session->anchor_state), session->devname);
      return 0;
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Anchor for '%s': %s -> %s on %s\n", session->devname,
          airplay_anchor_state_name(session->anchor_state), airplay_anchor_state_name(res.state), airplay_anchor_event_name(ev));

  session->anchor_state = res.state;
  session->anchor_first_sent_ms = res.first_sent_ms;
  session->anchor_budget_left_ms = res.budget_left_ms;
  session->anchor_hold_reason = res.hold_reason;

  if (res.actions & ANCHOR_ACT_MARK_SENT)
    {
      session->anchor_sent_ms = ctx.now_ms;
      session->anchor_hold_given_up = false;
    }

  if (res.actions & ANCHOR_ACT_TIMER_DEL)
    evtimer_del(session->anchorev);

  if (res.actions & ANCHOR_ACT_TIMER_ARM)
    evtimer_add(session->anchorev, &retry_tv);

  ams = session->master_session;

  // If no receiver holds the stored mapping, drop it so the retry computes a
  // fresh now+lead anchor (a stale point drifts into the past across retries).
  // A receiver holds it once it has confirmed an anchor on it or has one sent
  // and not yet answered; the mapping is then live and the retry must re-send
  // the same point, or that receiver would play on a line we have forgotten.
  if (res.actions & ANCHOR_ACT_LINE_DROP_IF_UNHELD)
    {
      holders = master_session_anchor_holders(ams, session);
      if (holders == 0)
	ams->buffered_anchor_mapped = false;

      DPRINTF(E_INFO, L_AIRPLAY, "SETRATEANCHORTIME for '%s': shared timing %s (%d other session(s) hold it)\n",
              session->devname, holders == 0 ? "dropped" : "kept", holders);
    }

  // While a sibling holds the shared line (its anchor is confirmed or still
  // unanswered) the line, its delivery and the shared encoder are left alone;
  // dropping the line would leave that sibling on a line we have forgotten.
  // A live session that reaches this point is streaming, so it has a master
  // session (see session_master_attach()), hence no NULL test.
  if ((res.actions & ANCHOR_ACT_LINE_RESET_IF_UNHELD) && master_session_anchor_holders(ams, session) == 0)
    {
      ams->buffered_marker_pending = true;
      // Playback resumes at a new wall time, so the old rtptime->networkTime
      // mapping no longer holds; the next anchor establishes a fresh one
      ams->buffered_anchor_mapped = false;
      // Queued-but-unsent frames would otherwise carry seqnums past
      // flushUntilSeq, and the receiver keeps those instead of discarding
      // them. The encoder has not been stopped either, because an encoder is
      // only stopped when the master session is freed.
      if (ams->encoder)
	airplay_encoder_flush(ams->encoder);
    }

  return res.actions;
}

// Re-times ONE session after a live offset change. Receivers accept a
// mid-stream SETRATEANCHORTIME but keep playing to their old schedule while
// the frame flow is continuous, so the buffer must be invalidated first -
// this is the pause/resume flow, scoped to a single session. As for any
// flush, the shared master-session state is left alone while another session
// holds the line: the stored mapping stays valid (this receiver rejoins it
// like a mid-play join, with its offset applied to the transmitted anchor
// time), the shared encoder is not flushed, and co-resident receivers play on
// undisturbed. In-flight frames below flushUntilSeq are discarded
// receiver-side, so the per-session send queue does not need clearing. If
// this was the only anchored session, the counters will freeze on the delivery
// gate and a join-point anchor would never be reached - so the full-flush
// behaviour applies, which is correct when alone.
static enum airplay_seq_type
response_handler_flush_offset(struct evrtsp_request *req, struct airplay_session *session)
{
  session->state = AIRPLAY_STATE_CONNECTED;
  anchor_event(session, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  return AIRPLAY_SEQ_CONTINUE;
}

// Whether the receiver of this session should be told to pause in place now
static bool
session_pause_due(struct airplay_session *session)
{
  struct airplay_pause_in in = {
    .buffered = session->buffered_mode,
    .streaming = (session->state == AIRPLAY_STATE_STREAMING),
    .held = session->held,
    .suppressed = session->audio_suppressed,
    .stopping = session->stopping,
    .anchor = session->anchor_state,
  };

  return airplay_anchor_pause_due(&in);
}

// Ends a hold (see airplay_device_hold_set). The receiver paused itself, and
// its own Play does not restart it: it has to be flushed and given a fresh
// anchor, as for an offset change. The session stays held until this answer,
// so no frame reaches it between the request and the flush taking effect; the
// next write then promotes it, which re-anchors it and sends the MediaRemote
// resume. If the session was held again while the flush was out, it stays
// held and is not promoted.
static enum airplay_seq_type
response_handler_flush_resume(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device = outputs_device_get(session->device_id);

  session->resume_in_flight = false;

  // Held again while the flush was out: it stays held, flushed and silent,
  // and the next end of the hold promotes it. A device that has gone reads
  // as not held
  session->held = device && device->held;
  if (session->held)
    DPRINTF(E_INFO, L_AIRPLAY, "'%s' was held again while resuming; it stays held\n", session->devname);

  session->state = AIRPLAY_STATE_CONNECTED;
  anchor_event(session, ANCHOR_EV_FLUSH, ANCHOR_HOLD_NONE);
  return AIRPLAY_SEQ_CONTINUE;
}

// The answer to a pause in place. A refusal changes nothing else: the session
// stays held and is sent no frames, so the receiver plays out what it has
static enum airplay_seq_type
response_handler_pause_anchor(struct evrtsp_request *req, struct airplay_session *session)
{
  plist_t response = NULL;
  plist_t item;
  int64_t inband_status = 0;
  uint64_t took_ms;

  if (evbuffer_get_length(req->input_buffer) > 0 && wplist_from_evbuf(&response, req->input_buffer) == 0)
    {
      item = (plist_get_node_type(response) == PLIST_DICT) ? plist_dict_get_item(response, "status") : NULL;
      if (item)
	plist_get_int_val(item, &inband_status);
      plist_free(response);
    }

  took_ms = session->ctrl_sent_ms ? monotonic_ms() - session->ctrl_sent_ms : 0;
  session->ctrl_sent_ms = 0;

  if (req->response_code == RTSP_OK && inband_status == 0)
    DPRINTF(E_INFO, L_AIRPLAY, "Paused '%s' in place after %" PRIu64 " ms\n", session->devname, took_ms);
  else
    DPRINTF(E_INFO, L_AIRPLAY, "'%s' did not pause in place (%d, in-band %" PRIi64 ") after %" PRIu64 " ms; it plays out its buffer\n",
            session->devname, req->response_code, inband_status, took_ms);

  return AIRPLAY_SEQ_CONTINUE;
}

// Describes how far the receiver's PTP peer had got when the latest anchor was
// sent: its age, and how many delay requests it had sent us by then
static void
anchor_sent_stats_describe(char *buf, size_t size, struct airplay_session *session)
{
  struct ptpd_peer_stats *stats = &session->anchor_sent_stats;

  if (!session->anchor_sent_stats_valid)
    {
      snprintf(buf, size, "clock statistics unavailable");
      return;
    }

  if (stats->delay_req_count == 0 || stats->first_delay_req_ms < stats->added_ms)
    snprintf(buf, size, "sent %" PRIi64 " ms after its timing peer was added, 0 delay requests from it by then",
             (int64_t)(session->anchor_sent_ms - stats->added_ms));
  else
    snprintf(buf, size, "sent %" PRIi64 " ms after its timing peer was added, %" PRIu32 " delay requests from it by then (first %" PRIu64 " ms after peer add)",
             (int64_t)(session->anchor_sent_ms - stats->added_ms), stats->delay_req_count, stats->first_delay_req_ms - stats->added_ms);
}

// Whether anchors were given up because the receiver never took our clock: it
// has sent our PTP service no delay request. Shairport Sync measures its clock
// another way, so it is never judged by this
static bool
anchor_no_clock(struct airplay_session *session)
{
  struct ptpd_peer_stats stats;
  struct output_device *device;
  struct airplay_extra *extra;

  if (session->ptpd_slave_id == 0 || ptpd_peer_stats_get(session->ptpd_slave_id, &stats) < 0)
    return false;

  device = outputs_device_get(session->device_id);
  extra = device ? device->extra_device_info : NULL;
  if (extra && extra->shairport)
    return false;

  return stats.delay_req_count == 0;
}

// Runs with proceed_on_rtsp_not_ok, since a rejected anchor is retryable: the
// suspected cause of an in-band or RTSP-level rejection is that the anchor
// raced the receiver's lock onto our PTP timeline (it can arrive under a
// second after SETPEERS). Audio written in the meantime is just held by the
// receiver, so streaming state is unaffected while we retry.
static enum airplay_seq_type
response_handler_send_anchor(struct evrtsp_request *req, struct airplay_session *session)
{
  plist_t response = NULL;
  char *xml;
  size_t len;
  int64_t inband_status = 0;
  char stats_desc[192];
  uint64_t answer_ms;
  unsigned actions;
  bool accepted;

  answer_ms = monotonic_ms() - session->anchor_sent_ms;

  // Some receivers can return 200 OK while rejecting the anchor IN-BAND with
  // a plist body carrying a nonzero status. Parse the body once up front;
  // acceptance requires 200 AND in-band status 0.
  len = evbuffer_get_length(req->input_buffer);
  if (len > 0 && wplist_from_evbuf(&response, req->input_buffer) == 0)
    {
      plist_t item = plist_dict_get_item(response, "status");
      if (item)
	plist_get_int_val(item, &inband_status);
    }

  anchor_sent_stats_describe(stats_desc, sizeof(stats_desc), session);

  accepted = (req->response_code == RTSP_OK && inband_status == 0);

  actions = anchor_event(session, accepted ? ANCHOR_EV_ACCEPTED : ANCHOR_EV_REJECTED, ANCHOR_HOLD_NONE);

  // An answer in a state that cannot have an anchor at all. The session could
  // neither be anchored nor retried from here, so end it.
  if (actions == 0)
    {
      if (response)
	plist_free(response);
      return AIRPLAY_SEQ_ABORT;
    }

  // An answer that no outstanding anchor matches, for instance one for an
  // anchor that a flush has since replaced with a new one, must not confirm or
  // reject the session's current anchor
  if (actions & ANCHOR_ACT_IGNORED)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "SETRATEANCHORTIME answer from '%s' ignored, no anchor of its own is outstanding (%s)\n",
              session->devname, airplay_anchor_state_name(session->anchor_state));
      if (response)
	plist_free(response);
      return AIRPLAY_SEQ_CONTINUE;
    }

  if (accepted)
    {
      if (response)
	plist_free(response);

      DPRINTF(E_INFO, L_AIRPLAY, "SETRATEANCHORTIME accepted by '%s' after %" PRIu64 " ms\n", session->devname, answer_ms);
      DPRINTF(E_DBG, L_AIRPLAY, "SETRATEANCHORTIME accepted by '%s': %s\n", session->devname, stats_desc);

      metadata_trouble_ended(session, monotonic_ms());

      // A session held before its anchor was accepted is paused now, so it
      // does not sit armed with an empty buffer
      if (session_pause_due(session))
	return AIRPLAY_SEQ_PAUSE_ANCHOR;

      return AIRPLAY_SEQ_CONTINUE;
    }

  if (!(actions & ANCHOR_ACT_ABORT))
    DPRINTF(E_LOG, L_AIRPLAY, "SETRATEANCHORTIME rejected by '%s' (%d %s, in-band %" PRIi64 ") after %" PRIu64 " ms, retrying in %d ms (%" PRIu64 " ms of the budget left): %s\n",
            session->devname, req->response_code, req->response_code_line, inband_status, answer_ms,
            AIRPLAY_BUFFERED_ANCHOR_RETRY_WAIT_MS, session->anchor_budget_left_ms, stats_desc);
  else
    DPRINTF(E_LOG, L_AIRPLAY, "SETRATEANCHORTIME rejected by '%s' (%d %s, in-band %" PRIi64 ") after %" PRIu64 " ms, budget of %" PRIu64 " ms spent: %s\n",
            session->devname, req->response_code, req->response_code_line, inband_status, answer_ms, session->anchor_budget_ms, stats_desc);

  // The response body may say why the anchor was rejected
  if (response)
    {
      xml = logger_wants(E_DBG, L_AIRPLAY) ? wplist_to_xml(response) : NULL;
      if (xml)
	{
	  DPRINTF(E_DBG, L_AIRPLAY, "SETRATEANCHORTIME error response from '%s' (rtsp %d, in-band status %" PRIi64 "):\n%s\n",
	          session->devname, req->response_code, inband_status, xml);
	  free(xml);
	}
      plist_free(response);
    }
  else if (len > 0)
    DHEXDUMP(E_DBG, L_AIRPLAY, evbuffer_pullup(req->input_buffer, -1), (int)len, "SETRATEANCHORTIME error response (not a plist)\n");

  if (actions & ANCHOR_ACT_ABORT)
    {
      if (anchor_no_clock(session))
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "SETRATEANCHORTIME repeatedly rejected by '%s', giving up (no delay requests from it)\n", session->devname);
	  session_fail_reason(session, OUTPUT_FAILURE_NO_CLOCK);
	}
      else
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "SETRATEANCHORTIME repeatedly rejected by '%s', giving up\n", session->devname);
	  session_fail_reason(session, OUTPUT_FAILURE_REFUSED);
	}
      return AIRPLAY_SEQ_ABORT;
    }

  return AIRPLAY_SEQ_CONTINUE;
}

static enum airplay_seq_type
response_handler_teardown(struct evrtsp_request *req, struct airplay_session *session)
{
  // Reached whatever the answer says: a refused TEARDOWN still ends the
  // session
  DPRINTF(E_INFO, L_AIRPLAY, "TEARDOWN answered by '%s' (%d) after %" PRIu64 " ms\n", session->devname,
          req->response_code, session->ctrl_sent_ms ? monotonic_ms() - session->ctrl_sent_ms : 0);
  session->ctrl_sent_ms = 0;
  session->state = AIRPLAY_STATE_STOPPED;
  return AIRPLAY_SEQ_CONTINUE;
}

static enum airplay_seq_type
response_handler_teardown_failure(struct evrtsp_request *req, struct airplay_session *session)
{
  if (session->state != AIRPLAY_STATE_AUTH)
    session->state = AIRPLAY_STATE_FAILED;
  return AIRPLAY_SEQ_CONTINUE;
}

// Parses the receiver's advertised buffered-transport (type 103) capability
// from a GET /info response into an output_mode bitmask (the
// OUTPUT_MODE_AIRPLAY2_BUFFERED*/SURROUND* bits). Receivers declare it two
// ways: supportedAudioFormatsExtended/bufferStream as an array of format ids,
// or supportedFormats/bufferStream as an integer bitmask with the format ids
// as bit positions (the same convention SETUP(stream)'s audioFormat field
// uses, see AIRPLAY_BUFFERED_AUDIOFORMAT). Format 39 (5.1) sets BOTH surround
// bits: the wire capability only says the receiver accepts a 5.1 buffered
// stream, not which of the two ways owntone might fill the channels, so both
// modes are recorded as available and the standalone-ATV gate (applied at
// selection/report time, not here) decides whether either is actually offered.
static uint32_t
buffered_modes_parse(plist_t response, bool *has_aac48, bool *has_aac44)
{
  uint32_t modes = 0;
  plist_t item;
  plist_t buffer_stream;

  *has_aac48 = false;
  *has_aac44 = false;

  item = plist_dict_get_item(response, "supportedAudioFormatsExtended");
  if (item)
    {
      buffer_stream = plist_dict_get_item(item, "bufferStream");
      if (buffer_stream)
	{
	  uint32_t n = plist_array_get_size(buffer_stream);
	  plist_t elm;
	  uint64_t fmt;
	  uint32_t idx;

	  for (idx = 0; idx < n; idx++)
	    {
	      elm = plist_array_get_item(buffer_stream, idx);
	      if (!elm)
		continue;

	      plist_get_uint_val(elm, &fmt);
	      if (fmt == AIRPLAY_FORMAT_ID_AAC_STEREO)
		{
		  modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED;
		  *has_aac48 = true;
		}
	      else if (fmt == AIRPLAY_FORMAT_ID_AAC44K_STEREO)
		{
		  modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED;
		  *has_aac44 = true;
		}
	      else if (fmt == AIRPLAY_FORMAT_ID_ALAC48K_24_STEREO)
		modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED_24;
	      else if (fmt == AIRPLAY_FORMAT_ID_AAC_51)
		modes |= OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO | OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX;
	    }
	}
    }

  item = plist_dict_get_item(response, "supportedFormats");
  if (item)
    {
      buffer_stream = plist_dict_get_item(item, "bufferStream");
      if (buffer_stream)
	{
	  uint64_t mask = 0;

	  plist_get_uint_val(buffer_stream, &mask);
	  if (mask & AIRPLAY_BUFFERED_AUDIOFORMAT(AIRPLAY_FORMAT_ID_AAC_STEREO))
	    {
	      modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED;
	      *has_aac48 = true;
	    }
	  if (mask & AIRPLAY_BUFFERED_AUDIOFORMAT(AIRPLAY_FORMAT_ID_AAC44K_STEREO))
	    {
	      modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED;
	      *has_aac44 = true;
	    }
	  if (mask & AIRPLAY_BUFFERED_AUDIOFORMAT(AIRPLAY_FORMAT_ID_ALAC48K_24_STEREO))
	    modes |= OUTPUT_MODE_AIRPLAY2_BUFFERED_24;
	  if (mask & AIRPLAY_BUFFERED_AUDIOFORMAT(AIRPLAY_FORMAT_ID_AAC_51))
	    modes |= OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO | OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX;
	}
    }

  return modes;
}

static enum airplay_seq_type
response_handler_info_generic(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  plist_t response;
  plist_t item;
  char *response_str;
  int ret;

  device = outputs_device_get(session->device_id);
  if (!device)
    return AIRPLAY_SEQ_ABORT;

  ret = session_ids_set(session);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not make session url or id for device '%s'\n", session->devname);
      return AIRPLAY_SEQ_ABORT;
    }

  ret = wplist_from_evbuf(&response, req->input_buffer);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not parse plist from '%s'\n", session->devname);
      return AIRPLAY_SEQ_ABORT;
    }

  item = plist_dict_get_item(response, "statusFlags");
  if (item)
    plist_get_uint_val(item, &session->statusflags);

  // Buffered AirPlay 2 capability gate. Parse the full bufferStream capability
  // list into an output_mode bitmask (not just whichever format id this
  // session happens to want), so the result can both drive this session's
  // decision and be cached/persisted on the device for the mode-selection API.
  {
    bool has_aac48 = false, has_aac44 = false;
    uint32_t advertised_buffered_modes = buffered_modes_parse(response, &has_aac48, &has_aac44);
    uint32_t wanted_mode_bit;

    // 5.1 surround output is offered only to a standalone Apple TV. Other
    // AirPlay 2 receivers (e.g. HomePods) may advertise the 5.1 bufferStream
    // format, but we do not present surround output for them, so strip the two
    // surround bits here before the capability is cached and reported.
    if (!airplay_device_allows_surround(device))
      advertised_buffered_modes &= ~(OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO | OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX);

    switch (session->wants_buffered_kind)
      {
        case AIRPLAY_BUFFERED_KIND_ALAC24:          wanted_mode_bit = OUTPUT_MODE_AIRPLAY2_BUFFERED_24;     break;
        case AIRPLAY_BUFFERED_KIND_SURROUND_STEREO: wanted_mode_bit = OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO; break;
        case AIRPLAY_BUFFERED_KIND_SURROUND_UPMIX:  wanted_mode_bit = OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX;  break;
        case AIRPLAY_BUFFERED_KIND_AAC_STEREO:
        case AIRPLAY_BUFFERED_KIND_NONE:
        default:                                    wanted_mode_bit = OUTPUT_MODE_AIRPLAY2_BUFFERED;        break;
      }
    session->device_supports_buffered = (advertised_buffered_modes & wanted_mode_bit) != 0;

    // For the plain AAC stereo path a receiver may advertise the 48kHz format
    // (23), the 44.1kHz format (22), or both. Prefer 23; fall back to the
    // 44.1kHz format only when the receiver offers 22 but not 23. A receiver
    // that lists neither leaves device_supports_buffered false above and stays
    // on realtime (and under "auto" such a device is routed to AirPlay 1 before
    // it ever reaches this backend - see effective_type_resolve).
    if (session->wants_buffered_kind == AIRPLAY_BUFFERED_KIND_AAC_STEREO
        && session->device_supports_buffered && has_aac44 && !has_aac48)
      {
        session->wants_buffered_kind = AIRPLAY_BUFFERED_KIND_AAC44_STEREO;
        session->buffered_format_id = buffered_format_id_for_kind(session->wants_buffered_kind);
        DPRINTF(E_INFO, L_AIRPLAY, "Device '%s' advertises 44.1kHz AAC (format 22) but not 48kHz (23); using format 22\n", session->devname);
      }

    // The setter no-ops and skips persistence when unchanged, so no guard here.
    outputs_device_buffered_modes_set(device, advertised_buffered_modes);
  }

  // The full /info plist is the only place a receiver declares its audio
  // capabilities (audioFormats, output device attributes), which we will need
  // for multichannel output detection. Dump it so a debug log captures it.
  if (logger_wants(E_DBG, L_AIRPLAY))
    {
      response_str = wplist_to_xml(response);
      DPRINTF(E_DBG, L_AIRPLAY, "GET /info response from '%s':\n%s\n", session->devname, response_str);
      free(response_str);
    }

  plist_free(response);

  DPRINTF(E_DBG, L_AIRPLAY, "Status flags from '%s' was %" PRIu64 ": cable attached %d, one time pairing %d, password %d, PIN %d\n",
    session->devname, session->statusflags, (bool)(session->statusflags & AIRPLAY_FLAG_AUDIO_CABLE_ATTACHED), (bool)(session->statusflags & AIRPLAY_FLAG_ONE_TIME_PAIRING_REQUIRED),
    (bool)(session->statusflags & AIRPLAY_FLAG_PASSWORD_REQUIRED), (bool)(session->statusflags & AIRPLAY_FLAG_PIN_REQUIRED));

  // A background capability probe only came to read the format list, which is
  // already parsed above. It must not drive any pairing/auth handshake or set
  // auth state on the device, so stop cleanly here whatever the pairing flags
  // say - otherwise merely discovering a device that wants pairing would prompt
  // for a PIN or leave it flagged as needing authentication.
  if (session->passive_probe)
    return AIRPLAY_SEQ_CONTINUE;

  // Identify next sequence based on response
  if (session->statusflags & AIRPLAY_FLAG_ONE_TIME_PAIRING_REQUIRED)
    {
      session->pair_type = PAIR_CLIENT_HOMEKIT_NORMAL;

      if (!device->auth_key)
	{
	  device->requires_auth = 1;
          session->state = AIRPLAY_STATE_AUTH;
	  return AIRPLAY_SEQ_PIN_START;
	}

      session->state = AIRPLAY_STATE_INFO;
      return AIRPLAY_SEQ_PAIR_VERIFY;
    }
  else if (session->statusflags & AIRPLAY_FLAG_PIN_REQUIRED)
    {
      free(device->auth_key);
      device->auth_key = NULL;
      device->requires_auth = 1;

      session->pair_type = PAIR_CLIENT_HOMEKIT_NORMAL;
      session->state = AIRPLAY_STATE_AUTH;
      return AIRPLAY_SEQ_PIN_START;
    }
  else if (session->statusflags & AIRPLAY_FLAG_PASSWORD_REQUIRED)
    {
      session->pair_type = PAIR_CLIENT_HOMEKIT_NORMAL;

      if (!session->password)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "'%s' requires password authentication, but none given in config\n", session->devname);
	  return AIRPLAY_SEQ_ABORT;
	}
      else if (!device->auth_key)
	{
          session->state = AIRPLAY_STATE_AUTH;
	  return AIRPLAY_SEQ_PAIR_SETUP;
	}

      session->state = AIRPLAY_STATE_INFO;
      return AIRPLAY_SEQ_PAIR_VERIFY;
    }

  session->pair_type = PAIR_CLIENT_HOMEKIT_TRANSIENT;
  session->state = AIRPLAY_STATE_INFO;
  return AIRPLAY_SEQ_PAIR_TRANSIENT;
}

static enum airplay_seq_type
response_handler_info_probe(struct evrtsp_request *req, struct airplay_session *session)
{
  enum airplay_seq_type seq_type;

  seq_type = response_handler_info_generic(req, session);
  if (seq_type == AIRPLAY_SEQ_PAIR_TRANSIENT || seq_type == AIRPLAY_SEQ_PAIR_VERIFY)
    seq_type = AIRPLAY_SEQ_CONTINUE; // When probing we don't proceed to PAIR_TRANSIENT/VERIFY

  // A background/passive capability probe never reaches any pairing sequence:
  // response_handler_info_generic() returns early for it (see passive_probe),
  // so no PIN prompt and no auth state are ever set on the device.

  return seq_type;
}

// Gives the session the master session of the kind the receiver's /info answer
// decided: buffered if the device is set to it and advertises it, otherwise
// realtime ALAC. Probes and PIN prompts never get one, nothing in those paths
// needs it. Returns -1 after setting the session failed, which the caller
// turns into an abort of the start sequence.
static int
session_master_attach(struct airplay_session *session, struct output_device *device)
{
  enum airplay_buffered_kind kind = AIRPLAY_BUFFERED_KIND_NONE;
  const char *reason = "realtime";

  if (session->wants_buffered_kind != AIRPLAY_BUFFERED_KIND_NONE)
    {
      if (session->device_supports_buffered)
	{
	  kind = session->wants_buffered_kind;
	  reason = "buffered, advertised";
	}
      else
	reason = "buffered configured, not advertised, realtime instead";
    }

  session->master_session = master_session_make(&device->quality, session->use_ptp, kind);
  if (!session->master_session)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not create %s master session for '%s'\n", kind == AIRPLAY_BUFFERED_KIND_NONE ? "realtime" : "buffered", session->devname);

      // A budget rejection is distinguishable from any other setup failure so
      // it can surface as a capacity-specific API error; either way this is a
      // hard failure, not a soft retry candidate.
      if (encoder_budget_rejected)
	session_fail_reason(session, OUTPUT_FAILURE_CAPACITY);
      session->state = AIRPLAY_STATE_FAILED;
      return -1;
    }

  if (kind != AIRPLAY_BUFFERED_KIND_NONE)
    {
      session->buffered_mode = true;
      anchor_event(session, ANCHOR_EV_ATTACH, ANCHOR_HOLD_NONE);
    }

  DPRINTF(E_INFO, L_AIRPLAY, "Stream mode for '%s': %s (kind %d, format id %u, %s timing)\n", session->devname, reason, kind, session->buffered_format_id, session->use_ptp ? "PTP" : "NTP");

  return 0;
}

static enum airplay_seq_type
response_handler_info_start(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  enum airplay_seq_type seq_type;

  seq_type = response_handler_info_generic(req, session);
  if (seq_type == AIRPLAY_SEQ_ABORT || seq_type == AIRPLAY_SEQ_PIN_START)
    return seq_type;

  device = outputs_device_get(session->device_id);
  if (!device || session_master_attach(session, device) < 0)
    return AIRPLAY_SEQ_ABORT;

  session->next_seq = AIRPLAY_SEQ_START_PLAYBACK; // Pair and then run SEQ_START_PLAYBACK which sets up the playback

  return seq_type;
}

static enum airplay_seq_type
response_handler_pair_generic(int step, struct evrtsp_request *req, struct airplay_session *session)
{
  uint8_t *response;
  const char *errmsg;
  size_t len;
  int ret;

  response = evbuffer_pullup(req->input_buffer, -1);
  len = evbuffer_get_length(req->input_buffer);

  switch (step)
    {
      case 1:
	ret = pair_setup_response1(session->pair_setup_ctx, response, len);
	errmsg = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 2:
	ret = pair_setup_response2(session->pair_setup_ctx, response, len);
	errmsg = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 3:
	ret = pair_setup_response3(session->pair_setup_ctx, response, len);
	errmsg = pair_setup_errmsg(session->pair_setup_ctx);
	break;
      case 4:
	ret = pair_verify_response1(session->pair_verify_ctx, response, len);
	errmsg = pair_verify_errmsg(session->pair_verify_ctx);
	break;
      case 5:
	ret = pair_verify_response2(session->pair_verify_ctx, response, len);
	errmsg = pair_verify_errmsg(session->pair_verify_ctx);
	break;
      default:
	ret = -1;
	errmsg = "Bug! Bad step number";
    }

  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Pairing step %d response from '%s' error: %s\n", step, session->devname, errmsg);
      DHEXDUMP(E_DBG, L_AIRPLAY, response, len, "Raw response");
      return AIRPLAY_SEQ_ABORT;
    }

  return AIRPLAY_SEQ_CONTINUE;
}

/* ------------------- Pair setup computation off the player ---------------- */

// The second pair-setup request is a heavy computation, so it is done by the
// pairing thread instead of the player thread. The job owns the pairing context
// while it is away from the player thread, and carries the serial of the
// session it belongs to, never the session itself, so a result for a session
// that has since gone is simply discarded.
struct airplay_pair_job
{
  uint64_t session_serial;
  struct pair_setup_context *sctx; // Owned by the job until the completion runs
  uint8_t *body; // Result, owned by the job until handed to the session
  size_t body_len;
  const char *errmsg; // Points into sctx (static strings), valid while sctx lives
  uint64_t queued_ms; // Player thread, at enqueue
  uint64_t started_ms; // Pairing thread
  uint64_t finished_ms; // Pairing thread
  struct airplay_pair_job *next;
};

// Queue wait above which the result is logged at the normal level
#define AIRPLAY_PAIR_WAIT_WARN_MS 1000

// Player thread only. Normally one job is with the pairing thread at a time.
// After a watchdog timeout the abandoned job may still be running when the
// next one is dispatched, and the next one then waits for it on that thread. A
// job asked for with a PIN is queued ahead of the others, since someone is
// waiting for it.
static struct airplay_pair_job *pair_job_queue_head;
static struct airplay_pair_job *pair_job_queue_tail;
static struct airplay_pair_job *pair_job_current;

// Set in airplay_deinit(). The pairing thread checks it and posts its result
// under the lock, so no result is posted to the player event base once it is
// set. The player thread takes the lock for that one assignment only and never
// waits for the pairing thread.
static pthread_mutex_t pair_job_lock = PTHREAD_MUTEX_INITIALIZER;
static bool pair_jobs_deinit;

static void
pair_job_free(struct airplay_pair_job *job)
{
  pair_setup_free(job->sctx);
  free(job->body);
  free(job);
}

static struct airplay_session *
session_find_by_serial(uint64_t serial)
{
  struct airplay_session *session;

  for (session = airplay_sessions; session; session = session->next)
    {
      if (session->serial == serial)
	return session;
    }

  return NULL;
}

static void
pair_job_done_cb(int fd, short what, void *arg);

// *** Thread: pairing ***
// Touches nothing but the job it is given and the shutdown flag
static void
pair_job_run(void *arg)
{
  struct airplay_pair_job *job = *(struct airplay_pair_job **)arg;
  struct timeval tv = { 0, 0 };
  int ret;

  job->started_ms = monotonic_ms();
  job->body = pair_setup_request2(&job->body_len, job->sctx);
  job->errmsg = job->body ? NULL : pair_setup_errmsg(job->sctx);
  job->finished_ms = monotonic_ms();

  pthread_mutex_lock(&pair_job_lock);

  // Shutting down, the player event base may be about to go and nobody is
  // waiting for the result
  if (pair_jobs_deinit)
    {
      pthread_mutex_unlock(&pair_job_lock);
      pair_job_free(job);
      return;
    }

  // The job belongs to the player thread from here, it must not be used after
  // the completion has been posted. If the post fails the job is left as it is,
  // since the player thread still refers to it, and the watchdog ends the
  // start.
  ret = event_base_once(evbase_player, -1, EV_TIMEOUT, pair_job_done_cb, job, &tv);

  pthread_mutex_unlock(&pair_job_lock);

  if (ret < 0)
    DPRINTF(E_LOG, L_AIRPLAY, "Could not post the result of a pair setup computation\n");
}

// Hands the head of the queue to the pairing thread if no job is out. A job
// whose session has gone, or no longer waits for it, is dropped here without
// costing the pairing thread anything.
static void
pair_jobs_dispatch(void)
{
  struct airplay_pair_job *job;
  struct airplay_session *session;
  struct output_device *device;

  while (!pair_job_current && (job = pair_job_queue_head))
    {
      pair_job_queue_head = job->next;
      if (!pair_job_queue_head)
	pair_job_queue_tail = NULL;

      job->next = NULL;

      session = session_find_by_serial(job->session_serial);
      if (!session || !session->suspended_seq_ctx)
	{
	  pair_job_free(job);
	  continue;
	}

      // A start whose device was deselected while it waited ends here, and
      // the pairing thread is not spent on it. A PIN pairing is the user's
      // and always goes ahead
      device = outputs_device_get(session->device_id);
      if (device && !device->selected && !session->pin_attempt)
	{
	  DPRINTF(E_INFO, L_AIRPLAY, "Start of '%s' cancelled while it waited to pair\n", session->devname);

	  pair_job_free(job);
	  session->start_cancelled = true;
	  session_fail_reason(session, OUTPUT_FAILURE_CANCELLED);
	  evtimer_del(session->pairev);
	  sequence_resume(session, false); // May free the session, no use of it after this
	  continue;
	}

      pair_job_current = job;
      if (worker_pairing_execute(pair_job_run, &job, sizeof(job)) < 0) // Copies the pointer
	{
	  // Never handed over, so the job and its context are still ours. Fail
	  // this start and go on to the next job.
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not hand the pair setup computation for '%s' to the pairing thread\n", session->devname);

	  pair_job_current = NULL;
	  pair_job_free(job);
	  evtimer_del(session->pairev);
	  sequence_resume(session, false); // May free the session, no use of it after this
	  continue;
	}

      return;
    }
}

// Takes the session's pairing context and queues the second pair-setup request
// for computation. The session keeps nothing of the context until the
// completion returns it. The job is handed out by pair_jobs_dispatch() once the
// sequence is parked. A PIN or password pairing goes to the head of the queue,
// the others to the tail. The watchdog is armed here, so it counts the time
// spent waiting in the queue as well as the computation.
static int
pair_job_enqueue(struct airplay_session *session)
{
  struct airplay_pair_job *job;
  struct airplay_pair_job *waiting;
  struct timeval tv = { AIRPLAY_PAIR_COMPUTE_TIMEOUT_SEC, 0 };
  int nwaiting;

  if (!session->pair_setup_ctx)
    return -1;

  CHECK_NULL(L_AIRPLAY, job = calloc(1, sizeof(*job)));

  job->session_serial = session->serial;
  job->sctx = session->pair_setup_ctx;
  session->pair_setup_ctx = NULL;
  job->queued_ms = monotonic_ms();

  if (session->pair_type == PAIR_CLIENT_HOMEKIT_NORMAL && pair_job_queue_head)
    {
      for (nwaiting = 0, waiting = pair_job_queue_head; waiting; waiting = waiting->next)
	nwaiting++;

      DPRINTF(E_INFO, L_AIRPLAY, "Pair setup for '%s' goes ahead of %d waiting: it was asked for with a PIN\n", session->devname, nwaiting);

      job->next = pair_job_queue_head;
      pair_job_queue_head = job;
    }
  else
    {
      if (pair_job_queue_tail)
	pair_job_queue_tail->next = job;
      else
	pair_job_queue_head = job;

      pair_job_queue_tail = job;
    }

  evtimer_add(session->pairev, &tv);

  return 0;
}

// *** Thread: player ***
static void
pair_job_done_cb(int fd, short what, void *arg)
{
  struct airplay_pair_job *job = arg;
  struct airplay_session *session;
  unsigned int waited_ms;
  bool abandoned;

  // A job that is not the current one was given up by the watchdog
  abandoned = (pair_job_current != job);
  if (!abandoned)
    pair_job_current = NULL;

  if (pair_jobs_deinit)
    {
      pair_job_free(job);
      return;
    }

  session = session_find_by_serial(job->session_serial);
  if (!session || !session->suspended_seq_ctx)
    {
      // The pairing thread spent this long on it, which the next job may have
      // waited for
      if (abandoned)
	DPRINTF(E_INFO, L_AIRPLAY, "Abandoned pair setup computation finished after %u ms\n", (unsigned int)(job->finished_ms - job->started_ms));
      else
	DPRINTF(E_DBG, L_AIRPLAY, "Discarding pair setup result, its session is gone\n");
      pair_job_free(job);
      pair_jobs_dispatch();
      return;
    }

  evtimer_del(session->pairev);

  // Ownership of the context returns to the session, whatever the outcome, so
  // the error message and the later steps have it
  session->pair_setup_ctx = job->sctx;
  job->sctx = NULL;

  if (!job->body)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Verification step 2 request error for '%s': %s\n", session->devname, job->errmsg);
      pair_job_free(job);
      sequence_resume(session, false); // May free the session
      pair_jobs_dispatch();
      return;
    }

  waited_ms = (unsigned int)(job->started_ms - job->queued_ms);
  DPRINTF((waited_ms > AIRPLAY_PAIR_WAIT_WARN_MS) ? E_LOG : E_INFO, L_AIRPLAY, "Pair setup for '%s' computed in %u ms off the player thread (waited %u ms for the pairing thread)\n",
    session->devname, (unsigned int)(job->finished_ms - job->started_ms), waited_ms);

  session->pair_setup_body = job->body;
  session->pair_setup_body_len = job->body_len;
  job->body = NULL;
  pair_job_free(job);

  sequence_resume(session, true); // May free the session
  pair_jobs_dispatch();
}

// Fires when a suspended sequence has waited too long for its result
static void
pair_job_timeout_cb(int fd, short what, void *arg)
{
  struct airplay_session *session = arg;
  struct airplay_pair_job *job;
  struct airplay_pair_job *prev = NULL;

  if (!session->suspended_seq_ctx)
    return;

  DPRINTF(E_LOG, L_AIRPLAY, "Pair setup for '%s' did not complete in %d s, giving up this attempt\n", session->devname, AIRPLAY_PAIR_COMPUTE_TIMEOUT_SEC);

  // A PIN pairing ends in the password state, but the receiver never judged
  // the PIN, so this reason is the one reported
  session_fail_reason(session, OUTPUT_FAILURE_TIMEOUT);

  // Release the slot if this session's job holds it. The job itself is left
  // alone, the pairing thread may still be using it, and its late result is
  // discarded by serial when it arrives.
  if (pair_job_current && pair_job_current->session_serial == session->serial)
    pair_job_current = NULL;

  // A job still waiting its turn is of no use any more
  for (job = pair_job_queue_head; job; prev = job, job = job->next)
    {
      if (job->session_serial != session->serial)
	continue;

      if (prev)
	prev->next = job->next;
      else
	pair_job_queue_head = job->next;

      if (pair_job_queue_tail == job)
	pair_job_queue_tail = prev;

      pair_job_free(job);
      break;
    }

  sequence_resume(session, false); // on_error may free the session
  pair_jobs_dispatch();
}

static enum airplay_seq_type
response_handler_pair_setup1(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  enum airplay_seq_type seq_type;

  if (session->pair_type == PAIR_CLIENT_HOMEKIT_TRANSIENT && req->response_code == RTSP_CONNECTION_AUTH_REQUIRED)
    {
      device = outputs_device_get(session->device_id);
      if (!device)
	return AIRPLAY_SEQ_ABORT;

      device->requires_auth = 1; // Sticky on the canonical, see effective_candidate_apply()
      session->pair_type = PAIR_CLIENT_HOMEKIT_NORMAL;

      return AIRPLAY_SEQ_PIN_START;
    }

  seq_type = response_handler_pair_generic(1, req, session);
  if (seq_type != AIRPLAY_SEQ_CONTINUE)
    return seq_type;

  if (pair_job_enqueue(session) < 0)
    return AIRPLAY_SEQ_ABORT;

  return AIRPLAY_SEQ_SUSPEND;
}

static enum airplay_seq_type
response_handler_pair_setup2(struct evrtsp_request *req, struct airplay_session *session)
{
  enum airplay_seq_type seq_type;
  struct pair_result *result;
  int ret;

  seq_type = response_handler_pair_generic(2, req, session);
  if (seq_type != AIRPLAY_SEQ_CONTINUE)
    return seq_type;

  if (session->pair_type != PAIR_CLIENT_HOMEKIT_TRANSIENT)
    return seq_type;

  ret = pair_setup_result(NULL, &result, session->pair_setup_ctx);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Transient setup result error: %s\n", pair_setup_errmsg(session->pair_setup_ctx));
      goto error;
    }

  ret = session_cipher_setup(session, result->shared_secret, result->shared_secret_len);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Pair transient error setting up encryption for '%s'\n", session->devname);
      goto error;
    }

  return AIRPLAY_SEQ_CONTINUE;

 error:
  session->state = AIRPLAY_STATE_FAILED;
  return AIRPLAY_SEQ_ABORT;
}

static enum airplay_seq_type
response_handler_pair_setup3(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  const char *authorization_key;
  enum airplay_seq_type seq_type;
  int ret;

  seq_type = response_handler_pair_generic(3, req, session);
  if (seq_type != AIRPLAY_SEQ_CONTINUE)
    return seq_type;

  ret = pair_setup_result(&authorization_key, NULL, session->pair_setup_ctx);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Pair setup result error: %s\n", pair_setup_errmsg(session->pair_setup_ctx));
      return AIRPLAY_SEQ_ABORT;
    }

  DPRINTF(E_LOG, L_AIRPLAY, "Pair setup stage complete, saving authorization key\n");

  device = outputs_device_get(session->device_id);
  if (!device)
    return AIRPLAY_SEQ_ABORT;

  free(device->auth_key);
  device->auth_key = strdup(authorization_key);

  // Written now: the user has just paired, the key must not be lost
  db_speaker_save_auth_key(device);

  // No longer AIRPLAY_STATE_AUTH
  session->state = AIRPLAY_STATE_STOPPED;

  return AIRPLAY_SEQ_CONTINUE;
}

static enum airplay_seq_type
response_handler_pair_verify1(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  enum airplay_seq_type seq_type;

  seq_type = response_handler_pair_generic(4, req, session);
  if (seq_type != AIRPLAY_SEQ_CONTINUE)
    {
      session->state = AIRPLAY_STATE_AUTH;

      device = outputs_device_get(session->device_id);
      if (!device)
	return AIRPLAY_SEQ_ABORT;

      // Clear auth_key, the device did not accept it
      free(device->auth_key);
      device->auth_key = NULL;

      return AIRPLAY_SEQ_ABORT;
    }

  return seq_type;
}

static enum airplay_seq_type
response_handler_pair_verify2(struct evrtsp_request *req, struct airplay_session *session)
{
  struct output_device *device;
  enum airplay_seq_type seq_type;
  struct pair_result *result;
  int ret;

  seq_type = response_handler_pair_generic(5, req, session);
  if (seq_type != AIRPLAY_SEQ_CONTINUE)
    goto error;

  ret = pair_verify_result(&result, session->pair_verify_ctx);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Pair verify result error: %s\n", pair_verify_errmsg(session->pair_verify_ctx));
      goto error;
    }

  ret = session_cipher_setup(session, result->shared_secret, result->shared_secret_len);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Pair verify error setting up encryption for '%s'\n", session->devname);
      goto error;
    }

  return AIRPLAY_SEQ_CONTINUE;

 error:
  device = outputs_device_get(session->device_id);
  if (!device)
    return AIRPLAY_SEQ_ABORT;

  // Clear auth_key, the device did not accept it, or some other unexpected error
  free(device->auth_key);
  device->auth_key = NULL;

  session->state = AIRPLAY_STATE_AUTH;

  return AIRPLAY_SEQ_ABORT;
}


/* ---------------------- Request/response sequence control ----------------- */

/*
 * Request queueing HOWTO
 *
 * Sending:
 * - increment session->reqs_in_flight and put the context on
 *   session->seq_ctxs
 * - set evrtsp connection closecb to NULL
 *
 * Request callback:
 * - decrement session->reqs_in_flight first thing, even if the callback is
 *   called for error handling (req == NULL or HTTP error code)
 * - take the context off session->seq_ctxs at the same time
 * - if session->reqs_in_flight == 0, setup evrtsp connection closecb
 *
 * When a request fails, the whole AirPlay session is declared failed and
 * torn down by calling session_failure(), even if there are requests
 * queued on the evrtsp connection. There is no reason to think pending
 * requests would work out better than the one that just failed and recovery
 * would be tricky to get right.
 *
 * evrtsp behaviour with queued requests:
 * - request callback is called with req == NULL to indicate a connection
 *   error; if there are several requests queued on the connection, this can
 *   happen for each request if the connection isn't destroyed
 * - the connection is reset, and the closecb is called if the connection was
 *   previously connected. There is no closecb set when there are requests in
 *   flight
 */

static struct airplay_seq_definition airplay_seq_definition[] =
{
  { AIRPLAY_SEQ_START, NULL, start_retry },
  { AIRPLAY_SEQ_START_PLAYBACK, session_connected, start_failure },
  { AIRPLAY_SEQ_PROBE, session_success, probe_retry },
  { AIRPLAY_SEQ_FLUSH, session_status, session_failure },
  { AIRPLAY_SEQ_STOP, session_success, session_failure },
  { AIRPLAY_SEQ_FAILURE, session_success, session_failure},
  { AIRPLAY_SEQ_PIN_START, session_success, session_failure },
  { AIRPLAY_SEQ_SEND_VOLUME, session_status, session_failure },
  { AIRPLAY_SEQ_SEND_TEXT, NULL, session_failure },
  { AIRPLAY_SEQ_SEND_PROGRESS, NULL, session_failure },
  { AIRPLAY_SEQ_SEND_ARTWORK, NULL, session_failure },
  { AIRPLAY_SEQ_SEND_NOWPLAYING, NULL, session_failure },
  { AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, NULL, session_failure },
  { AIRPLAY_SEQ_PAIR_SETUP, session_pair_success, session_failure },
  { AIRPLAY_SEQ_PAIR_VERIFY, session_pair_success, session_failure },
  // Transient pairing only runs during session start (probe converts it to
  // CONTINUE), so a failure here is a start failure. HomePod stereo pairs
  // sporadically reject it shortly after a TEARDOWN; the player's retry gets
  // past that
  { AIRPLAY_SEQ_PAIR_TRANSIENT, session_pair_success, start_retry },
  { AIRPLAY_SEQ_FEEDBACK, NULL, session_failure },
  { AIRPLAY_SEQ_SEND_ANCHOR, NULL, session_failure },
  { AIRPLAY_SEQ_FLUSH_BUFFERED, session_status, session_failure },
  { AIRPLAY_SEQ_FLUSH_OFFSET, NULL, session_failure },
  { AIRPLAY_SEQ_FLUSH_RESUME, NULL, session_failure },
  // An unanswered pause fails the session, as an unanswered anchor does
  { AIRPLAY_SEQ_PAUSE_ANCHOR, NULL, session_failure },
};

// The size of the second array dimension MUST at least be the size of largest
// sequence + 1, because then we can count on a zero terminator when iterating.
// The buffered start adds three POSTs to START_PLAYBACK (which is also the
// longest sequence, with SETPEERSX ahead of SETPEERS), so size for that plus
// the optional auth-setup step and the terminator.
static struct airplay_seq_request airplay_seq_request[][11] =
{
  {
    { AIRPLAY_SEQ_START, "GET /info", EVRTSP_REQ_GET, NULL, response_handler_info_start, NULL, "/info", false },
  },
  {
#if AIRPLAY_USE_AUTH_SETUP
    { AIRPLAY_SEQ_START_PLAYBACK, "auth-setup", EVRTSP_REQ_POST, payload_make_auth_setup, NULL, "application/octet-stream", "/auth-setup", true },
#endif
    // proceed_on_rtsp_not_ok is true because a device may reply with 401 Unauthorized
    // and a WWW-Authenticate header, and then we may need re-run with password auth
    { AIRPLAY_SEQ_START_PLAYBACK, "SETUP (session)", EVRTSP_REQ_SETUP, payload_make_setup_session, response_handler_setup_session, "application/x-apple-binary-plist", NULL, true },
    { AIRPLAY_SEQ_START_PLAYBACK, "RECORD", EVRTSP_REQ_RECORD, payload_make_record, response_handler_record, NULL, NULL, false },
    // SETPEERSX, when the airplay_setpeers setting wants it, else skipped. A
    // refusal does not end the start: the SETPEERS row below is then sent,
    // and is skipped only if SETPEERSX was accepted
    { AIRPLAY_SEQ_START_PLAYBACK, "SETPEERSX", EVRTSP_REQ_SETPEERSX, payload_make_setpeersx, response_handler_setpeersx, "application/x-apple-binary-plist", NULL, true },
    { AIRPLAY_SEQ_START_PLAYBACK, "SETPEERS", EVRTSP_REQ_SETPEERS, payload_make_setpeers, NULL, "/peer-list-changed", NULL, false },
    // Buffered mode, or a speaker with remote_commands (payload_make skips them
    // otherwise): the MediaRemote command table and audio-mode POST bracket
    // SETUP(stream), see payload_make_command_supported_commands. A speaker
    // that refuses the command table can still play, so a refusal does not
    // end the start.
    { AIRPLAY_SEQ_START_PLAYBACK, "POST /command", EVRTSP_REQ_POST, payload_make_command_supported_commands, NULL, "application/x-apple-binary-plist", "/command", true },
    // The empty command table is followed by the full one
    { AIRPLAY_SEQ_START_PLAYBACK, "POST /command (full)", EVRTSP_REQ_POST, payload_make_command_supported_commands_full, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_START_PLAYBACK, "SETUP (stream)", EVRTSP_REQ_SETUP, payload_make_setup_stream, response_handler_setup_stream, "application/x-apple-binary-plist", NULL, false },
    { AIRPLAY_SEQ_START_PLAYBACK, "POST /audioMode", EVRTSP_REQ_POST, payload_make_audio_mode, NULL, "application/x-apple-binary-plist", "/audioMode", false },
    // Some devices (e.g. Sonos Symfonisk) don't register the volume if it isn't last
    { AIRPLAY_SEQ_START_PLAYBACK, "SET_PARAMETER (volume)", EVRTSP_REQ_SET_PARAMETER, payload_make_set_volume, response_handler_volume_start, "text/parameters", NULL, true },
  },
  {
    { AIRPLAY_SEQ_PROBE, "GET /info (probe)", EVRTSP_REQ_GET, NULL, response_handler_info_probe, NULL, "/info", false },
  },
  {
    { AIRPLAY_SEQ_FLUSH, "FLUSH", EVRTSP_REQ_FLUSH, payload_make_flush, response_handler_flush, NULL, NULL, false },
  },
  {
    { AIRPLAY_SEQ_STOP, "TEARDOWN", EVRTSP_REQ_TEARDOWN, payload_make_teardown, response_handler_teardown, NULL, NULL, true },
  },
  {
    { AIRPLAY_SEQ_FAILURE, "TEARDOWN (failure)", EVRTSP_REQ_TEARDOWN, payload_make_teardown, response_handler_teardown_failure, NULL, NULL, false },
  },
  {
    { AIRPLAY_SEQ_PIN_START, "PIN start", EVRTSP_REQ_POST, payload_make_pin_start, response_handler_pin_start, NULL, "/pair-pin-start", false },
  },
  {
    { AIRPLAY_SEQ_SEND_VOLUME, "SET_PARAMETER (volume)", EVRTSP_REQ_SET_PARAMETER, payload_make_set_volume, NULL, "text/parameters", NULL, true },
  },
  {
    { AIRPLAY_SEQ_SEND_TEXT, "SET_PARAMETER (text)", EVRTSP_REQ_SET_PARAMETER, payload_make_send_text, NULL, "application/x-dmap-tagged", NULL, true },
  },
  {
    { AIRPLAY_SEQ_SEND_PROGRESS, "SET_PARAMETER (progress)", EVRTSP_REQ_SET_PARAMETER, payload_make_send_progress, NULL, "text/parameters", NULL, true },
  },
  {
    { AIRPLAY_SEQ_SEND_ARTWORK, "SET_PARAMETER (artwork)", EVRTSP_REQ_SET_PARAMETER, payload_make_send_artwork, NULL, NULL, NULL, true },
  },
  {
    // proceed_on_rtsp_not_ok is true throughout: MediaRemote is a cosmetic
    // add-on to the stream, a device rejecting one of these must never abort
    // playback (mirrors the legacy SEND_TEXT/PROGRESS/ARTWORK sequences).
    // Row order matches the sequence a receiver expects at connect: DEVICE_INFO
    // (once, must precede all other MRP messages) and updateMRSupportedCommands/
    // updateMRNowPlayingClient (once, extended-registration burst) are no-ops
    // via their payload_make gates on every push after the first.
    { AIRPLAY_SEQ_SEND_NOWPLAYING, "POST /command (DEVICE_INFO)", EVRTSP_REQ_POST, payload_make_deviceinfo, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_SEND_NOWPLAYING, "POST /command (NowPlayingInfo replace)", EVRTSP_REQ_POST, payload_make_nowplaying, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_SEND_NOWPLAYING, "POST /command (supported commands)", EVRTSP_REQ_POST, payload_make_mrp_supported_commands, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_SEND_NOWPLAYING, "POST /command (PlaybackState)", EVRTSP_REQ_POST, payload_make_playback_state, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_SEND_NOWPLAYING, "POST /command (NowPlayingClient)", EVRTSP_REQ_POST, payload_make_nowplaying_client, NULL, "application/x-apple-binary-plist", "/command", true },
  },
  {
    { AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, "POST /command (NowPlayingInfo update)", EVRTSP_REQ_POST, payload_make_nowplaying_update, NULL, "application/x-apple-binary-plist", "/command", true },
    { AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, "POST /command (PlaybackState)", EVRTSP_REQ_POST, payload_make_playback_state, NULL, "application/x-apple-binary-plist", "/command", true },
  },
  {
    { AIRPLAY_SEQ_PAIR_SETUP, "pair setup 1", EVRTSP_REQ_POST, payload_make_pair_setup1, response_handler_pair_setup1, "application/octet-stream", "/pair-setup", false },
    { AIRPLAY_SEQ_PAIR_SETUP, "pair setup 2", EVRTSP_REQ_POST, payload_make_pair_setup2, response_handler_pair_setup2, "application/octet-stream", "/pair-setup", false },
    { AIRPLAY_SEQ_PAIR_SETUP, "pair setup 3", EVRTSP_REQ_POST, payload_make_pair_setup3, response_handler_pair_setup3, "application/octet-stream", "/pair-setup", false },
  },
  {
    // Proceed on error is true because we want to delete the device key in the response handler if the verification fails
    { AIRPLAY_SEQ_PAIR_VERIFY, "pair verify 1", EVRTSP_REQ_POST, payload_make_pair_verify1, response_handler_pair_verify1, "application/octet-stream", "/pair-verify", true },
    { AIRPLAY_SEQ_PAIR_VERIFY, "pair verify 2", EVRTSP_REQ_POST, payload_make_pair_verify2, response_handler_pair_verify2, "application/octet-stream", "/pair-verify", false },
  },
  {
    // Some devices (i.e. my ATV4) gives a 470 when trying transient, so we proceed on that so the handler can trigger PIN setup sequence
    { AIRPLAY_SEQ_PAIR_TRANSIENT, "pair setup 1", EVRTSP_REQ_POST, payload_make_pair_setup1, response_handler_pair_setup1, "application/octet-stream", "/pair-setup", true },
    { AIRPLAY_SEQ_PAIR_TRANSIENT, "pair setup 2", EVRTSP_REQ_POST, payload_make_pair_setup2, response_handler_pair_setup2, "application/octet-stream", "/pair-setup", false },
  },
  {
    { AIRPLAY_SEQ_FEEDBACK, "POST /feedback", EVRTSP_REQ_POST, NULL, NULL, NULL, "/feedback", true },
  },
  {
    { AIRPLAY_SEQ_SEND_ANCHOR, "SETRATEANCHORTIME", EVRTSP_REQ_SETRATEANCHORTIME, payload_make_send_anchor, response_handler_send_anchor, "application/x-apple-binary-plist", NULL, true },
  },
  {
    { AIRPLAY_SEQ_FLUSH_BUFFERED, "FLUSHBUFFERED", EVRTSP_REQ_FLUSHBUFFERED, payload_make_flush_buffered, response_handler_flush_buffered, "application/x-apple-binary-plist", NULL, false },
  },
  {
    { AIRPLAY_SEQ_FLUSH_OFFSET, "FLUSHBUFFERED (offset)", EVRTSP_REQ_FLUSHBUFFERED, payload_make_flush_buffered, response_handler_flush_offset, "application/x-apple-binary-plist", NULL, false },
  },
  {
    { AIRPLAY_SEQ_FLUSH_RESUME, "FLUSHBUFFERED (resume)", EVRTSP_REQ_FLUSHBUFFERED, payload_make_flush_buffered, response_handler_flush_resume, "application/x-apple-binary-plist", NULL, false },
  },
  {
    { AIRPLAY_SEQ_PAUSE_ANCHOR, "SETRATEANCHORTIME (pause)", EVRTSP_REQ_SETRATEANCHORTIME, payload_make_pause_anchor, response_handler_pause_anchor, "application/x-apple-binary-plist", NULL, true },
  },
};


// Takes a context off the session's list of queued requests. The list is as
// long as the number of requests in flight, a handful at most
static void
seq_ctx_unlink(struct airplay_session *session, struct airplay_seq_ctx *seq_ctx)
{
  struct airplay_seq_ctx **p;

  for (p = &session->seq_ctxs; *p; p = &(*p)->next)
    {
      if (*p == seq_ctx)
	{
	  *p = seq_ctx->next;
	  seq_ctx->next = NULL;
	  return;
	}
    }
}

#ifdef STORM_DEBUG
// Test builds only: OWNTONE_STORM_DROP_TEARDOWN_ANSWERS=1 in the environment
// at start makes every TEARDOWN go unanswered as far as a session can tell
static bool
storm_drop_teardown_answers(void)
{
  static int drop = -1;
  const char *val;

  if (drop < 0)
    {
      val = getenv("OWNTONE_STORM_DROP_TEARDOWN_ANSWERS");
      drop = (val && strcmp(val, "1") == 0);
      if (drop)
	DPRINTF(E_LOG, L_AIRPLAY, "Storm debug: TEARDOWN answers will be dropped\n");
    }

  return drop;
}
#endif

static void
sequence_continue_cb(struct evrtsp_request *req, void *arg)
{
  struct airplay_seq_ctx *seq_ctx = arg;
  struct airplay_seq_request *cur_request = seq_ctx->cur_request;
  struct airplay_session *session = seq_ctx->session;
  enum airplay_seq_type seq_type;

  session->reqs_in_flight--;
  seq_ctx_unlink(session, seq_ctx);
  if (!session->reqs_in_flight)
    evrtsp_connection_set_closecb(session->ctrl, rtsp_close_cb, session);

#ifdef STORM_DEBUG
  // Test builds only: the TEARDOWN's answer is thrown away unseen, so a stop
  // takes the path of a receiver that never answers
  if (req && cur_request->rtsp_type == EVRTSP_REQ_TEARDOWN && storm_drop_teardown_answers())
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Storm debug: answer to %s from '%s' dropped\n", cur_request->name, session->devname);
      free(seq_ctx);
      return;
    }
#endif

  // Once a stop has begun nothing but the TEARDOWN's answer is acted on,
  // whatever it says: a flush answer would make the session connected again,
  // and a refusal would end the session before the TEARDOWN is written. No
  // answer at all still ends the session, which then reports stopped
  if (req && session->stopping && (session->state & AIRPLAY_STATE_F_CONNECTED)
      && cur_request->rtsp_type != EVRTSP_REQ_TEARDOWN)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "Answer to %s from '%s' not acted on, the session is stopping\n", cur_request->name, session->devname);
      free(seq_ctx);
      return;
    }

  if (!req)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "No response to %s from '%s'\n", cur_request->name, session->devname);
      session_fail_reason(session, (session->answered || session->encrypted_ok) ? OUTPUT_FAILURE_TIMEOUT : OUTPUT_FAILURE_UNREACHABLE);
      // The keys have already worked on this connection, so this timeout
      // cannot be an auth rejection - do not cost the user their pairing.
      if (session->encrypted_ok)
	session->protocol_error = true;
      // A receiver that drops the connection or never answers rather than
      // refusing SETPEERSX is sent SETPEERS when it is next started, so it is
      // not failed on every start
      if (cur_request->rtsp_type == EVRTSP_REQ_SETPEERSX)
	{
	  DPRINTF(E_WARN, L_AIRPLAY, "'%s' did not answer SETPEERSX, using SETPEERS from its next start\n", session->devname);
	  setpeersx_refused_set(session->device_id);
	}
      goto error;
    }

  session->answered = true;

  if (req->response_code != RTSP_OK)
    {
      if (!cur_request->proceed_on_rtsp_not_ok)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Response to %s from '%s' was negative, aborting (%d %s)\n", cur_request->name, session->devname, req->response_code, req->response_code_line);
	  // An authentication answer, or any answer during PIN pairing, is the
	  // password state's to report
	  if (req->response_code != RTSP_UNAUTHORIZED && req->response_code != RTSP_CONNECTION_AUTH_REQUIRED
	      && session->state != AIRPLAY_STATE_AUTH)
	    session_fail_reason(session, OUTPUT_FAILURE_REFUSED);
	  goto error;
	}

      DPRINTF(E_WARN, L_AIRPLAY, "Response to %s from '%s' was negative, proceeding anyway (%d %s)\n", cur_request->name, session->devname, req->response_code, req->response_code_line);
    }

  // We don't check that the reply CSeq matches the request CSeq, because some
  // targets like Reflector and AirFoil don't return the CSeq according to the
  // rtsp spec. And the CSeq is not really important anyway.

  if (session->control_cipher_ctx)
    session->encrypted_ok = true;

  if (cur_request->response_handler)
    {
      seq_type = cur_request->response_handler(req, session);
      if (seq_type != AIRPLAY_SEQ_CONTINUE)
	{
	  if (seq_type == AIRPLAY_SEQ_SUSPEND)
	    {
	      // The handler has handed work to another thread, or is waiting for
	      // an event, and will have the sequence resumed with
	      // sequence_resume(). Treat the pause like a
	      // request in flight: errors on the connection surface when the
	      // next request is sent, as they do for any queued request.
	      if (session->suspended_seq_ctx)
		DPRINTF(E_LOG, L_AIRPLAY, "Bug! Sequence suspended twice on '%s'\n", session->devname);

	      session->suspended_seq_ctx = seq_ctx;
	      evrtsp_connection_set_closecb(session->ctrl, NULL, NULL);

	      // Work queued by the handler is only handed out once the sequence
	      // is parked, since a job whose session has no parked sequence is
	      // dropped
	      pair_jobs_dispatch();
	      return;
	    }

	  if (seq_type == AIRPLAY_SEQ_ABORT)
	    goto error;

	  // Handler wanted to start a new sequence
	  sequence_start(seq_type, seq_ctx->session, seq_ctx->payload_make_arg, seq_ctx->log_caller);
	  free(seq_ctx);
	  return;
	}
    }

  seq_ctx->cur_request++;

  if (seq_ctx->cur_request->name)
    {
      sequence_continue(seq_ctx);
      return;
    }

  if (seq_ctx->on_success)
    seq_ctx->on_success(session);

  free(seq_ctx);
  return;

 error:
  if (seq_ctx->on_error)
    seq_ctx->on_error(session);

  free(seq_ctx);
}

static void
sequence_continue(struct airplay_seq_ctx *seq_ctx)
{
  struct airplay_session *session = seq_ctx->session;
  struct airplay_seq_request *cur_request = seq_ctx->cur_request;
  struct evrtsp_request *req = NULL;
  const char *uri;
  uint64_t start_ms;
  uint64_t took_ms;
  uint64_t start_cpu_us;
  unsigned int cpu_ms;
  size_t bytes;
  int ret;

  start_ms = monotonic_ms();
  start_cpu_us = thread_cpu_us();

  req = evrtsp_request_new(sequence_continue_cb, seq_ctx);
  if (!req)
    goto error;

  ret = request_headers_add(req, session, cur_request->rtsp_type);
  if (ret < 0)
    goto error;

  if (cur_request->content_type)
    evrtsp_add_header(req->output_headers, "Content-Type", cur_request->content_type);

  if (cur_request->payload_make)
    {
      ret = cur_request->payload_make(req, session, seq_ctx->payload_make_arg);
      if (ret > 0) // Skip to next request in sequence, if none -> sequence done
        {
	  seq_ctx->cur_request++;
	  if (!seq_ctx->cur_request->name)
	    {
	      // Every remaining request was skipped, so the sequence is
	      // complete. A normal outcome for sequences whose rows gate
	      // themselves out (once-per-session sends, deduplicated
	      // pushes) - complete like any other success rather than
	      // failing the session.
	      evrtsp_request_free(req);
	      if (seq_ctx->on_success)
		seq_ctx->on_success(session);
	      free(seq_ctx);
	      return;
	    }

	  evrtsp_request_free(req);
	  sequence_continue(seq_ctx);
	  return;
        }
      else if (ret < 0)
	goto error;
    }

  uri = (cur_request->uri) ? cur_request->uri : session->session_url;

  DPRINTF(E_DBG, L_AIRPLAY, "%s: Sending %s to '%s'\n", seq_ctx->log_caller, cur_request->name, session->devname);

  // The request is not ours once it has been made, so take its size first
  bytes = evbuffer_get_length(req->output_buffer);

  ret = evrtsp_make_request(session->ctrl, req, cur_request->rtsp_type, uri);
  if (ret < 0)
    {
      // A failed connect leaves req queued on session->ctrl, which frees it.
      // A connect is the only way this fails, e.g. with no route to the
      // receiver
      req = NULL;
      session_fail_reason(session, OUTPUT_FAILURE_UNREACHABLE);
      goto error;
    }

  took_ms = monotonic_ms() - start_ms;
  cpu_ms = (unsigned int)((thread_cpu_us() - start_cpu_us) / 1000);
  if (took_ms >= AIRPLAY_REQUEST_BUILD_SLOW_MS)
    DPRINTF(E_INFO, L_AIRPLAY, "%s: %s to '%s' built and queued in %u ms (%u ms on cpu, %zu bytes)\n", seq_ctx->log_caller, cur_request->name, session->devname, (unsigned int)took_ms, cpu_ms, bytes);
  else
    DPRINTF(E_DBG, L_AIRPLAY, "%s: %s to '%s' built and queued in %u ms (%u ms on cpu, %zu bytes)\n", seq_ctx->log_caller, cur_request->name, session->devname, (unsigned int)took_ms, cpu_ms, bytes);

  evrtsp_connection_set_closecb(session->ctrl, NULL, NULL);

  session->reqs_in_flight++;
  seq_ctx->next = session->seq_ctxs;
  session->seq_ctxs = seq_ctx;

  return;

 error:
  DPRINTF(E_LOG, L_AIRPLAY, "%s: Error sending %s to '%s'\n", seq_ctx->log_caller, cur_request->name, session->devname);

  if (req)
    evrtsp_request_free(req);

  // Sets status to FAILED, gives status to player and frees session. Must be
  // deferred, otherwise sequence_start() could invalidate the session, meaning
  // any dereference of the session by the caller after sequence_start() would
  // segfault.
  deferred_session_failure(session);

  free(seq_ctx);
}

// Continues a sequence parked by AIRPLAY_SEQ_SUSPEND: advances past the row
// whose handler suspended and sends the next one. With ok false the sequence
// ends through its error callback instead, as a negative response would have
// ended it.
static void
sequence_resume(struct airplay_session *session, bool ok)
{
  struct airplay_seq_ctx *seq_ctx = session->suspended_seq_ctx;

  session->suspended_seq_ctx = NULL;
  if (!seq_ctx)
    return; // Nothing parked, a teardown or the watchdog got there first

  if (!ok)
    {
      if (seq_ctx->on_error)
	seq_ctx->on_error(session); // May free the session, no use of it after this

      free(seq_ctx);
      return;
    }

  seq_ctx->cur_request++;

  if (!seq_ctx->cur_request->name)
    {
      if (seq_ctx->on_success)
	seq_ctx->on_success(session);

      free(seq_ctx);
      return;
    }

  sequence_continue(seq_ctx);
}

// The connection's limit for a sequence: the sequences that start a speaker up
// to and including pairing have AIRPLAY_START_TIMEOUT_SEC, a playback flush,
// which a player command waits for, AIRPLAY_FLUSH_TIMEOUT_SEC, and the rest
// the default (-1). The limit is the connection's, set at each sequence start,
// so it holds while that sequence is the newest
static int
sequence_timeout(enum airplay_seq_type seq_type)
{
  switch (seq_type)
    {
      case AIRPLAY_SEQ_START:
      case AIRPLAY_SEQ_PROBE:
      case AIRPLAY_SEQ_PAIR_TRANSIENT:
      case AIRPLAY_SEQ_PAIR_VERIFY:
	return AIRPLAY_START_TIMEOUT_SEC;
      case AIRPLAY_SEQ_FLUSH:
      case AIRPLAY_SEQ_FLUSH_BUFFERED:
	return AIRPLAY_FLUSH_TIMEOUT_SEC;
      default:
	return -1;
    }
}

// All errors that may occur during a sequence are called back async
static void
sequence_start(enum airplay_seq_type seq_type, struct airplay_session *session, void *arg, const char *log_caller)
{
  struct airplay_seq_ctx *seq_ctx;

  CHECK_NULL(L_AIRPLAY, seq_ctx = calloc(1, sizeof(struct airplay_seq_ctx)));

  // Up to and including pair-verify the connection and each request give up
  // quickly. From SETUP on the defaults apply: a SETUP that gets no answer is
  // taken for a rejection of our keys, which are then cleared, so it is given
  // time to be answered. The value is read each time a phase begins, and the
  // connection is made by the first request, so this covers the connect too.
  if (session->ctrl)
    evrtsp_connection_set_timeout(session->ctrl, sequence_timeout(seq_type));

  seq_ctx->session = session;
  seq_ctx->cur_request = &airplay_seq_request[seq_type][0]; // First step of the sequence
  seq_ctx->on_success = airplay_seq_definition[seq_type].on_success;
  seq_ctx->on_error = airplay_seq_definition[seq_type].on_error;
  seq_ctx->payload_make_arg = arg;
  seq_ctx->log_caller = log_caller;

  sequence_continue(seq_ctx); // Ownership transferred
}


/* ---------------- Airplay devices discovery - mDNS callback --------------- */
/*                              Thread: main (mdns)                           */

static int
features_parse(struct keyval *features_kv, const char *features_txt, const char *name)
{
  uint64_t features = 0;
  const char *delim_ptr;
  int i, j;

  // Even though features_txt may be two commaseparated values we can pass it to
  // safe_hextou32() which will only convert the first value.
  if ( safe_hextou32(features_txt, (uint32_t *)&features) < 0 ||
       ((delim_ptr = strchr(features_txt, ',')) && safe_hextou32(delim_ptr + 1, ((uint32_t *)&features) + 1) < 0) )
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay '%s': unexpected features field '%s' in TXT record\n", name, features_txt);
      return -1;
    }

  // Walk through the bits
  for (i = 0; i < (sizeof(features) * CHAR_BIT); i++)
    {
      if (((features >> i) & 0x01) == 0)
        continue;

      // Check if we have it in the features map
      for (j = 0; j < ARRAY_SIZE(features_map); j++)
	{
	  if (i == features_map[j].bit)
	    {
	      DPRINTF(E_SPAM, L_AIRPLAY, "Speaker '%s' announced feature %d: '%s'\n", name, i, features_map[j].name);
              keyval_add(features_kv, features_map[j].name, "1");
	      break;
	    }
	}

      if (j == ARRAY_SIZE(features_map))
	DPRINTF(E_SPAM, L_AIRPLAY, "Speaker '%s' announced feature %d: 'Unknown'\n", name, i);
    }

  return 0;
}

static bool
txt_flag_is_true(const char *value)
{
  if (!value)
    return false;

  return (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0);
}

static bool
airplay_name_contains_tv(const char *name)
{
  const char *p;

  if (!name)
    return false;

  for (p = name; *p; p++)
    {
      if (strncasecmp(p, "TV", 2) == 0)
        return true;
    }

  return false;
}

static bool
airplay_is_appletv_device(enum airplay_devtype devtype)
{
  return (devtype == AIRPLAY_DEV_APPLETV || devtype == AIRPLAY_DEV_APPLETV4);
}

// See the forward declaration/comment near the top of this file for the
// rationale: surround is only offered/accepted for a standalone Apple TV,
// not a HomePod, not a stereo-pair member, and not the visible leader of a
// HomePod-behind-Apple-TV proxy group.
static bool
airplay_device_allows_surround(struct output_device *device)
{
  struct airplay_extra *extra;

  if (!device || !device->extra_device_info)
    return false;

  extra = device->extra_device_info;

  if (!airplay_is_appletv_device(extra->devtype))
    return false;

  if (outputs_device_is_tv_proxy_group(device))
    return false;

  if (device->is_grouped)
    return false;

  return true;
}

static bool
airplay_homepod_gid_suffix_is(const char *gid, const char *tsid, const char *suffix)
{
  size_t tsid_len;

  if (!gid || !tsid || !suffix)
    return false;

  tsid_len = strlen(tsid);

  return (strncmp(gid, tsid, tsid_len) == 0 && strcmp(gid + tsid_len, suffix) == 0);
}

static char *
airplay_stereo_group_id_normalize(struct airplay_extra *extra)
{
  // HomePods may advertise a shared pair gid initially and later re-advertise
  // per-member gids such as "<tsid>+0" and "<tsid>+1". The tsid has been the
  // stable pair identifier across those transitions, so prefer it as the
  // runtime grouping key when present.
  if (extra->devtype == AIRPLAY_DEV_HOMEPOD && extra->tsid)
    return safe_strdup(extra->tsid);

  return safe_strdup(extra->gid);
}

static bool
airplay_stereo_leader_is_visible(struct airplay_extra *extra)
{
  if (!extra->igl)
    return false;

  // When HomePods split into per-member gids, both members may advertise
  // igl=1. Observed advertisements use "<tsid>+0" for the visible leader and
  // "<tsid>+1" for the secondary member.
  if (extra->devtype == AIRPLAY_DEV_HOMEPOD && extra->gid && extra->tsid)
    {
      if (airplay_homepod_gid_suffix_is(extra->gid, extra->tsid, "+1"))
        return false;

      if (airplay_homepod_gid_suffix_is(extra->gid, extra->tsid, "+0"))
        return true;
    }

  return true;
}

static void
airplay_stereo_state_set(struct output_device *device, struct airplay_extra *extra)
{
  bool grouped;
  char *group_id;

  // Based on observed HomePod stereo-pair advertisements we only treat a
  // speaker as stereo-grouped when:
  //  - it is a HomePod-class device
  //  - gid is present
  //  - gpn is present (pair name in Home)
  // The runtime group key is normalized separately because HomePods may switch
  // between a shared pair gid and per-member gids while still representing
  // the same stereo pair.
  grouped = (extra->devtype == AIRPLAY_DEV_HOMEPOD && extra->gid && extra->gpn);

  device->leader_hint_gcgl = extra->gcgl;
  device->leader_hint_igl = extra->igl;

  // Persist the raw mDNS gid for cross-referencing Apple TVs with their proxied
  // HomePod groups in output_group_refresh(). Only set when the device
  // advertises a gid (AirPlay 2 devices); RAOP-only devices have no gid.
  if (extra->gid)
    {
      free(device->raw_gid);
      device->raw_gid = safe_strdup(extra->gid);
    }

  if (!grouped)
    {
      if (airplay_is_appletv_device(extra->devtype) && !airplay_name_contains_tv(device->name))
        device->display_name = safe_asprintf("%s (TV)", device->name);
      else
        device->display_name = safe_strdup(device->name);

      return;
    }

  group_id = airplay_stereo_group_id_normalize(extra);

  device->group_id = group_id;
  device->group_name = safe_strdup(extra->gpn);
  device->is_grouped = 1;
  device->is_group_leader = airplay_stereo_leader_is_visible(extra);
  device->is_group_hidden = !device->is_group_leader;
  device->group_leader_id = device->is_group_leader ? device->id : 0;

  if (device->is_group_leader)
    device->display_name = safe_asprintf("%s (Stereo)", extra->gpn);
  else
    device->display_name = safe_strdup(device->name);
}

static void
airplay_stereo_metadata_log(struct output_device *device, struct airplay_extra *extra)
{
  const char *gid = extra->gid ? extra->gid : "(null)";
  const char *gpn = extra->gpn ? extra->gpn : "(null)";
  const char *tsid = extra->tsid ? extra->tsid : "(null)";
  const char *group_id = device->group_id ? device->group_id : "(null)";
  const char *display_name = device->display_name ? device->display_name : device->name;

  DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s': stereo metadata gid=%s, gpn='%s', tsid=%s, gcgl=%u, igl=%u\n",
          device->name, gid, gpn, tsid, extra->gcgl, extra->igl);

  DPRINTF(E_DBG, L_AIRPLAY,
          "AirPlay device '%s': derived stereo state type=%s, raw gid=%s, normalized group_id=%s, gpn='%s', tsid=%s, gcgl=%u, igl=%u, is_grouped=%u, is_group_leader=%u, is_group_hidden=%u, display_name='%s'\n",
          device->name, airplay_devtype[extra->devtype], gid, group_id, gpn, tsid,
          extra->gcgl, extra->igl, device->is_grouped, device->is_group_leader,
          device->is_group_hidden, display_name);

  if ((extra->gcgl || extra->igl) && !extra->gid)
    DPRINTF(E_WARN, L_AIRPLAY, "AirPlay stereo metadata inconsistency for device '%s': leader flags set but gid missing\n",
            device->name);

  if (!extra->gid)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s': no stereo metadata present\n", device->name);
      return;
    }

  if (!device->is_grouped)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s': gid present but not classified as stereo pair (type=%s, gpn='%s')\n",
              device->name, airplay_devtype[extra->devtype], gpn);
      return;
    }

  // Demoted to E_DBG - duplicates the log-on-change summary emitted by
  // output_group_refresh() (outputs.c) at E_INFO, so this would otherwise
  // re-log identical state on every mDNS callback pass.
  DPRINTF(E_DBG, L_AIRPLAY, "AirPlay stereo group detected for device '%s': group id=%s, raw gid=%s, group name='%s'\n",
          device->name, group_id, gid, gpn);

  if (device->is_group_leader)
    DPRINTF(E_DBG, L_AIRPLAY, "AirPlay stereo leader detected: device '%s', group id=%s, raw gid=%s, group name='%s'\n",
            device->name, group_id, gid, gpn);
  else
    DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s': classified as stereo member, leader=0\n", device->name);
}


/* Examples of txt content:
 * Airport Express 2:
     ["pk=7de...39" "gcgl=0" "gid=0fd...4" "pi=0fd...a4" "srcvers=366.0" "protovers=1.1" "serialNumber=C8...R" "manufacturer=Apple Inc." "model=AirPort10,115" "flags=0x4" "fv=p20.78100.3" "rsf=0x0" "features=0x445D0A00,0x1C340" "deviceid=74:1B:B2:D1:1A:B7" "acl=0"]
 * Apple TV 4:
     ["vv=2" "osvers=14.2" "srcvers=525.38.42" "pk=c4e...c88" "psi=67C...DBC" "pi=b0b...da0" "protovers=1.1" "model=AppleTV5,3" "gcgl=1" "igl=1" "gid=B...73" "flags=0x244" "features=0x5A7FDFD5,0x3C155FDE" "fex=1d9/Wt5fFTw" "deviceid=AA:BB:CC:DD:EE:FF" "btaddr=D0:00:44:66:BB:66" "acl=0"]
  * Roku
     ["pk=xxxxxxxxx” "gcgl=0" "gid=xxxxxxx” "psi=xxxxx” "pi=8A:71:CA:EF:xxxx" "srcvers=377.28.01" "protovers=1.1" "serialNumber=xxxxxxx” "manufacturer=Roku" "model=3810X" "flags=0x644" "at=0x3" "fv=p20.9.40.4190" "rsf=0x3" "features=0x7F8AD0,0x10BCF46" "deviceid=8A:71:CA:xxxxx” "acl=0"]
  * Samsung TV
     ["pk=7xxxxxxxxxx” "gcgl=0" "gid=xxxxxxxxxxx” "psi=xxxxxxx” "pi=4C:6F:64:xxxxxxx” "srcvers=377.17.24.6" "protovers=1.1" "serialNumber=xxxxxxx” "manufacturer=Samsung" "model=UNU7090" "flags=0x244" "fv=p20.0.1" "rsf=0x3" "features=0x7F8AD0,0x38BCB46" "deviceid=64:1C:AE:xxxxx” "acl=0"]
 * HomePod
     ["vv=2" "osvers=14.3" "srcvers=530.6" "pk=..." "psi=31...D3" "pi=fd...87" "protovers=1.1" "model=AudioAccessory1,1" "tsid=4...E" "gpn=name" "gcgl=1" "igl=1" "gid=4...E" "flags=0x1a404" "features=0x4A7FCA00,0x3C356BD0" "fex=AMp/StBrNTw" "deviceid=D4:...:C1" "btaddr=5E:...:F1" "acl=0"]
 *
 * Observed HomePod stereo-pair behavior in the field:
 *  - both members may initially share the same gid and gpn
 *  - later advertisements may split gid into per-member values such as
 *    "<tsid>+0" and "<tsid>+1"
 *  - both may advertise gcgl=1
 *  - igl=1 appears to identify the visible leader more reliably
 *  - when the gid splits per member, tsid remains the stable pair identifier
 *  - a "<tsid>+0" gid has identified the visible leader more reliably than
 *    igl alone in those split-gid advertisements
 * Sonos Symfonisk
     ["pk=e5...1c" "gcgl=0" "gid=[uuid]" "pi=[uuid]" "srcvers=366.0" "protovers=1.1" "serialNumber=xx" "manufacturer=Sonos" "model=Bookshelf" "flags=0x4" "fv=p20.63.2-88230" "rsf=0x0" "features=0x445F8A00,0x1C340" "deviceid=11:22:33:44:55:66" "acl=0"]
  * Marantz NR1607 and SR6009 (which don't support pairing)
     ["srcvers=190.9.p6" "model=NR1607" "fv=p105321.1400.0" "flags=0x4" "features=0x444F8A00" "deviceid=00:06:12:12:12:12"]
     ["srcvers=190.9" "seed=99" "model=SR6009" "flags=0x4" "features=0x444F8A00" "deviceid=00:06:12:12:12:12"]
  * Apple TV 3 (pairing supported, but not encryption)
     ["vv=2" "srcvers=220.68" "pi=24...08" "pk=4b...48" "pw=1" "model=AppleTV3,1" "flags=0xc4" "features=0x5A7FFFF7,0xE" "deviceid=70:73:12:12:12:12"]
  * Libratone Loop
     ["srcvers=190.9" "seed=99" "model=LibratoneLoop1" "flags=0x4" "features=0x444C0A00" "deviceid=XX:XX:XX:XX:XX:XX"]
 */
// Proactively learn a device's concrete buffered formats. Many AirPlay 2
// speakers also advertise the classic protocol, so under "auto" they resolve to
// that path and are never asked for their buffered formats - which keeps them
// off buffered indefinitely. When a device's mDNS advertisement claims buffered
// support, run a one-off GET /info against its AirPlay 2 candidate (independent
// of whichever transport it currently resolves to) so the learned formats can
// promote it to buffered on the next start. The mDNS claim only triggers the
// probe; the decision still rests on the concrete formats the probe returns, so
// a device that lists none simply stays where it was.
static void
airplay_buffered_capability_probe_maybe(uint64_t device_id)
{
  struct output_device *device;
  struct airplay_session *s;

  device = outputs_device_get(device_id);
  if (!device || !device->candidate_airplay2)
    return;

  // Already learned - nothing to gain from probing again.
  if (outputs_device_buffered_capable(device))
    return;

  // One attempt per device per run: keeps repeated mDNS re-advertisements from
  // re-firing, including for a device that claims the capability but lists no
  // usable format (which would otherwise never satisfy the check above).
  if (device->buffered_probe_attempted)
    return;

  // Don't race an existing session or an in-flight probe for this device.
  for (s = airplay_sessions; s; s = s->next)
    if (s->device_id == device_id)
      return;

  device->buffered_probe_attempted = true;

  DPRINTF(E_INFO, L_AIRPLAY, "Probing '%s' for buffered-audio capability (advertised via mDNS)\n", device->name);

  // Probe the AirPlay 2 candidate directly: its address and extra info are
  // always correct for AirPlay, whereas the canonical device may currently hold
  // the classic-protocol transport fields. The candidate shares the canonical's
  // id, so the /info handler attributes the learned formats to the canonical.
  airplay_device_capability_probe(device->candidate_airplay2);
}

// airplay_buffered_capability_probe_maybe() (and everything it calls -
// outputs_device_get(), session_make(), session_connection_setup(), ...) is
// Thread: player code: it walks and dereferences the live output_device list
// (name/v4_address/v6_address, candidate_airplay2, ...) with no locking of
// its own, relying on the player thread being the only thread that ever
// touches those fields. Its trigger, however, is a device's mDNS
// advertisement, detected in airplay_device_cb() below on Thread: main
// (mdns), where the player thread may concurrently free and replace the same
// device's strings (candidate_store()/effective_candidate_apply()). The probe
// must therefore never run on the mdns thread: route it through
// evbase_player, like deferred_session_stop_cb() above, carrying only the
// stable device id and looking the device up fresh on the player thread.
struct airplay_buffered_probe_ctx
{
  uint64_t device_id;
};

static void
airplay_buffered_capability_probe_deferred_cb(int fd, short what, void *arg)
{
  struct airplay_buffered_probe_ctx *ctx = arg;

  airplay_buffered_capability_probe_maybe(ctx->device_id);
  free(ctx);
}

// Returns true if this is a genuinely new device, or its address/port/
// features changed since we last logged it; updates the cache as a side
// effect (so a subsequent unchanged re-resolve returns false). If the fixed
// cache is full of distinct device ids, slot 0 is overwritten; the worst
// case is one extra E_INFO log for the bumped-out device next time it
// resolves, not a correctness issue.
static bool
airplay_seen_device_changed(uint64_t id, int family, const char *address, int port, const char *features)
{
  struct airplay_seen_device *slot;
  int i;

  // Keyed by (id, family): a dual-stack device resolves on both AF_INET and
  // AF_INET6 with different addresses, so a shared slot would see-saw
  // between the two and defeat the dedup.
  slot = NULL;
  for (i = 0; i < AIRPLAY_SEEN_DEVICES_MAX; i++)
    {
      if (airplay_seen_devices[i].valid && airplay_seen_devices[i].id == id && airplay_seen_devices[i].family == family)
	{
	  slot = &airplay_seen_devices[i];
	  break;
	}
    }

  if (!slot)
    {
      for (i = 0; i < AIRPLAY_SEEN_DEVICES_MAX; i++)
	{
	  if (!airplay_seen_devices[i].valid)
	    {
	      slot = &airplay_seen_devices[i];
	      break;
	    }
	}
    }

  if (!slot)
    slot = &airplay_seen_devices[0];

  if (slot->valid && slot->id == id && slot->family == family
      && slot->address && strcmp(slot->address, address) == 0
      && slot->port == port
      && slot->features && strcmp(slot->features, features) == 0)
    {
      return false;
    }

  free(slot->address);
  free(slot->features);
  slot->id = id;
  slot->family = family;
  slot->address = strdup(address);
  slot->port = port;
  slot->features = strdup(features);
  slot->valid = true;
  if (!slot->address || !slot->features)
    {
      // OOM: drop the slot rather than keep a half-valid entry; the only
      // cost is an extra E_INFO next resolve.
      free(slot->address);
      free(slot->features);
      slot->address = NULL;
      slot->features = NULL;
      slot->valid = false;
    }

  return true;
}

// Invalidates the (id, family) cache slot when the device says goodbye,
// so a later reappearance with unchanged details is still logged at E_INFO
// as a genuine re-add rather than being demoted as an unchanged re-resolve.
static void
airplay_seen_device_forget(uint64_t id, int family)
{
  int i;

  for (i = 0; i < AIRPLAY_SEEN_DEVICES_MAX; i++)
    {
      if (airplay_seen_devices[i].valid && airplay_seen_devices[i].id == id && airplay_seen_devices[i].family == family)
	{
	  free(airplay_seen_devices[i].address);
	  free(airplay_seen_devices[i].features);
	  airplay_seen_devices[i].address = NULL;
	  airplay_seen_devices[i].features = NULL;
	  airplay_seen_devices[i].valid = false;
	  return;
	}
    }
}

static void
airplay_device_cb(const char *name, const char *type, const char *domain, const char *hostname, int family, const char *address, int port, struct keyval *txt)
{
  struct output_device *device;
  struct airplay_extra *extra;
  struct keyval features_kv = { 0 };
  cfg_t *devcfg;
  cfg_opt_t *cfgopt;
  const char *p;
  const char *nickname = NULL;
  const char *password = NULL;
  const char *features;
  uint64_t id;
  bool advertises_buffered = false;
  bool wants_nowplaying_features = false;
  bool sends_own_buttons = false;
  bool device_changed;
  int ret;

  if (port > 0)
    {
      p = keyval_get(txt, "deviceid");
      if (!p)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "AirPlay device '%s' is missing a device ID\n", name);
	  return;
	}

      ret = device_id_colon_parse(&id, p);
      if (ret < 0)
	{
	  DPRINTF(E_LOG, L_AIRPLAY, "Could not extract AirPlay device ID ('%s'): %s\n", name, p);
	  return;
	}
    }
  else
    {
      ret = device_id_find_byname(&id, name);
      if (ret < 0)
	{
	  // Benign churn - a goodbye for a device we never added (or
	  // already removed); demoted from E_WARN since it's a routine
	  // no-op, not an error.
	  DPRINTF(E_DBG, L_AIRPLAY, "Could not remove, AirPlay device '%s' not in our list\n", name);
	  return;
	}
    }

  DPRINTF(E_DBG, L_AIRPLAY, "Event for AirPlay device '%s' (port %d, id %" PRIx64 ", Active-Remote %" PRIu32 ")\n", name, port, id, (uint32_t)id);

  devcfg = cfg_gettsec(cfg, "airplay", name);
  if (devcfg && cfg_getbool(devcfg, "exclude"))
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Excluding AirPlay device '%s' as set in config\n", name);
      return;
    }
  if (devcfg && cfg_getbool(devcfg, "permanent") && (port < 0))
    {
      DPRINTF(E_INFO, L_AIRPLAY, "AirPlay device '%s' disappeared, but set as permanent in config\n", name);
      return;
    }
  if (outputs_exclusive_mode_get() && !(devcfg && cfg_getbool(devcfg, "exclusive")))
    {
      DPRINTF(E_INFO, L_AIRPLAY, "AirPlay device '%s' ignored, other speaker(s) set as exclusive\n", name);
      return;
    }
  if (devcfg && cfg_getbool(devcfg, "airplay2_disable"))
    {
      DPRINTF(E_INFO, L_AIRPLAY, "Disabling AirPlay 2 for device '%s' as set in config\n", name);
      return;
    }
  if (devcfg && cfg_getstr(devcfg, "nickname"))
    {
      nickname = cfg_getstr(devcfg, "nickname");
    }
  if (devcfg && cfg_getstr(devcfg, "password"))
    {
      password = cfg_getstr(devcfg, "password");
    }

  CHECK_NULL(L_AIRPLAY, device = calloc(1, sizeof(struct output_device)));
  CHECK_NULL(L_AIRPLAY, extra = calloc(1, sizeof(struct airplay_extra)));

  device->id = id;
  device->name = nickname ? strdup(nickname) : strdup(name);
  device->password = password;
  device->type = OUTPUT_TYPE_AIRPLAY;
  device->type_name = outputs_name(device->type);
  device->extra_device_info = extra;
  device->supported_formats = MEDIA_FORMAT_ALAC;

  extra->mdns_name = strdup(name); // Used for identifying device when it disappears

  if (port < 0)
    {
      // Device stopped advertising
      airplay_seen_device_forget(id, family);

      switch (family)
	{
	  case AF_INET:
	    device->v4_port = 1;
	    break;

	  case AF_INET6:
	    device->v6_port = 1;
	    break;
	}

      ret = player_device_remove(device);
      if (ret < 0)
	goto free_device;

      return;
    }

  // Features, see features_map[]
  features = keyval_get(txt, "features");
  if (!features)
    {
      DPRINTF(E_WARN, L_AIRPLAY, "Not using AirPlay 2 for device '%s' as it does not have required 'features' in TXT field\n", name);
      goto free_device;
    }

  ret = features_parse(&features_kv, features, name);
  if (ret < 0)
    goto free_device;

  if (!keyval_get(&features_kv, "SupportsAirPlayAudio"))
    {
      DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s' does not support audio\n", name);
      goto free_device;
    }
  if (!keyval_get(&features_kv, "SupportsCoreUtilsPairingAndEncryption"))
    {
      DPRINTF(E_DBG, L_AIRPLAY, "AirPlay device '%s' does not support pairing/encryption, falling back to RAOP\n", name);
      goto free_device;
    }

  if (keyval_get(&features_kv, "MetadataFeatures_0"))
    extra->wanted_metadata |= AIRPLAY_MD_WANTS_ARTWORK;
  if (keyval_get(&features_kv, "MetadataFeatures_1"))
    extra->wanted_metadata |= AIRPLAY_MD_WANTS_PROGRESS;
  if (keyval_get(&features_kv, "MetadataFeatures_2"))
    extra->wanted_metadata |= AIRPLAY_MD_WANTS_TEXT;
  // MetadataFeatures_3 (bit 50) advertises the MediaRemote bplist channel.
  // Remember it here; it is applied below, after the device config is read.
  if (keyval_get(&features_kv, "MetadataFeatures_3"))
    wants_nowplaying_features = true;
  if (keyval_get(&features_kv, "Authentication_8"))
    extra->supports_auth_setup = 1;
  if (keyval_get(&features_kv, "SupportsPTP") && !(devcfg && cfg_getbool(devcfg, "ptp_disable")) && !airplay_ptp_is_disabled)
    extra->use_ptp = 1;
  if (keyval_get(&features_kv, "SupportsSetPeersExtendedMessage"))
    extra->supports_setpeersx = true;
  // SupportsHangdogRemoteControl (bit 58): the receiver sends its own
  // buttons to any sender, so it does not need remote_commands (below)
  if (keyval_get(&features_kv, "SupportsHangdogRemoteControl"))
    sends_own_buttons = true;

  // Whether the device claims buffered-audio support in its mDNS advertisement.
  // This claim is not trusted for the routing decision (some receivers set it
  // without reliably playing buffered) - it only decides whether it is worth
  // proactively probing GET /info to learn the concrete formats, which is what
  // the decision actually uses.
  if (keyval_get(&features_kv, "SupportsBufferedAudio"))
    advertises_buffered = true;

  // Currently always true since no SupportsCoreUtilsPairingAndEncryption means we fall back to RAOP
  extra->supports_encryption = 1;

  keyval_clear(&features_kv);

  // Only default audio quality supported so far
  device->quality.sample_rate = AIRPLAY_QUALITY_SAMPLE_RATE_DEFAULT;
  device->quality.bits_per_sample = AIRPLAY_QUALITY_BITS_PER_SAMPLE_DEFAULT;
  device->quality.channels = AIRPLAY_QUALITY_CHANNELS_DEFAULT;

  if (!quality_is_equal(&device->quality, &airplay_quality_default))
    DPRINTF(E_INFO, L_AIRPLAY, "Device '%s' requested non-default audio quality (%d/%d/%d)\n",
                                device->name, device->quality.sample_rate, device->quality.bits_per_sample, device->quality.channels);

  // Device type
  extra->devtype = AIRPLAY_DEV_OTHER;
  p = keyval_get(txt, "model");

  if (!p)
    extra->devtype = AIRPLAY_DEV_OTHER;
  else if (strncmp(p, "AirPort4", strlen("AirPort4")) == 0)
    extra->devtype = AIRPLAY_DEV_APEX2_80211N; // Second generation
  else if (strncmp(p, "AirPort", strlen("AirPort")) == 0)
    extra->devtype = AIRPLAY_DEV_APEX3_80211N; // Third generation and newer
  else if (strncmp(p, "AppleTV5,3", strlen("AppleTV5,3")) == 0)
    extra->devtype = AIRPLAY_DEV_APPLETV4; // Stream to ATV with tvOS 10 needs to be kept alive
  else if (strncmp(p, "AppleTV", strlen("AppleTV")) == 0)
    extra->devtype = AIRPLAY_DEV_APPLETV;
  else if (strncmp(p, "AudioAccessory", strlen("AudioAccessory")) == 0)
    extra->devtype = AIRPLAY_DEV_HOMEPOD;
  else if (*p == '\0')
    DPRINTF(E_WARN, L_AIRPLAY, "AirPlay device '%s': am has no value\n", name);

  extra->shairport = (p && strstr(p, "ShairportSync"));

  // The MediaRemote now-playing channel goes to every receiver that
  // advertises it (bit 50), whatever its model: a receiver with a screen
  // shows itself paused without it. The per-device config can veto it,
  // mirroring the ptp_disable idiom above.
  if (wants_nowplaying_features && !(devcfg && cfg_getbool(devcfg, "nowplaying_disable")))
    extra->wanted_metadata |= AIRPLAY_MD_WANTS_NOWPLAYING;

  // On by default for every speaker that does not advertise bit 58, whatever
  // its model; a speaker's setting can turn it off
  extra->remote_commands = !sends_own_buttons && config_get_device_bool(name, "remote_commands", true);

  extra->gid = safe_strdup(keyval_get(txt, "gid"));
  extra->gpn = safe_strdup(keyval_get(txt, "gpn"));
  extra->tsid = safe_strdup(keyval_get(txt, "tsid"));
  extra->gcgl = txt_flag_is_true(keyval_get(txt, "gcgl"));
  extra->igl = txt_flag_is_true(keyval_get(txt, "igl"));

  airplay_stereo_state_set(device, extra);

  airplay_stereo_metadata_log(device, extra);

  // Every speaker is retried after a failure unless the user set reconnect
  // false for it
  cfgopt = devcfg ? cfg_getopt(devcfg, "reconnect") : NULL;
  if (cfgopt && cfgopt->nvalues == 1)
    device->resurrect = cfg_opt_getnbool(cfgopt, 0);
  else
    device->resurrect = 1;

  // Demote to E_DBG when this is an unchanged re-resolve of an
  // already-known device (e.g. an Avahi TTL refresh), keep E_INFO for a
  // genuine add or an address/port/features change.
  device_changed = airplay_seen_device_changed(id, family, address, port, features);

  switch (family)
    {
      case AF_INET:
	device->v4_address = strdup(address);
	device->v4_port = port;
	DPRINTF(device_changed ? E_INFO : E_DBG, L_AIRPLAY, "Adding AirPlay device '%s': features %s, type %s, address %s:%d\n",
	  name, features, airplay_devtype[extra->devtype], address, port);
	break;

      case AF_INET6:
	device->v6_address = strdup(address);
	device->v6_port = port;
	DPRINTF(device_changed ? E_INFO : E_DBG, L_AIRPLAY, "Adding AirPlay device '%s': features %s, type %s, address [%s]:%d\n",
	  name, features, airplay_devtype[extra->devtype], address, port);
	break;

      default:
	DPRINTF(E_LOG, L_AIRPLAY, "Error: AirPlay device '%s' has neither ipv4 og ipv6 address\n", name);
	goto free_device;
    }

  ret = player_device_add(device);
  if (ret < 0)
    goto free_device;

  // `device` is now owned by the output layer and may have been freed/merged;
  // use the stable id from here on.
  //
  // The probe itself must run on the player thread (see the comment on
  // airplay_buffered_capability_probe_deferred_cb() above) - defer it via
  // evbase_player rather than calling it directly from this mdns callback.
  if (advertises_buffered)
    {
      struct airplay_buffered_probe_ctx *ctx;
      struct timeval tv;

      CHECK_NULL(L_AIRPLAY, ctx = malloc(sizeof(struct airplay_buffered_probe_ctx)));
      ctx->device_id = id;

      evutil_timerclear(&tv);
      event_base_once(evbase_player, -1, EV_TIMEOUT, airplay_buffered_capability_probe_deferred_cb, ctx, &tv);
    }

  return;

 free_device:
  outputs_device_free(device);
  keyval_clear(&features_kv);
}


/* ---------------------------- Module definitions -------------------------- */
/*                                Thread: player                              */

static int
airplay_device_probe(struct output_device *device, int callback_id)
{
  struct airplay_session *session;

  session = session_make(device, callback_id);
  if (!session)
    return -1;

  session->probing = true;

  sequence_start(AIRPLAY_SEQ_PROBE, session, NULL, "device_probe");

  return 1;
}

// Background capability probe: reads the buffered format list and nothing more.
// Unlike airplay_device_probe(), it never drives pairing/auth (see the
// passive_probe short-circuit in response_handler_info_generic), so discovering
// a device that wants pairing cannot prompt for a PIN or flag it as needing
// authentication. No status callback (-1).
static int
airplay_device_capability_probe(struct output_device *device)
{
  struct airplay_session *session;

  session = session_make(device, -1);
  if (!session)
    return -1;

  session->probing = true;
  session->passive_probe = true;

  sequence_start(AIRPLAY_SEQ_PROBE, session, NULL, "capability_probe");

  return 1;
}

static int
airplay_device_start(struct output_device *device, int callback_id)
{
  struct airplay_session *session;

  session = session_make(device, callback_id);
  if (!session)
    return -1;

  session->audio_suppressed = device->tv_proxy_audio_suppress;
  if (session->audio_suppressed)
    DPRINTF(E_INFO, L_AIRPLAY, "Starting '%s' as TV proxy leader with audio suppressed (followers render; control, anchor, metadata and volume only)\n", device->name);

  sequence_start(AIRPLAY_SEQ_START, session, NULL, "device_start");

  return 1;
}

static int
airplay_device_stop(struct output_device *device, int callback_id)
{
  struct airplay_session *session = device->session;
  struct timeval tv;

  session->callback_id = callback_id;

  // A second stop takes over the report but must not cut the TEARDOWN's
  // wait short
  if (session->stopping)
    return 1;

  session->stopping = true;

  // Deferred, so the backend never calls back inside this call (see
  // deferred_session_stop_cb). The event belongs to the session and is freed
  // with it
  evutil_timerclear(&tv);
  evtimer_add(session->stopev, &tv);

  return 1;
}

static int
airplay_device_flush(struct output_device *device, int callback_id)
{
  struct airplay_session *session = device->session;

  if (session->state != AIRPLAY_STATE_STREAMING)
    return 0; // No-op, nothing to flush

  session->callback_id = callback_id;

  // MediaRemote: a flush is how the player signals a pause to this backend.
  // Push the timeline (elapsed/rate) update BEFORE the state flip - a bare
  // state flip
  // alone leaves the receiver's extrapolated position wrong, since it only
  // recomputes position from a fresh ElapsedTime+Timestamp pair. This is
  // independent of, and does not alter, the actual RTSP FLUSH below.
  if (session->mrp && airplay_cur_metadata)
    {
      session->mrp->paused = true;
      sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, session, airplay_cur_metadata, "POST /command (NowPlayingInfo update, pause)");
    }

  sequence_start(session->buffered_mode ? AIRPLAY_SEQ_FLUSH_BUFFERED : AIRPLAY_SEQ_FLUSH, session, NULL, "flush");

  return 1;
}

// Pushes the MediaRemote timeline for a hold or its end, so the receiver's own
// paused state and ours agree in this and every later push
static void
hold_nowplaying_send(struct airplay_session *session, bool paused)
{
  // Taken here, at the start of the hold, so every push while held says the
  // same; cleared at its end
  session->held_elapsed_s = (paused && airplay_cur_metadata) ? airplay_mrp_elapsed_s(airplay_cur_metadata) : -1.0;

  if (!session->mrp || !airplay_cur_metadata)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "No MediaRemote %s for '%s': no now-playing yet\n", paused ? "pause" : "resume", session->devname);
      return;
    }

  session->mrp->paused = paused;
  sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, session, airplay_cur_metadata,
                 paused ? "POST /command (NowPlayingInfo update, hold)" : "POST /command (NowPlayingInfo update, hold end)");
}

// The kind of hold the session can take now, when it is CONNECTED or
// STREAMING and not stopping: a buffered session is paused in place and sent
// no audio; a real-time one is sent 0 while its audio keeps flowing, so it
// stays in time. buffered_mode is final before CONNECTED, so a session's kind
// cannot change during its hold. Anything else cannot be held.
static enum output_hold_kind
airplay_device_hold_kind(struct output_device *device)
{
  struct airplay_session *session = device->session;

  if (!session || session->stopping ||
      (session->state != AIRPLAY_STATE_CONNECTED && session->state != AIRPLAY_STATE_STREAMING))
    return OUTPUT_HOLD_NONE;

  return session->buffered_mode ? OUTPUT_HOLD_STREAM : OUTPUT_HOLD_MUTE;
}

// Holds or ends the hold of a buffered session whose receiver paused itself.
// While held it is sent no audio (see buffered_frame_send) and a connected
// session is not promoted. Ending the hold of a streaming session flushes it
// and re-anchors it (see response_handler_flush_resume); a connected one is
// promoted by the next write. A TV proxy leader with its audio suppressed
// carries no audio, so only its MediaRemote state changes. Returns 0, or -1
// when the session cannot be held this way.
static int
airplay_device_hold_set(struct output_device *device, bool held)
{
  struct airplay_session *session = device->session;

  if (airplay_device_hold_kind(device) != OUTPUT_HOLD_STREAM)
    return -1;

  if (held)
    {
      if (session->held)
	return 0;

      session->held = true;
      DPRINTF(E_INFO, L_AIRPLAY, "Holding '%s': it paused itself\n", session->devname);
      hold_nowplaying_send(session, true);

      // Every held member is paused in place, not only the one that paused
      // itself: the player holds each member of the row. A session whose
      // anchor is still out is paused when it is accepted
      if (session_pause_due(session))
	sequence_start(AIRPLAY_SEQ_PAUSE_ANCHOR, session, NULL, "hold");
      else
	DPRINTF(E_DBG, L_AIRPLAY, "No pause in place for '%s' yet (state %d, anchor %s)\n",
		session->devname, session->state, airplay_anchor_state_name(session->anchor_state));
      return 0;
    }

  if (!session->held)
    return 0;

  DPRINTF(E_INFO, L_AIRPLAY, "Ending the hold of '%s'\n", session->devname);

  if (session->audio_suppressed || session->state == AIRPLAY_STATE_CONNECTED)
    {
      session->held = false;
      // A connected session sends the resume itself when it is promoted
      if (session->audio_suppressed)
	hold_nowplaying_send(session, false);
      return 0;
    }

  if (session->resume_in_flight)
    {
      DPRINTF(E_DBG, L_AIRPLAY, "'%s' is already resuming\n", session->devname);
      return 0;
    }

  session->resume_in_flight = true;

  // Stays held until the flush is answered
  DPRINTF(E_INFO, L_AIRPLAY, "Resuming '%s' with a flush and a new anchor\n", session->devname);
  sequence_start(AIRPLAY_SEQ_FLUSH_RESUME, session, NULL, "resume");
  return 0;
}

static void
airplay_device_cb_set(struct output_device *device, int callback_id)
{
  struct airplay_session *session = device->session;

  session->callback_id = callback_id;
}

static void
airplay_device_free_extra(struct output_device *device)
{
  struct airplay_extra *extra = device->extra_device_info;

  free(extra->mdns_name);
  free(extra->gid);
  free(extra->gpn);
  free(extra->tsid);
  free(extra);
}

static int
airplay_device_authorize(struct output_device *device, const char *pin, int callback_id)
{
  struct airplay_session *session;

  // Make a session so we can communicate with the device
  session = session_make(device, callback_id);
  if (!session)
    return -1;

  session->pin_attempt = true;

  sequence_start(AIRPLAY_SEQ_PAIR_SETUP, session, (void *)pin, "device_authorize");

  return 1;
}

// True while another selected speaker of the session's device group is still
// being started: it has no session yet (it may be between start attempts), or
// its session has not got as far as connected, and has not failed. The Apple
// TV leading a group of HomePods is not a sibling, it carries no audio of its
// own while they play.
static bool
group_sibling_device_starting(struct airplay_session *session)
{
  struct output_device *self;
  struct output_device *device;
  struct airplay_session *other;
  const char *group_id;
  const char *other_group_id;

  self = outputs_device_get(session->device_id);
  if (!self)
    return false;

  group_id = outputs_device_group_id(self);
  if (!group_id)
    return false;

  for (device = outputs_list(); device; device = device->next)
    {
      if (device == self || device->type != OUTPUT_TYPE_AIRPLAY || !device->selected)
	continue;

      other_group_id = outputs_device_group_id(device);
      if (!other_group_id || strcmp(other_group_id, group_id) != 0)
	continue;

      if (outputs_device_leads_tv_proxy_group(device))
	continue;

      other = device->session;
      if (!other || !(other->state & (AIRPLAY_STATE_F_CONNECTED | AIRPLAY_STATE_F_FAILED)))
	return true;
    }

  return false;
}

// Whether a streaming buffered session may send its anchor yet, and if not,
// why. A receiver whose clock peer is too young would likely reject it. Members
// of a group are released together once the youngest has reached the minimum
// age, but a session never waits more than the sibling wait for the others, a
// suppressed session neither waits nor is waited for, and a session joining a
// group that is already playing waits only for its own age. A session that
// finds another member's speaker still being started waits for it, and then for
// its clock peer to mature, for a little longer than the sibling wait, so that
// a member that is slow to set up is not left to join the others later.
// Returns ANCHOR_HOLD_NONE when the anchor is due, otherwise whether the
// session is held for its own clock peer or for a sibling's.
static enum airplay_anchor_hold_reason
anchor_start_hold_reason(struct airplay_session *session, uint64_t now)
{
  struct airplay_anchor_hold_in in = { 0 };
  struct airplay_session *sibling;

  in.peer_known = (session->ptpd_peer_added_ms != 0);
  in.own_age_ms = (now > session->ptpd_peer_added_ms) ? now - session->ptpd_peer_added_ms : 0;
  in.suppressed = session->audio_suppressed;

  // Only a session past its own age and inside the longest wait needs to know
  // about its siblings
  if (in.peer_known && !in.suppressed && in.own_age_ms >= AIRPLAY_BUFFERED_ANCHOR_MIN_PEER_AGE_MS
      && in.own_age_ms < AIRPLAY_BUFFERED_ANCHOR_MIN_PEER_AGE_MS + AIRPLAY_BUFFERED_ANCHOR_GROUP_START_WAIT_MS)
    {
      for (sibling = airplay_sessions; sibling; sibling = sibling->next)
	{
	  if (sibling == session || !session_is_live_buffered(sibling, session->master_session))
	    continue;

	  // A line that is already playing: this is a join
	  if (sibling->anchor_state == ANCHOR_CONFIRMED)
	    return ANCHOR_HOLD_NONE;

	  if (sibling->audio_suppressed || sibling->anchor_state != ANCHOR_PENDING || sibling->ptpd_peer_added_ms == 0)
	    continue;

	  if (now - sibling->ptpd_peer_added_ms < AIRPLAY_BUFFERED_ANCHOR_MIN_PEER_AGE_MS)
	    in.sibling_young = true;
	}

      in.sibling_starting = group_sibling_device_starting(session);
      if (in.sibling_starting)
	session->anchor_sibling_waited = true;
    }

  return airplay_anchor_start_hold(&in, AIRPLAY_BUFFERED_ANCHOR_MIN_PEER_AGE_MS,
                                   session->anchor_sibling_waited ? AIRPLAY_BUFFERED_ANCHOR_GROUP_START_WAIT_MS : AIRPLAY_BUFFERED_ANCHOR_SIBLING_WAIT_MS);
}

static void
airplay_write(struct output_buffer *obuf)
{
  struct airplay_master_session *ams;
  struct airplay_session *session;
  struct airplay_encoded_frame *frame, *next_frame;
  enum airplay_anchor_hold_reason held_for;
  uint64_t now_ms = 0;
  int i;

  for (ams = airplay_master_sessions; ams; ams = ams->next)
    {
      // Buffered ams: deliver whatever the encoder thread has finished since
      // the last tick before feeding it more PCM, so frames leave in the
      // order they were encoded.
      if (ams->encoder)
	{
	  frame = airplay_encoder_frames_get(ams->encoder);
	  while (frame)
	    {
	      next_frame = frame->next;
	      buffered_frame_send(ams, frame->data, frame->len);
	      airplay_encoder_frame_free(frame);
	      frame = next_frame;
	    }

	  if (airplay_encoder_failed(ams->encoder))
	    {
	      // The encoder makes its contexts on its own thread, so it can fail
	      // while a session is still starting. This therefore runs on every
	      // tick while it has failed: a session is ended once it is connected,
	      // and a session that has been ended no longer matches below.
	      if (!ams->encoder_failure_handled)
		{
		  ams->encoder_failure_handled = true;

		  DPRINTF(E_LOG, L_AIRPLAY, "Buffered encoder (kind %d) failed, ending its sessions\n", ams->buffered_kind);
		}

	      for (session = airplay_sessions; session; session = session->next)
		{
		  if (session->master_session != ams)
		    continue;
		  if (session->state != AIRPLAY_STATE_CONNECTED && session->state != AIRPLAY_STATE_STREAMING)
		    continue;

		  deferred_session_failure(session);
		}
	    }
	}

      for (i = 0; obuf->data[i].buffer; i++)
	{
	  if (!quality_is_equal(&obuf->data[i].quality, &ams->rtp_session->quality))
	    continue;

	  // Set ams->cur_stamp, which involves a calculation of which session
	  // rtptime corresponds to the pts we are given by the player.
	  timestamp_set(ams, obuf->pts);

	  // Sends sync packets to new sessions, and if it is sync time then also
	  // to old sessions. Buffered sessions have no UDP sync/retransmit
	  // buffer, so this is realtime-only.
	  if (!ams->buffered)
	    packets_sync_send(ams);

	  if (ams->encoder)
	    {
	      // Copy - obuf is drained/reused by the player right after this
	      // function returns.
	      airplay_encoder_pcm_write(ams->encoder, obuf->data[i].buffer, obuf->data[i].bufsize, obuf->data[i].samples);
	      continue;
	    }

	  // TODO avoid this copy
	  evbuffer_add(ams->input_buffer, obuf->data[i].buffer, obuf->data[i].bufsize);
	  ams->input_buffer_samples += obuf->data[i].samples;

	  // Send as many packets as we have data for (one packet requires rawbuf_size bytes)
	  while (evbuffer_get_length(ams->input_buffer) >= ams->rawbuf_size)
	    {
	      evbuffer_remove(ams->input_buffer, ams->rawbuf, ams->rawbuf_size);
	      ams->input_buffer_samples -= ams->samples_per_packet;

	      packets_send(ams);
	    }
	}
    }

  // Check for devices that have joined since last write (we have already sent them
  // initialization sync and rtp packets via packets_sync_send and packets_send)
  for (session = airplay_sessions; session; session = session->next)
    {
      // A session whose master session had no data in this write (its resampling
      // context is not ready, or the resampler emitted nothing for its quality
      // on this write) has not been sent its start sync packet and first
      // packet yet, so it waits for a write that has
      if (session->state == AIRPLAY_STATE_CONNECTED && !session->held && (!session->master_session || outputs_buffer_has_quality(obuf, &session->master_session->rtp_session->quality)))
	{
	  // Start sending progress to keep ATV's alive
	  if (!event_pending(keep_alive_timer, EV_TIMEOUT, NULL))
	    evtimer_add(keep_alive_timer, &keep_alive_tv);

	  session->state = AIRPLAY_STATE_STREAMING;
	  session->streaming_reported = false;

	  // MediaRemote resume: this CONNECTED->STREAMING transition also
	  // covers a session coming back from a flush/pause (see
	  // airplay_device_flush()). A fresh join never sets mrp->paused, so
	  // this only fires for a genuine resume, not on first connect (the
	  // startup NowPlayingInfo/PlaybackState push is handled separately
	  // by airplay_metadata_startup_send()).
	  if (session->mrp && session->mrp->paused && airplay_cur_metadata)
	    {
	      session->mrp->paused = false;
	      sequence_start(AIRPLAY_SEQ_SEND_NOWPLAYING_PROGRESS, session, airplay_cur_metadata, "POST /command (NowPlayingInfo update, resume)");
	    }

	  session_volume_resync(session);
	}

      // A buffered receiver plays nothing until it has accepted a rate=1
      // SETRATEANCHORTIME, and audio is held until it does (see
      // buffered_frame_send), so the first delivered frame carries exactly the
      // anchor's rtpTime. A session owes an anchor when its buffered mode is
      // decided and again after every flush, which invalidates the receiver's
      // previous anchor; the anchor is sent from here once the receiver's
      // clock peer is old enough.
      if (session->state == AIRPLAY_STATE_STREAMING && session->buffered_mode && session->anchor_state == ANCHOR_PENDING)
	{
	  // The anchor waits, still pending, until the receiver's clock peer is
	  // old enough. The clock is read once, and only while one is waiting.
	  if (!now_ms)
	    now_ms = monotonic_ms();

	  held_for = anchor_start_hold_reason(session, now_ms);
	  if (held_for != ANCHOR_HOLD_NONE)
	    {
	      // Record the hold once per reason: it only feeds the release line
	      if (session->anchor_hold_reason != held_for && session->anchor_hold_reason != ANCHOR_HOLD_SIBLING)
		anchor_event(session, ANCHOR_EV_HELD, held_for);
	    }
	  else
	    {
	      if (session->anchor_hold_reason != ANCHOR_HOLD_NONE)
		DPRINTF(E_INFO, L_AIRPLAY, "Releasing anchor for '%s': clock peer %" PRIu64 " ms old%s\n", session->devname,
		        now_ms - session->ptpd_peer_added_ms, session->anchor_hold_reason == ANCHOR_HOLD_SIBLING ? ", waited for a sibling" : "");

	      session->anchor_sibling_waited = false;
	      sequence_start(AIRPLAY_SEQ_SEND_ANCHOR, session, NULL, "anchor");
	    }
	}

      session_streaming_report(session);
    }
}

// Reports the current buffered-encoder admission state, for memory and
// diagnostic logging elsewhere.
void
airplay_encoder_budget_get(int *in_use, int *budget)
{
  *in_use = encoder_cost_in_use;
  *budget = encoder_cost_budget;
}

// Scores the host's encode capacity so the admission budget (ENCODER_COST_*)
// scales with the board instead of assuming every core is equally fast. Core
// count alone is wrong across the fleet: a clock-limited board with cores
// offlined must not get the same budget as a stock one at full clock, and a
// much faster board should be effectively uncapped.
static int
encoder_budget_compute(void)
{
  long online_cores;
  long conf_cores;
  double max_khz = 0.0;
  double max_clock_ghz;
  double points;
  int arch_weight;
  int cpu;
  bool have_clock = false;
  struct utsname uts;
  int budget;
  bool used_fallback = false;
  char path[96];
  FILE *fp;
  long khz;

  online_cores = sysconf(_SC_NPROCESSORS_ONLN);
  if (online_cores < 1)
    online_cores = 1;

  conf_cores = sysconf(_SC_NPROCESSORS_CONF);
  if (conf_cores < online_cores)
    conf_cores = online_cores;

  if (uname(&uts) != 0)
    snprintf(uts.machine, sizeof(uts.machine), "unknown");

  // Kernel arch, deliberately: a 32-bit userland on a 64-bit kernel still
  // scores the silicon, not the ABI.
  if (strncmp(uts.machine, "armv6", 5) == 0)
    arch_weight = 1;
  else if (strncmp(uts.machine, "armv7", 5) == 0)
    arch_weight = 2;
  else if (strcmp(uts.machine, "aarch64") == 0)
    arch_weight = 4;
  else
    arch_weight = 4;

  for (cpu = 0; cpu < conf_cores; cpu++)
    {
      snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
      fp = fopen(path, "r");
      if (!fp)
        continue; // offline or not present on this kernel

      if (fscanf(fp, "%ld", &khz) == 1 && khz > max_khz)
        {
          have_clock = true;
          max_khz = khz;
        }
      fclose(fp);
    }

  if (have_clock)
    {
      max_clock_ghz = max_khz / 1e6;
      points = arch_weight * max_clock_ghz * online_cores;
      budget = (int)lround(0.75 * points);
      if (budget < 2)
        budget = 2;
      else if (budget > 64)
        budget = 64;
    }
  else
    {
      // No boot-time clock limit readable (WSL/VMs/some x86): reserve one
      // core for the player/RTSP thread and score the rest at the default cost.
      used_fallback = true;
      max_clock_ghz = 0.0;
      points = 0.0;
      budget = 4 * ((online_cores - 1 > 1) ? (online_cores - 1) : 1);
    }

  DPRINTF(E_INFO, L_AIRPLAY, "Encoder admission budget: machine '%s', %ld online cores, max clock %.2f GHz, points %.2f -> budget %d%s\n",
          uts.machine, online_cores, max_clock_ghz, points, budget, used_fallback ? " (fallback)" : "");

  return budget;
}

static int
airplay_init(void)
{
  const char *cfg_str;
  int ret;
  int i;
  int timing_port;
  int control_port;

  airplay_device_id = libhash;

  encoder_cost_budget = encoder_budget_compute();

  uuid_make(airplay_ptp_clock_uuid);

  // Check alignment of enum seq_type with airplay_seq_definition and
  // airplay_seq_request
  for (i = 0; i < ARRAY_SIZE(airplay_seq_definition); i++)
    {
      if (airplay_seq_definition[i].seq_type != i || airplay_seq_request[i][0].seq_type != i)
        {
	  DPRINTF(E_LOG, L_AIRPLAY, "Bug! Misalignment between sequence enum and structs: %d, %d, %d\n", i, airplay_seq_definition[i].seq_type, airplay_seq_request[i][0].seq_type);
	  return -1;
        }
    }

  CHECK_NULL(L_AIRPLAY, keep_alive_timer = evtimer_new(evbase_player, airplay_keep_alive_timer_cb, NULL));

  // Take owned copies. cfg_getstr() returns a pointer into the settings
  // object, and reloading settings frees that object -- so caching the raw
  // pointer here leaves it dangling for the rest of the process, and these
  // are read on every RTSP request the player thread sends.
  cfg_str = cfg_getstr(cfg_getsec(cfg, "general"), "user_agent");
  CHECK_NULL(L_AIRPLAY,
             airplay_user_agent = strdup(cfg_str ? cfg_str : PACKAGE_NAME "/" PACKAGE_VERSION));

  cfg_str = cfg_getstr(cfg_getsec(cfg, "library"), "name");
  CHECK_NULL(L_AIRPLAY, airplay_client_name = strdup(cfg_str ? cfg_str : PACKAGE_NAME));

  timing_port = cfg_getint(cfg_getsec(cfg, "airplay_shared"), "timing_port");
  ret = service_start(&airplay_timing_svc, timing_svc_cb, timing_port, "AirPlay timing");
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay time synchronization failed to start\n");
      goto out_free_timer;
    }

  control_port = cfg_getint(cfg_getsec(cfg, "airplay_shared"), "control_port");
  ret = service_start(&airplay_control_svc, control_svc_cb, control_port, "AirPlay control");
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay playback control failed to start\n");
      goto out_stop_timing;
    }

  ret = airplay_events_init();
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay events failed to start\n");
      goto out_stop_control;
    }

  // libhash is just a seed to make the clock id unique
  ret = ptpd_init(libhash);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "AirPlay PTP daemon unavailable, only NTP will be available\n");
      airplay_ptp_is_disabled = true;
    }

  ret = mdns_browse("_airplay._tcp", airplay_device_cb, MDNS_CONNECTION_TEST);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_AIRPLAY, "Could not add mDNS browser for AirPlay devices\n");
      goto out_stop_events;
    }

  return 0;

 out_stop_events:
  airplay_events_deinit();
 out_stop_control:
  service_stop(&airplay_control_svc);
 out_stop_timing:
  service_stop(&airplay_timing_svc);
 out_free_timer:
  event_free(keep_alive_timer);

  return -1;
}

static void
airplay_deinit(void)
{
  struct airplay_session *session;
  struct airplay_pair_job *job;

  airplay_shutting_down = true;

  airplay_events_deinit();
  service_stop(&airplay_control_svc);
  service_stop(&airplay_timing_svc);

  event_free(keep_alive_timer);

  for (session = airplay_sessions; airplay_sessions; session = airplay_sessions)
    {
      airplay_sessions = session->next;

      session_free(session);
    }

  // Encoders stopped earlier were not waited for, and must be gone before the
  // logger is
  airplay_encoder_wait_all();

  // Queued computations have no session left to serve
  while (pair_job_queue_head)
    {
      job = pair_job_queue_head;
      pair_job_queue_head = job->next;
      pair_job_free(job);
    }

  pair_job_queue_tail = NULL;
  pair_job_current = NULL;

  // A computation already with the pairing thread frees itself when it
  // finishes, from now on, instead of posting its result to the player event
  // base. A result posted before this is either run and discarded or dropped
  // with the base.
  pthread_mutex_lock(&pair_job_lock);
  pair_jobs_deinit = true;
  pthread_mutex_unlock(&pair_job_lock);

  // After freeing sessions, since that's where the active ptp peers get removed
  ptpd_deinit();

  free(airplay_user_agent);
  airplay_user_agent = NULL;
  free(airplay_client_name);
  airplay_client_name = NULL;
}

struct output_definition output_airplay =
{
  .name = "AirPlay 2",
  .cfg_name = "airplay",
  .type = OUTPUT_TYPE_AIRPLAY,
#ifdef PREFER_AIRPLAY2
  .priority = 1,
#else
  .priority = 2,
#endif
  .disabled = 0,
  .init = airplay_init,
  .deinit = airplay_deinit,
  .device_start = airplay_device_start,
  .device_stop = airplay_device_stop,
  .device_flush = airplay_device_flush,
  .device_probe = airplay_device_probe,
  .device_cb_set = airplay_device_cb_set,
  .device_free_extra = airplay_device_free_extra,
  .device_volume_set = airplay_set_volume_one,
  .device_offset_set = airplay_set_offset_one,
  .device_hold_set = airplay_device_hold_set,
  .device_hold_kind = airplay_device_hold_kind,
  .device_volume_to_pct = airplay_volume_to_pct,
  .write = airplay_write,
  .metadata_prepare = airplay_metadata_prepare,
  .metadata_send = airplay_metadata_send,
  .metadata_purge = airplay_metadata_purge,
  .device_authorize = airplay_device_authorize,
};
