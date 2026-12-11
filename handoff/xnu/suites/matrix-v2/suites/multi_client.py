"""Multi-client concurrency & slow-client isolation matrix (MC-01, MC-02)."""
import argparse
import json
from pathlib import Path
import re
import sys
import threading
import time

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))

from harness.protocol import NS
from harness.tty import now
from suites.latency import dump
from suites.v2_common import (
    TmuxSession,
    resolve_tmux_role,
    run_repeat_burst,
    server_metrics,
    summarize_ms,
)

STATUS_RE = re.compile(rb"\[\s*\d+/\d+\]")


def run_mc01_slow_client_isolation(role, output, *, duration_s=8.0, pause_s=2.0, slow_bps=32768):
    """MC-01 (A30): Fast Client A must stay low-latency while Slow Client B is throttled & paused 2s."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "mc01"

    with TmuxSession(role, out, token, cols=120, rows=40, history=20000) as sess:
        # Session `fast`: interactive foreground probe watched by fast Client A
        cli_a = sess.start(sess.v1_app("fg"), session_name="fast", window_name="fore")
        cli_a.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)

        # Session `flood`: rich streaming window watched by throttled Client B
        sess.tmux(
            "new-session", "-d", "-s", "flood", "-n", "stream", "-x", "120", "-y", "40",
            "--", *sess.rich_app("rich-flood-b", dict(pane_id=1, profile="rich", rate_bps=2 << 20)),
        )
        sess.wait_ready(["fg", "rich-flood-b"], timeout=15)
        cli_b = sess.attach_session("flood", name="slow_client_b", cols=120, rows=40, throttled_bps=slow_bps)
        time.sleep(0.3)

        # Inject 12 Hz keys on Fast Client A for `duration_s`, pausing Slow Client B in the middle
        injected = []
        t0 = now()
        pause_start = t0 + int(2.0 * NS)
        pause_end = pause_start + int(pause_s * NS)
        end_ns = t0 + int(duration_s * NS)
        paused_done = False
        resumed_done = False
        seq = 0

        while now() < end_ns:
            cur = now()
            if not paused_done and cur >= pause_start:
                cli_b.paused.set()
                paused_done = True
            if paused_done and not resumed_done and cur >= pause_end:
                cli_b.paused.clear()
                resumed_done = True
            sched = now()
            _, acc, written = cli_a.send(b"k", sched + NS)
            injected.append(dict(seq=seq, scheduled_ns=sched, accepted_ns=acc, written=written,
                                 during_pause=(paused_done and not resumed_done)))
            seq += 1
            time.sleep(max(0.0, 0.08 - (now() - sched) / NS))

        if paused_done and not resumed_done:
            cli_b.paused.clear()

        # Verify Slow Client B recovers cleanly after unpausing (switch to a clean marker or send message)
        time.sleep(0.3)
        recovery_tag = f"RECOVER-{token}".encode()
        sess.tmux("display-message", "-t", "flood", recovery_tag.decode())
        t_rec = now()
        recovered = True
        try:
            cli_b.wait(lambda s: recovery_tag in s or b"ROW-" in s, timeout=5.0)
            recover_ms = round((now() - t_rec) / 1e6, 2)
        except TimeoutError:
            recovered = False
            recover_ms = None

        time.sleep(0.15)
        with cli_a.condition:
            acks = dict(cli_a.acks)
        all_lat = []
        pause_lat = []
        dropped = 0
        for rec in injected:
            hit = acks.get(rec["seq"])
            if hit and hit[0] == ord("k"):
                ms = (hit[1].time_ns - rec["scheduled_ns"]) / 1e6
                all_lat.append(ms)
                if rec["during_pause"]:
                    pause_lat.append(ms)
            else:
                dropped += 1

        cstats = sess.client_stats()
        a_vt_err = cli_a.failure
        b_vt_err = cli_b.failure

    lat_all = summarize_ms(all_lat)
    lat_pause = summarize_ms(pause_lat)
    passed = (
        dropped == 0
        and recovered
        and a_vt_err is None
        and b_vt_err is None
        and (lat_pause["p99_ms"] is not None and lat_pause["p99_ms"] < 15.0)
    )
    return dict(
        case="MC-01",
        status="PASS" if passed else "FAIL",
        slow_rate_bps=slow_bps,
        pause_s=pause_s,
        fast_client_a_overall=lat_all,
        fast_client_a_during_b_pause=lat_pause,
        fast_client_a_dropped=dropped,
        slow_client_b_recovered=recovered,
        slow_client_b_recover_ms=recover_ms,
        client_stats=cstats,
        vt_errors=dict(client_a=a_vt_err, client_b=b_vt_err),
    )


def run_mc02_dual_independent_modes(role, output, *, history_rows=30000):
    """MC-02 (B18): Client A scrolls 30 Hz copy-mode while Client B concurrently navigates & types."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "mc02"
    hist_cfg = dict(id="mc02", rows=history_rows, profile="rich", long_wrap=False)

    with TmuxSession(role, out, token, cols=140, rows=44, history=history_rows + 5000) as sess:
        cli_a = sess.start(sess.rich_app("rich-history-mc02", hist_cfg), session_name="shared", window_name="hist")
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        cli_a.wait(lambda s: marker in s, timeout=90)

        # Create a grouped session `shared2` sharing windows with `shared` so Client B can view another window
        sess.tmux("new-window", "-d", "-t", "shared", "-n", "work", "--", *sess.v1_app("fg"))
        sess.tmux("new-session", "-d", "-t", "shared", "-s", "shared2")
        sess.tmux("select-window", "-t", "shared2:work")
        cli_b = sess.attach_session("shared2", name="client_b", cols=120, rows=40)
        cli_b.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)
        sess.wait_ready(["fg"], timeout=10)

        # Client B types continuously in background thread while Client A drives 30 Hz copy-mode
        stop_b = threading.Event()
        b_sent = []

        def drive_b():
            seq = 0
            while not stop_b.is_set():
                sched = now()
                cli_b.send(b"z", sched + NS)
                b_sent.append(dict(seq=seq, scheduled_ns=sched))
                seq += 1
                stop_b.wait(0.06)

        tb = threading.Thread(target=drive_b, daemon=True)
        tb.start()

        # Client A enters copy-mode and scrolls 30 Hz up & down
        cli_a.send(b"\x02[")
        cli_a.wait(lambda s: bool(STATUS_RE.search(s)), timeout=8)
        up = run_repeat_burst(cli_a, sess, key_bytes=b"\x15", steps=30, hz=30.0)
        down = run_repeat_burst(cli_a, sess, key_bytes=b"\x04", steps=30, hz=30.0)
        cli_a.send(b"q")
        cli_a.wait(lambda s: not STATUS_RE.search(s), timeout=8)

        stop_b.set()
        tb.join(2)
        time.sleep(0.15)
        with cli_b.condition:
            b_acks = dict(cli_b.acks)
        b_lat = [(b_acks[r["seq"]][1].time_ns - r["scheduled_ns"]) / 1e6
                 for r in b_sent if r["seq"] in b_acks and b_acks[r["seq"]][0] == ord("z")]
        b_dropped = len(b_sent) - len(b_lat)
        disc = up["client_discarded_delta"] + down["client_discarded_delta"]

    b_sum = summarize_ms(b_lat)
    passed = (disc == 0) and (b_dropped == 0) and (b_sum["p99_ms"] is not None and b_sum["p99_ms"] < 15.0)
    return dict(
        case="MC-02",
        status="PASS" if passed else "FAIL",
        client_a_up=up,
        client_a_down=down,
        client_b_typing=b_sum,
        client_b_dropped=b_dropped,
        client_discarded_delta=disc,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--cases", nargs="+", default=["MC-01", "MC-02"])
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    if "MC-01" in args.cases:
        report["MC-01"] = run_mc01_slow_client_isolation(role, args.output / "mc01")
    if "MC-02" in args.cases:
        report["MC-02"] = run_mc02_dual_independent_modes(role, args.output / "mc02")
    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
