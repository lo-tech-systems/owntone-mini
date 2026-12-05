"""What a scenario is made of: the Ctx it drives the bed through, the
registry, and the timing marks it declares.

A scenario is a function of a Ctx. It acts (select, feed, fault, ...) and
waits for what should follow; a wait that runs out ends the scenario as an
error. Everything it does and sees lands in one Stream, which normalise.py
turns into the fingerprint and the timing ledger.
"""
import re
import time

from bed import BY_NAME

SCENARIOS = {}
END_STATES = ("streaming", "failed", "password", "pin", "stopped")


class ScenarioError(Exception):
    pass


class Scenario:
    def __init__(self, sid, func, devices, doc, timing, flaky, skip_log):
        self.sid = sid
        self.skip_log = skip_log
        self.func = func
        self.devices = devices
        self.doc = doc
        self.timing = timing
        self.flaky = flaky


def scenario(sid, devices, timing=(), flaky=None, skip_log=()):
    """Registers a scenario. devices are the receivers its fingerprint
    covers; timing the marks of its ledger; flaky, when set, says why the
    scenario cannot be made reliable (it still runs and is reported);
    skip_log, (mark name, log regex) pairs: owntone's log is left out of
    the fingerprint from that host mark until the first log message the
    regex matches, that message included."""
    def wrap(func):
        doc = " ".join((func.__doc__ or "").split())
        SCENARIOS[sid] = Scenario(sid, func, list(devices), doc, list(timing), flaky, list(skip_log))
        return func
    return wrap


class Mark:
    """A timing mark: the seconds from the record start selects to the first
    record end selects after it, expected within [lo, hi].

    A selector is a tuple:
      ("mark", name)                    a host mark
      ("log", regex)                    an owntone log message (after the label)
      ("event", device, state[, reason]) an output_state event
      ("member", device, state[, reason]) the same by the failing member's own
                                        member_state and member_reason
    with an optional trailing int n: the nth match (1-based) instead of the
    first. start is searched from the scenario's beginning, end from start.
    """

    def __init__(self, name, start, end, lo, hi):
        self.name = name
        self.start = start
        self.end = end
        self.lo = lo
        self.hi = hi


LOG_LINE = re.compile(r"^\[[^\]]+\] \[\s*(\w+)\] \[[^\]]*\]\s+(\S+): (.*)$")


def log_message(record):
    """(severity, label, message) of a log record, None for a continuation
    line (owntone logs some replies over several lines)."""
    match = LOG_LINE.match(record.get("line", ""))
    return match.groups() if match else None


def is_output_event(record):
    msg = record.get("msg") or {}
    return (record.get("src") == "event" and msg.get("type") == "event"
            and msg.get("kind") == "output_state")


def event_device(record):
    return ((record.get("msg") or {}).get("speaker") or {}).get("name")


class Ctx:
    def __init__(self, bed, stream, capture, rows):
        self.bed = bed
        self.api = bed.api
        self.stream = stream
        self.capture = capture
        self.ids = {r["name"]: r["id"] for r in rows}
        self.since = stream.cursor()

    # --- marks and the record ---------------------------------------------------------

    def mark(self, name):
        self.stream.host("mark", name=name)

    def _acted(self):
        self.since = self.stream.cursor()

    def note(self, text):
        self.stream.host("note", text=text)

    def expect(self, ok, text):
        """A check beyond the fingerprint; a failed one fails the run."""
        self.stream.host("check", ok=bool(ok), text=text)
        return ok

    # --- the API ------------------------------------------------------------------------

    def put(self, name, **fields):
        self._acted()
        status = self.api.put_output(self.ids[name], fields)
        self.stream.host("api", call="put", name=name, fields=fields, status=status)
        return status

    def select(self, name, **fields):
        return self.put(name, selected=True, **fields)

    def deselect(self, name):
        return self.put(name, selected=False)

    def player_stop(self):
        self._acted()
        status, _ = self.api.request("PUT", "/api/player/stop")
        self.stream.host("api", call="player_stop", status=status)
        return status

    def update(self):
        self._acted()
        status, _ = self.api.request("PUT", "/api/update")
        self.stream.host("api", call="update", status=status)
        return status

    def snapshot(self, label):
        rows = self.api.outputs() or []
        self.stream.host("snapshot", label=label, rows=rows)
        return {r.get("name"): r for r in rows}

    def row(self, name):
        rows = self.api.outputs() or []
        return next((r for r in rows if r.get("name") == name), None)

    # --- the feed, faults and containers ------------------------------------------

    def feed(self, *words):
        self._acted()
        self.capture.send("feed " + " ".join(str(w) for w in words))
        self.stream.host("feed_cmd", words=[str(w) for w in words])

    def fault(self, name, *args):
        self._acted()
        self.bed.fault(name, *args)
        self.stream.host("fault", name=name, args=list(args))

    def receiver(self, name, action):
        self._acted()
        self.bed.receiver(name, action)
        self.stream.host("receiver", name=name, action=action)

    def sleep(self, seconds):
        time.sleep(seconds)

    # --- waits -------------------------------------------------------------------------

    def event(self, name, state=None, timeout=15.0, since=None, **fields):
        """Waits for an output_state event of name in state (and with the
        given fields), from since or the last action. The record."""
        states = (state,) if isinstance(state, str) else state

        def match(record):
            if not is_output_event(record) or event_device(record) != name:
                return False
            msg = record["msg"]
            if states is not None and msg.get("state") not in states:
                return False
            return all(msg.get(k) == v for k, v in fields.items())
        record = self.stream.wait(match, timeout, self.since if since is None else since)
        if record is None:
            raise ScenarioError("no %s event for %s%s within %.1f s" % (
                state or "output_state", name, " %s" % fields if fields else "", timeout))
        return record

    def ended(self, name, timeout=20.0, since=None):
        """Waits until a start of name has ended, however it ended (streaming,
        failed, password, pin or stopped): the fingerprint records which."""
        return self.event(name, END_STATES, timeout=timeout, since=since)

    def log(self, pattern, timeout=15.0, since=None):
        """Waits for an owntone log message matching pattern. The record."""
        regex = re.compile(pattern)

        def match(record):
            if record.get("src") != "log":
                return False
            parts = log_message(record)
            return bool(parts and regex.search(parts[2]))
        record = self.stream.wait(match, timeout, self.since if since is None else since)
        if record is None:
            raise ScenarioError("no log line /%s/ within %.1f s" % (pattern, timeout))
        return record

    def quiet(self, name, seconds=1.0):
        """Waits until name has had no output_state event for seconds."""
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            since = self.stream.cursor()
            if self.stream.wait(lambda r: is_output_event(r) and event_device(r) == name,
                                seconds, since) is None:
                return
        raise ScenarioError("%s never went quiet" % name)

    # --- common steps ------------------------------------------------------------------

    def play(self, seconds=600):
        """Starts the feed and waits until the player is playing it."""
        self.feed("start", seconds)
        self.log(r"Autostarting pipe", timeout=10)

    def start(self, name, timeout=20.0, **fields):
        """Selects name and waits until it streams."""
        self.mark("select " + name)
        self.select(name, **fields)
        self.event(name, "streaming", timeout=timeout)
        self.mark("streaming " + name)

    def stop(self, name, timeout=15.0):
        """Deselects name and waits until it reads stopped."""
        self.mark("deselect " + name)
        self.deselect(name)
        self.event(name, "stopped", timeout=timeout)
        self.mark("stopped " + name)

    def end(self):
        """Closes the feed (pipe EOF) and waits for the player to stop."""
        self.feed("stop")
        self.sleep(1.0)


def backend_of(name):
    return BY_NAME[name].backend
