"""Versioned open-loop schedules, W1 records and sample arithmetic."""
import hashlib
import math

NS = 1_000_000_000
BATCH = 4096
RECORD = 64
CHECKPOINT = NS // 4
KEYS = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
ACK_SLOTS = 32


def foreground(seed, seconds):
    slots = int(seconds * 10)
    for n in range(slots):
        digest = hashlib.sha256(f"{seed}/fg/{n}".encode()).digest()
        offset = int.from_bytes(digest[:8], "big") % 60_000_001
        yield n*100_000_000+50_000_000+offset-30_000_000, KEYS[n % len(KEYS)]


def writes(pane, streams, rate, duration_ns, phase="staggered"):
    if not rate:
        return
    batch = 0
    while True:
        index = batch*streams + (pane if phase == "staggered" else 0)
        due = index * NS * BATCH // rate
        if due >= duration_ns:
            break
        yield due, (batch+1)*BATCH
        batch += 1


def checkpoints(pane, streams, rate, duration_ns, phase="staggered"):
    last = -CHECKPOINT
    final = None
    for due, end in writes(pane, streams, rate, duration_ns, phase):
        final = due, end
        if due-last >= CHECKPOINT:
            yield final
            last = due
    if final is not None and final[0] != last:
        yield final


def record(pane, index):
    return f"{pane:08x}:{index:016x}".encode() + b"."*37 + b"\r\n"


def ack(token, sequence, key):
    return f"ACK-{token}-{sequence:07x}-{key:02x}".encode()


def order_stat(values, p):
    values = sorted(values)
    return values[max(0, math.ceil(len(values)*p)-1)] if values else None


def scored_quantile(events, q):
    values = [x["visible_ns"] - x["scheduled_ns"] for x in events
              if x.get("visible_ns") is not None]
    i = math.ceil(len(events)*q)-1
    values.sort()
    # Missing events are right censored at the recorded observation endpoint.
    if i >= 0 and i < len(values):
        v = values[i]
        if all(e.get("visible_ns") is not None or
               e.get("observed_until_ns", e["deadline_ns"])-e["scheduled_ns"] >= v
               for e in events):
            return v/1e6
    return None


def tail_intervals(events, threshold_ns):
    intervals = []
    for e in events:
        end = e.get("visible_ns") or e.get("observed_until_ns", e["deadline_ns"])
        start = e["scheduled_ns"]+threshold_ns
        if end <= start:
            continue
        if intervals and start <= intervals[-1][1]:
            intervals[-1][1] = max(end, intervals[-1][1])
        else:
            intervals.append([start, end])
    return len(intervals), max((end-start for start, end in intervals), default=0)/1e6

