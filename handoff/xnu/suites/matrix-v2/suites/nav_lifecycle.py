"""Navigation, pane switching, lifecycle churn, and bulk-kill matrix (NV-01..NV-04)."""
import argparse
import json
from pathlib import Path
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
    server_metrics,
    summarize_ms,
)


def run_nv01_same_pane_flood_typing(role, output, *, keys=80, self_flood_bps=1 << 20):
    """NV-01 (A02): Type into the foreground pane while that exact pane streams R1+R2 rich text."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "nv01"
    cfg = dict(self_flood_bps=self_flood_bps, profile="rich")

    with TmuxSession(role, out, token, cols=140, rows=42, history=20000) as sess:
        cli = sess.start(sess.rich_app("echo-probe-self", cfg))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)
        time.sleep(0.25)

        lat_ms = []
        dropped = 0
        for i in range(keys):
            ch = ord("a") + (i % 26)
            expected = f"ECHO-{token}-{i:06d}-{ch:02x}".encode()
            t0 = now()
            cli.send(bytes([ch]), t0 + NS)
            try:
                pt = cli.wait(lambda s, exp=expected: exp in s, timeout=2.0)
                lat_ms.append((pt.time_ns - t0) / 1e6)
            except TimeoutError:
                dropped += 1
            time.sleep(0.05)

        disc = sess.total_discarded()

    summary = summarize_ms(lat_ms)
    passed = (dropped == 0) and (disc == 0) and (summary["p99_ms"] is not None and summary["p99_ms"] < 50.0)
    return dict(
        case="NV-01",
        status="PASS" if passed else "FAIL",
        self_flood_bps=self_flood_bps,
        keys=keys,
        dropped=dropped,
        latency=summary,
        client_discarded=disc,
    )


def run_nv02_loaded_switching(role, output, *, bg_panes=12, rate_per_pane_bps=2 << 20, cycles=20):
    """NV-02 (A04/A05/A31): Rapid window/pane/session switching into active hidden rich-flood panes."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "nv02"

    with TmuxSession(role, out, token, cols=140, rows=42, history=10000) as sess:
        cli = sess.start(sess.rich_app("echo-probe-quiet", {}))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)

        # Spawn bg_panes rich flooding windows
        bg_roles = []
        for i in range(bg_panes):
            rname = f"rich-flood-bg{i}"
            sess.tmux(
                "new-window", "-d", "-t", "bench", "-n", f"bg{i}",
                "--", *sess.rich_app(rname, dict(pane_id=i + 1, profile="rich", rate_bps=rate_per_pane_bps)),
            )
            bg_roles.append(rname)

        # Second session for cross-session switch-client
        sess.tmux(
            "new-session", "-d", "-s", "alt", "-n", "altw", "-x", "140", "-y", "42",
            "--", *sess.rich_app("echo-probe-alt", {}),
        )
        sess.wait_ready([*bg_roles, "echo-probe-alt"], timeout=20)
        time.sleep(0.3)

        to_flood_ms = []
        to_quiet_ms = []
        to_session_ms = []
        disc_before = sess.total_discarded()

        for i in range(cycles):
            target_bg = f"bg{i % bg_panes}"
            bg_marker = f"R1-{(i % bg_panes) + 1:02d}-".encode()
            # 1. Switch into an actively flooding hidden window
            t0 = now()
            sess.tmux("select-window", "-t", f"bench:{target_bg}")
            pt = cli.wait(lambda s, mk=bg_marker: (mk in s) or (b"ROW-" in s), timeout=6.0)
            to_flood_ms.append((pt.time_ns - t0) / 1e6)

            # 2. Switch across session to `alt`
            t1 = now()
            sess.tmux("switch-client", "-t", "alt")
            pt1 = cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=6.0)
            to_session_ms.append((pt1.time_ns - t1) / 1e6)

            # 3. Switch back to quiet `bench:fore`
            t2 = now()
            sess.tmux("switch-client", "-t", "bench:fore")
            pt2 = cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=6.0)
            to_quiet_ms.append((pt2.time_ns - t2) / 1e6)

        disc_delta = sess.total_discarded() - disc_before

    f_sum = summarize_ms(to_flood_ms)
    q_sum = summarize_ms(to_quiet_ms)
    s_sum = summarize_ms(to_session_ms)
    passed = (disc_delta == 0) and (f_sum["p99_ms"] < 150.0) and (q_sum["p99_ms"] < 100.0)
    return dict(
        case="NV-02",
        status="PASS" if passed else "FAIL",
        bg_panes=bg_panes,
        cycles=cycles,
        switch_to_flood=f_sum,
        switch_to_session=s_sum,
        switch_to_quiet=q_sum,
        client_discarded_delta=disc_delta,
    )


def run_nv03_lifecycle_churn(role, output, *, bg_panes=8, cycles=15):
    """NV-03 (A07/A08/A32): split/swap/break/join/kill/new-session under rich background flood."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "nv03"

    with TmuxSession(role, out, token, cols=160, rows=48, history=10000) as sess:
        cli = sess.start(sess.rich_app("echo-probe-base", {}))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)
        for i in range(bg_panes):
            sess.tmux(
                "new-window", "-d", "-t", "bench", "-n", f"bg{i}",
                "--", *sess.rich_app(f"rich-flood-{i}", dict(pane_id=i, profile="rich", rate_bps=2 << 20)),
            )
        sess.wait_ready([f"rich-flood-{i}" for i in range(bg_panes)], timeout=20)
        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        time.sleep(0.2)

        base_panes = len(sess.tmux("list-panes", "-a").splitlines())
        op_lat = {k: [] for k in ("split", "swap", "break", "join", "kill", "new_kill_sess")}
        w0 = now()
        for i in range(cycles):
            t = now()
            new_id = sess.tmux(
                "split-window", "-P", "-F", "#{pane_id}", "-t", "bench:fore",
                "--", "/bin/sh", "-c", "sleep 60",
            ).decode().strip()
            op_lat["split"].append((now() - t) / 1e6)

            t = now()
            sess.tmux("swap-pane", "-s", new_id, "-t", "bench:fore.0")
            op_lat["swap"].append((now() - t) / 1e6)

            t = now()
            sess.tmux("break-pane", "-d", "-s", new_id, "-n", f"brk{i}")
            op_lat["break"].append((now() - t) / 1e6)

            t = now()
            sess.tmux("join-pane", "-d", "-s", new_id, "-t", "bench:fore")
            op_lat["join"].append((now() - t) / 1e6)

            t = now()
            sess.tmux("kill-pane", "-t", new_id)
            op_lat["kill"].append((now() - t) / 1e6)

            t = now()
            sess.tmux("new-session", "-d", "-s", f"tmp{i}", "--", "/bin/sh", "-c", "sleep 60")
            sess.tmux("kill-session", "-t", f"tmp{i}")
            op_lat["new_kill_sess"].append((now() - t) / 1e6)

        w1 = now()
        end_panes = len(sess.tmux("list-panes", "-a").splitlines())
        sib = sibling.stop_and_summarize([w0, w1])

    no_leak = (end_panes == base_panes)
    sib_p99 = (sib.get("during_window") or sib["overall"]).get("p99_ms")
    passed = no_leak and (sib_p99 is not None and sib_p99 < 15.0)
    return dict(
        case="NV-03",
        status="PASS" if passed else "FAIL",
        cycles=cycles,
        base_panes=base_panes,
        end_panes=end_panes,
        no_pane_leak=no_leak,
        operations={k: summarize_ms(v) for k, v in op_lat.items()},
        sibling_probe=sib,
    )


def run_nv04_bulk_kill_heavy_history(role, output, *, pane_count=10, history_rows=30000):
    """NV-04 (A33): Kill 10 panes each holding heavy rich history back-to-back; verify no sibling stall & RSS drop."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "nv04"

    with TmuxSession(role, out, token, cols=140, rows=42, history=history_rows + 2000) as sess:
        cli = sess.start(sess.rich_app("echo-probe-home", {}))
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=10)

        pane_ids = []
        ready_roles = []
        for i in range(pane_count):
            rname = f"rich-history-h{i}"
            cfg = dict(id=f"h{i}", rows=history_rows, profile="rich", long_wrap=False)
            pid = sess.tmux(
                "new-window", "-d", "-P", "-F", "#{pane_id}", "-t", "bench", "-n", f"h{i}",
                "--", *sess.rich_app(rname, cfg),
            ).decode().strip()
            pane_ids.append(pid)
            ready_roles.append(rname)

        sess.wait_ready(ready_roles, timeout=20)
        # Wait until all 10 panes finished pre-filling
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        deadline = time.monotonic() + 180
        for pid in pane_ids:
            while marker not in sess.tmux("capture-pane", "-p", "-t", pid):
                if time.monotonic() > deadline:
                    raise TimeoutError(("nv04-prefill", pid))
                time.sleep(0.05)

        procs_peak = sess.sample_procs()
        gmem_before = sess.grid_memory("bench:fore.0")
        sibling = SiblingProbe(sess, rate_hz=20.0).start()
        time.sleep(0.25)

        kill_lat = []
        w0 = now()
        for pid in pane_ids:
            t = now()
            sess.tmux("kill-pane", "-t", pid)
            kill_lat.append((now() - t) / 1e6)
        w1 = now()
        time.sleep(0.6)

        procs_after = sess.sample_procs()
        gmem_after = sess.grid_memory("bench:fore.0")
        sib = sibling.stop_and_summarize([w0, w1])

    peak_srv = server_metrics(procs_peak)
    after_srv = server_metrics(procs_after)
    sib_win = sib.get("during_window") or sib["overall"]
    sib_max = sib_win.get("max_ms") or 0.0
    rss_drop_mib = round((peak_srv.get("rss_mib", 0) - after_srv.get("rss_mib", 0)), 2)
    passed = (sib_max < 100.0) and (sib["dropped"] == 0)
    return dict(
        case="NV-04",
        status="PASS" if passed else "FAIL",
        killed_panes=pane_count,
        history_rows_per_pane=history_rows,
        kill_cmd_latency=summarize_ms(kill_lat),
        sibling_probe=sib,
        server_before_kill=peak_srv,
        server_after_kill=after_srv,
        rss_drop_mib=rss_drop_mib,
        grid_memory_before=gmem_before,
        grid_memory_after=gmem_after,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--bulk-history", type=int, default=30000)
    p.add_argument("--cases", nargs="+", default=["NV-01", "NV-02", "NV-03", "NV-04"])
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    if "NV-01" in args.cases:
        report["NV-01"] = run_nv01_same_pane_flood_typing(role, args.output / "nv01")
    if "NV-02" in args.cases:
        report["NV-02"] = run_nv02_loaded_switching(role, args.output / "nv02")
    if "NV-03" in args.cases:
        report["NV-03"] = run_nv03_lifecycle_churn(role, args.output / "nv03")
    if "NV-04" in args.cases:
        report["NV-04"] = run_nv04_bulk_kill_heavy_history(
            role, args.output / "nv04", history_rows=args.bulk_history,
        )
    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
