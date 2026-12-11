#!/usr/bin/env python3
"""Benchmark Matrix v2.0 Unified Tiered Runner & SCORECARD-v2.md Generator.

Targets the tmux family (io256-workers / io256 / tmux-stable / custom --binary).
Tiers:
  - Tier 1 (Fast Interactive Gate, ~3-5 min):
      CM-01, CM-02 (30 Hz rich C-u/C-d + client_discarded==0),
      RS-01 (30 Hz rich resize-pane -L 1 + slow-SIGWINCH right TUI),
      RS-02 (historical OSC 66 residual resize),
      CAP-RICH (15-pane R1+R2 32 MiB/s x 20s),
      UI-01 (popup over rich/OSC66 flood),
      NV-02 (high-load window/session switching)
  - Tier 2 (Pre-Release Full Matrix, ~35-50 min):
      Full CM-01..06, RS-01..04, UI-01..03, MC-01..02, NV-01..04,
      AGENT-CTRL (50+ panes + Control Mode + status-interval 1),
      CAP-RICH (16/32/64 MiB/s), plus optional --include-v1 core suites
  - Tier 3 (Realistic Soak):
      Multi-agent mixed workspace soak (Codex/agy + slow Neovim + build flood +
      heavy rich history + status-interval 1 + periodic human gestures)
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import time
import traceback

BASE = Path(__file__).resolve().parent
sys.path.insert(0, str(BASE))

from suites import (
    agent_control,
    copy_scroll,
    multi_client,
    nav_lifecycle,
    realistic_soak,
    resize_interactive,
    ui_overlays,
)
from suites.latency import dump
from suites.v2_common import resolve_tmux_role


def sha256_file(path):
    with Path(path).open("rb") as fh:
        return hashlib.file_digest(fh, "sha256").hexdigest()


def _fmt(val, suffix=""):
    if val is None:
        return "—"
    if isinstance(val, float):
        return f"{val:.2f}{suffix}"
    return f"{val}{suffix}"


def _extract_scorecard_rows(results):
    """Flatten case results into concise scorecard rows."""
    rows = []

    def add(case_id, status, primary_metric, secondary_metric, discarded, gate_notes):
        rows.append(dict(
            case_id=case_id,
            status=status,
            primary=primary_metric,
            secondary=secondary_metric,
            discarded=discarded,
            notes=gate_notes,
        ))

    for key, res in results.items():
        if not isinstance(res, dict):
            continue
        if res.get("status") == "ERROR":
            exc_txt = " ".join(str(res.get("exception", "")).split())[:140]
            add(key, "ERROR", "—", "—", "—", exc_txt)
            continue

        if key == "CM-core":
            sib_p99 = (res.get("sibling_probe") or {}).get("overall", {}).get("p99_ms")
            for cid, c in (res.get("cases") or {}).items():
                if cid == "CM-01":
                    add(cid, c["status"],
                        f"entry={_fmt(c.get('entry_ms'), 'ms')} exit={_fmt(c.get('exit_ms'), 'ms')}",
                        f"top={_fmt(c.get('top_ms'), 'ms')} osc52={c.get('osc52_exact')}",
                        "0", f"sibP99={_fmt(sib_p99, 'ms')}")
                elif cid == "CM-02":
                    v = (c.get("variants") or {}).get("default", {})
                    add(cid, c["status"],
                        f"settle={_fmt(v.get('max_settle_ms'), 'ms')} maxGap={_fmt(v.get('max_frame_gap_ms'), 'ms')}",
                        f"frames(U/D)={v.get('page_up', {}).get('frame_count')}/{v.get('page_down', {}).get('frame_count')}",
                        str(v.get("client_discarded_delta")),
                        f"sibP99={_fmt(sib_p99, 'ms')} gate={v.get('gate')}")
                elif cid == "CM-03":
                    add(cid, c["status"],
                        f"settle={_fmt(c.get('max_settle_ms'), 'ms')} maxGap={_fmt(c.get('max_frame_gap_ms'), 'ms')}",
                        f"100x k/j @ 30Hz",
                        str(c.get("client_discarded_delta")),
                        f"sibP99={_fmt(sib_p99, 'ms')}")
                elif cid == "CM-04":
                    add(cid, c["status"],
                        f"deep={_fmt(c.get('deep_hit_ms'), 'ms')} regex={_fmt(c.get('regex_hit_ms'), 'ms')}",
                        f"near={_fmt(c.get('near_hit_ms'), 'ms')} miss={_fmt(c.get('miss_total_ms'), 'ms')}",
                        str(c.get("client_discarded_delta")),
                        f"sibP99={_fmt(sib_p99, 'ms')}")
        elif key == "CM-05":
            add("CM-05", res["status"],
                f"line={_fmt(res.get('line_copy_ms'), 'ms')} rect={_fmt(res.get('rect_copy_ms'), 'ms')}",
                f"exact={res.get('line_exact')}/{res.get('rect_exact')}",
                "0", f"reclaim_ok={res.get('reclaim_ok')}")
        elif key == "CM-06":
            b = res.get("burst", {})
            sib = ((res.get("sibling_probe") or {}).get("during_window") or {}).get("p99_ms")
            add("CM-06", res["status"],
                f"settle={_fmt(b.get('settle_ms'), 'ms')} exit={_fmt(res.get('exit_ms'), 'ms')}",
                f"width={res.get('final_width')}/{res.get('expected_width')}",
                str(b.get("client_discarded_delta")), f"sibP99={_fmt(sib, 'ms')}")
        elif key == "RS-01":
            b = res.get("burst", {})
            sib = ((res.get("sibling_probe") or {}).get("during_window") or {}).get("p99_ms")
            add("RS-01", res["status"],
                f"settle={_fmt(res.get('total_settle_ms'), 'ms')} winchLag={_fmt(res.get('tiocswinsz_lag_ms'), 'ms')} maxGap={_fmt(b.get('max_frame_gap_ms'), 'ms')}",
                f"sibP99={_fmt(sib, 'ms')} RSS={_fmt((res.get('server') or {}).get('peak_rss_mib'), 'MiB')}",
                str(b.get("client_discarded_delta")),
                f"w={res.get('initial_left_width')}->{res.get('final_left_width')} pty={res.get('inner_pty_size')}")
        elif key == "RS-02":
            arms = res.get("arms", {})
            c_sib = ((arms.get("control_no_osc66", {}).get("sibling_during") or {}).get("p99_ms"))
            o_sib = ((arms.get("residual_osc66_row5", {}).get("sibling_during") or {}).get("p99_ms"))
            o_set = arms.get("residual_osc66_row5", {}).get("settle_ms")
            add("RS-02", res["status"],
                f"osc66_settle={_fmt(o_set, 'ms')} sibP99={_fmt(o_sib, 'ms')}",
                f"ctrl_sibP99={_fmt(c_sib, 'ms')} ratio={res.get('osc66_vs_control_sibling_p99_ratio')}x",
                str(arms.get("residual_osc66_row5", {}).get("client_discarded_delta")),
                "historical OSC 66 fallback check")
        elif key == "RS-03":
            add("RS-03", res["status"],
                f"zoomP99={_fmt(res.get('zoom_toggle', {}).get('p99_ms'), 'ms')} layP99={_fmt(res.get('layout_cycle', {}).get('p99_ms'), 'ms')}",
                f"geom_ok={res.get('geometry_matched')}",
                str(res.get("client_discarded")),
                f"sibP99={_fmt((res.get('sibling_probe') or {}).get('overall', {}).get('p99_ms'), 'ms')}")
        elif key == "RS-04":
            b = res.get("burst", {})
            add("RS-04", res["status"],
                f"settle={_fmt(b.get('settle_ms'), 'ms')} maxGap={_fmt(b.get('max_frame_gap_ms'), 'ms')}",
                f"finalW={res.get('final_window_width')} vtErr={res.get('vt_failure')}",
                str(b.get("client_discarded_delta")), f"{res.get('steps')} drag steps")
        elif key == "UI-01":
            add("UI-01", res["status"],
                f"openP99={_fmt(res.get('popup_open', {}).get('p99_ms'), 'ms')} closeP99={_fmt(res.get('popup_close', {}).get('p99_ms'), 'ms')}",
                f"sibP99={_fmt(((res.get('sibling_probe') or {}).get('during_window') or {}).get('p99_ms'), 'ms')}",
                str(res.get("client_discarded_delta")), f"{res.get('cycles')} cycles over {res.get('profile')}")
        elif key == "UI-02":
            add("UI-02", res["status"],
                f"open={_fmt(res.get('open_ms'), 'ms')} exit={_fmt(res.get('exit_ms'), 'ms')}",
                f"panes={res.get('total_panes')} downSettle={_fmt(res.get('scroll_down', {}).get('settle_ms'), 'ms')}",
                str(res.get("client_discarded_delta")),
                f"sibP99={_fmt(((res.get('sibling_probe') or {}).get('during_window') or {}).get('p99_ms'), 'ms')}")
        elif key == "UI-03":
            add("UI-03", res["status"],
                f"promptP99={_fmt(res.get('command_prompt', {}).get('p99_ms'), 'ms')} menuP99={_fmt(res.get('display_menu', {}).get('p99_ms'), 'ms')}",
                f"sibP99={_fmt(((res.get('sibling_probe') or {}).get('during_window') or {}).get('p99_ms'), 'ms')}",
                str(res.get("client_discarded")), "realistic-config + 4-pane rich flood")
        elif key == "MC-01":
            add("MC-01", res["status"],
                f"fastA_duringPause_P99={_fmt(res.get('fast_client_a_during_b_pause', {}).get('p99_ms'), 'ms')}",
                f"slowB_recover={res.get('slow_client_b_recovered')} ({_fmt(res.get('slow_client_b_recover_ms'), 'ms')})",
                "—", f"dropped={res.get('fast_client_a_dropped')}")
        elif key == "MC-02":
            add("MC-02", res["status"],
                f"cliB_P99={_fmt(res.get('client_b_typing', {}).get('p99_ms'), 'ms')}",
                f"cliA_settle={_fmt(max(res.get('client_a_up', {}).get('settle_ms', 0), res.get('client_a_down', {}).get('settle_ms', 0)), 'ms')}",
                str(res.get("client_discarded_delta")), f"cliB_dropped={res.get('client_b_dropped')}")
        elif key == "NV-01":
            add("NV-01", res["status"],
                f"p99={_fmt(res.get('latency', {}).get('p99_ms'), 'ms')} max={_fmt(res.get('latency', {}).get('max_ms'), 'ms')}",
                f"dropped={res.get('dropped')}/{res.get('keys')}",
                str(res.get("client_discarded")), "same-pane rich flood")
        elif key == "NV-02":
            add("NV-02", res["status"],
                f"toFloodP99={_fmt(res.get('switch_to_flood', {}).get('p99_ms'), 'ms')} toSessP99={_fmt(res.get('switch_to_session', {}).get('p99_ms'), 'ms')}",
                f"toQuietP99={_fmt(res.get('switch_to_quiet', {}).get('p99_ms'), 'ms')}",
                str(res.get("client_discarded_delta")), f"{res.get('bg_panes')} hidden rich panes")
        elif key == "NV-03":
            ops = res.get("operations", {})
            add("NV-03", res["status"],
                f"splitP99={_fmt(ops.get('split', {}).get('p99_ms'), 'ms')} killP99={_fmt(ops.get('kill', {}).get('p99_ms'), 'ms')}",
                f"no_leak={res.get('no_pane_leak')} ({res.get('base_panes')}->{res.get('end_panes')})",
                "—", f"sibP99={_fmt(((res.get('sibling_probe') or {}).get('during_window') or {}).get('p99_ms'), 'ms')}")
        elif key == "NV-04":
            sib = ((res.get("sibling_probe") or {}).get("during_window") or {}).get("max_ms")
            add("NV-04", res["status"],
                f"sibMax={_fmt(sib, 'ms')} killP99={_fmt(res.get('kill_cmd_latency', {}).get('p99_ms'), 'ms')}",
                f"RSS drop={_fmt(res.get('rss_drop_mib'), ' MiB')}",
                "—", f"{res.get('killed_panes')}x {res.get('history_rows_per_pane')} rich rows")
        elif key == "AGENT-CTRL":
            add("AGENT-CTRL", res["status"],
                f"humanP99={_fmt(res.get('human_fg_latency', {}).get('p99_ms'), 'ms')} max={_fmt(res.get('human_fg_latency', {}).get('max_ms'), 'ms')}",
                f"listP99={_fmt(res.get('list_panes_20hz', {}).get('p99_ms'), 'ms')} capP99={_fmt(res.get('capture_pane_10hz', {}).get('p99_ms'), 'ms')}",
                str(res.get("client_discarded")),
                f"panes={res.get('pane_count')} cc_events={res.get('control_mode_events')}")
        elif key.startswith("CAP-RICH"):
            srv = res.get("server", {})
            ck = res.get("checkpoints", {})
            add(key, res["status"],
                f"fgP99={_fmt(res.get('fg_latency', {}).get('p99_ms'), 'ms')} max={_fmt(res.get('fg_latency', {}).get('max_ms'), 'ms')}",
                f"achieved={_fmt(res.get('achieved_mib_s'), ' MiB/s')} ckptMax={_fmt(ck.get('lag', {}).get('max_ms'), 'ms')}",
                str(res.get("client_discarded")),
                f"RSS={_fmt(srv.get('peak_rss_mib'), ' MiB')} sys={_fmt(srv.get('delta_sys_s'), 's')}")
        elif key == "REALISTIC-SOAK":
            add("REALISTIC-SOAK", res["status"],
                f"sibP99={_fmt((res.get('sibling_probe') or {}).get('overall', {}).get('p99_ms'), 'ms')} cycles={res.get('cycles_run')}",
                f"RSS {res.get('rss_start_mib')}->{res.get('rss_end_mib')} (drift {res.get('rss_drift_mib')} MiB)",
                str(res.get("client_discarded_delta")), f"{res.get('duration_s')}s mixed soak")
    return rows


def render_scorecard(manifest, results):
    rows = _extract_scorecard_rows(results)
    passed = sum(1 for r in rows if r["status"] == "PASS")
    failed = sum(1 for r in rows if r["status"] in ("FAIL", "ERROR"))
    lines = [
        f"# Benchmark Matrix v2.0 Scorecard — Tier {manifest['tier']}",
        "",
        f"- **Binary**: `{manifest['role']['binary']}` (`sha256={manifest['binary_sha256'][:12]}`)",
        f"- **Role / Workers**: `{manifest['role_label']}` (`TMUX_PANE_WORKERS={manifest['role']['workers']}`)",
        f"- **Content Profile**: `{manifest['profile']}` | **History Rows**: `{manifest['history_rows']}` | **Realistic Config**: `{manifest['realistic_config']}`",
        f"- **Affinity**: `{manifest['affinity']}` | **Elapsed**: `{manifest['elapsed_s']}s`",
        f"- **Verdict**: **{passed} PASS / {failed} FAIL** (total {len(rows)} checks)",
        "",
        "| Case | Status | Primary Metric | Secondary Metric | `client_discarded` | Notes / Gate |",
        "|---|---|---|---|---:|---|",
    ]
    for r in rows:
        badge = "✅ PASS" if r["status"] == "PASS" else ("❌ FAIL" if r["status"] == "FAIL" else f"⚠️ {r['status']}")
        lines.append(
            f"| `{r['case_id']}` | {badge} | {r['primary']} | {r['secondary']} | `{r['discarded']}` | {r['notes']} |"
        )
    if failed:
        lines.extend(["", "## Red-Light Failures", ""])
        for r in rows:
            if r["status"] != "PASS":
                lines.append(f"- **`{r['case_id']}`** ({r['status']}): {r['primary']} | {r['secondary']} | discarded=`{r['discarded']}` | {r['notes']}")
    lines.append("")
    return "\n".join(lines)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("--tier", type=int, choices=(1, 2, 3), default=1)
    p.add_argument("--role", default="io256-workers")
    p.add_argument("--binary", default=None)
    p.add_argument("--workers", type=int, default=None)
    p.add_argument("--history", type=int, default=None, help="override rich history rows (default: 50000 Tier 1 / 100000 Tier 2)")
    p.add_argument("--profile", choices=("ascii", "rich", "extreme"), default="rich")
    p.add_argument("--realistic-config", action="store_true")
    p.add_argument("--cap-seconds", type=float, default=20.0)
    p.add_argument("--soak-seconds", type=float, default=300.0)
    p.add_argument("--only", nargs="+", default=None, help="run only specific case keys (e.g. CM-core RS-01)")
    args = p.parse_args()

    role = resolve_tmux_role(args.role, binary=args.binary, workers=args.workers)
    if not Path(role["binary"]).is_file():
        raise FileNotFoundError(f"tmux binary not found: {role['binary']}")

    history_rows = args.history if args.history is not None else (50000 if args.tier == 1 else 100000)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    # Build ordered execution plan by tier
    tasks = []
    if args.tier == 1:
        tasks = [
            ("CM-core", lambda d: copy_scroll.run_cm01_02_03_04(
                role, d, history_rows=history_rows, profile=args.profile,
                cases=("CM-01", "CM-02"), realistic_config=args.realistic_config,
            )),
            ("RS-01", lambda d: resize_interactive.run_rs01_repeat_resize_pane(
                role, d, history_rows=history_rows, profile=args.profile,
                realistic_config=args.realistic_config,
            )),
            ("RS-02", lambda d: resize_interactive.run_rs02_osc66_residual(
                role, d, history_rows=min(history_rows, 40000),
            )),
            ("CAP-RICH-32M", lambda d: agent_control.run_cap_rich(
                role, d, streams=15, rate_mib_s=32, seconds=args.cap_seconds, warmup=4.0, profile=args.profile,
            )),
            ("UI-01", lambda d: ui_overlays.run_ui01_popup_over_flood(role, d, cycles=10)),
            ("NV-02", lambda d: nav_lifecycle.run_nv02_loaded_switching(role, d, bg_panes=10, cycles=15)),
        ]
    elif args.tier == 2:
        tasks = [
            ("CM-core", lambda d: copy_scroll.run_cm01_02_03_04(
                role, d, history_rows=history_rows, profile=args.profile,
                cases=("CM-01", "CM-02", "CM-03", "CM-04"), realistic_config=args.realistic_config,
            )),
            ("CM-05", lambda d: copy_scroll.run_cm05_multi_snapshot(
                role, d, history_rows=min(history_rows, 30000), profile=args.profile,
            )),
            ("CM-06", lambda d: copy_scroll.run_cm06_copy_resize(
                role, d, history_rows=min(history_rows, 50000), profile=args.profile,
            )),
            ("RS-01", lambda d: resize_interactive.run_rs01_repeat_resize_pane(
                role, d, history_rows=history_rows, profile=args.profile,
                realistic_config=args.realistic_config,
            )),
            ("RS-02", lambda d: resize_interactive.run_rs02_osc66_residual(
                role, d, history_rows=min(history_rows, 50000),
            )),
            ("RS-03", lambda d: resize_interactive.run_rs03_height_zoom_layout(
                role, d, history_rows=min(history_rows, 40000),
            )),
            ("RS-04", lambda d: resize_interactive.run_rs04_outer_tiocswinsz_drag(role, d)),
            ("UI-01", lambda d: ui_overlays.run_ui01_popup_over_flood(role, d, cycles=12)),
            ("UI-02", lambda d: ui_overlays.run_ui02_choose_tree(role, d, pane_count=80)),
            ("UI-03", lambda d: ui_overlays.run_ui03_prompt_and_menu(role, d, cycles=10)),
            ("MC-01", lambda d: multi_client.run_mc01_slow_client_isolation(role, d)),
            ("MC-02", lambda d: multi_client.run_mc02_dual_independent_modes(role, d)),
            ("NV-01", lambda d: nav_lifecycle.run_nv01_same_pane_flood_typing(role, d)),
            ("NV-02", lambda d: nav_lifecycle.run_nv02_loaded_switching(role, d, bg_panes=15, cycles=20)),
            ("NV-03", lambda d: nav_lifecycle.run_nv03_lifecycle_churn(role, d, bg_panes=8, cycles=15)),
            ("NV-04", lambda d: nav_lifecycle.run_nv04_bulk_kill_heavy_history(
                role, d, pane_count=10, history_rows=min(history_rows, 40000),
            )),
            ("AGENT-CTRL", lambda d: agent_control.run_agent_control(role, d, pane_count=60, duration_s=15.0)),
            ("CAP-RICH-16M", lambda d: agent_control.run_cap_rich(
                role, d, streams=15, rate_mib_s=16, seconds=args.cap_seconds, warmup=4.0, profile=args.profile,
            )),
            ("CAP-RICH-32M", lambda d: agent_control.run_cap_rich(
                role, d, streams=15, rate_mib_s=32, seconds=args.cap_seconds, warmup=4.0, profile=args.profile,
            )),
            ("CAP-RICH-64M", lambda d: agent_control.run_cap_rich(
                role, d, streams=15, rate_mib_s=64, seconds=args.cap_seconds, warmup=4.0, profile=args.profile,
            )),
        ]
    else:
        tasks = [
            ("REALISTIC-SOAK", lambda d: realistic_soak.run_realistic_soak(
                role, d, duration_s=args.soak_seconds, history_rows=min(history_rows, 40000),
            )),
        ]

    if args.only:
        want = set(args.only)
        tasks = [(k, fn) for k, fn in tasks if k in want]

    t_start = time.monotonic()
    results = {}
    for key, fn in tasks:
        print(f"=== [v2 Tier {args.tier}] START {key} ===", flush=True)
        t0 = time.monotonic()
        try:
            res = fn(out / key.lower())
        except Exception as exc:
            tb = traceback.format_exc()
            res = dict(
                case=key,
                status="ERROR",
                exception=repr(exc)[:300],
                traceback=(tb[:1200] + "\n...\n" + tb[-800:]) if len(tb) > 2200 else tb,
            )
        dt = round(time.monotonic() - t0, 2)
        res["elapsed_s"] = dt
        results[key] = res
        dump(out / "raw-v2.json", results)
        print(f"=== [v2 Tier {args.tier}] DONE  {key} -> {res.get('status', 'OK')} ({dt}s) ===", flush=True)

    manifest = dict(
        protocol="io256-bench/2.0",
        tier=args.tier,
        role_label=args.role,
        role=role,
        binary_sha256=sha256_file(role["binary"]),
        profile=args.profile,
        history_rows=history_rows,
        realistic_config=args.realistic_config,
        affinity=sorted(os.sched_getaffinity(0)),
        host=platform.uname()._asdict(),
        elapsed_s=round(time.monotonic() - t_start, 2),
    )
    dump(out / "manifest-v2.json", manifest)
    scorecard = render_scorecard(manifest, results)
    (out / "SCORECARD-v2.md").write_text(scorecard)
    print("\n" + scorecard, flush=True)


if __name__ == "__main__":
    main()
