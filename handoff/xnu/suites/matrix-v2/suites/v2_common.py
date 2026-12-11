"""Shared tmux-only v2 benchmark harness utilities.

Built purely on top of existing v1 Adapter / Client / instrumentation without
mutating any v1 file so in-flight v1 benchmarks remain completely untouched.
"""
import atexit
import json
import os
from pathlib import Path
import re
import select
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time

BASE = Path(__file__).resolve().parents[1]
REPO = BASE.parents[1]
sys.path.insert(0, str(BASE))

from adapters.products import Adapter, isolated
from harness.protocol import NS, order_stat
from harness.tty import Client, now, winsize
from instrumentation.proc import sample, stop_owned
from run import roles as v1_roles
from suites.latency import dump, jsonl

RICH_APP = BASE / "workloads/rich_text.py"
CLK_TCK = os.sysconf("SC_CLK_TCK")


def resolve_tmux_role(label, binary=None, workers=None):
    """Resolve a tmux-family role dict (io256-workers, io256, tmux-stable, custom)."""
    known = v1_roles()
    if label in known:
        role = dict(known[label])
    else:
        role = dict(product="tmux", binary=str(binary or ""), version=label, workers=1, grid_memory=True)
    if role.get("product") != "tmux":
        raise ValueError(f"v2 suites target tmux-family builds only, got: {label}")
    if binary is not None:
        role["binary"] = str(Path(binary).expanduser().resolve())
    if workers is not None:
        role["workers"] = int(workers)
    return role


def summarize_ms(values):
    """Return consistent latency summary dict in milliseconds."""
    vals = sorted(float(v) for v in values if v is not None)
    if not vals:
        return dict(count=0, min_ms=None, p50_ms=None, p95_ms=None, p99_ms=None, max_ms=None, mean_ms=None)
    return dict(
        count=len(vals),
        min_ms=round(vals[0], 3),
        p50_ms=round(order_stat(vals, 0.50), 3),
        p95_ms=round(order_stat(vals, 0.95), 3),
        p99_ms=round(order_stat(vals, 0.99), 3),
        max_ms=round(vals[-1], 3),
        mean_ms=round(statistics.fmean(vals), 3),
    )


def server_metrics(proc_samples):
    """Extract tmux server CPU/RSS/PSS/threads summary from instrumentation.proc.sample()."""
    if not proc_samples:
        return {}
    if isinstance(proc_samples[0], dict) and "role" in proc_samples[0]:
        # Single snapshot
        srv = next((p for p in proc_samples if p.get("role") == "server"), None)
        if not srv:
            return {}
        return dict(
            pid=srv["pid"],
            rss_mib=round(srv["rss_bytes"] / (1 << 20), 2),
            pss_mib=round(srv["pss_bytes"] / (1 << 20), 2) if srv.get("pss_bytes") else None,
            user_s=round(srv["user_ticks"] / CLK_TCK, 3),
            sys_s=round(srv["system_ticks"] / CLK_TCK, 3),
            threads=srv.get("threads"),
            fds=srv.get("fds"),
        )
    # Time series of snapshots
    srvs = [next((p for p in snap if p.get("role") == "server"), None) for snap in proc_samples]
    srvs = [s for s in srvs if s]
    if not srvs:
        return {}
    first, last = srvs[0], srvs[-1]
    return dict(
        pid=last["pid"],
        peak_rss_mib=round(max(s["rss_bytes"] for s in srvs) / (1 << 20), 2),
        end_rss_mib=round(last["rss_bytes"] / (1 << 20), 2),
        peak_pss_mib=round(max((s.get("pss_bytes") or 0) for s in srvs) / (1 << 20), 2),
        delta_user_s=round((last["user_ticks"] - first["user_ticks"]) / CLK_TCK, 3),
        delta_sys_s=round((last["system_ticks"] - first["system_ticks"]) / CLK_TCK, 3),
        max_threads=max(s.get("threads", 0) for s in srvs),
        max_fds=max(s.get("fds", 0) for s in srvs),
    )


class ThrottledClient(Client):
    """Client subclass that rate-limits reads from its PTY master (for MC-01)."""

    def __init__(self, *args, rate_bps=32768, **kwargs):
        self.rate_bps = max(1024, int(rate_bps))
        super().__init__(*args, **kwargs)

    def read(self):
        import errno
        try:
            while not self.closed.is_set():
                if self.paused.wait(0):
                    self.closed.wait(0.01)
                    continue
                if not select.select([self.fd], [], [], 0.03)[0]:
                    continue
                try:
                    # Read small chunks and pace them at rate_bps
                    chunk = os.read(self.fd, min(4096, max(256, self.rate_bps // 16)))
                except BlockingIOError:
                    continue
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                timestamp = now()
                if not chunk:
                    break
                with self.condition:
                    if self.last_batch_ns is not None:
                        self.max_gap_ns = max(self.max_gap_ns, timestamp - self.last_batch_ns)
                    self.last_batch_ns = timestamp
                    self.pending += len(chunk)
                    self.highwater = max(self.highwater, self.pending)
                    if self.pending > self.budget:
                        self.failure = "reference reader queue exceeded 32 MiB"
                        break
                self.batches.put((chunk, timestamp))
                # Throttle reader pacing
                sleep_s = len(chunk) / self.rate_bps
                if sleep_s > 0.001:
                    self.closed.wait(min(0.25, sleep_s))
        except Exception as error:
            self.failure = repr(error)
        finally:
            self.reader_open = False
            self.batches.put((None, now()))


class TmuxSession:
    """Isolated tmux server fixture for v2 suites."""

    def __init__(
        self,
        role,
        output,
        token,
        *,
        cols=160,
        rows=48,
        history=120000,
        realistic_config=False,
        extra_conf="",
    ):
        self.role = role
        self.output = Path(output)
        self.output.mkdir(parents=True, exist_ok=True)
        self.token = token
        self.cols = cols
        self.rows = rows
        self.history = history
        self.realistic_config = realistic_config
        self.extra_conf = extra_conf
        self._tmp = tempfile.TemporaryDirectory(prefix="iov2-")
        self.root = Path(self._tmp.name)
        self.adapter = Adapter(
            "tmux", role["binary"], self.root, self.output, token,
            cols, rows, history, role.get("workers", 1),
        )
        if role.get("grid_memory"):
            self.adapter.env["TMUX_GRID_MEMORY"] = "1"
        self.adapter.env["TMUX_PANE_WORKERS"] = str(role.get("workers", 1))
        self.clients = []
        self._probes = []
        self.base = None
        self.client = None
        self._closed = False
        atexit.register(self.close)

    def rich_app(self, role_name, cfg=None):
        cmd = [sys.executable, "-B", str(RICH_APP), str(self.root), str(role_name), self.token]
        if cfg is not None:
            cmd.append(json.dumps(cfg, separators=(",", ":")))
        return cmd

    def v1_app(self, role_name):
        return self.adapter.app(role_name)

    def start(self, initial_argv, *, session_name="bench", window_name="fore", attach=True):
        conf_lines = [
            f"set -g history-limit {self.history}",
            "set -g default-shell /bin/sh",
            "set -g window-size manual",
            "setw -g automatic-rename off",
            "setw -g mode-keys vi",
            "set -g set-clipboard on",
            "set -as terminal-features ',xterm*:clipboard'",
            "set -g escape-time 10",
            "set -g repeat-time 1000",
        ]
        if self.realistic_config:
            conf_lines.extend([
                "set -g status on",
                "set -g status-interval 1",
                "set -g status-right '#(/bin/sh -c \"date +%H:%M:%S\") | #S'",
                "set -g mouse on",
                "set -g focus-events on",
                "set -g extended-keys on",
            ])
        else:
            conf_lines.append("set -g status off")
        if self.extra_conf:
            conf_lines.append(self.extra_conf)
        config = self.root / "tmux.conf"
        config.write_text("\n".join(conf_lines) + "\n")

        self.base = [self.role["binary"], "-S", str(self.root / "tm"), "-f", str(config)]
        self.adapter.base = self.base
        self.adapter.cleanup = self.base + ["kill-server"]
        win_rows = (self.rows - 1) if self.realistic_config else self.rows
        self.tmux(
            "new", "-d", "-s", session_name, "-n", window_name,
            "-x", str(self.cols), "-y", str(win_rows),
            "--", *initial_argv,
        )
        if attach:
            self.client = self.attach_session(session_name, name="primary")
        return self.client

    def tmux(self, *args, check=True, log_output=True):
        return self.adapter.run(*self.base, *args, check=check, log_output=log_output)

    def attach_session(self, session_name="bench", *, name="client", cols=None, rows=None,
                       throttled_bps=None):
        out_dir = self.output if name == "primary" else (self.output / name)
        out_dir.mkdir(parents=True, exist_ok=True)
        argv = [*self.base, "attach", "-t", session_name]
        if throttled_bps is not None:
            cli = ThrottledClient(
                [str(x) for x in argv], self.adapter.env, str(self.root), out_dir,
                cols or self.cols, rows or self.rows, self.token, rate_bps=throttled_bps,
            )
        else:
            cli = self.adapter.attach(argv, cols=cols or self.cols, rows=rows or self.rows, output=out_dir)
        self.clients.append(cli)
        return cli

    def wait_ready(self, roles, timeout=15):
        return self.adapter.ready(roles, timeout=timeout)

    def server_pid(self):
        return int(self.tmux("display-message", "-p", "#{pid}").strip())

    def client_stats(self):
        """Return dict keyed by client_tty with client_discarded & client_written."""
        raw = self.tmux(
            "list-clients", "-F", "#{client_tty}|#{client_discarded}|#{client_written}|#{client_session}",
            check=False,
        )
        out = {}
        for line in raw.decode(errors="replace").splitlines():
            parts = line.split("|")
            if len(parts) >= 4:
                out[parts[0]] = dict(
                    discarded=int(parts[1] or 0),
                    written=int(parts[2] or 0),
                    session=parts[3],
                )
        return out

    def total_discarded(self):
        return sum(v["discarded"] for v in self.client_stats().values())

    def grid_memory(self, target="bench:fore.0"):
        raw = self.tmux("display-message", "-p", "-t", target, "#{grid_memory}", check=False)
        txt = raw.decode(errors="replace").strip()
        if txt.startswith("{"):
            try:
                return json.loads(txt)
            except json.JSONDecodeError:
                return None
        return None

    def sample_procs(self):
        primary_pid = self.client.pid if self.client else 0
        return sample(self.root, primary_pid)

    def stop_workloads(self):
        (self.root / "stop").write_text("stop\n")

    def close(self):
        if self._closed:
            return
        self._closed = True
        try:
            atexit.unregister(self.close)
        except Exception:
            pass
        for prb in self._probes:
            try:
                prb.stop_evt.set()
            except Exception:
                pass
        for prb in self._probes:
            try:
                if prb.thread:
                    prb.thread.join(1)
            except Exception:
                pass
        self._probes.clear()
        try:
            self.stop_workloads()
        except Exception:
            pass
        for cli in self.clients:
            try:
                cli.close()
            except Exception:
                pass
        self.clients.clear()
        self.adapter.client = None
        try:
            self.adapter.close()
        finally:
            try:
                self._tmp.cleanup()
            finally:
                shutil.rmtree(self.root, ignore_errors=True)

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()
        return False


class SiblingProbe:
    """Dedicated sibling session typing 10-20 Hz keys to measure global event-loop stalls."""

    def __init__(self, session, *, rate_hz=12.0, session_name="sibling"):
        self.session = session
        self.rate_hz = float(rate_hz)
        self.session_name = session_name
        self.client = None
        self.stop_evt = threading.Event()
        self.thread = None
        self.injected = []

    def start(self):
        self.session.tmux(
            "new", "-d", "-s", self.session_name, "-n", "probe",
            "-x", "120", "-y", "40",
            "--", *self.session.v1_app("fg"),
        )
        self.client = self.session.attach_session(self.session_name, name="sibling", cols=120, rows=40)
        self.client.wait(lambda s: b"READY-" + self.session.token.encode() in s, 10)
        self.session.wait_ready(["fg"], timeout=10)
        self.thread = threading.Thread(target=self._run, name="sibling-probe", daemon=True)
        self.session._probes.append(self)
        self.thread.start()
        return self

    def _run(self):
        interval = 1.0 / self.rate_hz
        seq = 0
        while not self.stop_evt.is_set():
            sched = now()
            try:
                _, acc, written = self.client.send(b"x", sched + NS)
            except OSError:
                break
            self.injected.append(dict(
                sequence=seq, scheduled_ns=sched, accepted_ns=acc, written=written,
            ))
            seq += 1
            spent = (now() - sched) / NS
            self.stop_evt.wait(max(0.0, interval - spent))

    def stop_and_summarize(self, window_ns=None):
        """Stop probe and return latency summary (overall and optional [start_ns, end_ns] window)."""
        self.stop_evt.set()
        if self.thread:
            self.thread.join(2)
        time.sleep(0.15)
        with self.client.condition:
            acks = dict(self.client.acks)
        all_lat = []
        win_lat = []
        dropped = 0
        for rec in self.injected:
            hit = acks.get(rec["sequence"])
            if hit and hit[0] == ord("x"):
                vis_ns = hit[1].time_ns
                rec["visible_ns"] = vis_ns
                lat_ms = (vis_ns - rec["scheduled_ns"]) / 1e6
                all_lat.append(lat_ms)
                if window_ns and rec["scheduled_ns"] <= window_ns[1] and vis_ns >= window_ns[0]:
                    win_lat.append(lat_ms)
            else:
                rec["visible_ns"] = None
                dropped += 1
        res = dict(
            sent=len(self.injected),
            seen=len(all_lat),
            dropped=dropped,
            overall=summarize_ms(all_lat),
        )
        if window_ns:
            res["during_window"] = summarize_ms(win_lat)
        return res


def run_repeat_burst(
    client,
    session,
    *,
    key_bytes=None,
    command_fn=None,
    steps=40,
    hz=30.0,
    settle_timeout_s=5.0,
    expect_fn=None,
):
    """Inject a 30 Hz human key-repeat (or tmux command) burst and observe screen updates.

    Measures:
      - frame_count: how many distinct ReferenceVT screen frames appeared during the burst
      - max_frame_gap_ms: longest visual freeze between screen updates during the burst
      - send_block_ms: any blocking delay on PTY write / command execution
      - settle_ms: time from last injected step until screen stops changing (and optional expect_fn holds)
      - client_discarded_delta: bytes discarded by tmux TTY_BLOCK during the burst (gate: == 0)
    """
    interval_ns = int((1.0 / hz) * NS)
    frames = []
    last_screen = [None]
    watch_lock = threading.Lock()

    def watcher(lines, point):
        body = lines[:-1] if (session.realistic_config and len(lines) > 1) else lines
        snap = b"\n".join(body)
        with watch_lock:
            if snap != last_screen[0]:
                last_screen[0] = snap
                frames.append((point.time_ns, point.batch_id))

    discard_before = session.total_discarded()
    with client.condition:
        prev_watch = client.screen_watch
        client.screen_watch = watcher

    t0 = now()
    sent_times = []
    send_lat_ms = []
    try:
        for i in range(steps):
            target = t0 + i * interval_ns
            delay = (target - now()) / NS
            if delay > 0:
                time.sleep(delay)
            st = now()
            if key_bytes is not None:
                _, acc, written = client.send(key_bytes, st + 2 * NS)
                if written != len(key_bytes):
                    raise RuntimeError(f"short key write at step {i}: {written}/{len(key_bytes)}")
            elif command_fn is not None:
                command_fn(i)
            else:
                raise ValueError("Specify key_bytes or command_fn")
            ed = now()
            sent_times.append(st)
            send_lat_ms.append((ed - st) / 1e6)

        last_sent_ns = now()

        # Wait for visual convergence (and optional final predicate)
        deadline = time.monotonic() + settle_timeout_s
        if expect_fn is not None:
            client.wait(expect_fn, timeout=settle_timeout_s)
        # Also wait until 150ms of quiet screen (no further trailing redraws / snowball overshoot)
        quiet_ns = 150_000_000
        while time.monotonic() < deadline:
            with watch_lock:
                last_frame_ns = frames[-1][0] if frames else last_sent_ns
            if now() - max(last_frame_ns, last_sent_ns) >= quiet_ns:
                break
            time.sleep(0.015)

        with watch_lock:
            snap_frames = list(frames)
    finally:
        with client.condition:
            client.screen_watch = prev_watch

    discard_after = session.total_discarded()
    burst_frames = [ts for ts, _ in snap_frames if ts >= t0]
    gaps_ms = [(b - a) / 1e6 for a, b in zip(burst_frames, burst_frames[1:])]
    last_vis_ns = burst_frames[-1] if burst_frames else last_sent_ns
    settle_ms = max(0.0, (last_vis_ns - last_sent_ns) / 1e6)
    post_frames = [ts for ts, _ in snap_frames if ts > last_sent_ns]

    return dict(
        steps=steps,
        hz=hz,
        burst_duration_ms=round((last_sent_ns - t0) / 1e6, 2),
        frame_count=len(burst_frames),
        post_release_frames=len(post_frames),
        settle_ms=round(settle_ms, 2),
        max_frame_gap_ms=round(max(gaps_ms), 2) if gaps_ms else None,
        frame_gap_summary=summarize_ms(gaps_ms),
        send_latency=summarize_ms(send_lat_ms),
        client_discarded_before=discard_before,
        client_discarded_after=discard_after,
        client_discarded_delta=discard_after - discard_before,
        start_ns=t0,
        end_ns=last_vis_ns,
    )
