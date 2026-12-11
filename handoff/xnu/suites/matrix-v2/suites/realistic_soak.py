"""Tier 3: Realistic multi-agent workspace soak with periodic human interactions."""
import argparse
import json
from pathlib import Path
import re
import sys
import time

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))

from harness.protocol import NS
from harness.tty import now
from suites.latency import dump
from suites.v2_common import (
    SiblingProbe,
    TmuxSession,
    resolve_tmux_role,
    run_repeat_burst,
    server_metrics,
    summarize_ms,
)
from workloads.realistic import build_realistic_workspace

STATUS_RE = re.compile(rb"\[\s*\d+/\d+\]")


def run_realistic_soak(
    role,
    output,
    *,
    duration_s=300.0,
    history_rows=30000,
    agent_panes=3,
    extra_idle_panes=12,
):
    """Run mixed multi-agent workload with periodic copy-mode, resize, split/kill, and RSS drift tracking."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "soakv2"
    hist_cfg = dict(id="soak", rows=history_rows, profile="rich", long_wrap=True)

    with TmuxSession(
        role, out, token,
        cols=180, rows=48, history=history_rows + 5000,
        realistic_config=True,
        extra_conf="bind -r C-h resize-pane -L 1\nbind -r C-l resize-pane -R 1\nset -g repeat-time 3000\n",
    ) as sess:
        cli = sess.start(sess.rich_app("rich-history-soak", hist_cfg))
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        cli.wait(lambda s: marker in s, timeout=120)

        topo = build_realistic_workspace(
            sess,
            history_rows=history_rows,
            agent_panes=agent_panes,
            extra_idle_panes=extra_idle_panes,
        )
        sess.tmux("select-pane", "-t", "bench:fore.0")
        sibling = SiblingProbe(sess, rate_hz=10.0).start()

        start_ns = now()
        end_ns = start_ns + int(duration_s * NS)
        rss_series = []
        cycles = []
        cycle_idx = 0
        disc_before = sess.total_discarded()

        while now() < end_ns:
            procs = sess.sample_procs()
            srv = server_metrics(procs)
            rss_series.append(dict(
                elapsed_s=round((now() - start_ns) / NS, 1),
                rss_mib=srv.get("rss_mib"),
                pss_mib=srv.get("pss_mib"),
                grid_memory=sess.grid_memory("bench:fore.0"),
            ))

            op = cycle_idx % 3
            if op == 0:
                # 30 Hz copy-mode paging burst
                cli.send(b"\x02[")
                cli.wait(lambda s: bool(STATUS_RE.search(s)), timeout=8)
                up = run_repeat_burst(cli, sess, key_bytes=b"\x15", steps=20, hz=30.0)
                dn = run_repeat_burst(cli, sess, key_bytes=b"\x04", steps=20, hz=30.0)
                cli.send(b"q")
                cli.wait(lambda s: not STATUS_RE.search(s), timeout=8)
                cycles.append(dict(cycle=cycle_idx, op="copy-scroll",
                                   max_settle_ms=max(up["settle_ms"], dn["settle_ms"]),
                                   discarded=up["client_discarded_delta"] + dn["client_discarded_delta"]))
            elif op == 1:
                # 30 Hz left/right resize-pane burst
                cli.send(b"\x02")
                time.sleep(0.01)
                rl = run_repeat_burst(cli, sess, key_bytes=b"\x08", steps=10, hz=30.0, settle_timeout_s=10.0)
                cli.send(b"\x02")
                time.sleep(0.01)
                rr = run_repeat_burst(cli, sess, key_bytes=b"\x0c", steps=10, hz=30.0, settle_timeout_s=10.0)
                cycles.append(dict(cycle=cycle_idx, op="resize-pane",
                                   max_settle_ms=max(rl["settle_ms"], rr["settle_ms"]),
                                   discarded=rl["client_discarded_delta"] + rr["client_discarded_delta"]))
            else:
                # Split + kill churn on agents window
                t0 = now()
                pid = sess.tmux("split-window", "-d", "-P", "-F", "#{pane_id}", "-t", "bench:agents",
                                "--", "/bin/sh", "-c", "sleep 30").decode().strip()
                time.sleep(0.2)
                sess.tmux("kill-pane", "-t", pid)
                cycles.append(dict(cycle=cycle_idx, op="split-kill", ms=round((now() - t0) / 1e6, 2)))

            cycle_idx += 1
            rem = (end_ns - now()) / NS
            if rem > 0:
                time.sleep(min(5.0, rem))

        disc_delta = sess.total_discarded() - disc_before
        sib = sibling.stop_and_summarize()

    rss_vals = [x["rss_mib"] for x in rss_series if x["rss_mib"] is not None]
    rss_start = rss_vals[0] if rss_vals else None
    rss_end = rss_vals[-1] if rss_vals else None
    rss_peak = max(rss_vals) if rss_vals else None
    sib_p99 = sib["overall"].get("p99_ms")
    passed = (disc_delta == 0) and (sib["dropped"] == 0) and (sib_p99 is not None and sib_p99 < 15.0)
    return dict(
        case="REALISTIC-SOAK",
        status="PASS" if passed else "FAIL",
        duration_s=duration_s,
        topology=topo,
        cycles_run=len(cycles),
        client_discarded_delta=disc_delta,
        rss_start_mib=rss_start,
        rss_peak_mib=rss_peak,
        rss_end_mib=rss_end,
        rss_drift_mib=round(rss_end - rss_start, 2) if (rss_start is not None and rss_end is not None) else None,
        sibling_probe=sib,
        cycles=cycles,
        rss_series=rss_series,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--seconds", type=float, default=300.0)
    p.add_argument("--history", type=int, default=30000)
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    res = run_realistic_soak(role, args.output, duration_s=args.seconds, history_rows=args.history)
    dump(args.output / "result.json", res)
    print(json.dumps({k: v for k, v in res.items() if k not in ("cycles", "rss_series")}, indent=2))


if __name__ == "__main__":
    main()
