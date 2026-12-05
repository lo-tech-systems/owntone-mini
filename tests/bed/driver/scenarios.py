"""The bed's scenarios. Each names the stop it uses (deselect, player stop or
the feed's pipe EOF): they are three different paths in player.c.

Fault scenarios run on both backends: "a" on the AirPlay 2 receiver Bed AP2 F,
"b" on the AirPlay 1 receiver Bed AP1 F. Faults are armed only once the
receiver is listed and its capability probe is over (the runner's bring-up
and reset make sure of that).
"""
import re
import time

from steps import Mark, scenario

AP2 = "Bed AP2 A"
AP2B = "Bed AP2 B"
AP1 = "Bed AP1"
AP1PW = "Bed AP1 PW"
F = {"a": "Bed AP2 F", "b": "Bed AP1 F"}
G = "Bed AP2 G"
# The first request of a start on each backend, the one the proxy faults
FIRST = {"a": "GET /info", "b": "OPTIONS"}
# The same request as the method proxy names it: method, then URI text
FAULT_ON = {"a": ["GET", "/info"], "b": ["OPTIONS"]}


def q(name):
    return re.escape("'%s'" % name)


def start_request(name, first):
    """The log line of a start's first request to name (not the probe)."""
    return r"^device_start: Sending %s to %s$" % (re.escape(first), q(name))


# --- plain sessions -----------------------------------------------------------------

@scenario("S01", [AP2], timing=[
    Mark("select to streaming", ("mark", "select " + AP2), ("event", AP2, "streaming"), 0.5, 6.0),
    Mark("deselect to stopped", ("mark", "deselect " + AP2), ("event", AP2, "stopped"), 0.0, 1.5),
])
def s01(ctx):
    """AirPlay 2 buffered: select, play, stop by deselect. The rows at
    discovery show the effective types (AirPlay 2 for an AirPlay 2
    receiver, AirPlay 1 for a classic one)."""
    ctx.snapshot("discovery")
    ctx.play()
    ctx.start(AP2)
    ctx.snapshot("streaming")
    ctx.sleep(5)
    ctx.stop(AP2)
    ctx.end()


@scenario("S02", [AP2], timing=[
    Mark("select to streaming", ("mark", "select " + AP2), ("event", AP2, "streaming"), 0.0, 6.0),
])
def s02(ctx):
    """AirPlay 2 realtime (mode airplay2): select, play, stop by deselect."""
    ctx.put(AP2, mode="airplay2")
    ctx.play()
    ctx.start(AP2)
    ctx.snapshot("streaming")
    ctx.sleep(5)
    ctx.stop(AP2)
    ctx.end()
    ctx.put(AP2, mode="auto")


@scenario("S03", [AP1], timing=[
    Mark("select to streaming", ("mark", "select " + AP1), ("event", AP1, "streaming"), 0.0, 6.0),
    Mark("deselect to stopped", ("mark", "deselect " + AP1), ("event", AP1, "stopped"), 0.0, 2.5),
])
def s03(ctx):
    """AirPlay 1: select, play, stop by deselect."""
    ctx.snapshot("discovery")
    ctx.play()
    ctx.start(AP1)
    ctx.snapshot("streaming")
    ctx.sleep(5)
    ctx.stop(AP1)
    ctx.end()


def restart_owntone_unrecorded(ctx):
    """Restarts owntone so that it reads the settings file, keeping the restart
    out of the record: the capture is stopped over it and resumes at the end of
    the log once every receiver is listed again. The capture and the feed run
    inside the container, so both go with the restart; the feed is started
    again and the player is playing it when this returns, as it was before,
    with what that produced dropped from the record."""
    ctx.capture.stop()
    ctx.bed.restart_owntone()
    ctx.bed.wait_listed(timeout=90, settle=5)
    ctx.capture.start(log_offset=ctx.bed.log_size())
    since = ctx.stream.cursor()
    ctx.capture.send("feed start 600")
    ctx.log(r"Autostarting pipe", timeout=10, since=since)
    with ctx.stream.cond:
        del ctx.stream.records[since:]


def set_password(ctx, password):
    """The S04 mechanism: the password is read when the receiver is
    resolved, and the settings file only at start, so edit the settings,
    restart owntone, and make the receiver announce itself again."""
    settings = ctx.bed.read_settings()
    devices = settings.setdefault("airplay_devices", {})
    if password is None:
        devices.pop(AP1PW, None)
    else:
        devices[AP1PW] = {"password": password}
    ctx.bed.write_settings(settings)
    restart_owntone_unrecorded(ctx)
    ctx.update()
    ctx.receiver(AP1PW, "restart")
    ctx.log(r"^Adding AirPlay device %s" % q(AP1PW), timeout=20)
    ctx.quiet(AP1PW, 2.0)


@scenario("S04", [AP1PW])
def s04(ctx):
    """AirPlay 1 with a password: none configured, a wrong one, the right
    one (settings edit, owntone restart, PUT /api/update, receiver restart for each). Stop by
    deselect."""
    ctx.play()
    ctx.mark("no password")
    ctx.select(AP1PW)
    ctx.ended(AP1PW, timeout=15)
    ctx.quiet(AP1PW, 2.0)
    ctx.deselect(AP1PW)
    ctx.quiet(AP1PW, 1.0)

    ctx.mark("wrong password")
    set_password(ctx, "wrong")
    ctx.select(AP1PW)
    ctx.ended(AP1PW, timeout=15)
    ctx.quiet(AP1PW, 2.0)
    ctx.deselect(AP1PW)
    ctx.quiet(AP1PW, 1.0)

    ctx.mark("right password")
    set_password(ctx, "bedpass")
    ctx.start(AP1PW)
    ctx.sleep(3)
    ctx.stop(AP1PW)
    ctx.end()


@scenario("S05", [AP2, AP1])
def s05(ctx):
    """Two receivers of different backends together (AirPlay 2 and AirPlay
    1); deselect one, then the other."""
    ctx.play()
    ctx.select(AP2)
    ctx.select(AP1)
    ctx.event(AP2, "streaming", timeout=20, since=0)
    ctx.event(AP1, "streaming", timeout=20, since=0)
    ctx.sleep(3)
    ctx.snapshot("both streaming")
    ctx.stop(AP2)
    ctx.sleep(2)
    ctx.snapshot("one streaming")
    ctx.stop(AP1)
    ctx.end()


@scenario("S06", [AP2, AP1])
def s06(ctx):
    """Volume while playing on both backends: 30, 0, back to 50, then mute
    and unmute."""
    ctx.play()
    ctx.start(AP2)
    ctx.start(AP1)
    ctx.sleep(1)
    for name in (AP2, AP1):
        for fields in ({"volume": 30}, {"volume": 0}, {"volume": 50}, {"muted": True}, {"muted": False}):
            ctx.put(name, **fields)
            ctx.quiet(name, 1.0)
    ctx.snapshot("after volume")
    ctx.stop(AP2)
    ctx.stop(AP1)
    ctx.end()


@scenario("S07a", [AP2, AP1])
def s07a(ctx):
    """A player stop flushes both speakers (answered) and keeps their
    sessions; the feed, paused with the pipe open meanwhile, resumes and the
    pipe's autostart plays again. Then the feed closes (pipe EOF). A feed
    pause alone does not pause the player: it rides over a gap of a few
    seconds."""
    ctx.play()
    ctx.start(AP2)
    ctx.start(AP1)
    ctx.sleep(3)
    ctx.mark("player stop")
    # The feed pauses a second before the stop, so the pipe is empty by then
    # and its autostart does not play again straight away
    ctx.feed("pause")
    ctx.sleep(1)
    ctx.player_stop()
    # Shorter than the classic receiver's 4 s idle timeout
    ctx.sleep(2.5)
    ctx.snapshot("player stopped")
    ctx.mark("feed resume")
    ctx.feed("resume")
    ctx.sleep(5)
    ctx.snapshot("resumed")
    ctx.mark("feed stop")
    ctx.feed("stop")
    ctx.sleep(4)
    ctx.snapshot("after EOF")
    ctx.deselect(AP2)
    ctx.deselect(AP1)
    ctx.quiet(AP2, 1.0)


def s07b(side):
    name = F[side]

    def run(ctx):
        """A player stop with the receiver stalled: the flush goes unanswered
        and is given up at 4 s. Stop by deselect once the fault is lifted."""
        ctx.play()
        ctx.start(name)
        ctx.sleep(3)
        ctx.feed("pause")
        ctx.sleep(1)
        ctx.fault(name, "stall")
        ctx.mark("player stop")
        ctx.player_stop()
        ctx.sleep(6)
        ctx.quiet(name, 2.0)
        ctx.snapshot("after flush")
        ctx.fault(name, "clear")
        # Deselect before the feed closes: the data left in the pipe would
        # start the player again and take the failed speaker with it
        ctx.deselect(name)
        ctx.quiet(name, 1.0)
        ctx.feed("stop")
        ctx.quiet(name, 2.0)
    return run


for _side in "ab":
    scenario("S07b" + _side, [F[_side]], timing=[
        Mark("flush sent to failed", ("log", r"^\w+: Sending FLUSH\w* to %s" % q(F[_side])),
             ("event", F[_side], "failed"), 3.5, 4.8),
    ])(s07b(_side))


@scenario("S08", [AP2])
def s08(ctx):
    """Hold and resume on a buffered session, then hold twice quickly. Stop
    by deselect."""
    ctx.play()
    ctx.start(AP2)
    ctx.sleep(2)
    ctx.put(AP2, hold=True)
    ctx.event(AP2, held=True, timeout=10)
    ctx.quiet(AP2, 1.5)
    ctx.snapshot("held")
    ctx.put(AP2, hold=False)
    ctx.event(AP2, held=False, timeout=10)
    ctx.quiet(AP2, 1.5)
    ctx.mark("hold twice")
    ctx.put(AP2, hold=True)
    ctx.put(AP2, hold=False)
    ctx.put(AP2, hold=True)
    ctx.quiet(AP2, 2.0)
    ctx.snapshot("held again")
    ctx.put(AP2, hold=False)
    ctx.quiet(AP2, 2.0)
    ctx.stop(AP2)
    ctx.end()


@scenario("S09a", [AP2])
def s09a(ctx):
    """Mode switch while stopped: auto -> raop (start, stop), -> auto
    (start, stop). Stop by deselect."""
    ctx.play()
    ctx.put(AP2, mode="raop")
    ctx.quiet(AP2, 1.0)
    ctx.start(AP2)
    ctx.snapshot("raop streaming")
    ctx.sleep(3)
    ctx.stop(AP2)
    ctx.put(AP2, mode="auto")
    ctx.quiet(AP2, 1.0)
    # The receiver may keep a classic session's play lock for a moment
    ctx.sleep(5)
    ctx.start(AP2)
    ctx.snapshot("auto streaming")
    ctx.sleep(2)
    ctx.stop(AP2)
    ctx.end()


@scenario("S09b", [AP2])
def s09b(ctx):
    """Mode switch while playing: raop asked for while the AirPlay 2
    session streams is deferred until the session ends; deselect, select
    again (raop), then back to auto. Stop by deselect."""
    ctx.play()
    ctx.start(AP2)
    ctx.sleep(2)
    ctx.put(AP2, mode="raop")
    ctx.quiet(AP2, 2.0)
    ctx.snapshot("switch asked")
    ctx.stop(AP2)
    ctx.quiet(AP2, 1.0)
    ctx.start(AP2)
    ctx.snapshot("after switch")
    ctx.sleep(3)
    ctx.stop(AP2)
    ctx.put(AP2, mode="auto")
    ctx.quiet(AP2, 1.0)
    ctx.end()
    # The receiver may keep a classic session's play lock for a moment
    ctx.sleep(5)


# --- start faults ---------------------------------------------------------------------

def start_fault(side, fault_args, doc, timeout=20):
    name = F[side]

    def run(ctx):
        # The fault is armed before the feed starts, so no start is made
        # before it is in place. Stop by deselect.
        ctx.fault(name, *fault_args)
        ctx.play()
        ctx.mark("select " + name)
        ctx.select(name)
        ctx.ended(name, timeout=timeout)
        ctx.mark("failed " + name)
        ctx.quiet(name, 2.0)
        ctx.snapshot("failed")
        ctx.deselect(name)
        ctx.quiet(name, 1.0)
        ctx.end()
    run.__doc__ = doc
    return run


def retry_marks(side, first_lo, first_hi, second_lo, second_hi, give_lo, give_hi):
    name = F[side]
    first = ("log", start_request(name, FIRST[side]))
    return [
        Mark("first attempt to retry 1", first, ("log", start_request(name, FIRST[side]), 2),
             first_lo, first_hi),
        Mark("first attempt to retry 2", first, ("log", start_request(name, FIRST[side]), 3),
             second_lo, second_hi),
        Mark("first attempt to given up", first, ("event", name, "failed"), give_lo, give_hi),
    ]


for _side in "ab":
    scenario("S10" + _side, [F[_side]], timing=retry_marks(_side, 1.8, 2.4, 4.8, 5.4, 4.8, 5.6))(
        start_fault(_side, ["proxy", "error", "500"] + FAULT_ON[_side],
                    "Refused at once: the method proxy answers the start's first request "
                    "with 500. Retried at 2 s and 5 s from the first attempt, then given up."))
    scenario("S11" + _side, [F[_side]], timing=retry_marks(_side, 1.8, 2.4, 4.8, 5.4, 6.8, 7.6))(
        start_fault(_side, ["blackhole"],
                    "Never answers: RTSP packets dropped before the select. The 2 s start "
                    "limit, retried at once, then at 5 s, given up at about 7 s."))
    scenario("S12" + _side, [F[_side]], timing=retry_marks(_side, 1.8, 2.4, 4.8, 5.4, 4.8, 5.6))(
        start_fault(_side, ["refuse"],
                    "Connection refused: a TCP reset for every new RTSP connection. "
                    "Unreachable at once, retried at 2 s and 5 s, then given up."))
    scenario("S13" + _side, [F[_side]], timing=retry_marks(_side, 1.8, 2.4, 4.8, 5.4, 6.8, 7.6))(
        start_fault(_side, ["proxy", "blackhole-after"] + FAULT_ON[_side],
                    "Answered, then silent: the method proxy passes the start's first "
                    "request and its answer, then answers nothing (a timeout, not unreachable)."))


# --- faults while streaming --------------------------------------------------------

def s14(side):
    name = F[side]

    def run(ctx):
        """Lost while streaming: the live RTSP connection is reset (a volume
        change makes owntone send at once rather than at its next
        keepalive), the fault lifted, the session recovered; then lost
        again 11 s later, past the 10 s of streaming that resets the retry
        budget, which must count from 1 again. Stop by deselect."""
        ctx.play()
        ctx.start(name)
        ctx.sleep(3)
        for n in (1, 2):
            ctx.mark("drop %d" % n)
            ctx.fault(name, "drop-live")
            ctx.put(name, volume=40 + n)
            ctx.log(LOST % q(name), timeout=15)
            ctx.mark("lost %d" % n)
            ctx.fault(name, "clear")
            ctx.fault(name, "poke")
            ctx.event(name, "streaming", timeout=20)
            ctx.mark("recovered %d" % n)
            ctx.sleep(11 if n == 1 else 4)
        ctx.snapshot("recovered twice")
        ctx.stop(name)
        ctx.put(name, volume=50)
        ctx.end()
    return run


# The phase line of a loss: the same on both backends, whichever request
# met the reset
LOST = r"^%s streaming -> failed "

for _side in "ab":
    _lost = LOST % q(F[_side])
    _retry = ("log", start_request(F[_side], FIRST[_side]))
    scenario("S14" + _side, [F[_side]], timing=[
        Mark("loss to retry", ("log", _lost, 1), _retry, 1.7, 2.5),
        Mark("loss to recovered", ("log", _lost, 1), ("event", F[_side], "streaming"), 1.7, 7.0),
        Mark("second loss to retry", ("log", _lost, 2), _retry, 1.7, 2.5),
    ])(s14(_side))


def s15(side):
    name = F[side]

    def run(ctx):
        """Stop while connecting (deselect 0, 50 and 200 ms after select),
        then select again while stopping. Stop by deselect."""
        ctx.play()
        for delay in (0, 0.05, 0.2):
            ctx.mark("select then deselect after %d ms" % (delay * 1000))
            ctx.select(name)
            ctx.sleep(delay)
            ctx.deselect(name)
            ctx.event(name, "stopped", timeout=15)
            ctx.quiet(name, 2.0)
        ctx.start(name)
        ctx.sleep(2)
        ctx.mark("deselect then select")
        ctx.deselect(name)
        ctx.select(name)
        ctx.event(name, "streaming", timeout=20)
        ctx.quiet(name, 2.0)
        ctx.snapshot("streaming again")
        ctx.stop(name)
        ctx.end()
    return run


for _side in "ab":
    scenario("S15" + _side, [F[_side]],
             flaky="races by design: the stop lands at a different point of the start each run")(s15(_side))


def s16(side):
    name = F[side]

    def run(ctx):
        """Stalled, then deselected: the TEARDOWN goes unanswered and the
        speaker ends stopped, never failed (1.5 s AirPlay 2, 2 s AirPlay
        1)."""
        ctx.play()
        ctx.start(name)
        ctx.sleep(2)
        ctx.fault(name, "stall")
        ctx.stop(name, timeout=10)
        ctx.quiet(name, 2.0)
        ctx.snapshot("stopped")
        ctx.fault(name, "clear")
        ctx.end()
    return run


for _side, _lo, _hi in (("a", 1.3, 1.9), ("b", 1.8, 2.5)):
    scenario("S16" + _side, [F[_side]], timing=[
        Mark("deselect to stopped", ("mark", "deselect " + F[_side]), ("event", F[_side], "stopped"), _lo, _hi),
    ])(s16(_side))


# --- receivers going away, owntone restarting -----------------------------------------

def gone_marks(name):
    """A receiver gone while streaming: lost, retried 2 s after the loss and
    3 s after that (each attempt meets the 2 s start limit), given up."""
    lost = ("log", LOST % q(name))
    retry = start_request(name, FIRST["a"])
    return [
        Mark("loss to retry 1", lost, ("log", retry, 1), 1.7, 2.5),
        Mark("loss to retry 2", lost, ("log", retry, 2), 4.7, 5.5),
        Mark("loss to given up", lost, ("event", name, "failed"), 6.7, 7.6),
    ]


@scenario("S17a", [AP2B], timing=gone_marks(AP2B),
          skip_log=[("relearn", r"^%s stopping -> stopped " % q(AP2B))])
def s17a(ctx):
    """The receiver's container is stopped while streaming (docker stop), the
    device removed once owntone's mDNS view has lost it and the short grace
    period the bed configures has passed, then started again and listed
    again. Stop by deselect."""
    ctx.play()
    ctx.start(AP2B)
    ctx.sleep(2)
    ctx.mark("receiver stop")
    ctx.receiver(AP2B, "stop")
    # The removal has come 20 to 40 s after the stop, not just the grace
    # period after it: it waits on avahi dropping the receiver first
    ctx.log(r"^Removing .* device %s" % q(AP2B), timeout=90)
    ctx.quiet(AP2B, 2.0)
    ctx.snapshot("removed")
    ctx.mark("receiver start")
    ctx.receiver(AP2B, "start")
    ctx.log(r"^Adding AirPlay device %s" % q(AP2B), timeout=30)
    ctx.quiet(AP2B, 3.0)
    ctx.snapshot("back")
    # A session once it is back, so the next scenario finds the receiver as
    # it would after any other: a removed device learns its capabilities
    # again. Whether this session is realtime or buffered depends on whether
    # the capability probe from mDNS got in first, so its log is left out
    ctx.mark("relearn")
    ctx.start(AP2B)
    ctx.sleep(2)
    ctx.stop(AP2B)
    ctx.end()


@scenario("S17b", [AP2B], timing=gone_marks(AP2B))
def s17b(ctx):
    """The receiver's container is killed while streaming (no goodbye): the
    session is lost and the device lingers; started again it is listed
    again. Stop by deselect."""
    ctx.play()
    ctx.start(AP2B)
    ctx.sleep(2)
    ctx.mark("receiver kill")
    ctx.receiver(AP2B, "kill")
    ctx.event(AP2B, "failed", timeout=30)
    ctx.quiet(AP2B, 3.0)
    ctx.snapshot("killed")
    ctx.mark("receiver start")
    ctx.receiver(AP2B, "start")
    ctx.sleep(8)
    ctx.quiet(AP2B, 2.0)
    ctx.snapshot("back")
    ctx.deselect(AP2B)
    ctx.quiet(AP2B, 1.0)
    ctx.end()


# The log of the shutdown itself is left out: which session's last lines
# make it to the file before the logger stops differs from run to run.
# Two AirPlay 2 receivers, not one of each: the classic receiver at times
# keeps its play lock through owntone's stop and restart and refuses the
# sessions afterwards (a shairport-sync fault, see compose.yml)
@scenario("S18", [AP2, AP2B], skip_log=[("restart", r" version \S+ taking off$")])
def s18(ctx):
    """owntone restarted (SIGTERM) with two sessions up; the receivers are
    found again and play again once the feed returns. Stop by deselect."""
    ctx.play()
    ctx.start(AP2)
    ctx.start(AP2B)
    ctx.sleep(2)
    ctx.mark("restart")
    ctx.capture.stop()
    offset = ctx.bed.log_size()
    ctx.bed.restart_owntone()
    ctx.mark("restarted")
    ctx.capture.start(log_offset=offset)
    ctx.bed.wait_listed([AP2, AP2B], timeout=60, settle=3)
    ctx.snapshot("after restart")
    ctx.play()
    ctx.select(AP2)
    ctx.select(AP2B)
    ctx.event(AP2, "streaming", timeout=20)
    ctx.event(AP2B, "streaming", timeout=20)
    ctx.sleep(2)
    ctx.stop(AP2)
    ctx.stop(AP2B)
    ctx.end()


# --- the retry back-off of speakers failing together ----------------------------------

@scenario("S21a", [F["a"], G], timing=[
    Mark("blackout to lost F", ("mark", "blackout F"), ("member", F["a"], "failed", "lost"), 3.0, 8.0),
    Mark("blackout to lost G", ("mark", "blackout G"), ("member", G, "failed", "lost"), 3.0, 8.0),
    Mark("lost F to retry 1", ("member", F["a"], "failed", "lost"), ("log", start_request(F["a"], "GET /info")), 1.7, 2.5),
    Mark("lost G to retry 1", ("member", G, "failed", "lost"), ("log", start_request(G, "GET /info")), 1.7, 3.1),
    Mark("lost F to retry 2", ("member", F["a"], "failed", "lost"), ("log", start_request(F["a"], "GET /info"), 2), 6.3, 9.0),
    Mark("lost G to retry 2", ("member", G, "failed", "lost"), ("log", start_request(G, "GET /info"), 2), 6.3, 9.8),
    Mark("clear to streaming F", ("mark", "clear both"), ("event", F["a"], "streaming"), 0.5, 45.0),
    Mark("clear to streaming G", ("mark", "clear both"), ("event", G, "streaming"), 0.5, 45.0),
])
def s21a(ctx):
    """Two buffered receivers blacked out a second apart: both sessions hit
    the backlog cap within seconds of each other and are lost together, so
    their retries share one growing gap. The first to fail keeps the single
    path for that failure, the second is the cohort; from the second failure
    both are. The blackout is lifted at 20 s, before the third retry, which
    succeeds. Stop by deselect."""
    ctx.play()
    ctx.start(F["a"])
    ctx.start(G)
    ctx.sleep(3)
    rss0 = ctx.bed.rss_kib()
    ctx.mark("blackout F")
    ctx.fault(F["a"], "blackout", "keep-mdns")
    ctx.sleep(1.0)
    ctx.mark("blackout G")
    ctx.fault(G, "blackout", "keep-mdns")
    t0 = time.monotonic()
    ctx.event(F["a"], None, timeout=15, member_state="failed", member_reason="lost")
    ctx.event(G, None, timeout=15, member_state="failed", member_reason="lost")
    ctx.mark("both lost")
    ctx.log(r"^Retrying the .+ device %s in \d+ ms \(2/6, cohort level" % q(F["a"]), timeout=20)
    ctx.log(r"^Retrying the .+ device %s in \d+ ms \(2/6, cohort level" % q(G), timeout=20)
    ctx.snapshot("waiting")
    ctx.sleep(max(0.0, 20.0 - (time.monotonic() - t0)))
    ctx.mark("clear both")
    ctx.fault(F["a"], "clear")
    ctx.fault(G, "clear")
    ctx.event(F["a"], "streaming", timeout=60)
    ctx.event(G, "streaming", timeout=60)
    ctx.mark("both back")
    ctx.sleep(3)
    ctx.snapshot("recovered")
    ctx.expect(abs(ctx.bed.rss_kib() - rss0) <= 2048, "rss within 2 MiB of the start")
    ctx.stop(F["a"])
    ctx.stop(G)
    ctx.end()


@scenario("S21b", [F["a"], G], timing=[
    Mark("lost F to retries spent", ("member", F["a"], "failed", "lost"), ("log", r"^Retries spent for %s" % q(F["a"])), 100.0, 200.0),
    Mark("lost G to retries spent", ("member", G, "failed", "lost"), ("log", r"^Retries spent for %s" % q(G)), 100.0, 200.0),
])
def s21b(ctx):
    """The cohort's retries spent: the blackout stays until both receivers
    have made six retries (gaps growing from 2 to 30 s, with their jitter), each
    failing on the 2 s connect limit. Both read exhausted and, as failed
    starts, are deselected. Cleared and started again, each gets a fresh
    budget. Stop by deselect."""
    ctx.play()
    ctx.start(F["a"])
    ctx.start(G)
    ctx.sleep(3)
    ctx.mark("blackout F")
    ctx.fault(F["a"], "blackout", "keep-mdns")
    ctx.sleep(1.0)
    ctx.mark("blackout G")
    ctx.fault(G, "blackout", "keep-mdns")
    ctx.event(F["a"], None, timeout=15, member_state="failed", member_reason="lost")
    ctx.event(G, None, timeout=15, member_state="failed", member_reason="lost")
    ctx.event(F["a"], "failed", timeout=250, retry_state="exhausted")
    ctx.event(G, "failed", timeout=250, retry_state="exhausted")
    ctx.quiet(F["a"], 2.0)
    ctx.snapshot("exhausted")
    ctx.fault(F["a"], "clear")
    ctx.fault(G, "clear")
    ctx.sleep(2)
    ctx.start(F["a"])
    ctx.start(G)
    ctx.snapshot("back")
    ctx.stop(F["a"])
    ctx.stop(G)
    ctx.end()
