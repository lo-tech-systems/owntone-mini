"""The host side of the bed: docker, the JSON API, the capture stream and the
receivers' faults. Runs on the machine that runs the bed's containers (the
bridge network is reachable from it); Python standard library only.
"""
import json
import os
import subprocess
import threading
import time
import urllib.error
import urllib.request

BED_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROJECT = "owntone-bed"
OWNTONE = "bed-owntone"
API_BASE = "http://172.30.0.10:3689"
LOG = "/var/log/owntone/owntone.log"
SETTINGS = "/var/lib/owntone-mini/owntone-settings.json"
PRISTINE = "/tmp/owntone-settings.pristine.json"


class Receiver:
    def __init__(self, name, container, backend, address, sidecar=None):
        self.name = name
        self.container = container
        self.backend = backend
        self.address = address
        self.sidecar = sidecar


RECEIVERS = [
    Receiver("Bed AP2 A", "bed-ap2-a", "airplay", "172.30.0.21"),
    Receiver("Bed AP2 B", "bed-ap2-b", "airplay", "172.30.0.22"),
    Receiver("Bed AP2 F", "bed-ap2-f", "airplay", "172.30.0.23", "bed-ap2-f-fault"),
    Receiver("Bed AP2 G", "bed-ap2-g", "airplay", "172.30.0.24", "bed-ap2-g-fault"),
    Receiver("Bed AP1", "bed-ap1", "raop", "172.30.0.31"),
    Receiver("Bed AP1 PW", "bed-ap1-pw", "raop", "172.30.0.32"),
    Receiver("Bed AP1 F", "bed-ap1-f", "raop", "172.30.0.33", "bed-ap1-f-fault"),
]
BY_NAME = {r.name: r for r in RECEIVERS}

# A session in one of these is still going; the rest (stopped, failed,
# password, pin) are ends
LIVE_STATES = ("connecting", "startup", "connected", "streaming", "stopping")
BY_ADDRESS = {r.address: r for r in RECEIVERS}


class BedError(Exception):
    pass


def docker(*args, check=True, timeout=120, stdin=None):
    """Runs docker with args; the CompletedProcess, text mode."""
    proc = subprocess.run(["docker", *args], capture_output=True, text=True, timeout=timeout,
                          input=stdin)
    if check and proc.returncode != 0:
        raise BedError("docker %s: %s" % (" ".join(args), proc.stderr.strip() or proc.stdout.strip()))
    return proc


def compose(*args, check=True, timeout=1800, env=None):
    full_env = dict(os.environ, **(env or {}))
    proc = subprocess.run(["docker", "compose", "-p", PROJECT, *args], cwd=BED_DIR,
                          capture_output=True, text=True, timeout=timeout, env=full_env)
    if check and proc.returncode != 0:
        raise BedError("compose %s: %s" % (" ".join(args), proc.stderr.strip()[-2000:]))
    return proc


class Api:
    """owntone-mini's JSON API, from the host over the bed's bridge."""

    def __init__(self, base=API_BASE, timeout=10.0):
        self.base = base
        self.timeout = timeout

    def request(self, method, path, body=None):
        """(status, parsed body); status is "error" when nothing answered."""
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                status, payload = resp.status, resp.read()
        except urllib.error.HTTPError as exc:
            status, payload = exc.code, exc.read()
        except (urllib.error.URLError, OSError):
            return "error", None
        try:
            return status, json.loads(payload) if payload else None
        except ValueError:
            return status, None

    def outputs(self):
        status, body = self.request("GET", "/api/outputs")
        if status == 200 and isinstance(body, dict):
            return body.get("outputs") or []
        return None

    def put_output(self, row_id, fields):
        return self.request("PUT", "/api/outputs/%s" % row_id, fields)[0]


class Stream:
    """Everything a scenario saw, in arrival order: the capture's records and
    the host's own (marks, API calls, snapshots, faults). Waiters block on it."""

    def __init__(self):
        self.records = []
        self.cond = threading.Condition()
        self.last_log_offset = -1

    def add(self, record):
        with self.cond:
            if record.get("src") == "log":
                # A capture started again after a restart re-reads from an
                # offset; lines already seen are dropped
                o = record.get("o", 0)
                if o <= self.last_log_offset:
                    return
                self.last_log_offset = o
            self.records.append(record)
            self.cond.notify_all()

    def host(self, src, **fields):
        fields["t"] = round(time.monotonic(), 4)
        fields["src"] = src
        self.add(fields)
        return fields

    def cursor(self):
        with self.cond:
            return len(self.records)

    def wait(self, predicate, timeout, since=0):
        """The first record from index since that predicate accepts, or None
        once timeout seconds have passed."""
        deadline = time.monotonic() + timeout
        index = since
        with self.cond:
            while True:
                while index < len(self.records):
                    record = self.records[index]
                    index += 1
                    if predicate(record):
                        return record
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                self.cond.wait(min(left, 0.5))


class Capture:
    """capture.py running in bed-owntone, its stdout feeding a Stream."""

    def __init__(self, stream):
        self.stream = stream
        self.proc = None
        self.thread = None

    def start(self, log_offset=None):
        cmd = ["docker", "exec", "-i", "-w", "/bed", OWNTONE, "python3", "-u", "/bed/capture.py"]
        if log_offset is not None:
            cmd.append(str(log_offset))
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, bufsize=1)
        since = self.stream.cursor()
        self.thread = threading.Thread(target=self._read, args=(self.proc,), daemon=True)
        self.thread.start()
        ready = self.stream.wait(lambda r: r.get("src") == "capture" and r.get("what") in
                                 ("ready", "done") or r.get("what", "").startswith("no event"),
                                 40, since)
        if not ready or ready.get("what") != "ready":
            raise BedError("capture did not start: %s" % (ready or {}).get("what"))

    def _read(self, proc):
        for line in proc.stdout:
            try:
                self.stream.add(json.loads(line))
            except ValueError:
                continue

    def send(self, command):
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.stdin.write(command + "\n")
                self.proc.stdin.flush()
            except (BrokenPipeError, OSError):
                pass

    def stop(self):
        if not self.proc:
            return
        self.send("quit")
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        if self.thread:
            self.thread.join(5)
        self.proc = None


class Bed:
    """The running bed: bring-up checks, the reset between scenarios, and the
    receivers' faults and containers."""

    # A receiver is not used again until this many seconds after the last
    # scenario that used it: a classic receiver may hold its play lock for up
    # to its idle timeout (-t 4 in compose.yml), and an AirPlay 2 receiver
    # asked to pair again straight after a session has now and then answered
    # pair-setup with a bad reply
    COOLDOWN_S = 5.0

    def __init__(self):
        self.api = Api()
        self.last_used = {}
        # Set when a scenario edits the settings file, which owntone reads only
        # at start
        self.settings_edited = False

    def used(self, names):
        """Notes that a scenario has just used these receivers."""
        now = time.monotonic()
        for name in names:
            self.last_used[name] = now

    def cool_down(self, names):
        """Waits until every receiver among names is past its cooldown, then
        makes sure each classic one takes a session: one still refusing is
        restarted (a shairport-sync fault, not owntone's; see compose.yml).
        The names restarted."""
        restarted = []
        for name in names:
            rx = BY_NAME.get(name)
            if not rx:
                continue
            if name in self.last_used:
                left = self.last_used[name] + self.COOLDOWN_S - time.monotonic()
                if left > 0:
                    time.sleep(left)
            if rx.backend == "raop" and self.classic_refusing(rx):
                time.sleep(3)
                if self.classic_refusing(rx):
                    self.receiver(name, "restart")
                    self.wait_listed([name], timeout=60, settle=5)
                    restarted.append(name)
        return restarted

    PROBE = ("import socket,sys\n"
             "s=socket.create_connection((sys.argv[1],int(sys.argv[2])),2)\n"
             "s.settimeout(2)\n"
             "s.sendall(b'OPTIONS * RTSP/1.0\\r\\nCSeq: 1\\r\\nUser-Agent: bed-probe\\r\\n\\r\\n')\n"
             "try:\n d=s.recv(64)\n"
             "except OSError:\n d=b''\n"
             "print('answered' if d.startswith(b'RTSP/1.0') else 'refused')\n")

    def classic_refusing(self, rx):
        """Whether a classic receiver closes a new RTSP connection without an
        answer (it still holds an old session's play lock)."""
        proc = docker("exec", OWNTONE, "python3", "-c", self.PROBE, rx.address,
                      "5000", check=False, timeout=20)
        return proc.stdout.strip() != "answered"

    # --- bring-up -------------------------------------------------------------------

    def wait_listed(self, names=None, timeout=120, settle=5.0):
        """Waits until every receiver (or names) is in GET /api/outputs, then
        settle seconds more so the AirPlay 2 capability probes are over."""
        names = set(names or BY_NAME)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rows = self.api.outputs() or []
            if names <= {r.get("name") for r in rows}:
                time.sleep(settle)
                return rows
            time.sleep(0.5)
        raise BedError("receivers not listed: %s" % sorted(names - {r.get("name") for r in rows}))

    def save_pristine_settings(self):
        docker("exec", OWNTONE, "sh", "-c", "[ -f %s ] || cp %s %s" % (PRISTINE, SETTINGS, PRISTINE))

    def versions(self):
        """The receivers' images and shairport-sync versions, for the record."""
        out = {}
        for rx in RECEIVERS:
            image = docker("inspect", "--format", "{{.Config.Image}}", rx.container, check=False)
            version = docker("exec", rx.container, "shairport-sync", "-V", check=False)
            out[rx.name] = {"image": image.stdout.strip(), "version": version.stdout.strip()}
        return out

    # --- settings ---------------------------------------------------------------------

    def read_settings(self):
        return json.loads(docker("exec", OWNTONE, "cat", SETTINGS).stdout)

    def write_settings(self, settings):
        self.settings_edited = True
        docker("exec", "-i", OWNTONE, "sh", "-c", "cat > %s" % SETTINGS,
               stdin=json.dumps(settings, indent=2) + "\n")

    def restore_settings(self):
        """Puts the bed's settings back and restarts owntone so that it reads
        them, when a scenario edited them through write_settings(). The file
        is read only at start. (The daemon also rewrites the file itself, for
        what it learns about receivers; that is not a reason to restart.)"""
        if not self.settings_edited:
            return False
        docker("exec", OWNTONE, "cp", PRISTINE, SETTINGS)
        self.settings_edited = False
        self.restart_owntone()
        self.wait_listed(timeout=90, settle=5)
        return True

    # --- receivers and faults ------------------------------------------------------

    def fault(self, name, *args):
        rx = BY_NAME[name]
        if not rx.sidecar:
            raise BedError("%s has no fault sidecar" % name)
        return docker("exec", rx.sidecar, "/fault/fault.sh", *args).stdout

    def clear_faults(self):
        for rx in RECEIVERS:
            if rx.sidecar:
                docker("exec", rx.sidecar, "/fault/fault.sh", "clear", check=False)

    def receiver(self, name, action):
        """docker start, stop, kill or restart of a receiver's container."""
        rx = BY_NAME[name]
        args = {"stop": ["stop", "-t", "5"], "restart": ["restart", "-t", "5"]}.get(action, [action])
        docker(*args, rx.container)

    def receivers_running(self):
        for rx in RECEIVERS:
            state = docker("inspect", "--format", "{{.State.Running}}", rx.container, check=False)
            if state.stdout.strip() != "true":
                docker("start", rx.container, check=False)

    def receiver_logs(self, since_epoch):
        out = {}
        for rx in RECEIVERS:
            proc = docker("logs", "--since", "%.3f" % since_epoch, rx.container, check=False)
            out[rx.name] = (proc.stdout + proc.stderr).splitlines()
        return out

    def truncate_log(self):
        docker("exec", OWNTONE, "truncate", "-s", "0", LOG, check=False)

    def log_size(self):
        proc = docker("exec", OWNTONE, "stat", "-c", "%s", LOG, check=False)
        try:
            return int(proc.stdout.strip())
        except ValueError:
            return 0

    def rss_kib(self):
        """owntone-mini's resident set in KiB, from /proc."""
        proc = docker("exec", OWNTONE, "sh", "-c", "grep VmRSS /proc/$(pidof owntone)/status", check=False)
        try:
            return int(proc.stdout.split()[1])
        except (IndexError, ValueError):
            return 0

    def restart_owntone(self):
        """A SIGTERM restart (a coverage build writes its counters on a clean
        exit, never on a kill)."""
        docker("restart", "-t", "30", OWNTONE, timeout=90)

    # --- the reset between scenarios ----------------------------------------------

    def reset(self, timeout=60):
        """No fault, every receiver running and listed, the player stopped,
        no speaker selected or in a session, modes auto, volumes 50."""
        self.clear_faults()
        self.receivers_running()
        self.restore_settings()
        self.api.request("PUT", "/api/player/stop")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rows = self.api.outputs() or []
            names = {r.get("name") for r in rows}
            busy = False
            for row in rows:
                session = row.get("session") or {}
                if row.get("selected"):
                    self.api.put_output(row["id"], {"selected": False})
                    busy = True
                if row.get("mode") != "auto":
                    self.api.put_output(row["id"], {"mode": "auto"})
                    busy = True
                if row.get("volume") != 50:
                    self.api.put_output(row["id"], {"volume": 50})
                    busy = True
                if row.get("muted"):
                    self.api.put_output(row["id"], {"muted": False})
                    busy = True
                if session.get("state") in LIVE_STATES:
                    busy = True
            if not busy and set(BY_NAME) <= names:
                return rows
            time.sleep(0.5)
        raise BedError("the bed did not settle: %s" % [
            (r.get("name"), r.get("selected"), (r.get("session") or {}).get("state"))
            for r in (self.api.outputs() or [])])
