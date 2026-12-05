# Fork Relationship: owntone-mini vs OwnTone

owntone-mini is a fork of [OwnTone](https://github.com/owntone/owntone-server).
This file documents what was removed, what was changed, and the rationale.

---

## Scope

owntone-mini has a single purpose: stream audio from a named pipe (FIFO) to one or more
AirPlay 1 and/or AirPlay 2 speakers, controlled by an HTTP JSON API.

Everything outside that scope has been removed.

owntone-mini is an independent open-source project. It is not affiliated with, authorised, sponsored or endorsed by Apple Inc. AirPlay, Apple TV, Apple Home View, HomePod and iTunes are trademarks of Apple Inc., registered in the U.S. and other countries.

---

## What was removed

### Features

| Removed feature | Rationale |
|----------------|-----------|
| Web interface | Not needed for headless API-only use |
| Library scanning and SQLite database | No file library; queue is a single in-memory pipe item |
| Spotify / LastFM / Chromecast / MPD integrations | Out of scope |
| Smart playlist parser (flex/bison) | No library |
| ALSA / PulseAudio output | Audio stays inside the pipeline; AirPlay is the only output |
| Artwork cache | The cache used SQLite. Artwork now comes from the picture sent on the pipe metadata input, which is held in memory for the session and never written to disk |
| HTTP push notifications (websockets) | No web clients |

### Dependencies

| Removed dependency | Reason removed |
|--------------------|---------------|
| SQLite3 | Queue and speaker state are now in-memory |
| libconfuse | Config is now a JSON file (`owntone-settings.json`) |
| libcurl | Was used for artwork download; removed with cache |
| libxml2 | Was used for smart playlist parsing |
| libunistring | Was used in `unicode_fixup_string`; no library scanning means no charset fixup |
| inotify | Was used to watch the library directory |
| libmount | Was used to detect mount events |
| flex / bison | Were used for the smart playlist parser |

### Source files deleted

```
src/db_init.c / src/db_init.h
src/db_upgrade.c / src/db_upgrade.h
src/cache.c / src/cache.h
src/library.c / src/library.h
src/settings.c / src/settings.h
src/parsers/smartpl_lexer.l
src/parsers/smartpl_parser.y
sqlext/sqlext.c / sqlext/Makefile.am
```

### Source files replaced by minimal shims

These keep their names, so the rest of the code builds unchanged, but the
upstream implementations were removed and replaced with small versions written
for owntone-mini:

| File | What the shim does |
|------|--------------------|
| `src/db.c` / `src/db.h` | Only `db_speaker_save()`, which saves a device's AirPlay pairing key and learned buffered-transport capability in the settings file |
| `src/conffile.c` / `src/conffile.h` | Compatibility layer so the `cfg_get*` calls read from the JSON settings (see `src/owntone_config.c`) |
| `src/artwork.c` / `src/artwork.h` | Serves artwork from the picture held in memory by the pipe input; no cache |
| `src/dmap_common.c` / `src/dmap_common.h` | Inline DMAP text encoding of the current track for AirPlay 1 metadata |

---

## What was changed

### New files

| File | Purpose |
|------|---------|
| `src/queue.c` / `src/queue.h` | In-memory single-item queue (replaces SQLite-backed `db_queue_*`) |
| `src/owntone_config.c` / `src/owntone_config.h` | JSON settings reader and writer (replaces the libconfuse parser that was in `conffile.c`); writes the file atomically with a synced backup and reads the backup when the file does not parse; the file lives under the state directory |
| `src/settings_file.c` / `src/settings_file.h` | Writes the settings file through a temporary file and fsync, keeps the previous file as a hard-linked backup, and loads the backup when the file does not parse |
| `src/sdnotify.c` / `src/sdnotify.h` | Sends READY, WATCHDOG and STOPPING lines to the service manager's notification socket; a no-op outside a service manager |
| `src/httpd_jsonapi_errors.c` / `src/httpd_jsonapi_errors.h` | The JSON API's error names and reason phrases for a status, and the content-type check for a JSON body, with no libevent in them so a test can link them |
| `src/outputs/airplay_buffered.c` / `.h` | AirPlay 2 buffered-audio (stream type 103) transport and ChaCha20-Poly1305 framing; caps the per-session send backlog at two start buffers of audio and fails the session if a receiver stops draining it |
| `src/memstats.c` / `.h` | Periodic memory-usage logging (resident/peak/locked size, heap in-use and held, malloc arenas, sessions, encoder budget, system memory and swap); also runs a heap trim on its tick |
| `src/outputs/airplay_encoder.c` / `.h` | Threaded per-transform audio encoder feeding the buffered transport; absorbs a stall by draining its backlog instead of dropping audio, warning once it falls about a second behind, and failing the session only past a five-second hard limit |
| `src/outputs/airplay_common.h` | Shared definitions for the buffered/encoder units |
| `src/outputs/airplay_limits.h` | How much of a buffered stream the sender holds: the kernel's unsent share and the backlog cap, from the lead and the format's rate |
| `src/output_recovery.c` / `.h` | The rule for retrying a speaker that failed while the player plays: two quick retries alone, a shared growing gap when several fail together; pure, table-tested |
| `src/retry_jitter.h` | The deterministic jitter added to a shared retry gap |
| `src/outputs/rtp_resend_gate.h` | Refuses repeated and excessive retransmit requests from an AirPlay 1 or realtime AirPlay 2 receiver and counts them for a summary line |
| `src/outputs/airplay_mrp.c` / `.h` | MediaRemote now-playing client for Apple TV: registers the session and pushes track metadata, artwork and playback state over the AirPlay control channel (see `docs/audio-outputs/airplay.md`) |
| `src/evchan.c` / `src/evchan.h` | The event channel: a notifier thread with a local Unix socket that tells a supervisor, without polling, that the output list changed and what receivers have asked for (see `docs/event-channel.md`). Never calls into the player and never blocks it |
| `src/evchan_proto.c` / `.h` | The channel's message wording and the reading of a client's lines, with no I/O so it can be tested on its own |
| `src/outputs_group_flags.h` | The rule for which devices of an Apple TV's HomePod group behave as a leader or follower, with the Apple TV included or left out |
| `tools/event_channel_client.py` | Command line client for the event channel and for enabling an Apple TV's group with or without the Apple TV |
| `src/outputs/airplay_crypto.c` / `.h` | ChaCha20-Poly1305 primitives shared by the realtime and buffered AirPlay 2 senders, adapted from the upstream AirPlay output |
| `src/output_phase.c` / `.h` | The phase of a speaker as clients see it (connecting, streaming, stopping, failed, waiting for a PIN), the operation in flight on it, and the rule that moves both on a request or a backend report; pure, so every case is tested on its own |
| `src/output_failure.h` | Why a speaker's last start failed (unreachable, refused, timed out, no clock, PIN required or refused, capacity), recorded where it fails and reported on its row |
| `src/outputs_callbacks.h` | The slots that hold a backend's report for the player until it is made, and the rules for taking and giving them up |
| `src/speakers_summary.h` | One state for a group of speakers from the states of its members |
| `src/level_rules.c` / `.h` | The level a speaker is sent (0 while it is muted or held), when it must be sent again, and what a level the speaker reports means (its own change, an answer, or a wake from silence) |
| `src/outputs/airplay_remote_level.h` | Reads a level an AirPlay 2 speaker reports for itself, safely under `-Ofast` |
| `src/upnp_follow.c` / `.h` | Follows the level a speaker sets on itself when it reports it only over UPnP (for example Linkplay-based speakers): finds its renderer with SSDP, subscribes to its volume events and records each level; runs on its own thread |
| `src/upnp_http.c` / `.h` | The network side of that: a minimal HTTP/1.1 client and event listener on libevent bufferevents, and the SSDP search |
| `src/upnp_parse.c` / `.h` | Reads SSDP replies, HTTP heads, device descriptions and RenderingControl events, with no I/O |
| `src/upnp_sub.c` / `.h` | The life of one speaker's subscription (search, describe, subscribe, renew, back off, unsubscribe) as a pure state machine |
| `tools/upnp_fake_renderer.py` | A stand-in UPnP renderer for checking volume following without a speaker |

### Modified files (summary)

| File | Change |
|------|--------|
| `src/player.c` / `src/player.h` | Removed seek, shuffle, repeat, multi-queue, verification kickoff; restarts a TV proxy leader (Apple TV) directly, replacing its audio-suppressed session, if every HomePod follower in its group drops; starts a TV proxy leader's deferred HomePod followers once playback begins; fans per-speaker volume out to every member of an AirPlay 2 stereo group (with or without an Apple TV leader) at one absolute level; reports each output's session state and whether an Apple TV has HomePods; can enable an Apple TV's HomePod group without the Apple TV (`include_tv`); announces a speaker change that fails at once; lets selected speakers join a session that is already playing; starts an enabled speaker, and the rest of its group, at the volume sent with the enable; no longer pauses or deselects an output when a receiver sends Pause (`paused_by_device` is removed); holds a speaker that paused itself, with the rest of its group, and ends the hold, on request; mutes an output while keeping its level; answers every speaker write at once and reports what becomes of the speaker as its state (connecting, streaming, stopping, failed with a reason) on its row and the event channel; pairs and starts a speaker with a PIN in one request; brings back a failed session from a timer; gives every speaker two quick retries while playing (2 s, then 3 s; one shared growing gap, up to six retries, when several fail together), whether its start failed or its session was lost, including a session lost during a volume change or a flush; shows each output row as its whole group, with the count of members not playing (`members_missing`); holds a member that comes back into a held group |
| `src/transcode.c` / `src/transcode.h` | Reduced to encode-only path (PCM → ALAC/PCM16); removed file decode, seeking, metadata extraction. Extended with AirPlay 2 encode profiles (48 kHz AAC stereo, AAC 5.1, 24-bit ALAC), ffmpeg surround-upmix filters, and CPU-class AAC coder selection |
| `src/outputs.c` | Removed XCODE_PCM24/32/UNKNOWN dead references; adds per-output protocol mode selection, buffered-audio capability and mode handling, a device removal grace period for transient mDNS dropouts, and live offset changes; defers the end-of-session heap trim until after the session is freed; tracks whether a TV proxy leader's session should be sent no audio, and whether its follower start was deferred until playback begins; lets an Apple TV be left out of its HomePod group, in which case the HomePods start as a plain stereo pair and the Apple TV gets no session; per-device hold of a session whose receiver paused itself; the `auto` mode plays AirPlay 2 (buffered or realtime) whenever a speaker offers it, and AirPlay 1 only when it does not |
| `src/misc.c` / `src/misc.h` | Removed: `unicode_fixup_string`, `two_str_hash`, `keyval_sort`, `linear_regression`, `m_readfile`, `atrim`; removed libunistring includes |
| `src/listener.h` | Reduced to 3 event types: PLAYER, VOLUME, SPEAKER |
| `src/logger.c` / `src/logger.h` | Removed unused log domains; removed `logger_alsa`; log lines are handed to a dedicated writer thread through a bounded queue, so the audio threads never wait on the log file (synchronous until the thread starts; lines are dropped and counted if the queue fills), and repetitive lines are throttled at the call site |
| `src/input.c` | Pipe input buffer capacity is a duration (3 s) computed from the stream's sample rate and bit depth, instead of a fixed byte count sized for one format |
| `src/main.c` | Starts from the JSON settings file (creates it if missing, checks its access at startup, copies a legacy settings file into the state directory on first start); reports as `owntone-mini`; locks process memory once daemonized and privileges are dropped, so the audio threads are not delayed by page faults under memory pressure; starts the log writer thread at the same point; logs memory statistics; tells systemd when it is ready and stopping |
| `src/outputs/raop.c` | AirPlay 1 sender. Fixed `raop_metadata_prepare` to build the DMAP text buffer and load the artwork held in memory; per-device password from the settings file; a start makes one attempt, with a 2 second limit on the connection and each request until SETUP; applies offset changes to live sessions; sends true mute for volume 0; summarises a receiver's retransmit requests every 10 s at info level |
| `src/outputs/airplay.c` | Substantially extended: AirPlay 2 buffered-audio output (RTP type 0x67 / stream type 103) with ChaCha20-Poly1305 framing; PTP-timed playback to HomePod stereo pairs (SETPEERS peer setup, timing-anchor handling); stream-type and audio-format selection/capability negotiation; 5.1 surround to a standalone Apple TV; one start attempt with a 2 second limit before pairing, every failure reported at once for the player to retry; holds the first anchor of a stereo pair while its other member is still starting; skips sending audio to a TV proxy leader whose HomePod followers are already rendering it; plus the `airplay_metadata_prepare` DMAP/artwork fix; holds a buffered session whose receiver paused itself (paused in place with a rate 0 anchor, MediaRemote paused) and restarts it with a flush and a fresh anchor; tells receivers that support it about our clock with `SETPEERSX` (setting `airplay_setpeers`), and adds a receiver reached over a non-link-local IPv6 address as a timing peer at that address; sends the now-playing channel to every receiver that advertises it; sets up sessions with an iPhone's sender description and the list of commands the sender accepts, so speakers send their own buttons (per speaker `remote_commands`); ends a session with `TEARDOWN`; a stereo AAC encoder costs 3 of the encoder admission budget, against 2 for the other buffered kinds |
| `src/ptpd.c` | PTP grandmaster/announce settings for prompt receiver lock; maps libairptp's log severity to the log level and passes the send counters through; see also the vendored libairptp changes under Licence |
| `src/inputs/pipe.c` | Rewritten as the only input. Reads metadata items without libxml2, applies a metadata bundle as one update, holds the current picture in memory for the session, keeps its autostart watch on the FIFO and re-arms it, owns the metadata watch on the pipe thread, reloads its settings live, and logs feed-rate diagnostics |
| `src/httpd_jsonapi.c` | Largely rewritten around the pipe-only scope. Serves the player, outputs, settings, config and metadata endpoints; adds per-output protocol mode, offset and buffered-audio capability, runtime-settable settings written back to the JSON file, and a restart-required status. `PUT /api/metadata` is new; `hold` on an output, and `session.held`; every refusal has a JSON body with a named error; `PUT /api/update` rescans without reading the settings file; a player command that is not taken up within five seconds answers 503 |
| `src/httpd.c` | Reduced to the JSON API and DACP; evaluates peer trust when a request arrives; accepts receiver volume reports over DACP |
| `src/httpd_dacp.c` | Rewritten to the few DACP requests AirPlay receivers send back (`setproperty` for volume and device volume, `volumeup`, `volumedown`), which update the speaker volume held by the player and are reported on the event channel; accepts a request only from the address of a receiver in the outputs list |
| `src/outputs/airplay_events.c` | Passes a receiver's command (pause, play, next, previous or any other word, in either the four-letter or the numbered form) to the event channel instead of acting on it; records a level the speaker reports for its own volume control (`dvlc`); puts each message together from its `Content-Length` and answers every request |
| `src/worker.c` / `src/worker.h` | A thread of its own for AirPlay 2 pair setup, so a start no longer waits behind API requests held up by a speaker that does not answer; a pairing with a PIN goes first |
| `src/mdns_avahi.c` | Logs mDNS changes once instead of on every announcement; supports one in-process rediscovery when all AirPlay outputs have disappeared |
| `owntone.service.in` | Freezes glibc's malloc thresholds (`MALLOC_MMAP_THRESHOLD_`, `MALLOC_TRIM_THRESHOLD_`) low, alongside the existing `MALLOC_ARENA_MAX=2`, so heap freed after a large transient allocation is handed back to the OS instead of being retained by the allocator; creates the directory for the event channel's socket and the settings directory before the daemon starts; no longer sets `MemoryMax` or `MemorySwapMax`; runs as a notifying service with a 30 second watchdog that the player loop feeds |
| `configure.ac` | Removed: LIBCURL, LIBXML2, INOTIFY, libunistring, AM_ICONV, sqlext |
| `Makefile.am` | Removed `sqlext` from SUBDIRS |

---

## Code metrics by stage

Measured by the test bed's metrics image (tests/bed/metrics.sh) at the end of each work package; NLOC and functions are lizard's, duplication is PMD CPD over raop.c and airplay.c, text is the stripped -Ofast binary.

| Stage | NLOC airplay.c / raop.c / outputs.c / player.c | Functions airplay.c / raop.c / outputs.c / player.c | CPD raop+airplay blocks strict / ignoring identifiers | Unit tests | Stripped text (bytes) |
|---|---|---|---|---|---|
| 1.6.1 with the test bed | 5167 / 3245 / 2438 / 3570 | 200 / 108 / 144 / 211 | 5 / 40 | 12 | 608968 |
| Diagnostics | 5171 / 3268 / 2438 / 3570 | 200 / 109 / 144 / 211 | 5 / 39 | 13 | 609384 |
| Issue 41 relief | 5247 / 3270 / 2438 / 3636 | 204 / 109 / 144 / 214 | 5 / 40 | 16 | 615536 |
| Robustness and tightenings | 5260 / 3270 / 2438 / 3680 | 205 / 109 / 144 / 218 | 5 / 40 | 19 | 627520 |

## Upstream

https://github.com/owntone/owntone-server

## Licence

owntone-mini is licensed under the GNU General Public License, version 2 or
later, the same licence as OwnTone.

- The original copyright notices are retained in full in each file.
- Files modified for owntone-mini say so in their header.
- Modifications and new files are Copyright (C) 2026 James Pearce.

Vendored components keep their own licences unchanged: `src/pair_ap` (MIT),
`src/libairptp` (MIT) and `src/evrtsp` (BSD-3-Clause). The fork makes small
changes to all three:

| Component | Change |
|-----------|--------|
| `src/libairptp` | Announce interval changed to 0.25 s and sent at that rate, so AirPlay 2 receivers lock to the grandmaster promptly (`airptp_internal.h`); clearer PTP port-bind error messages (`airptp.c`); a failed `getaddrinfo()` in `utils_net_sockaddr_get()` now returns an error without calling `freeaddrinfo()` on an unset pointer (`utils.c`); a peer-add address longer than a socket address is refused rather than copied onto the stack (`ptp_msg_handle.c`); a line names a receiver that probes our clock for 5 s while announcing a grandmaster of its own (`daemon.c`); log messages carry a severity so that line is logged at info while the rest stays at debug (`airptp.h`, `airptp.c`, `daemon.c`, `ptp_msg_handle.c`); a peer's statistics count the Sync and Announce messages sent to it and the sends that failed (`airptp.h`, `daemon.c`, `ptp_msg_handle.c`, `airptp.c`); peer liveness is judged on the monotonic clock, so a wall-clock step no longer marks every peer stale (`utils.c`, `daemon.c`, `ptp_msg_handle.c`) |
| `src/pair_ap` | An empty TLV is counted when the output buffer is sized, so formatting one no longer writes past the end (`pair-tlv.c`) |
| `src/evrtsp` | Added the `SETRATEANCHORTIME` and `FLUSHBUFFERED` RTSP methods (`evrtsp.h`, `rtsp.c`) |
