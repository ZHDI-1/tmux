"""Copy-mode full interaction matrix (CM-01 through CM-06).

Reproduces P0-2 (30 Hz C-d/C-u copy-mode lag, TTY_BLOCK client_discarded,
utf8_items_mutex contention under rich worker load) plus incremental search,
visual/rect selection, overlapping multi-snapshot reclaim, and resize-while-held.
"""
import argparse
import base64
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

STATUS_RE = re.compile(rb"\[\s*\d+/\d+\]")


def _spawn_bg_rich_floods(session, count, rate_per_pane_bps=2 << 20, profile="rich"):
    roles = []
    for i in range(count):
        rname = f"rich-flood-bg{i}"
        cfg = dict(pane_id=i + 1, profile=profile, rate_bps=rate_per_pane_bps, batch_bytes=4096)
        session.tmux(
            "new-window", "-d", "-t", "bench", "-n", f"bg{i}",
            "--", *session.rich_app(rname, cfg),
        )
        roles.append(rname)
    if roles:
        session.wait_ready(roles, timeout=15)
    return roles


def _timed_key(client, data, predicate, timeout=12.0):
    t0 = now()
    _, _, written = client.send(data, t0 + 2 * NS)
    if written != len(data):
        raise RuntimeError(f"short write: {written}/{len(data)}")
    pt = client.wait(predicate, timeout=timeout)
    return round((pt.time_ns - t0) / 1e6, 3)


def _osc52_copy(client, keys, timeout=8.0):
    with client.condition:
        old = len(client.clipboard)
    t0 = now()
    _, _, written = client.send(keys, t0 + 2 * NS)
    if written != len(keys):
        raise RuntimeError(f"short copy write: {written}/{len(keys)}")
    deadline = time.monotonic() + timeout
    with client.condition:
        while len(client.clipboard) <= old:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(("osc52-timeout", client.published[-1000:]))
            client.condition.wait(rem)
        encoded, ts, _ = client.clipboard[old]
    decoded = base64.b64decode(encoded, validate=True).decode("utf-8", errors="replace")
    return round((ts - t0) / 1e6, 3), decoded


def run_cm01_02_03_04(
    role,
    output,
    *,
    history_rows=60000,
    profile="rich",
    bg_panes=4,
    bg_rate_bps=2 << 20,
    scroll_steps=40,
    line_steps=100,
    hz=30.0,
    cases=("CM-01", "CM-02", "CM-03", "CM-04"),
    realistic_config=False,
):
    """Run CM-01..CM-04 on one pre-filled rich-history pane (+ optional 4-pane rich flood)."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "cmv2"
    needles = {
        "200": "NEEDLE_DEEP_ALPHA_9911",
        str(max(300, history_rows // 2)): "NEEDLE_MID_BETA_7722",
        str(max(400, history_rows - 200)): "NEEDLE_NEAR_GAMMA_5533",
    }
    hist_cfg = dict(
        id="main",
        rows=history_rows,
        profile=profile,
        long_wrap=False,
        needles=needles,
    )
    results = {}

    with TmuxSession(
        role, out, token,
        cols=160, rows=48, history=history_rows + 5000,
        realistic_config=realistic_config,
    ) as sess:
        cli = sess.start(sess.rich_app("rich-history-main", hist_cfg))
        sess.tmux("bind", "-T", "copy-mode-vi", "Y", "send-keys", "-X", "copy-selection")
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        t_fill0 = now()
        cli.wait(lambda s: marker in s, timeout=90)
        fill_ms = round((now() - t_fill0) / 1e6, 2)
        actual_hist = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{history_size}").strip())
        procs_before = sess.sample_procs()

        # Start background rich worker floods (4 panes)
        _spawn_bg_rich_floods(sess, bg_panes, rate_per_pane_bps=bg_rate_bps, profile=profile)
        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        time.sleep(0.25)

        # ---- CM-01: Rich Entry / Top / Bottom / OSC 52 Copy / Exit ----
        if "CM-01" in cases:
            w0 = now()
            entry_ms = _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
            top_ms = _timed_key(cli, b"g", lambda s: b"ROW-00000000" in s)
            copy_ms, clip_text = _osc52_copy(cli, b"g0VjY")
            bottom_ms = _timed_key(cli, b"G", lambda s: marker in s)
            exit_ms = _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s))
            w1 = now()
            clip_ok = ("ROW-00000000" in clip_text) and ("ROW-00000001" in clip_text)
            passed = clip_ok and (entry_ms < 50.0) and (exit_ms < 30.0)
            results["CM-01"] = dict(
                status="PASS" if passed else "FAIL",
                history_rows=actual_hist,
                prefill_ms=fill_ms,
                entry_ms=entry_ms,
                top_ms=top_ms,
                bottom_ms=bottom_ms,
                osc52_copy_ms=copy_ms,
                osc52_exact=clip_ok,
                exit_ms=exit_ms,
                window_ns=[w0, w1],
            )

        # ---- CM-02: 30 Hz 40x C-u + 40x C-d Continuous Paging ----
        if "CM-02" in cases:
            cm02_variants = {}
            for variant, opts in (
                ("default", []),
                ("rich-chrome", [
                    ("set", "-g", "copy-mode-line-numbers", "on"),
                    ("set", "-g", "copy-mode-current-line-style", "bg=colour238"),
                ]),
            ):
                supported = True
                for opt_cmd in opts:
                    try:
                        sess.tmux(*opt_cmd, check=True)
                    except RuntimeError:
                        supported = False
                        break
                if not supported:
                    cm02_variants[variant] = dict(status="SKIP", reason="option unsupported on this build")
                    continue

                _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
                # Start at bottom, page UP 40x (C-u = 0x15), then page DOWN 40x (C-d = 0x04)
                up_burst = run_repeat_burst(cli, sess, key_bytes=b"\x15", steps=scroll_steps, hz=hz)
                down_burst = run_repeat_burst(cli, sess, key_bytes=b"\x04", steps=scroll_steps, hz=hz)
                _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s))

                # Reset chrome options if enabled
                if opts:
                    sess.tmux("set", "-g", "copy-mode-line-numbers", "off", check=False)
                    sess.tmux("set", "-gu", "copy-mode-current-line-style", check=False)

                disc_total = up_burst["client_discarded_delta"] + down_burst["client_discarded_delta"]
                max_settle = max(up_burst["settle_ms"], down_burst["settle_ms"])
                max_gap = max(
                    up_burst["max_frame_gap_ms"] or 0.0,
                    down_burst["max_frame_gap_ms"] or 0.0,
                )
                # Hard gates from plan: client_discarded == 0, settle < 50ms, no 100ms freeze
                gate_pass = (disc_total == 0) and (max_settle < 50.0) and (max_gap < 100.0)
                cm02_variants[variant] = dict(
                    status="PASS" if gate_pass else "FAIL",
                    gate=dict(
                        discarded_zero=(disc_total == 0),
                        settle_under_50ms=(max_settle < 50.0),
                        no_100ms_freeze=(max_gap < 100.0),
                    ),
                    client_discarded_delta=disc_total,
                    max_settle_ms=round(max_settle, 2),
                    max_frame_gap_ms=round(max_gap, 2),
                    page_up=up_burst,
                    page_down=down_burst,
                )

            overall_pass = cm02_variants["default"]["status"] == "PASS"
            results["CM-02"] = dict(
                status="PASS" if overall_pass else "FAIL",
                bg_rich_panes=bg_panes,
                history_rows=actual_hist,
                variants=cm02_variants,
            )

        # ---- CM-03: 30 Hz 100x k + 100x j Line Scrolling ----
        if "CM-03" in cases:
            _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
            # Move cursor to top of viewport (H) so every 'k' scrolls 1 line up,
            # then to bottom of viewport (L) so every 'j' scrolls 1 line down.
            cli.send(b"H", now() + NS)
            time.sleep(0.05)
            up_lines = run_repeat_burst(cli, sess, key_bytes=b"k", steps=line_steps, hz=hz)
            cli.send(b"L", now() + NS)
            time.sleep(0.05)
            down_lines = run_repeat_burst(cli, sess, key_bytes=b"j", steps=line_steps, hz=hz)
            _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s))
            disc = up_lines["client_discarded_delta"] + down_lines["client_discarded_delta"]
            max_settle = max(up_lines["settle_ms"], down_lines["settle_ms"])
            max_gap = max(up_lines["max_frame_gap_ms"] or 0.0, down_lines["max_frame_gap_ms"] or 0.0)
            results["CM-03"] = dict(
                status="PASS" if (disc == 0 and max_settle < 50.0 and max_gap < 100.0) else "FAIL",
                client_discarded_delta=disc,
                max_settle_ms=round(max_settle, 2),
                max_frame_gap_ms=round(max_gap, 2),
                scroll_up=up_lines,
                scroll_down=down_lines,
            )

        # ---- CM-04: Long-History Incremental Search (? / / / regex / n / N + paging) ----
        if "CM-04" in cases:
            _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
            # Near hit (backward search from bottom)
            near_ms = _timed_key(cli, b"?NEEDLE_NEAR_GAMMA_5533\r", lambda s: b"NEEDLE_NEAR_GAMMA_5533" in s, timeout=15)
            # Deep hit (backward search to row 200)
            deep_ms = _timed_key(cli, b"?NEEDLE_DEEP_ALPHA_9911\r", lambda s: b"NEEDLE_DEEP_ALPHA_9911" in s, timeout=20)
            # Forward search to mid
            mid_ms = _timed_key(cli, b"/NEEDLE_MID_BETA_7722\r", lambda s: b"NEEDLE_MID_BETA_7722" in s, timeout=20)
            # Miss search (scans full history without match)
            t_miss = now()
            cli.send(b"?NO_SUCH_NEEDLE_ZZZ999\r", t_miss + 2 * NS)
            # Send a lightweight move right after to know when search finished
            time.sleep(0.05)
            miss_probe_ms = _timed_key(cli, b"G", lambda s: marker in s, timeout=20)
            miss_total_ms = round((now() - t_miss) / 1e6, 2)
            # Regex search + highlighted n/N + C-u paging
            regex_ms = _timed_key(cli, b"?ROW-000002[0-9]{2}\r", lambda s: b"ROW-000002" in s, timeout=20)
            n_burst = run_repeat_burst(cli, sess, key_bytes=b"n", steps=15, hz=20.0)
            hl_page = run_repeat_burst(cli, sess, key_bytes=b"\x15", steps=15, hz=hz)
            _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s))
            disc = n_burst["client_discarded_delta"] + hl_page["client_discarded_delta"]
            results["CM-04"] = dict(
                status="PASS" if (disc == 0 and deep_ms < 2000.0) else "FAIL",
                near_hit_ms=near_ms,
                deep_hit_ms=deep_ms,
                mid_forward_ms=mid_ms,
                miss_total_ms=miss_total_ms,
                miss_post_G_ms=miss_probe_ms,
                regex_hit_ms=regex_ms,
                next_match_burst=n_burst,
                highlighted_page_burst=hl_page,
                client_discarded_delta=disc,
            )

        sib_summary = sibling.stop_and_summarize()
        procs_after = sess.sample_procs()
        gmem = sess.grid_memory("bench:fore.0")

    return dict(
        suite="copy_scroll_core",
        role=role.get("version", role["binary"]),
        workers=role.get("workers", 1),
        history_rows=history_rows,
        profile=profile,
        cases=results,
        sibling_probe=sib_summary,
        grid_memory_end=gmem,
        server=server_metrics([procs_before, procs_after]),
    )


def run_cm05_multi_snapshot(role, output, *, history_rows=20000, profile="rich"):
    """CM-05: Visual/Line/Rect selection (v/V/C-v) + 3 overlapping snapshots released out of order."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "cm05"
    cfg0 = dict(id="p0", rows=history_rows, profile=profile, long_wrap=False)
    cfg1 = dict(id="p1", rows=history_rows // 2, profile=profile, long_wrap=False)
    cfg2 = dict(id="p2", rows=history_rows // 2, profile=profile, long_wrap=False)

    with TmuxSession(role, out, token, cols=160, rows=48, history=history_rows + 2000) as sess:
        cli = sess.start(sess.rich_app("rich-history-p0", cfg0))
        sess.tmux("bind", "-T", "copy-mode-vi", "Y", "send-keys", "-X", "copy-selection")
        sess.tmux("new-window", "-d", "-t", "bench", "-n", "w1", "--", *sess.rich_app("rich-history-p1", cfg1))
        sess.tmux("new-window", "-d", "-t", "bench", "-n", "w2", "--", *sess.rich_app("rich-history-p2", cfg2))
        sess.wait_ready(["rich-history-p0", "rich-history-p1", "rich-history-p2"], timeout=15)

        m0 = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        cli.wait(lambda s: m0 in s, timeout=60)
        # Wait for p1 and p2 via capture-pane
        for win, cnt in (("bench:w1", history_rows // 2), ("bench:w2", history_rows // 2)):
            mk = f"RICH-HISTORY-{token}-{cnt:09d}".encode()
            deadline = time.monotonic() + 60
            while mk not in sess.tmux("capture-pane", "-p", "-t", win):
                if time.monotonic() > deadline:
                    raise TimeoutError(("prefill", win))
                time.sleep(0.05)

        # Enter copy-mode on all 3 windows (3 simultaneous snapshots held)
        _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
        sess.tmux("copy-mode", "-t", "bench:w1")
        sess.tmux("copy-mode", "-t", "bench:w2")
        mem_held = sess.grid_memory("bench:fore.0")

        # Line selection (V) + Rectangle selection (Space + C-v in copy-mode-vi) on primary pane
        line_ms, line_txt = _osc52_copy(cli, b"g0VjY")
        # Rectangle selection: top-left 12 chars across 3 rows (ROW-00000000..02)
        rect_ms, rect_txt = _osc52_copy(cli, b"g0 \x16jj11lY")
        line_ok = ("ROW-00000000" in line_txt) and ("ROW-00000001" in line_txt)
        rect_lines = [ln.strip() for ln in rect_txt.splitlines() if ln.strip()]
        rect_ok = len(rect_lines) == 3 and all(ln.startswith("ROW-0000000") for ln in rect_lines)

        # Trigger live churn on p0 while its snapshot is still held
        dump(sess.root / "history-cmd-p0.json", dict(generation=1, rows=3000))
        time.sleep(0.3)

        # Out-of-order release: w2 -> fore -> w1
        sess.tmux("send-keys", "-t", "bench:w2", "-X", "cancel")
        _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s))
        sess.tmux("send-keys", "-t", "bench:w1", "-X", "cancel")
        time.sleep(0.35)
        mem_released = sess.grid_memory("bench:fore.0")
        reclaim_ok = True
        if isinstance(mem_released, dict):
            # Retired snapshots should drain to 0 after all snapshots are closed
            reclaim_ok = (mem_released.get("retired", 0) == 0)

    return dict(
        case="CM-05",
        status="PASS" if (line_ok and rect_ok and reclaim_ok) else "FAIL",
        line_copy_ms=line_ms,
        line_exact=line_ok,
        rect_copy_ms=rect_ms,
        rect_exact=rect_ok,
        rect_sample=rect_lines[:3],
        grid_memory_held=mem_held,
        grid_memory_released=mem_released,
        reclaim_ok=reclaim_ok,
    )


def run_cm06_copy_resize(role, output, *, history_rows=40000, profile="rich", steps=16):
    """CM-06: 30 Hz continuous resize while holding a rich-history copy-mode snapshot (A25)."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "cm06"
    cfg = dict(id="cm06", rows=history_rows, profile=profile, long_wrap=True)

    with TmuxSession(role, out, token, cols=160, rows=48, history=history_rows * 3 + 5000) as sess:
        cli = sess.start(sess.rich_app("rich-history-cm06", cfg))
        marker = f"RICH-HISTORY-{token}-{history_rows:09d}".encode()
        cli.wait(lambda s: marker in s, timeout=90)
        sibling = SiblingProbe(sess, rate_hz=12.0).start()

        _timed_key(cli, b"\x02[", lambda s: bool(STATUS_RE.search(s)))
        _timed_key(cli, b"g", lambda s: b"ROW-00000000" in s)

        pane_h = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_height}").strip())
        widths = [160 - (i + 1) * 4 if i < steps // 2 else 160 - (steps - i - 1) * 4 for i in range(steps)]
        def do_step(i):
            w = max(60, widths[i])
            sess.tmux("resize-window", "-t", "bench:fore", "-x", str(w), "-y", str(pane_h))
            # Interleave scroll keys while resizing
            cli.send(b"j" if (i % 2 == 0) else b"k")

        burst = run_repeat_burst(cli, sess, command_fn=do_step, steps=steps, hz=15.0)
        # Verify copy-mode stays responsive and exits cleanly
        top_after_ms = _timed_key(cli, b"g", lambda s: b"ROW-00000000" in s, timeout=8)
        exit_ms = _timed_key(cli, b"q", lambda s: not STATUS_RE.search(s), timeout=8)
        sib = sibling.stop_and_summarize([burst["start_ns"], burst["end_ns"]])
        final_w = int(sess.tmux("display-message", "-p", "-t", "bench:fore.0", "#{pane_width}").strip())

    passed = (burst["client_discarded_delta"] == 0) and (exit_ms < 100.0) and (final_w == widths[-1])
    return dict(
        case="CM-06",
        status="PASS" if passed else "FAIL",
        history_rows=history_rows,
        final_width=final_w,
        expected_width=widths[-1],
        top_after_resize_ms=top_after_ms,
        exit_ms=exit_ms,
        burst=burst,
        sibling_probe=sib,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--history", type=int, default=60000)
    p.add_argument("--profile", choices=("ascii", "rich", "extreme"), default="rich")
    p.add_argument("--bg-panes", type=int, default=4)
    p.add_argument("--cases", nargs="+", default=["CM-01", "CM-02", "CM-03", "CM-04", "CM-05", "CM-06"])
    p.add_argument("--realistic-config", action="store_true")
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}

    core_cases = [c for c in args.cases if c in ("CM-01", "CM-02", "CM-03", "CM-04")]
    if core_cases:
        report["core"] = run_cm01_02_03_04(
            role, args.output / "cm01-04",
            history_rows=args.history, profile=args.profile,
            bg_panes=args.bg_panes, cases=core_cases,
            realistic_config=args.realistic_config,
        )
    if "CM-05" in args.cases:
        report["CM-05"] = run_cm05_multi_snapshot(
            role, args.output / "cm05",
            history_rows=min(args.history, 25000), profile=args.profile,
        )
    if "CM-06" in args.cases:
        report["CM-06"] = run_cm06_copy_resize(
            role, args.output / "cm06",
            history_rows=min(args.history, 50000), profile=args.profile,
        )

    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
