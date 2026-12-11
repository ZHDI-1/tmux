"""Interactive Resize & Layout Matrix (RS-01 through RS-04).

Reproduces P0-1:
  - RS-01: 30 Hz long-press `prefix+Ctrl+h` (30x resize-pane -L 1) on a 100k
           R1+R2+R3 rich-history left pane + slow-SIGWINCH (80ms) TUI right pane.
           Measures BOTH same-window visual convergence/overshoot AND sibling P99.
  - RS-02: Historical OSC 66 residual resize (1 OSC 66 block deep in history vs
           control without OSC 66) to catch permanent worker eligibility fallback.
  - RS-03: Height resize (-U/-D), 10x Zoom (-Z), and select-layout cycling.
  - RS-04: Outer PTY continuous TIOCSWINSZ drag (220 -> 100 -> 220) across 4 rich panes.
"""
import argparse
import json
from pathlib import Path
import sys
import time

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))

from harness.protocol import NS
from harness.tty import now, winsize
from suites.latency import dump
from suites.v2_common import (
    SiblingProbe,
    TmuxSession,
    resolve_tmux_role,
    run_repeat_burst,
    server_metrics,
    summarize_ms,
)


def run_rs01_repeat_resize_pane(
    role,
    output,
    *,
    history_rows=60000,
    profile="rich",
    steps=30,
    hz=30.0,
    slow_tui_delay_ms=80.0,
    realistic_config=False,
):
    """RS-01: 30 Hz prefix+C-h (30x resize-pane -L 1) with rich left pane + slow-SIGWINCH right TUI."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "rs01"
    left_cfg = dict(id="left", rows=history_rows, profile=profile, long_wrap=True)
    right_cfg = dict(sigwinch_delay_ms=slow_tui_delay_ms, idle_fps=3.0, marker_prefix="RIGHTTUI")

    with TmuxSession(
        role, out, token,
        cols=180, rows=48, history=history_rows + 10000,
        realistic_config=realistic_config,
        extra_conf="bind -r C-h resize-pane -L 1\nbind -r C-l resize-pane -R 1\nset -g repeat-time 3000\n",
    ) as sess:
        cli = sess.start(sess.rich_app("rich-history-left", left_cfg))
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        t_fill = now()
        cli.wait(lambda s: marker in s, timeout=120)
        fill_ms = round((now() - t_fill) / 1e6, 2)

        # Split right pane with slow-SIGWINCH DEC 2026 TUI, then refocus left pane
        sess.tmux(
            "split-window", "-h", "-t", "bench:fore.0",
            "--", *sess.rich_app("slow-tui-right", right_cfg),
        )
        sess.wait_ready(["rich-history-left", "slow-tui-right"], timeout=15)
        cli.wait(lambda s: b"RIGHTTUI" in s, timeout=10)
        sess.tmux("select-pane", "-t", "bench:fore.0")

        init_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_width}").strip())
        target_w = init_w - steps
        left_pid = sess.wait_ready(["rich-history-left"])["rich-history-left"]["pid"]
        procs_before = sess.sample_procs()
        sibling = SiblingProbe(sess, rate_hz=15.0).start()
        time.sleep(0.2)

        # Concurrently watch inner PTY size so TIOCSWINSZ convergence is timed
        # directly without adding run_repeat_burst()'s post-settle quiet sleep.
        import threading
        winch_seen_ns = [None]
        stop_watch = threading.Event()

        def watch_pty_size():
            while not stop_watch.is_set():
                try:
                    sz = sess.adapter.pty_size(left_pid)
                    if sz[0] == target_w:
                        winch_seen_ns[0] = now()
                        return
                except OSError:
                    return
                time.sleep(0.005)

        wt = threading.Thread(target=watch_pty_size, daemon=True)
        wt.start()

        # Send prefix (\x02) once, then 30x Ctrl+h (\x08) at 30 Hz (real human long-press!)
        cli.send(b"\x02")
        time.sleep(0.01)

        burst = run_repeat_burst(
            cli, sess,
            key_bytes=b"\x08",
            steps=steps,
            hz=hz,
            settle_timeout_s=15.0,
        )
        last_key_ns = burst["start_ns"] + int(burst["burst_duration_ms"] * 1e6)

        # Wait until tmux reports exact final pane_width and inner PTY receives TIOCSWINSZ
        t_after = now()
        deadline = time.monotonic() + 15.0
        final_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_width}").strip())
        while final_w != target_w and time.monotonic() < deadline:
            time.sleep(0.01)
            final_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_width}").strip())
        extra_width_wait_ms = round((now() - t_after) / 1e6, 2)

        wt.join(timeout=10.0)
        stop_watch.set()
        inner_size = sess.adapter.pty_size(left_pid)
        if winch_seen_ns[0] is not None:
            tiocswinsz_lag_ms = round(max(0.0, (winch_seen_ns[0] - last_key_ns) / 1e6), 2)
        else:
            tiocswinsz_lag_ms = round((now() - last_key_ns) / 1e6, 2)

        # Verify capture-pane -J content integrity (deterministic markers intact)
        captured = sess.tmux("capture-pane", "-p", "-J", "-S", "-40", "-t", "bench:fore.0").decode(errors="replace")
        expected_tail = f"ROW-{history_rows - 1:08d}"
        content_ok = (expected_tail in captured) and (f"RICH-HISTORY-{token}-{history_rows:09d}" in captured)

        sib = sibling.stop_and_summarize([burst["start_ns"], burst["end_ns"]])
        procs_after = sess.sample_procs()

    sib_p99 = (sib.get("during_window") or sib["overall"]).get("p99_ms")
    total_settle = burst["settle_ms"] + extra_width_wait_ms
    passed = (
        final_w == target_w
        and inner_size[0] == target_w
        and content_ok
        and (burst["client_discarded_delta"] == 0)
        and (total_settle < 250.0)
        and (tiocswinsz_lag_ms < 250.0)
        and (sib_p99 is not None and sib_p99 < 10.0)
    )
    return dict(
        case="RS-01",
        status="PASS" if passed else "FAIL",
        history_rows=history_rows,
        profile=profile,
        prefill_ms=fill_ms,
        initial_left_width=init_w,
        expected_left_width=target_w,
        final_left_width=final_w,
        inner_pty_size=inner_size,
        tiocswinsz_lag_ms=tiocswinsz_lag_ms,
        content_exact=content_ok,
        total_settle_ms=round(total_settle, 2),
        burst=burst,
        sibling_probe=sib,
        server=server_metrics([procs_before, procs_after]),
    )


def run_rs02_osc66_residual(role, output, *, history_rows=40000, steps=20, hz=30.0):
    """RS-02: Compare 30 Hz resize with 1 deep-history OSC 66 block vs control without OSC 66."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    arms = {}
    for arm_name, osc66_rows in (("control_no_osc66", []), ("residual_osc66_row5", [5])):
        arm_dir = out / arm_name
        token = f"rs02{arm_name[:3]}"
        cfg = dict(id=arm_name, rows=history_rows, profile="rich", long_wrap=True, osc66_rows=osc66_rows)
        with TmuxSession(
            role, arm_dir, token,
            cols=160, rows=48, history=history_rows + 5000,
            extra_conf="bind -r C-h resize-pane -L 1\nset -g repeat-time 3000\n",
        ) as sess:
            cli = sess.start(sess.rich_app("rich-history-osc", cfg))
            marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
            cli.wait(lambda s: marker in s, timeout=90)
            sess.tmux("split-window", "-h", "-t", "bench:fore.0", "--", *sess.rich_app("echo-probe-r", {}))
            sess.tmux("select-pane", "-t", "bench:fore.0")
            sibling = SiblingProbe(sess, rate_hz=15.0).start()
            time.sleep(0.15)
            cli.send(b"\x02")
            time.sleep(0.01)
            burst = run_repeat_burst(cli, sess, key_bytes=b"\x08", steps=steps, hz=hz, settle_timeout_s=15.0)
            sib = sibling.stop_and_summarize([burst["start_ns"], burst["end_ns"]])
            arms[arm_name] = dict(
                settle_ms=burst["settle_ms"],
                max_frame_gap_ms=burst["max_frame_gap_ms"],
                client_discarded_delta=burst["client_discarded_delta"],
                sibling_during=sib.get("during_window"),
                sibling_overall=sib["overall"],
            )

    ctrl_sib = (arms["control_no_osc66"]["sibling_during"] or arms["control_no_osc66"]["sibling_overall"]).get("p99_ms") or 0.0
    osc_sib = (arms["residual_osc66_row5"]["sibling_during"] or arms["residual_osc66_row5"]["sibling_overall"]).get("p99_ms") or 0.0
    osc_settle = arms["residual_osc66_row5"]["settle_ms"]
    passed = (osc_settle < 250.0) and (osc_sib < 15.0)
    return dict(
        case="RS-02",
        status="PASS" if passed else "FAIL",
        history_rows=history_rows,
        arms=arms,
        osc66_vs_control_sibling_p99_ratio=round(osc_sib / ctrl_sib, 2) if ctrl_sib > 0 else None,
    )


def run_rs03_height_zoom_layout(role, output, *, history_rows=30000):
    """RS-03: Height resize (-U/-D), 10x Zoom (-Z), and select-layout cycling on 4 rich panes."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "rs03"
    cfg = dict(id="main", rows=history_rows, profile="rich", long_wrap=True)

    with TmuxSession(role, out, token, cols=160, rows=48, history=history_rows + 5000) as sess:
        cli = sess.start(sess.rich_app("rich-history-main", cfg))
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        cli.wait(lambda s: marker in s, timeout=90)
        for i in range(3):
            sess.tmux("split-window", "-t", "bench:fore", "--", *sess.rich_app(f"echo-probe-p{i}", {}))
        sess.tmux("select-layout", "-t", "bench:fore", "tiled")
        sess.tmux("select-pane", "-t", "bench:fore.0")
        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        disc_before = sess.total_discarded()

        height_lat = []
        for i in range(10):
            flag = "-U" if i % 2 == 0 else "-D"
            t0 = now()
            sess.tmux("resize-pane", "-t", "bench:fore.0", flag, "2")
            height_lat.append((now() - t0) / 1e6)

        zoom_lat = []
        for _ in range(10):
            t0 = now()
            sess.tmux("resize-pane", "-Z", "-t", "bench:fore.0")
            zoom_lat.append((now() - t0) / 1e6)

        layouts = ["even-horizontal", "tiled", "main-vertical", "even-vertical", "tiled"]
        layout_lat = []
        for lay in layouts * 2:
            t0 = now()
            sess.tmux("select-layout", "-t", "bench:fore", lay)
            layout_lat.append((now() - t0) / 1e6)

        pane_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_width}").strip())
        pane_h = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_height}").strip())
        p0_pid = sess.wait_ready(["rich-history-main"])["rich-history-main"]["pid"]
        # Wait up to 600ms for async reflow + upstream 250ms wp->resize_timer TIOCSWINSZ flush
        inner = None
        deadline = time.monotonic() + 0.6
        while time.monotonic() < deadline:
            inner = sess.adapter.pty_size(p0_pid)
            if inner == [pane_w, pane_h]:
                break
            time.sleep(0.02)
        sib = sibling.stop_and_summarize()
        disc = sess.total_discarded() - disc_before

    geom_ok = (inner == [pane_w, pane_h])
    passed = geom_ok and (disc == 0)
    return dict(
        case="RS-03",
        status="PASS" if passed else "FAIL",
        geometry_matched=geom_ok,
        pane_geometry=[pane_w, pane_h],
        inner_pty_size=inner,
        client_discarded=disc,
        height_resize=summarize_ms(height_lat),
        zoom_toggle=summarize_ms(zoom_lat),
        layout_cycle=summarize_ms(layout_lat),
        sibling_probe=sib,
    )


def run_rs04_outer_tiocswinsz_drag(role, output):
    """RS-04: Outer PTY continuous TIOCSWINSZ drag (220 -> 100 -> 220) with 4 rich streaming panes."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "rs04"

    with TmuxSession(
        role, out, token,
        cols=220, rows=48, history=20000,
        extra_conf="set -g window-size latest\n",
    ) as sess:
        cli = sess.start(sess.rich_app("rich-flood-0", dict(pane_id=0, profile="rich", rate_bps=512 << 10)))
        for i in range(1, 4):
            sess.tmux(
                "split-window", "-t", "bench:fore",
                "--", *sess.rich_app(f"rich-flood-{i}", dict(pane_id=i, profile="rich", rate_bps=512 << 10)),
            )
        sess.tmux("select-layout", "-t", "bench:fore", "tiled")
        sess.wait_ready([f"rich-flood-{i}" for i in range(4)], timeout=15)
        time.sleep(0.25)

        widths = list(range(220, 96, -4)) + list(range(100, 224, 4))

        def do_drag(i):
            w = widths[i]
            winsize(cli.fd, w, 48)

        t_drag0 = now()
        burst = run_repeat_burst(cli, sess, command_fn=do_drag, steps=len(widths), hz=30.0, settle_timeout_s=1.0)
        # Measure actual window_width convergence to 220 (streaming panes keep updating the screen)
        t_conv0 = now()
        win_w = 0
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            win_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore", "#{window_width}").strip())
            if win_w == 220:
                break
            time.sleep(0.01)
        conv_ms = round((now() - t_conv0) / 1e6, 2)
        vt_failed = cli.failure

    passed = (vt_failed is None) and (win_w == 220) and (conv_ms < 400.0)
    return dict(
        case="RS-04",
        status="PASS" if passed else "FAIL",
        steps=len(widths),
        final_window_width=win_w,
        converge_ms=conv_ms,
        vt_failure=vt_failed,
        burst=burst,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--history", type=int, default=60000)
    p.add_argument("--profile", choices=("ascii", "rich", "extreme"), default="rich")
    p.add_argument("--cases", nargs="+", default=["RS-01", "RS-02", "RS-03", "RS-04"])
    p.add_argument("--realistic-config", action="store_true")
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    if "RS-01" in args.cases:
        report["RS-01"] = run_rs01_repeat_resize_pane(
            role, args.output / "rs01",
            history_rows=args.history, profile=args.profile,
            realistic_config=args.realistic_config,
        )
    if "RS-02" in args.cases:
        report["RS-02"] = run_rs02_osc66_residual(
            role, args.output / "rs02", history_rows=min(args.history, 40000),
        )
    if "RS-03" in args.cases:
        report["RS-03"] = run_rs03_height_zoom_layout(
            role, args.output / "rs03", history_rows=min(args.history, 30000),
        )
    if "RS-04" in args.cases:
        report["RS-04"] = run_rs04_outer_tiocswinsz_drag(role, args.output / "rs04")

    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
