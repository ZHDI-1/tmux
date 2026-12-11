"""Agent Manager control-plane stress (AGENT-CTRL) & Ultra-Rich Capacity screen (CAP-RICH)."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import threading
import time

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))

from harness.protocol import NS
from harness.tty import now
from suites.latency import dump, rows as read_jsonl
from suites.v2_common import (
    TmuxSession,
    resolve_tmux_role,
    server_metrics,
    summarize_ms,
)


def run_agent_control(role, output, *, pane_count=50, duration_s=12.0, with_control_mode=True):
    """AGENT-CTRL: 50-200 panes + list-panes 20Hz + capture-pane 10Hz + Control Mode + status-interval 1."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "agctl"

    with TmuxSession(
        role, out, token,
        cols=140, rows=42, history=10000,
        realistic_config=True,  # includes status-interval 1 external command!
    ) as sess:
        cli = sess.start(sess.v1_app("fg"))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)

        # Spawn active + idle panes to reach `pane_count`
        agent_n = min(6, max(2, pane_count // 10))
        pane_targets = []
        for i in range(agent_n):
            rname = f"agent-burst-{i}"
            pid = sess.tmux(
                "new-window", "-d", "-P", "-F", "#{pane_id}", "-t", "bench", "-n", f"ag{i}",
                "--", *sess.rich_app(rname, dict(pane_id=i, think_ms=350, burst_bytes=64 << 10, osc66=(i == 0))),
            ).decode().strip()
            pane_targets.append(pid)

        # Fill remaining panes with lightweight sleeping shells across windows
        extra = max(0, pane_count - 1 - agent_n)
        for i in range(extra):
            if i % 4 == 0:
                pid = sess.tmux(
                    "new-window", "-d", "-P", "-F", "#{pane_id}", "-t", "bench", "-n", f"w{i // 4}",
                    "--", "/bin/sh", "-c", "sleep 300",
                ).decode().strip()
            else:
                pid = sess.tmux(
                    "split-window", "-d", "-P", "-F", "#{pane_id}", "-t", f"bench:w{i // 4}",
                    "--", "/bin/sh", "-c", "sleep 300",
                ).decode().strip()
                sess.tmux("select-layout", "-t", f"bench:w{i // 4}", "tiled")
            pane_targets.append(pid)

        sess.wait_ready(["fg", *[f"agent-burst-{i}" for i in range(agent_n)]], timeout=20)
        procs_before = sess.sample_procs()

        # Optional Control Mode (`tmux -C attach`) subscriber
        cc_proc = None
        cc_lines = [0]
        stop_evt = threading.Event()
        if with_control_mode:
            cc_proc = subprocess.Popen(
                [*sess.base, "-C", "attach", "-t", "bench"],
                cwd=sess.root, env=sess.adapter.env,
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            )

            def drain_cc():
                while not stop_evt.is_set() and cc_proc.stdout:
                    line = cc_proc.stdout.readline()
                    if not line:
                        break
                    cc_lines[0] += 1

            cc_thread = threading.Thread(target=drain_cc, daemon=True)
            cc_thread.start()
        else:
            cc_thread = None

        # Background control-plane storm: list-panes @ 20Hz + capture-pane @ 10Hz
        list_lat = []
        cap_lat = []
        ctl_errors = [0]

        def list_storm():
            fmt = "#{session_name}|#{window_index}|#{pane_id}|#{pane_width}x#{pane_height}|#{pane_pid}|#{history_size}"
            while not stop_evt.is_set():
                t = now()
                try:
                    sess.tmux("list-panes", "-a", "-F", fmt, log_output=False)
                    list_lat.append((now() - t) / 1e6)
                except Exception:
                    ctl_errors[0] += 1
                spent = (now() - t) / NS
                stop_evt.wait(max(0.0, 0.05 - spent))

        def cap_storm():
            idx = 0
            while not stop_evt.is_set():
                t = now()
                target = pane_targets[idx % len(pane_targets)]
                idx += 1
                try:
                    sess.tmux("capture-pane", "-p", "-S", "-200", "-t", target, log_output=False)
                    cap_lat.append((now() - t) / 1e6)
                except Exception:
                    ctl_errors[0] += 1
                spent = (now() - t) / NS
                stop_evt.wait(max(0.0, 0.10 - spent))

        tl = threading.Thread(target=list_storm, daemon=True)
        tc = threading.Thread(target=cap_storm, daemon=True)
        tl.start()
        tc.start()

        # Human foreground typing at 12 Hz during the full duration
        injected = []
        end_ns = now() + int(duration_s * NS)
        seq = 0
        while now() < end_ns:
            sched = now()
            cli.send(b"a", sched + NS)
            injected.append(dict(seq=seq, scheduled_ns=sched))
            seq += 1
            time.sleep(max(0.0, 0.08 - (now() - sched) / NS))

        stop_evt.set()
        tl.join(3)
        tc.join(3)
        if cc_proc:
            try:
                cc_proc.terminate()
                cc_proc.wait(timeout=2)
            except Exception:
                cc_proc.kill()
        if cc_thread:
            cc_thread.join(2)

        time.sleep(0.15)
        with cli.condition:
            acks = dict(cli.acks)
        fg_lat = [(acks[r["seq"]][1].time_ns - r["scheduled_ns"]) / 1e6
                  for r in injected if r["seq"] in acks and acks[r["seq"]][0] == ord("a")]
        dropped = len(injected) - len(fg_lat)
        procs_after = sess.sample_procs()
        disc = sess.total_discarded()

    fg_sum = summarize_ms(fg_lat)
    passed = (
        dropped == 0
        and ctl_errors[0] == 0
        and disc == 0
        and (fg_sum["p99_ms"] is not None and fg_sum["p99_ms"] < 10.0)
    )
    return dict(
        case="AGENT-CTRL",
        status="PASS" if passed else "FAIL",
        pane_count=1 + len(pane_targets),
        duration_s=duration_s,
        human_fg_latency=fg_sum,
        human_fg_dropped=dropped,
        list_panes_20hz=summarize_ms(list_lat),
        capture_pane_10hz=summarize_ms(cap_lat),
        control_mode_events=cc_lines[0],
        control_errors=ctl_errors[0],
        client_discarded=disc,
        server=server_metrics([procs_before, procs_after]),
    )


def run_cap_rich(
    role,
    output,
    *,
    streams=15,
    rate_mib_s=32,
    seconds=20.0,
    warmup=4.0,
    profile="rich",
):
    """CAP-RICH: 15 hidden panes streaming R1+R2 ultra-rich text with DSR checkpoints + FG latency."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "caprich"
    agg_bps = int(rate_mib_s) << 20
    per_pane_bps = max(65536, agg_bps // max(1, streams))

    with TmuxSession(role, out, token, cols=120, rows=40, history=10000) as sess:
        cli = sess.start(sess.v1_app("fg"))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)

        bg_roles = []
        for i in range(streams):
            rname = f"rich-flood-cap{i}"
            cfg = dict(
                pane_id=i, profile=profile, rate_bps=per_pane_bps,
                batch_bytes=4096, dsr_checkpoints=True, checkpoint_every=64,
                wait_start=True,
            )
            sess.tmux(
                "new-window", "-d", "-t", "bench", "-n", f"bg{i}",
                "--", *sess.rich_app(rname, cfg),
            )
            bg_roles.append(rname)

        sess.wait_ready(["fg", *bg_roles], timeout=25)
        start_ns = now() + 400_000_000 + int(warmup * NS)
        dump(sess.root / "start.json", dict(
            start_ns=start_ns,
            warmup_ns=int(warmup * NS),
            duration_ns=int(seconds * NS),
            per_pane_rate_bps=per_pane_bps,
        ))

        # Wait warmup, then sample resources + inject 10 Hz foreground keys for `seconds`
        while now() < start_ns:
            time.sleep(0.05)

        procs_series = [sess.sample_procs()]
        injected = []
        end_ns = start_ns + int(seconds * NS)
        seq = 0
        next_sample = now() + NS
        while now() < end_ns:
            sched = now()
            cli.send(b"m", sched + NS)
            injected.append(dict(seq=seq, scheduled_ns=sched))
            seq += 1
            if now() >= next_sample:
                procs_series.append(sess.sample_procs())
                next_sample = now() + NS
            time.sleep(max(0.0, 0.1 - (now() - sched) / NS))

        # Drain 2s for final DSR confirmations
        time.sleep(2.0)
        procs_series.append(sess.sample_procs())
        sess.stop_workloads()
        time.sleep(0.25)

        with cli.condition:
            acks = dict(cli.acks)
        fg_lat = [(acks[r["seq"]][1].time_ns - r["scheduled_ns"]) / 1e6
                  for r in injected if r["seq"] in acks and acks[r["seq"]][0] == ord("m")]
        dropped = len(injected) - len(fg_lat)

        # Parse rich producer DSR checkpoints
        total_bytes = 0
        ckpt_lags = []
        ckpt_total = 0
        ckpt_confirmed = 0
        for i in range(streams):
            evts = read_jsonl(sess.root / f"app-rich-flood-cap{i}.jsonl")
            by_off = {}
            for e in evts:
                if e.get("kind") == "checkpoint" and e.get("requested"):
                    by_off[e["offset"]] = e["planned_ns"]
                    ckpt_total += 1
                elif e.get("kind") == "confirmed" and e.get("offset") in by_off:
                    ckpt_confirmed += 1
                    ckpt_lags.append((e["confirmed_ns"] - by_off[e["offset"]]) / 1e6)
                elif e.get("kind") == "done":
                    total_bytes += e.get("bytes", 0)

        gmem = sess.grid_memory("bench:fore.0")
        disc = sess.total_discarded()

    fg_sum = summarize_ms(fg_lat)
    lag_sum = summarize_ms(ckpt_lags)
    achieved_mib_s = round(total_bytes / ((seconds + warmup) * (1 << 20)), 2)
    passed = (
        dropped == 0
        and disc == 0
        and (fg_sum["p99_ms"] is not None and fg_sum["p99_ms"] < 10.0)
        and (lag_sum["max_ms"] is None or lag_sum["max_ms"] < 500.0)
    )
    return dict(
        case="CAP-RICH",
        status="PASS" if passed else "FAIL",
        profile=profile,
        streams=streams,
        offered_mib_s=rate_mib_s,
        achieved_mib_s=achieved_mib_s,
        seconds=seconds,
        warmup=warmup,
        fg_latency=fg_sum,
        fg_dropped=dropped,
        checkpoints=dict(requested=ckpt_total, confirmed=ckpt_confirmed, lag=lag_sum),
        client_discarded=disc,
        grid_memory=gmem,
        server=server_metrics(procs_series),
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--panes", type=int, default=50)
    p.add_argument("--cap-rate", type=int, default=32)
    p.add_argument("--cap-seconds", type=float, default=20.0)
    p.add_argument("--cases", nargs="+", default=["AGENT-CTRL", "CAP-RICH"])
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    if "AGENT-CTRL" in args.cases:
        report["AGENT-CTRL"] = run_agent_control(role, args.output / "agent-ctrl", pane_count=args.panes)
    if "CAP-RICH" in args.cases:
        report["CAP-RICH"] = run_cap_rich(
            role, args.output / "cap-rich",
            rate_mib_s=args.cap_rate, seconds=args.cap_seconds,
        )
    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
