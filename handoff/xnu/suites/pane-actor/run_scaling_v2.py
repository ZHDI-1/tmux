#!/usr/bin/env python3
"""C-producer end-to-end single-pane peak & horizontal scaling benchmark for pane-actor-v2."""
import argparse
import atexit
import json
import os
from pathlib import Path
import pty
import select
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time

BASE_V1 = Path("/home/zhdi/build_part/tmux/audit/io256-benchmark-matrix-v1")
sys.path.insert(0, str(BASE_V1))
from harness.tty import Client, now, winsize  # noqa: E402
from harness.protocol import NS, order_stat  # noqa: E402

CLK_TCK = os.sysconf("SC_CLK_TCK")


def sample_server_threads(pid):
    """Read per-thread CPU ticks, thread count, and RSS of tmux server (supports v1 & v2)."""
    res = dict(total_user=0, total_sys=0, main_ticks=0, worker_ticks=0,
               reader_ticks=0, other_ticks=0, threads=0, rss_mib=0.0)
    try:
        st = Path(f"/proc/{pid}/status").read_text()
        for ln in st.splitlines():
            if ln.startswith("VmRSS:"):
                res["rss_mib"] = int(ln.split()[1]) / 1024.0
    except OSError:
        return res
    task_dir = Path(f"/proc/{pid}/task")
    if not task_dir.exists():
        return res
    for tid_dir in task_dir.iterdir():
        try:
            tid = int(tid_dir.name)
            stat = (tid_dir / "stat").read_text()
            rp = stat.rfind(")")
            comm = stat[stat.find("(") + 1:rp]
            fields = stat[rp + 2:].split()
            utime = int(fields[11])
            stime = int(fields[12])
            ticks = utime + stime
            res["total_user"] += utime
            res["total_sys"] += stime
            res["threads"] += 1
            if tid == pid:
                res["main_ticks"] += ticks
            elif ("tmux-pane" in comm or comm.startswith("tmux-b") or
                  comm.startswith("tmux-v")):
                res["worker_ticks"] += ticks
            elif "tmux-io" in comm or "tmux-epoll" in comm:
                res["reader_ticks"] += ticks
            else:
                res["other_ticks"] += ticks
        except (OSError, ValueError, IndexError):
            continue
    return res


def diff_threads(before, after, wall_s):
    if wall_s <= 0:
        wall_s = 1e-6
    du = (after["total_user"] - before["total_user"]) / CLK_TCK
    ds = (after["total_sys"] - before["total_sys"]) / CLK_TCK
    dm = (after["main_ticks"] - before["main_ticks"]) / CLK_TCK
    dw = (after["worker_ticks"] - before["worker_ticks"]) / CLK_TCK
    dr = (after["reader_ticks"] - before["reader_ticks"]) / CLK_TCK
    return dict(
        total_cores=round((du + ds) / wall_s, 2),
        user_cores=round(du / wall_s, 2),
        sys_cores=round(ds / wall_s, 2),
        main_core_pct=round(100.0 * dm / wall_s, 1),
        worker_cores=round(dw / wall_s, 2),
        reader_cores=round(dr / wall_s, 2),
        threads=after["threads"],
        rss_mib=round(after["rss_mib"], 1),
    )


def drain_pty_attached(binary, sock, conf, session_name, cols, rows, stop_evt):
    master, slave = pty.openpty()
    winsize(master, cols, rows)
    winsize(slave, cols, rows)
    env = dict(os.environ, TERM="xterm-256color")
    env.pop("TMUX", None)
    proc = subprocess.Popen(
        [binary, "-S", sock, "-f", conf, "attach", "-t", session_name],
        stdin=slave, stdout=slave, stderr=slave, env=env, close_fds=True,
    )
    os.close(slave)
    os.set_blocking(master, False)
    total_outer = [0]

    def reader():
        while not stop_evt.is_set():
            r, _, _ = select.select([master], [], [], 0.05)
            if r:
                try:
                    chunk = os.read(master, 65536)
                    if not chunk:
                        break
                    total_outer[0] += len(chunk)
                except OSError:
                    break
        try:
            os.close(master)
        except OSError:
            pass

    t = threading.Thread(target=reader, daemon=True)
    t.start()
    return proc, t, total_outer


def run_one(binary, producer, mode, panes, *, visibility="hidden", warmup_ms=1500,
            measure_ms=8000, history=10000, cols=120, rows=40, probe_fg=True):
    tmp = tempfile.mkdtemp(prefix="iov2-scale-")
    root = Path(tmp)
    sock = str(root / "tm")
    conf = str(root / "tmux.conf")
    Path(conf).write_text(
        f"set -g history-limit {history}\n"
        "set -g default-shell /bin/sh\n"
        "set -g window-size manual\n"
        "setw -g automatic-rename off\n"
        "set -g status off\n"
        "set -g escape-time 10\n"
    )
    base = [binary, "-S", sock, "-f", conf]
    env = dict(os.environ, TERM="xterm-256color", TMUX_GRID_MEMORY="1")
    env.pop("TMUX", None)

    def tmux(*args, check=True):
        r = subprocess.run(base + list(args), env=env, capture_output=True)
        if check and r.returncode != 0:
            raise RuntimeError((args, r.returncode, r.stderr.decode("utf-8", "replace")))
        return r.stdout

    fg_client = None
    vis_proc = None
    vis_stop = threading.Event()
    vis_thread = None
    vis_outer = [0]
    probe_stop = threading.Event()
    probe_thread = None
    probe_injected = []

    def cleanup():
        probe_stop.set()
        vis_stop.set()
        try:
            (root / "stop").write_text("1\n")
        except OSError:
            pass
        if fg_client is not None:
            try:
                fg_client.close()
            except Exception:
                pass
        if vis_proc is not None:
            try:
                vis_proc.terminate()
                vis_proc.wait(2)
            except Exception:
                pass
        if vis_thread is not None:
            vis_thread.join(2)
        try:
            subprocess.run(base + ["kill-server"], env=env, capture_output=True, timeout=5)
        except Exception:
            pass
        shutil.rmtree(root, ignore_errors=True)

    atexit.register(cleanup)
    try:
        token = f"sc{mode[0]}{panes}"
        if visibility == "visible":
            tmux(
                "new", "-d", "-s", "bench", "-n", "p0", "-x", str(cols), "-y", str(rows),
                "--", producer, str(root), "0", mode, str(warmup_ms), str(measure_ms),
            )
            vis_proc, vis_thread, vis_outer = drain_pty_attached(
                binary, sock, conf, "bench", cols, rows, vis_stop
            )
            probe_fg = False
        else:
            fg_cmd = [sys.executable, "-B", str(BASE_V1 / "workloads/program.py"), str(root), "fg", token]
            tmux(
                "new", "-d", "-s", "bench", "-n", "fore", "-x", str(cols), "-y", str(rows),
                "--", *fg_cmd,
            )
            if probe_fg:
                fg_client = Client(
                    base + ["attach", "-t", "bench"], env, root, root, cols, rows, token,
                )
                fg_client.wait(lambda s: ("READY-" + token).encode() in s, timeout=15)
            for i in range(panes):
                tmux(
                    "new-window", "-d", "-t", "bench", "-n", f"p{i}",
                    "--", producer, str(root), str(i), mode, str(warmup_ms), str(measure_ms),
                )

        srv_pid = int(tmux("display-message", "-p", "#{pid}").decode().strip())

        deadline = time.monotonic() + 30
        while True:
            ready = sum(1 for i in range(panes) if (root / f"ready-{i}").exists())
            if ready == panes:
                break
            if time.monotonic() > deadline:
                raise TimeoutError(f"only {ready}/{panes} producers ready")
            time.sleep(0.02)

        (root / "go").write_text("1\n")
        deadline = time.monotonic() + 45
        while True:
            warmed = sum(1 for i in range(panes) if (root / f"warmed-{i}").exists())
            if warmed == panes:
                break
            if time.monotonic() > deadline:
                raise TimeoutError(f"only {warmed}/{panes} producers warmed")
            time.sleep(0.02)

        if probe_fg and fg_client is not None:
            def run_probe():
                seq = 0
                while not probe_stop.is_set():
                    sched = now()
                    try:
                        _, acc, wr = fg_client.send(b"x", sched + NS)
                    except OSError:
                        break
                    probe_injected.append((seq, sched, acc, wr))
                    seq += 1
                    spent = (now() - sched) / NS
                    probe_stop.wait(max(0.0, 0.1 - spent))

            probe_thread = threading.Thread(target=run_probe, daemon=True)
            probe_thread.start()

        cpu_before = sample_server_threads(srv_pid)
        t_wall0 = time.monotonic()
        (root / "measure").write_text("1\n")

        deadline = time.monotonic() + max(60.0, measure_ms / 1000.0 + 45.0)
        while True:
            done = sum(1 for i in range(panes) if (root / f"result-{i}.json").exists())
            if done == panes:
                break
            if time.monotonic() > deadline:
                raise TimeoutError(f"only {done}/{panes} producers confirmed")
            time.sleep(0.02)

        t_wall1 = time.monotonic()
        cpu_after = sample_server_threads(srv_pid)
        probe_stop.set()
        if probe_thread:
            probe_thread.join(2)
        time.sleep(0.1)

        results = [json.loads((root / f"result-{i}.json").read_text()) for i in range(panes)]
        all_ok = all(r["ok"] for r in results)
        total_bytes = sum(r["bytes"] for r in results)
        wall_s = t_wall1 - t_wall0
        agg_mib_s = (total_bytes / (1024.0 * 1024.0)) / wall_s
        sum_pane_mib_s = sum(r["mib_s"] for r in results)
        per_pane = [r["mib_s"] for r in results]
        max_drain_ms = max(r["drain_s"] * 1000.0 for r in results)

        fg_stats = None
        if probe_fg and fg_client is not None:
            with fg_client.condition:
                acks = dict(fg_client.acks)
            lats = []
            dropped = 0
            for seq, sched, _, _ in probe_injected:
                hit = acks.get(seq)
                if hit and hit[0] == ord("x"):
                    lats.append((hit[1].time_ns - sched) / 1e6)
                else:
                    dropped += 1
            fg_stats = dict(
                count=len(lats),
                dropped=dropped,
                p50_ms=round(order_stat(lats, 0.50), 2) if lats else None,
                p99_ms=round(order_stat(lats, 0.99), 2) if lats else None,
                max_ms=round(max(lats), 2) if lats else None,
            )

        cpu = diff_threads(cpu_before, cpu_after, wall_s)
        return dict(
            mode=mode,
            visibility=visibility,
            panes=panes,
            all_confirmed=all_ok,
            wall_s=round(wall_s, 3),
            total_mib=round(total_bytes / (1024.0 * 1024.0), 1),
            agg_mib_s=round(agg_mib_s, 2),
            sum_pane_mib_s=round(sum_pane_mib_s, 2),
            pane_mean_mib_s=round(statistics.mean(per_pane), 2),
            pane_min_mib_s=round(min(per_pane), 2),
            pane_max_mib_s=round(max(per_pane), 2),
            max_drain_ms=round(max_drain_ms, 2),
            outer_pty_mib=round(vis_outer[0] / (1024.0 * 1024.0), 2) if visibility == "visible" else None,
            cpu=cpu,
            fg=fg_stats,
        )
    finally:
        atexit.unregister(cleanup)
        cleanup()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("output", type=Path)
    p.add_argument("--binary", required=True)
    p.add_argument("--producer", required=True)
    p.add_argument("--panes", type=int, nargs="+", default=[1, 2, 4, 8, 15, 32, 64])
    p.add_argument("--measure-ms", type=int, default=8000)
    p.add_argument("--warmup-ms", type=int, default=1500)
    args = p.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    records = []

    for mode in ("ascii", "rich"):
        print(f"=== SINGLE VISIBLE ({mode}) ===", flush=True)
        r = run_one(args.binary, args.producer, mode, 1, visibility="visible",
                    warmup_ms=args.warmup_ms, measure_ms=args.measure_ms, probe_fg=False)
        records.append(r)
        print(f"  -> {r['agg_mib_s']:.2f} MiB/s (drain={r['max_drain_ms']:.1f}ms, main={r['cpu']['main_core_pct']}%, workers={r['cpu']['worker_cores']}c, epoll={r['cpu']['reader_cores']}c, threads={r['cpu']['threads']}, total={r['cpu']['total_cores']}c, outer={r['outer_pty_mib']} MiB)", flush=True)

    for mode in ("ascii", "rich"):
        base_1 = None
        for n in args.panes:
            print(f"=== SCALING ({mode}, N={n} hidden) ===", flush=True)
            r = run_one(args.binary, args.producer, mode, n, visibility="hidden",
                        warmup_ms=args.warmup_ms, measure_ms=args.measure_ms, probe_fg=True)
            if n == 1:
                base_1 = r["agg_mib_s"]
            r["speedup_vs_1"] = round(r["agg_mib_s"] / base_1, 2) if base_1 else 1.0
            records.append(r)
            fg = r["fg"] or {}
            print(
                f"  -> agg={r['agg_mib_s']:.2f} MiB/s ({r['speedup_vs_1']:.2f}x), "
                f"per_pane={r['pane_mean_mib_s']:.2f}, main={r['cpu']['main_core_pct']}%, "
                f"workers={r['cpu']['worker_cores']}c, epoll={r['cpu']['reader_cores']}c, "
                f"threads={r['cpu']['threads']}, total={r['cpu']['total_cores']}c, "
                f"RSS={r['cpu']['rss_mib']}MiB, fgP50/P99={fg.get('p50_ms')}/{fg.get('p99_ms')}ms",
                flush=True,
            )

    (args.output / "raw-scaling.json").write_text(json.dumps(records, indent=2))

    lines = [
        "# End-to-End Throughput & Horizontal Scaling Report (`pane-actor-v2`)",
        "",
        f"- **Binary**: `{args.binary}`",
        f"- **Window**: `warmup={args.warmup_ms} ms`, `measure={args.measure_ms} ms`, end-to-end DSR (`\\x1b[6n]`) confirmation barrier",
        "- **Geometry**: `120x40`, `history-limit 10000`, `TMUX_GRID_MEMORY=1`, unthrottled C producer (`64 KiB` writes)",
        "",
        "## 1. Single-Pane Peak End-to-End Throughput (`N = 1`)",
        "",
        "| Mode | Path | Confirmed MiB/s | Drain (ms) | Main Thread CPU | Worker CPU | Epoll/Reader CPU | Threads | Total CPU | RSS (MiB) |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in records:
        if r["panes"] == 1:
            c = r["cpu"]
            lines.append(
                f"| `{r['mode']}` | `{r['visibility']}` | **{r['agg_mib_s']:.2f}** | {r['max_drain_ms']:.1f} | "
                f"{c['main_core_pct']:.1f}% | {c['worker_cores']:.2f}c | {c['reader_cores']:.2f}c | "
                f"{c['threads']} | {c['total_cores']:.2f}c | {c['rss_mib']:.1f} |"
            )

    for mode, title in (("ascii", "2. Pure ASCII Horizontal Scaling (Hidden Panes + Live FG Probe)"),
                        ("rich", "3. Ultra-Rich R1+R2+R3 Horizontal Scaling (Hidden Panes + Live FG Probe)")):
        lines.extend([
            "",
            f"## {title}",
            "",
            "| Panes (N) | Aggregate MiB/s | Speedup vs 1P | Per-Pane Mean MiB/s | Main Thread CPU | Worker CPU | Epoll CPU | Threads | Total CPU | RSS (MiB) | FG P50 / P99 (ms) |",
            "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|",
        ])
        for r in records:
            if r["mode"] == mode and r["visibility"] == "hidden":
                c = r["cpu"]
                fg = r["fg"] or {}
                lines.append(
                    f"| {r['panes']} | **{r['agg_mib_s']:.2f}** | {r['speedup_vs_1']:.2f}× | {r['pane_mean_mib_s']:.2f} | "
                    f"{c['main_core_pct']:.1f}% | {c['worker_cores']:.2f}c | {c['reader_cores']:.2f}c | "
                    f"{c['threads']} | {c['total_cores']:.2f}c | {c['rss_mib']:.1f} | {fg.get('p50_ms')} / {fg.get('p99_ms')} |"
                )

    (args.output / "SCALING-REPORT.md").write_text("\n".join(lines) + "\n")
    print("\n" + "\n".join(lines), flush=True)


if __name__ == "__main__":
    main()
