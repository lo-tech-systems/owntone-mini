"""Turns one scenario run into its fingerprint and its timing ledger, and
compares fingerprints.

The fingerprint holds what the code makes stable, per device, compared
exactly: the output_state events (seq and at_ms dropped), the whitelisted
rows of each API snapshot, the owntone log lines the whitelist accepts
(golden/whitelist.json, numbers, ports, ids and addresses left out), the
method proxy's request trace, and the scenario's own checks. It holds no
durations; those go to the ledger, which is judged separately on the median
of the repetitions.
"""
import difflib
import json
import re

from bed import BY_ADDRESS
from steps import is_output_event, event_device, log_message

EVENT_FIELDS = ("state", "reason", "member_state", "member_reason", "selected", "held",
                "holdable", "muted", "volume", "pin_pending", "members_missing", "retry_state")
ROW_FIELDS = ("type", "mode", "selected", "volume", "muted", "members_missing")
SESSION_FIELDS = ("state", "failure", "held", "holdable", "retry.state", "retry.attempt")


class Whitelist:
    """The committed table of owntone log lines the fingerprint keeps. Each
    entry has a regex for the message (after the log label), with a named
    group dev (the quoted device name) or addr (its address), and a fmt that
    names only the groups worth keeping. An entry may also be limited to one
    severity (sev) or say that the line is only counted (count: true)."""

    def __init__(self, path):
        with open(path) as f:
            table = json.load(f)
        self.entries = []
        for entry in table["lines"]:
            self.entries.append({
                "id": entry["id"],
                "re": re.compile(entry["re"]),
                "fmt": entry.get("fmt", entry["id"]),
                "sev": entry.get("sev"),
                "count": entry.get("count", False),
            })
        self.drop = [re.compile(p) for p in table.get("drop", [])]

    def match(self, severity, message):
        """(entry, device or None, text) for a kept line, else None."""
        if any(p.search(message) for p in self.drop):
            return None
        for entry in self.entries:
            if entry["sev"] and entry["sev"] != severity:
                continue
            m = entry["re"].search(message)
            if not m:
                continue
            groups = m.groupdict()
            device = groups.get("dev")
            if not device and groups.get("addr") in BY_ADDRESS:
                device = BY_ADDRESS[groups["addr"]].name
            return entry, device, entry["fmt"].format(**groups)
        return None


def event_text(msg):
    m = {k: msg.get(k) for k in EVENT_FIELDS}
    return ("%(state)s/%(reason)s member=%(member_state)s/%(member_reason)s selected=%(selected)s "
            "held=%(held)s holdable=%(holdable)s muted=%(muted)s volume=%(volume)s "
            "pin=%(pin_pending)s missing=%(members_missing)s retry=%(retry_state)s" % m)


def _get(d, key):
    """d[key] where key may be dotted (a member of a member); None if absent."""
    for part in key.split("."):
        d = d.get(part) if isinstance(d, dict) else None
    return d


def row_text(row):
    session = row.get("session") or {}
    parts = ["%s=%s" % (k, row.get(k)) for k in ROW_FIELDS]
    parts += ["session.%s=%s" % (k, _get(session, k)) for k in SESSION_FIELDS]
    return " ".join(parts)


def anchor_bucket(n):
    return "0" if n == 0 else "1-2" if n <= 2 else "3+"


PROXY_URI_MASK = re.compile(r"\d+")


def proxy_text(lines):
    """The proxy trace as one line per request or event, each connection's
    lines together, connections numbered in the order they opened.
    Connections that carried no request (owntone's mDNS connection tests,
    which land at any moment) are left out."""
    conns = {}
    for line in lines:
        conns.setdefault(line.get("conn"), []).append(line)
    out = []
    number = 0
    for conn_lines in conns.values():
        if not any(line.get("method") for line in conn_lines):
            continue
        number += 1
        for line in conn_lines:
            if line.get("event") == "accepted":
                continue
            uri = PROXY_URI_MASK.sub("N", line.get("uri") or "")
            words = ("conn%d" % number, line.get("method"), uri, line.get("action") or line.get("event"))
            out.append(" ".join(w for w in words if w))
    return out


def fingerprint(records, scenario, whitelist):
    devices = {name: {"events": [], "log": [], "proxy": []} for name in scenario.devices}
    fp = {"scenario": scenario.sid, "outcome": "ok", "devices": devices, "global": [],
          "snapshots": [], "checks": [], "counts": {}}
    rejections = {name: 0 for name in scenario.devices}
    skip_ends = dict(scenario.skip_log)
    skipping_until = None
    for record in records:
        src = record.get("src")
        if src == "mark" and skipping_until is None and record.get("name") in skip_ends:
            skipping_until = re.compile(skip_ends[record["name"]])
        if src == "log" and skipping_until is not None:
            parts = log_message(record)
            if parts and skipping_until.search(parts[2]):
                skipping_until = None
            continue
        if is_output_event(record):
            name = event_device(record)
            if name in devices:
                devices[name]["events"].append(event_text(record["msg"]))
        elif src == "log":
            parts = log_message(record)
            if not parts:
                continue
            severity, _, message = parts
            if message.startswith("SETRATEANCHORTIME rejected by"):
                name = re.search(r"'([^']+)'", message)
                if name and name.group(1) in rejections:
                    rejections[name.group(1)] += 1
                continue
            hit = whitelist.match(severity, message)
            if not hit:
                continue
            entry, device, text = hit
            if entry["count"]:
                key = "%s %s" % (entry["id"], device or "")
                fp["counts"][key.strip()] = fp["counts"].get(key.strip(), 0) + 1
            elif device in devices:
                devices[device]["log"].append(text)
            elif device is None:
                fp["global"].append(text)
        elif src == "snapshot":
            rows = {r.get("name"): r for r in record.get("rows") or []}
            fp["snapshots"].append({"label": record["label"], "rows": {
                name: row_text(rows[name]) if name in rows else "absent" for name in scenario.devices}})
        elif src == "proxy" and record.get("name") in devices:
            devices[record["name"]]["proxy"] += proxy_text(record.get("lines") or [])
        elif src == "check":
            fp["checks"].append(("ok " if record["ok"] else "FAILED ") + record["text"])
        elif src == "outcome":
            fp["outcome"] = record["text"]
    fp["counts"].update({"anchor rejections %s" % k: anchor_bucket(v) for k, v in rejections.items()})
    return fp


# --- the timing ledger ----------------------------------------------------------------

def _selector_match(selector, record):
    kind = selector[0]
    if kind == "mark":
        return record.get("src") == "mark" and record.get("name") == selector[1]
    if kind == "log":
        if record.get("src") != "log":
            return False
        parts = log_message(record)
        return bool(parts and re.search(selector[1], parts[2]))
    if kind == "event":
        if not is_output_event(record) or event_device(record) != selector[1]:
            return False
        msg = record["msg"]
        if msg.get("state") != selector[2]:
            return False
        return len(selector) < 4 or not isinstance(selector[3], str) or msg.get("reason") == selector[3]
    if kind == "member":
        if not is_output_event(record) or event_device(record) != selector[1]:
            return False
        msg = record["msg"]
        if msg.get("member_state") != selector[2]:
            return False
        return len(selector) < 4 or not isinstance(selector[3], str) or msg.get("member_reason") == selector[3]
    raise ValueError("unknown selector %r" % (selector,))


def _find(records, selector, after_t=None):
    n = selector[-1] if isinstance(selector[-1], int) else 1
    sel = selector[:-1] if isinstance(selector[-1], int) else selector
    seen = 0
    for record in records:
        if after_t is not None and record["t"] < after_t:
            continue
        if _selector_match(sel, record):
            seen += 1
            if seen == n:
                return record
    return None


def ledger(records, scenario):
    """{mark name: seconds or None} for the scenario's timing marks."""
    out = {}
    for mark in scenario.timing:
        start = _find(records, mark.start)
        end = _find(records, mark.end, start["t"]) if start else None
        out[mark.name] = round(end["t"] - start["t"], 3) if start and end else None
    return out


# --- comparing -----------------------------------------------------------------------

def flatten(fp):
    """The fingerprint as sorted lines, for a readable diff."""
    lines = ["outcome: %s" % fp["outcome"]]
    for name, streams in fp["devices"].items():
        for kind in ("events", "log", "proxy"):
            lines += ["%s %s: %s" % (name, kind, x) for x in streams[kind]]
    lines += ["global: %s" % x for x in fp["global"]]
    for snap in fp["snapshots"]:
        lines += ["snapshot %s %s: %s" % (snap["label"], n, r) for n, r in snap["rows"].items()]
    lines += ["check: %s" % c for c in fp["checks"]]
    lines += ["count %s: %s" % (k, v) for k, v in sorted(fp["counts"].items())]
    return lines


def diff(golden, actual):
    """A unified diff of two fingerprints, empty when they are equal."""
    if golden == actual:
        return []
    return list(difflib.unified_diff(flatten(golden), flatten(actual), "golden", "actual",
                                     lineterm="", n=2))
