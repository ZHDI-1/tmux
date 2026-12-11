"""Overlay UI interaction matrix: display-popup, choose-tree, command-prompt, display-menu (UI-01..UI-03)."""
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
    run_repeat_burst,
    server_metrics,
    summarize_ms,
)


def run_ui01_popup_over_flood(role, output, *, cycles=12, profile="extreme"):
    """UI-01: Open/interact/close display-popup over an actively flooding R1+R2+OSC66 pane."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "ui01"
    flood_cfg = dict(pane_id=0, profile=profile, rate_bps=2 << 20, batch_bytes=4096)

    with TmuxSession(role, out, token, cols=160, rows=48, history=20000) as sess:
        cli = sess.start(sess.rich_app("rich-flood-0", flood_cfg))
        sess.wait_ready(["rich-flood-0"], timeout=15)
        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        time.sleep(0.25)

        open_ms = []
        close_ms = []
        disc_before = sess.total_discarded()
        w0 = now()
        for i in range(cycles):
            tag = f"POPUP-OPEN-{i:03d}"
            # Popup prints tag and waits for one char before exiting
            popup_cmd = f"printf '{tag}\\n'; head -c 1 >/dev/null"
            t0 = now()
            sess.tmux(
                "display-popup", "-t", "bench:fore", "-w", "60", "-h", "14", "-E",
                f"/bin/sh -c \"{popup_cmd}\"",
                check=False,
            ) if False else None
            # Run display-popup asynchronously via tmux client keybinding so it doesn't block our control subprocess.
            # Center the marker inside the 60-col popup (indent 16 cols) so libvterm's lack of
            # Emoji ZWJ grapheme clustering on the underlying R2 pane never drifts over the test tag.
            sess.tmux(
                "bind", "-n", "F9",
                "display-popup", "-w", "60", "-h", "14", "-E",
                f"/bin/sh -c \"printf '\\n                {tag}\\n'; read -r _\"",
            )
            t0 = now()
            cli.send(b"\x1b[20~")  # F9
            pt_open = cli.wait(lambda s, tg=tag.encode(): tg in s, timeout=8.0)
            open_ms.append(max(0.0, (pt_open.time_ns - t0) / 1e6))

            t1 = now()
            cli.send(b"q\n")
            pt_close = cli.wait(lambda s, tg=tag.encode(): tg not in s, timeout=8.0)
            close_ms.append(max(0.0, (pt_close.time_ns - t1) / 1e6))
            time.sleep(0.04)

        w1 = now()
        disc_after = sess.total_discarded()
        sib = sibling.stop_and_summarize([w0, w1])

    open_sum = summarize_ms(open_ms)
    close_sum = summarize_ms(close_ms)
    disc_delta = disc_after - disc_before
    passed = (disc_delta == 0) and (cli.failure is None) and (open_sum["p99_ms"] < 250.0) and (close_sum["p99_ms"] < 150.0)
    return dict(
        case="UI-01",
        status="PASS" if passed else "FAIL",
        cycles=cycles,
        profile=profile,
        popup_open=open_sum,
        popup_close=close_sum,
        client_discarded_delta=disc_delta,
        sibling_probe=sib,
    )


def run_ui02_choose_tree(role, output, *, pane_count=60, scroll_steps=30):
    """UI-02: choose-tree -Z navigation (30 Hz j/k) and filter across 50-200 panes."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "ui02"

    with TmuxSession(role, out, token, cols=160, rows=48, history=2000) as sess:
        cli = sess.start(sess.rich_app("echo-probe-0", {}))
        # Create multiple sessions & windows to populate choose-tree cleanly
        sessions_n = max(4, pane_count // 10)
        created = 1
        for s_idx in range(sessions_n):
            sname = f"s{s_idx:02d}"
            sess.tmux("new-session", "-d", "-s", sname, "-n", "w0", "--", "/bin/sh", "-c", "sleep 300")
            created += 1
            for w_idx in range(1, max(2, pane_count // sessions_n)):
                if created >= pane_count:
                    break
                sess.tmux("new-window", "-d", "-t", sname, "-n", f"w{w_idx}", "--", "/bin/sh", "-c", "sleep 300")
                created += 1

        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        time.sleep(0.2)

        t_open = now()
        cli.send(b"\x02w")  # choose-tree -Zw default binding
        pt = cli.wait(lambda s: b"s00" in s or b"bench" in s, timeout=10.0)
        open_ms = round((pt.time_ns - t_open) / 1e6, 2)

        down = run_repeat_burst(cli, sess, key_bytes=b"j", steps=scroll_steps, hz=30.0)
        up = run_repeat_burst(cli, sess, key_bytes=b"k", steps=scroll_steps, hz=30.0)

        # Incremental filter via Ctrl-s / f (choose-tree filter key is 'f')
        t_filt = now()
        cli.send(b"fs01\r")
        time.sleep(0.15)
        filt_ms = round((now() - t_filt) / 1e6, 2)

        t_exit = now()
        cli.send(b"q")
        cli.wait(lambda s: b"READY-" + token.encode() in s, timeout=8.0)
        exit_ms = round((now() - t_exit) / 1e6, 2)

        sib = sibling.stop_and_summarize([down["start_ns"], up["end_ns"]])
        disc = down["client_discarded_delta"] + up["client_discarded_delta"]

    passed = (disc == 0) and (open_ms < 250.0) and (exit_ms < 100.0)
    return dict(
        case="UI-02",
        status="PASS" if passed else "FAIL",
        total_panes=created,
        open_ms=open_ms,
        filter_ms=filt_ms,
        exit_ms=exit_ms,
        client_discarded_delta=disc,
        scroll_down=down,
        scroll_up=up,
        sibling_probe=sib,
    )


def run_ui03_prompt_and_menu(role, output, *, cycles=10):
    """UI-03: command-prompt (:) and display-menu under 4-pane rich background flood."""
    out = Path(output)
    out.mkdir(parents=True, exist_ok=True)
    token = "ui03"

    with TmuxSession(role, out, token, cols=160, rows=48, history=10000, realistic_config=True) as sess:
        cli = sess.start(sess.rich_app("echo-probe-main", {}))
        for i in range(4):
            sess.tmux(
                "new-window", "-d", "-t", "bench", "-n", f"bg{i}",
                "--", *sess.rich_app(f"rich-flood-{i}", dict(pane_id=i, profile="rich", rate_bps=2 << 20)),
            )
        sess.wait_ready(["echo-probe-main", *[f"rich-flood-{i}" for i in range(4)]], timeout=15)
        sibling = SiblingProbe(sess, rate_hz=12.0).start()
        time.sleep(0.2)

        prompt_ms = []
        menu_ms = []
        w0 = now()
        for i in range(cycles):
            tag = f"PMTOK-{i:03d}"
            t0 = now()
            cli.send(f"\x02:display-message '{tag}'\r".encode())
            pt = cli.wait(lambda s, tg=tag.encode(): tg in s, timeout=8.0)
            prompt_ms.append((pt.time_ns - t0) / 1e6)

            # Bind F8 to a menu that selects item 'a' -> display-message MENUOK-i
            mtag = f"MENUOK-{i:03d}"
            sess.tmux(
                "bind", "-n", "F8",
                "display-menu", "-T", "BenchMenu",
                "Alpha", "a", f"display-message '{mtag}'",
                "Cancel", "q", "",
            )
            t1 = now()
            cli.send(b"\x1b[19~")  # F8
            cli.wait(lambda s: b"BenchMenu" in s, timeout=8.0)
            cli.send(b"a")
            pt2 = cli.wait(lambda s, tg=mtag.encode(): tg in s, timeout=8.0)
            menu_ms.append((pt2.time_ns - t1) / 1e6)
            time.sleep(0.03)
        w1 = now()
        sib = sibling.stop_and_summarize([w0, w1])
        disc = sess.total_discarded()

    p_sum = summarize_ms(prompt_ms)
    m_sum = summarize_ms(menu_ms)
    passed = (disc == 0) and (p_sum["p99_ms"] < 150.0) and (m_sum["p99_ms"] < 200.0)
    return dict(
        case="UI-03",
        status="PASS" if passed else "FAIL",
        cycles=cycles,
        command_prompt=p_sum,
        display_menu=m_sum,
        client_discarded=disc,
        sibling_probe=sib,
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--tree-panes", type=int, default=60)
    p.add_argument("--cases", nargs="+", default=["UI-01", "UI-02", "UI-03"])
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    args.output.mkdir(parents=True, exist_ok=True)
    report = {}
    if "UI-01" in args.cases:
        report["UI-01"] = run_ui01_popup_over_flood(role, args.output / "ui01")
    if "UI-02" in args.cases:
        report["UI-02"] = run_ui02_choose_tree(role, args.output / "ui02", pane_count=args.tree_panes)
    if "UI-03" in args.cases:
        report["UI-03"] = run_ui03_prompt_and_menu(role, args.output / "ui03")
    dump(args.output / "result.json", report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
