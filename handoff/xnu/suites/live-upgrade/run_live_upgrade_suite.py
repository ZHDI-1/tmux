#!/usr/bin/env python3
"""
Comprehensive Live Upgrade (restart-server) Functional, Chaos, Security, and
Upgrade-Process Stress Benchmark Suite.

Covers:
  F01-F10: Functional, fidelity, policy, preflight/rollback/wire-fuzz, SIGCHLD,
           client matrix (-r, ignore-size, -C, -CC, old client), FD hygiene,
           and real cross-IO-mode (batch -> ring -> off -> batch) transitions.
  F11-F16: Targeted regressions for all Codex Astra 6.2 Ultra P0 & P1 findings:
           F11 Bidirectional PTY backpressure + strict write ordering (batch/ring/off)
           F12 Handoff env hygiene + deleted global env + long/split OSC + dead/empty ictx
           F13 Multi-session destroy-unattached grace + default key rebind/unbind sync
           F14 wait-for lock/waiter + JOB_CLOSED gating + unrelated CLI non-zero exit
           F15 Lowered image-limit non-hang + Kitty upload/re-place/delete + instance_id check
           F16 Active live-fire streaming under TMUX_IO_MODE=off/ring/batch + distinct A/B build
  S01-S05: Heavy upgrade-process stress tests:
           S01 Live-fire 64 MiB/s x 15 panes (ASCII & Rich) exact-once + per-line checksum
           S02 Massive 40-pane / 200k+ rich-row pause latency & background peak RSS
           S03 Rapid 25x back-to-back upgrade storm with 4 attached PTY clients + gen/inode
           S04 16 simultaneous attached PTY client reattach storm
           S05 Concurrent chaos: debounced resize + kernel stty winsize + huge pane kill
"""

import argparse
import atexit
import base64
import fcntl
import hashlib
import json
import os
import pty
import re
import select
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import zlib

OLD_TMUX = os.environ.get("OLD_TMUX", "/home/zhdi/build_part/tmux/final/tmux")
TEMP_DIRS = []
ACTIVE_SOCKS = []


def cleanup_all():
    for binp, sock in list(ACTIVE_SOCKS):
        try:
            subprocess.run([binp, "-S", sock, "kill-server"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=5)
        except Exception:
            pass
    for td in list(TEMP_DIRS):
        shutil.rmtree(td, ignore_errors=True)


atexit.register(cleanup_all)


def fnv1a32(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xffffffff
    return h


class PeakRssSampler:
    """Background 5ms sampler of server RSS + any direct child (e.g. probe)."""

    def __init__(self, pid: int):
        self.pid = pid
        self.peak_server_mib = 0.0
        self.peak_total_mib = 0.0
        self._stop = threading.Event()
        self._thr = threading.Thread(target=self._run, daemon=True)

    @staticmethod
    def _rss_mib(pid: int) -> float:
        try:
            with open(f"/proc/{pid}/status") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        return int(line.split()[1]) / 1024.0
        except OSError:
            pass
        return 0.0

    def _run(self):
        while not self._stop.is_set():
            srss = self._rss_mib(self.pid)
            if srss > self.peak_server_mib:
                self.peak_server_mib = srss
            total = srss
            try:
                with open(f"/proc/{self.pid}/task/{self.pid}/children") as f:
                    for tok in f.read().split():
                        if tok.isdigit():
                            total += self._rss_mib(int(tok))
            except OSError:
                pass
            if total > self.peak_total_mib:
                self.peak_total_mib = total
            time.sleep(0.005)

    def start(self):
        self._thr.start()

    def stop(self):
        self._stop.set()
        self._thr.join(timeout=2.0)


class TmuxEnv:
    def __init__(self, binpath, prefix="tmux-lu-"):
        self.bin = binpath
        self.td = tempfile.mkdtemp(prefix=prefix)
        self.sock = os.path.join(self.td, "sock")
        TEMP_DIRS.append(self.td)
        ACTIVE_SOCKS.append((self.bin, self.sock))
        self.clients = []
        self.fds = []

    def run(self, *args, binpath=None, check=True, env=None, timeout=30):
        b = binpath or self.bin
        e = dict(os.environ) if env is None else dict(env)
        e.pop("TMUX", None)
        return subprocess.run([b, "-S", self.sock, *args],
                              capture_output=True, text=True, check=check,
                              env=e, timeout=timeout)

    def spawn_client(self, args, binpath=None, rows=30, cols=100, env=None):
        b = binpath or self.bin
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))
        e = dict(os.environ if env is None else env, TERM="xterm-256color")
        e.pop("TMUX", None)
        p = subprocess.Popen([b, "-S", self.sock, *args],
                             stdin=slave, stdout=slave, stderr=slave,
                             env=e, close_fds=True)
        os.close(slave)
        os.set_blocking(master, False)
        self.clients.append(p)
        self.fds.append(master)
        return p, master

    def drain_clients(self, wait=0.02):
        total = bytearray()
        if not self.fds:
            return bytes(total)
        r, _, _ = select.select(self.fds, [], [], wait)
        for fd in r:
            while True:
                try:
                    d = os.read(fd, 65536)
                    if not d:
                        break
                    total.extend(d)
                except OSError:
                    break
        return bytes(total)

    def wait_server(self, binpath=None, timeout=15.0):
        b = binpath or self.bin
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.drain_clients(0.01)
            rem = max(0.5, deadline - time.monotonic())
            try:
                r = subprocess.run([b, "-S", self.sock, "list-sessions"],
                                   stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL,
                                   timeout=rem)
                if r.returncode == 0:
                    return True
            except subprocess.TimeoutExpired:
                return False
            time.sleep(0.01)
        return False

    def server_pid(self, binpath=None):
        return int(self.run("display-message", "-p", "#{pid}",
                            binpath=binpath).stdout.strip())

    def generation(self, binpath=None):
        return int(self.run("display-message", "-p",
                            "#{server_restart_generation}",
                            binpath=binpath).stdout.strip())

    def rss_mib(self, pid):
        return PeakRssSampler._rss_mib(pid)

    def fd_count(self, pid):
        return len(os.listdir(f"/proc/{pid}/fd"))

    def close(self):
        for p in self.clients:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except Exception:
                    p.kill()
        for fd in self.fds:
            try:
                os.close(fd)
            except OSError:
                pass
        self.clients.clear()
        self.fds.clear()
        try:
            subprocess.run([self.bin, "-S", self.sock, "kill-server"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=5)
        except Exception:
            pass
        shutil.rmtree(self.td, ignore_errors=True)
        if self.td in TEMP_DIRS:
            TEMP_DIRS.remove(self.td)


def wait_for_text(env, target, needle, timeout=15.0, history=False):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        args = ["capture-pane", "-t", target, "-p"]
        if history:
            args += ["-S", "-"]
        r = env.run(*args, check=False, timeout=max(2.0, deadline - time.monotonic()))
        if r.returncode == 0 and needle in r.stdout:
            return r.stdout
        time.sleep(0.05)
    raise AssertionError(f"Timeout waiting for {needle!r} in {target}")


def build_mode_wrapper(td: str, name: str, tmux_bin: str, io_mode: str) -> str:
    """Compile a tiny native ELF wrapper that sets TMUX_IO_MODE and execv's tmux_bin."""
    c_path = os.path.join(td, f"{name}.c")
    out_path = os.path.join(td, name)
    src = f"""
#include <stdlib.h>
#include <unistd.h>
int main(int argc, char **argv) {{
    (void)argc;
    setenv("TMUX_IO_MODE", "{io_mode}", 1);
    execv("{tmux_bin}", argv);
    return 127;
}}
"""
    with open(c_path, "w") as f:
        f.write(src)
    subprocess.run(["gcc", "-O2", "-o", out_path, c_path], check=True, timeout=15)
    return out_path


# =========================================================================
# Functional & Chaos Tests (F01 - F10)
# =========================================================================

def test_f01_default_noarg_atomic_replace(tmux_bin, _prod):
    """F01: Default no-arg restart-server after atomic binary replacement + pane PID + gen bump."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f01-")
    try:
        inst_bin = os.path.join(env.td, "tmux-live")
        shutil.copy2(tmux_bin, inst_bin)
        env.bin = inst_bin
        ACTIVE_SOCKS.append((inst_bin, env.sock))

        env.run("-f", "/dev/null", "new-session", "-d", "-s", "s0",
                "sh -c 'echo F01_READY; sleep 60'")
        wait_for_text(env, "s0:0", "F01_READY")
        spid = env.server_pid()
        ppid0 = env.run("display-message", "-t", "s0:0", "-p", "#{pane_pid}").stdout.strip()
        assert env.generation() == 0
        ino_before = os.stat(inst_bin).st_ino

        tmp_bin = os.path.join(env.td, "tmux-new-tmp")
        shutil.copy2(tmux_bin, tmp_bin)
        os.replace(tmp_bin, inst_bin)
        ino_after = os.stat(inst_bin).st_ino
        assert ino_before != ino_after
        assert "(deleted)" in os.readlink(f"/proc/{spid}/exe")

        t0 = time.monotonic()
        env.run("restart-server")
        assert env.wait_server()
        dt_ms = (time.monotonic() - t0) * 1000.0

        assert env.server_pid() == spid
        assert env.run("display-message", "-t", "s0:0", "-p", "#{pane_pid}").stdout.strip() == ppid0
        assert env.generation() == 1, f"Expected gen=1, got {env.generation()}"
        exe_after = os.readlink(f"/proc/{spid}/exe")
        assert "(deleted)" not in exe_after and os.stat(exe_after).st_ino == ino_after
        return {"ms": round(dt_ms, 1), "gen": 1, "pane_pid_preserved": True}
    finally:
        env.close()


def test_f02_trigger_from_inside_attached_client(tmux_bin, _prod):
    """F02: Trigger restart-server via key binding from INSIDE attached client + strict first-frame & client exe switch."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f02-")
    try:
        bin_a = os.path.join(env.td, "tmux-a")
        bin_b = os.path.join(env.td, "tmux-b")
        shutil.copy2(tmux_bin, bin_a)
        shutil.copy2(tmux_bin, bin_b)
        ino_a = os.stat(bin_a).st_ino
        ino_b = os.stat(bin_b).st_ino
        assert ino_a != ino_b
        env.bin = bin_a
        ACTIVE_SOCKS.append((bin_a, env.sock))

        env.run("-f", "/dev/null", "new-session", "-d", "-s", "work", "-x", "100", "-y", "30",
                "sh -c 'echo INSIDE_READY; sleep 60'")
        wait_for_text(env, "work:0", "INSIDE_READY")
        env.run("bind-key", "-T", "root", "F9", f"restart-server {bin_b}")

        c, m = env.spawn_client(["attach-session", "-t", "work"])
        time.sleep(0.35)
        env.drain_clients()
        spid = env.server_pid()
        assert os.stat(f"/proc/{c.pid}/exe").st_ino == ino_a
        assert env.generation() == 0

        t0 = time.monotonic()
        os.write(m, b"\x1b[20~")
        reattached = False
        first_frame_ms = None
        ready_ms = None
        for _ in range(250):
            chunk = env.drain_clients(0.015)
            if first_frame_ms is None and b"INSIDE_READY" in chunk:
                first_frame_ms = (time.monotonic() - t0) * 1000.0
            r = env.run("display-message", "-p", "#{server_restart_generation}", check=False)
            if r.returncode == 0 and r.stdout.strip() == "1":
                lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
                if lc.returncode == 0 and f"{c.pid}:work" in lc.stdout:
                    if ready_ms is None:
                        ready_ms = (time.monotonic() - t0) * 1000.0
                    reattached = True
                    if first_frame_ms is not None:
                        break
            time.sleep(0.015)
        assert reattached, "Client triggering restart-server failed to reattach at gen=1"
        assert first_frame_ms is not None, "First frame marker INSIDE_READY never arrived on client PTY!"
        assert c.poll() is None
        assert env.server_pid() == spid
        assert env.generation() == 1
        assert os.stat(f"/proc/{spid}/exe").st_ino == ino_b
        assert os.stat(f"/proc/{c.pid}/exe").st_ino == ino_b, "Client did not self-upgrade exe inode!"
        return {
            "ready_ms": round(ready_ms, 1),
            "first_frame_ms": round(first_frame_ms, 1),
            "gen": 1,
            "client_exe_switched": True,
        }
    finally:
        env.close()


def test_f03_complex_topology_zoom_float_dead_hooks(tmux_bin, _prod):
    """F03: Session groups (order), splits, zoom+unzoom layout, float, dead, paste, ACL, custom+monitor hooks, env."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f03-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "grp_z", "-x", "120", "-y", "36",
                "sh -c 'echo P0_MAIN; sleep 60'")
        # Second session alphabetically earlier ('grp_a') in same group to verify group member order!
        env.run("new-session", "-d", "-t", "grp_z", "-s", "grp_a")
        env.run("split-window", "-h", "-t", "grp_z:0", "sh -c 'echo P1_RIGHT; sleep 60'")
        env.run("split-window", "-v", "-t", "grp_z:0.1", "sh -c 'echo P2_BOT; sleep 60'")
        env.run("select-pane", "-t", "grp_z:0.1")
        unzoomed_layout_before = env.run("display-message", "-t", "grp_z:0", "-p", "#{window_layout}").stdout.strip()
        env.run("resize-pane", "-Z", "-t", "grp_z:0.1")

        env.run("new-window", "-t", "grp_z", "-n", "special",
                "sh -c 'echo SPECIAL_BASE; sleep 60'")
        env.run("set-window-option", "-t", "grp_z:special", "remain-on-exit", "on")
        env.run("split-window", "-t", "grp_z:special", "sh -c 'echo DEAD_OUT_42; sleep 0.1; exit 42'")
        env.run("new-pane", "-P", "-t", "grp_z:special", "-x", "40", "-y", "10",
                "sh -c 'echo FLOAT_OK; sleep 60'")
        env.run("select-pane", "-m", "-t", "grp_z:0.0")

        # Server ACL entry preserved across upgrade (use non-owner user 'nobody')
        env.run("server-access", "-a", "-r", "nobody")
        acl_before = env.run("server-access", "-l").stdout

        # Binary paste buffer + automatic buffer counter
        env.run("set-buffer", "-b", "binbuf", "HELLO\x01\x02WORLD")
        env.run("set-buffer", "auto_payload_1")

        # Built-in hook + custom @hook + global set-hook -B monitor whose creation session is DESTROYED before upgrade!
        env.run("set-hook", "-g", "after-new-window", "set-option -g @hook_fired yes")
        env.run("set-hook", "-g", "@my_custom_evt", "set-option -g @custom_fired yes")
        env.run("new-session", "-d", "-s", "mon_origin", "sleep 60")
        env.run("set-hook", "-g", "-t", "mon_origin", "-B", "@mon_win:@*:#{window_name}",
                "set-option -g @mon_fired yes")
        env.run("kill-session", "-t", "mon_origin")

        # Session-scoped monitor cycle check (s -> s->options -> monitor -> s) +
        # shared-window dormant monitor (bound session destroyed before upgrade MUST NOT revive on another session!)
        env.run("new-session", "-d", "-s", "sess_mon_cyc", "sleep 60")
        env.run("set-hook", "-t", "sess_mon_cyc", "-B", "@mon_sess:@*:#{window_name}",
                "set-option -g @sess_mon_fired yes")
        env.run("new-session", "-d", "-s", "s_dorm", "-n", "shw", "sleep 60")
        env.run("link-window", "-s", "s_dorm:shw", "-t", "grp_z:9")
        env.run("set-hook", "-w", "-t", "s_dorm:shw", "-B", "@mon_dorm:@*:#{window_name}",
                "set-option -g @dorm_fired yes")
        env.run("kill-session", "-t", "s_dorm")

        env.run("set-environment", "-g", "MY_GLOBAL_ENV", "val_999")
        env.run("set-environment", "-t", "grp_z", "MY_SESS_ENV", "sval_777")
        time.sleep(0.45)

        before = {
            "sessions": env.run("list-sessions", "-F", "#{session_id}:#{session_name}:#{session_group}:#{session_group_list}:#{session_windows}").stdout,
            "windows": env.run("list-windows", "-a", "-F", "#{window_id}:#{window_name}:#{window_zoomed_flag}:#{window_layout}").stdout,
            "panes": env.run("list-panes", "-a", "-F", "#{pane_id}:#{pane_pid}:#{pane_dead}:#{pane_dead_status}:#{pane_marked}:#{pane_flags}").stdout,
            "dead_cap": env.run("capture-pane", "-t", "grp_z:special.1", "-p", "-S", "-").stdout,
            "float_cap": env.run("capture-pane", "-t", "grp_z:special.2", "-p").stdout,
            "binbuf": env.run("show-buffer", "-b", "binbuf").stdout,
        }
        assert "DEAD_OUT_42" in before["dead_cap"]
        assert "FLOAT_OK" in before["float_cap"]

        env.run("restart-server")
        assert env.wait_server()
        assert env.generation() == 1

        after = {
            "sessions": env.run("list-sessions", "-F", "#{session_id}:#{session_name}:#{session_group}:#{session_group_list}:#{session_windows}").stdout,
            "windows": env.run("list-windows", "-a", "-F", "#{window_id}:#{window_name}:#{window_zoomed_flag}:#{window_layout}").stdout,
            "panes": env.run("list-panes", "-a", "-F", "#{pane_id}:#{pane_pid}:#{pane_dead}:#{pane_dead_status}:#{pane_marked}:#{pane_flags}").stdout,
            "dead_cap": env.run("capture-pane", "-t", "grp_z:special.1", "-p", "-S", "-").stdout,
            "float_cap": env.run("capture-pane", "-t", "grp_z:special.2", "-p").stdout,
            "binbuf": env.run("show-buffer", "-b", "binbuf").stdout,
        }
        for k in before:
            assert before[k] == after[k], f"Mismatch in {k}:\nBEFORE:\n{before[k]}\nAFTER:\n{after[k]}"
        assert env.run("server-access", "-l").stdout == acl_before, "Server ACL entries lost!"

        # Verify next automatic paste buffer counter did not reset to buffer0
        env.run("set-buffer", "auto_payload_2")
        bufs = env.run("list-buffers", "-F", "#{buffer_name}").stdout.splitlines()
        assert "buffer1" in bufs, f"Paste counter did not advance: {bufs}"

        # Unzoom and verify FULL restored layout matches pre-zoom layout!
        env.run("resize-pane", "-Z", "-t", "grp_z:0.1")
        unzoomed_layout_after = env.run("display-message", "-t", "grp_z:0", "-p", "#{window_layout}").stdout.strip()
        assert unzoomed_layout_after == unzoomed_layout_before, (
            f"Unzoomed layout mismatch: {unzoomed_layout_after} != {unzoomed_layout_before}"
        )

        # Trigger built-in hook + custom @hook via run-hook + monitor -B hook (explicitly clearing sentinel first!)
        env.run("new-window", "-t", "grp_z", "-n", "hooktest", "sleep 30")
        assert env.run("show-option", "-gv", "@hook_fired").stdout.strip() == "yes"
        env.run("set-hook", "-R", "-g", "@my_custom_evt")
        assert env.run("show-option", "-gv", "@custom_fired").stdout.strip() == "yes", (
            "Custom @my_custom_evt hook did not fire after restore!"
        )
        # Wait for baseline monitor tick, clear @mon_fired & @dorm_fired, rename & verify:
        # (1) global monitor fires fresh, (2) dormant dead-session window monitor NEVER revives on grp_z,
        # (3) session-scoped monitor session kills cleanly without refcount-cycle leak!
        time.sleep(1.15)
        env.run("set-option", "-gu", "@mon_fired")
        env.run("set-option", "-gu", "@dorm_fired")
        env.run("rename-window", "-t", "grp_z:hooktest", "hooktest_renamed")
        env.run("rename-window", "-t", "grp_z:shw", "shw_renamed")
        mon_ok = False
        for _ in range(30):
            rmon = env.run("show-option", "-gv", "@mon_fired", check=False)
            if rmon.returncode == 0 and rmon.stdout.strip() == "yes":
                mon_ok = True
                break
            time.sleep(0.1)
        assert mon_ok, "Restored set-hook -B monitor did not fire after rename!"
        time.sleep(1.15)
        rdorm = env.run("show-option", "-gv", "@dorm_fired", check=False)
        assert rdorm.returncode != 0 or rdorm.stdout.strip() != "yes", (
            "Dormant dead-session window monitor improperly revived on surviving session!"
        )
        env.run("kill-session", "-t", "sess_mon_cyc")
        assert "MY_GLOBAL_ENV=val_999" in env.run("show-environment", "-g", "MY_GLOBAL_ENV").stdout
        assert "MY_SESS_ENV=sval_777" in env.run("show-environment", "-t", "grp_z", "MY_SESS_ENV").stdout
        return {"ok": True, "dormant_window_monitor_omitted": True, "session_monitor_cycle_cleaned": True}
    finally:
        env.close()


def test_f04_rich_parser_bce_osc8_osc66_sixel(tmux_bin, _prod):
    """F04: BCE, RGB wide padding width, SGR, mid-CSI, mid-OSC8 (-H URI), mid-UTF8, DECSC+AltScreen, OSC66, Sixel, OSC133."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f04-")
    try:
        fifo = os.path.join(env.td, "f.fifo")
        os.mkfifo(fifo)
        alt_fifo = os.path.join(env.td, "alt.fifo")
        os.mkfifo(alt_fifo)
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f4", "-x", "100", "-y", "30",
                f"sh -c 'exec 3<>\"{fifo}\"; cat <&3; sleep 60'")
        env.run("new-window", "-t", "f4", "-n", "alt",
                f"sh -c 'exec 3<>\"{alt_fifo}\"; cat <&3; sleep 60'")
        env.run("new-window", "-t", "f4", "-n", "bce",
                "python3 -c 'import sys, time; "
                "sys.stdout.write(\"\\x1b]133;A\\x07PROMPT$ \\x1b]133;B\\x07cmd\\x1b]133;C\\x07OUT\\x1b]133;D;0\\x07\\n\"); "
                "sys.stdout.write(\"\\x1b[48;2;20;40;80mBCE_LINE\\x1b[K\\x1b[0m\\n\"); "
                "sys.stdout.write(\"\\x1b[48;2;10;90;150m中文字宽TAIL_AFTER_CJK\\x1b[0m\\n\"); "
                "sys.stdout.write(\"COMB31:e\" + \"\\u0301\" * 15 + \"_END\\n\"); "
                "sys.stdout.write(\"\\x1b[1;3;4:3;9;53;58:2::255:0:128mSTYLES_ALL\\x1b[0m\\n\"); "
                "sys.stdout.write(\"TAB\\tSTOP\\tEND\\n\"); "
                "sys.stdout.write(\"\\x1b]66;s=2;SCALED_HDR\\x1b\\\\\\n\"); "
                "sys.stdout.write(\"\\x1bPq#0;2;0;100;0#0~~~~~~\\x1b\\\\\\n\"); "
                "sys.stdout.flush(); time.sleep(60)'")
        time.sleep(0.35)

        fd = os.open(fifo, os.O_WRONLY)
        afd = os.open(alt_fifo, os.O_WRONLY)

        # Window 0: open active OSC 8 hyperlink pen AND start half of CSI color
        os.write(fd, b"\x1b]8;id=hl42;https://tmux.test/a\x1b\\PRE_\x1b[38;2;9;188;")
        # Alt window: write primary with OSC 8 link + DECSC, then switch to alt screen!
        os.write(afd, b"PRIMARY_BASE\n\x1b]8;id=slink;https://saved.test/1\x1b\\L1\x1b7\x1b[?1049hALT_VIEW_ACTIVE")
        time.sleep(0.15)

        bce_before = env.run("capture-pane", "-t", "f4:bce", "-e", "-p").stdout
        osc133_before = env.run("capture-pane", "-t", "f4:bce", "-F", "-p").stdout
        env.run("restart-server")
        assert env.wait_server()

        # Finish CSI, print text STILL inside active OSC 8 hyperlink, close link, start half UTF-8
        os.write(fd, b"77mPOST_LINK\x1b]8;;\x1b\\\x1b[0m \xf0\x9f")
        time.sleep(0.1)
        env.run("restart-server")
        assert env.wait_server()

        os.write(fd, b"\x94\xa5_FIRE\n")
        # Exit alt screen + DECRC + write text using restored saved_cell OSC 8 hyperlink!
        os.write(afd, b"\x1b[?1049l\x1b8AFTER_ALT_LINK\x1b]8;;\x1b\\\n")
        time.sleep(0.15)
        os.close(fd)
        os.close(afd)

        cap0 = env.run("capture-pane", "-t", "f4:0", "-e", "-p").stdout
        assert "\x1b[38;2;9;188;77mPOST_LINK" in cap0, f"Mid-CSI failed: {cap0!r}"
        assert "🔥_FIRE" in cap0, f"Mid-UTF8 failed: {cap0!r}"
        # Explicit hyperlink verification via capture-pane -H
        hl0 = env.run("capture-pane", "-t", "f4:0", "-H", "-p").stdout
        assert "https://tmux.test/a" in hl0, f"OSC 8 URI missing in capture-pane -H: {hl0!r}"

        cap_alt = env.run("capture-pane", "-t", "f4:alt", "-e", "-p").stdout
        assert "PRIMARY_BASE" in cap_alt, f"Primary screen lost on alt round-trip: {cap_alt!r}"
        assert "AFTER_ALT_LINK" in cap_alt, f"DECRC text lost: {cap_alt!r}"
        hl_alt = env.run("capture-pane", "-t", "f4:alt", "-H", "-p").stdout
        assert "https://saved.test/1" in hl_alt, (
            f"DECRC saved_cell OSC 8 URI lost in capture-pane -H after alt round-trip: {hl_alt!r}"
        )

        bce_after = env.run("capture-pane", "-t", "f4:bce", "-e", "-p").stdout
        assert bce_before == bce_after, "BCE / CJK / SGR / Tab / OSC66 / Sixel mismatch!"
        assert "TAIL_AFTER_CJK" in bce_after, "RGB wide padding corrupted trailing text!"
        assert ("COMB31:e" + "\u0301" * 15 + "_END") in bce_after, "31-byte combining cluster lost!"
        # Verify OSC 133 line flags (P/O) preserved
        osc133_after = env.run("capture-pane", "-t", "f4:bce", "-F", "-p").stdout
        assert osc133_before == osc133_after, f"OSC 133 line flags diverged:\n{osc133_before}\nvs\n{osc133_after}"
        # Reflow RGB wide-CJK line narrow->wide and attach a client to exercise grid_reflow & tty_draw_line
        # on restored RGB extended padding cells (catches width=255 underflow if padding data was zeroed!).
        env.run("resize-window", "-t", "f4:bce", "-x", "14", "-y", "30")
        env.run("resize-window", "-t", "f4:bce", "-x", "100", "-y", "30")
        c4, _ = env.spawn_client(["attach-session", "-t", "f4"])
        env.run("select-window", "-t", "f4:bce")
        time.sleep(0.25)
        env.drain_clients()
        assert c4.poll() is None, "Client exited when rendering restored RGB wide padding cells!"
        reflow_cap = env.run("capture-pane", "-t", "f4:bce", "-e", "-p").stdout
        assert "中文字宽TAIL_AFTER_CJK" in reflow_cap, (
            f"RGB wide padding corrupted on narrow->wide reflow:\n{reflow_cap!r}"
        )
        return {"ok": True}
    finally:
        env.close()


def test_f05_policy_pipe_pane_and_jobs(tmux_bin, _prod):
    """F05: Decision 2-A policy for active pipe-pane and background run-shell jobs."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f05-")
    try:
        pipe_out = os.path.join(env.td, "pipe.log")
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f5", "sh -c 'sleep 60'")
        env.run("pipe-pane", "-t", "f5:0", f"cat >> {pipe_out}")
        time.sleep(0.1)

        r = env.run("restart-server", check=False)
        assert r.returncode != 0 and "pipe-pane" in r.stderr
        env.run("send-keys", "-t", "f5:0", "echo STILL_PIPED", "Enter")
        time.sleep(0.2)
        with open(pipe_out) as f:
            assert "STILL_PIPED" in f.read()

        env.run("restart-server", "-f")
        assert env.wait_server()

        env.run("run-shell", "-b", "sleep 20")
        time.sleep(0.15)
        r = env.run("restart-server", check=False)
        assert r.returncode != 0 and "job" in r.stderr
        env.run("restart-server", "-f")
        assert env.wait_server()
        return {"ok": True}
    finally:
        env.close()


def test_f06_preflight_rollback_and_corrupt_wire(tmux_bin, _prod):
    """F06: Preflight refusal matrix (incl. FIFO non-blocking) + 18 synthetic wire/semantic/budget checks."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f06-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f6", "sh -c 'echo ALIVE; sleep 60'")
        spid = env.server_pid()

        nonexec = os.path.join(env.td, "noexec")
        with open(nonexec, "w") as f:
            f.write("#!/bin/sh\nexit 0\n")
        script_exec = os.path.join(env.td, "script_wrapper.sh")
        with open(script_exec, "w") as f:
            f.write(f"#!/bin/sh\nexec \"{tmux_bin}\" \"$@\"\n")
        os.chmod(script_exec, 0o755)
        corrupt = os.path.join(env.td, "corrupt_elf")
        with open(corrupt, "wb") as f:
            f.write(b"\x7fELF\x00\x00badbinary")
        os.chmod(corrupt, 0o755)
        # FIFO with no writer MUST be rejected immediately via O_NONBLOCK (never hang main thread!)
        fifo_target = os.path.join(env.td, "hanging_fifo")
        os.mkfifo(fifo_target)
        os.chmod(fifo_target, 0o755)

        for bad in ["/nonexistent/path/tmux", env.td, nonexec, script_exec, corrupt, fifo_target,
                    "/bin/true", "/bin/false", OLD_TMUX]:
            t0 = time.monotonic()
            r = env.run("restart-server", bad, check=False, timeout=5)
            assert r.returncode != 0, f"Should have rejected {bad}"
            if bad == script_exec:
                assert "script" in r.stderr, f"Expected script rejection, got: {r.stderr!r}"
            if bad == fifo_target:
                assert (time.monotonic() - t0) < 2.0, "FIFO target blocked server!"
            assert env.server_pid() == spid

        def put_varint(v: int) -> bytes:
            out = bytearray()
            while True:
                b = v & 0x7f
                v >>= 7
                if v:
                    b |= 0x80
                out.append(b)
                if not v:
                    break
            return bytes(out)

        def put_str(s: str) -> bytes:
            b = s.encode("utf-8")
            return put_varint(len(b)) + b

        def make_chunk(fourcc, flags, ver, payload):
            crc = zlib.crc32(payload) & 0xffffffff
            ch = fourcc + struct.pack("<HHQII", flags, ver, len(payload), crc, 0)
            return ch, payload

        def build_ckpt(overrides=None, extra_chunks=None, omit=None, glob_ver=1, glob_flags=1, trailing=b""):
            overrides = dict(overrides or {})
            omit = set(omit or [])
            hdr = bytearray(b"TMUXCKPT")
            hdr += struct.pack("<HHHHQI", 1, 0, 1, 0, int(time.time()), 1)
            hdr += struct.pack("<I", zlib.crc32(hdr) & 0xffffffff)

            glob_p = struct.pack("<IIIIQqqB", 1, 1, 1, 1, 0x123456789abcdef0, 0, 0, 0) + b"\x00\x00\x00\x00\x00"
            defaults = [
                (b"FDMN", 1, 1, b"\x00"),
                (b"GLOB", glob_flags, glob_ver, glob_p),
                (b"WAIT", 1, 1, b"\x00"),
                (b"KEYS", 1, 1, b"\x00"),
                (b"HOOK", 1, 1, b"\x00\x00"),
                (b"PAST", 1, 1, struct.pack("<II", 0, 0) + b"\x00"),
                (b"SESS", 1, 1, b"\x00"),
                (b"WIND", 1, 1, b"\x00"),
                (b"LAYT", 1, 1, b"\x00"),
                (b"TERM", 1, 1, b"\x00"),
                (b"PANE", 1, 1, b"\x00"),
                (b"GRID", 1, 1, b"\x00"),
                (b"PDIO", 1, 1, b"\x00"),
                (b"INPT", 1, 1, b"\x00"),
            ]
            chunks = []
            for fourcc, flags, ver, pl in defaults:
                if fourcc in omit:
                    continue
                if fourcc in overrides:
                    flags, ver, pl = overrides[fourcc]
                chunks.append(make_chunk(fourcc, flags, ver, pl))
            for fourcc, flags, ver, pl in (extra_chunks or []):
                chunks.append(make_chunk(fourcc, flags, ver, pl))

            chain = 0
            out = bytes(hdr)
            for ch, pl in chunks:
                chain = zlib.crc32(ch, chain) & 0xffffffff
                out += ch + pl
            end_pl = struct.pack("<QII", len(chunks), chain, 0)
            ech, epl = make_chunk(b"END0", 1, 1, end_pl)
            return out + ech + epl + trailing

        def run_check(data):
            e = dict(os.environ, TMUX_RESTART_CHECK="testnonce")
            return subprocess.run([tmux_bin, "-S", "/dev/null", "has-session"],
                                  input=data, capture_output=True, env=e, timeout=15)

        # 1. Valid complete V1 minimal + unknown ANCILLARY chunk -> MUST PASS!
        r_anc = run_check(build_ckpt(extra_chunks=[(b"XFOO", 2, 1, b"future_extension_data")]))
        assert r_anc.returncode == 0 and b"TMUX_RESTART_OK testnonce" in r_anc.stdout, r_anc.stderr

        # 2. Unknown CRITICAL chunk -> MUST FAIL!
        r_crit = run_check(build_ckpt(extra_chunks=[(b"XCRT", 1, 1, b"required_future")]))
        assert r_crit.returncode != 0 and b"unknown critical" in r_crit.stderr

        # 3. Trailing garbage after END0 -> MUST FAIL!
        r_trail = run_check(build_ckpt(trailing=b"JUNK"))
        assert r_trail.returncode != 0 and b"trailing" in r_trail.stderr, r_trail.stderr

        # 4. Known CRITICAL section (GLOB) with incompatible version & forged ANCILLARY bit -> MUST FAIL!
        r_ver = run_check(build_ckpt(glob_ver=99, glob_flags=2))
        assert r_ver.returncode != 0 and b"unsupported version" in r_ver.stderr, r_ver.stderr

        # 5. Real payload CRC bit-flip inside GLOB payload (NOT END0 header!) -> MUST FAIL with CRC error!
        good = bytearray(build_ckpt())
        # Offset: 32B file hdr + 25B FDMN (24+1) + 24B GLOB hdr = 81 -> flip byte 85 inside GLOB payload!
        good[85] ^= 0xff
        r_crc = run_check(bytes(good))
        assert r_crc.returncode != 0 and b"CRC" in r_crc.stderr, r_crc.stderr

        # 6. Truncated checkpoint -> MUST FAIL!
        assert run_check(bytes(good[:40])).returncode != 0

        # 7. Bogus huge blob length exceeding chunk remaining (must fail fast, no OOM!)
        huge_past = struct.pack("<II", 0, 0) + put_varint(1) + put_str("b0") + b"\x00" + struct.pack("<Iq", 0, 0) + put_varint(200 * 1024 * 1024) + b"tiny"
        r_huge = run_check(build_ckpt(overrides={b"PAST": (1, 1, huge_past)}))
        assert r_huge.returncode != 0 and b"exceeds chunk" in r_huge.stderr, r_huge.stderr

        # 8. Missing required V1 CRITICAL section (omit WAIT) -> MUST FAIL!
        r_miss = run_check(build_ckpt(omit=[b"WAIT"]))
        assert r_miss.returncode != 0 and b"missing required" in r_miss.stderr, r_miss.stderr

        # Helper to construct a real valid 80x24 SESS+WIND+LAYT+TERM+PANE+GRID graph (supports non-identical term_id != pane_id & real FDMN!)
        def minimal_graph(pane_count=1, with_grid=True, with_layt=True, tab_width=None, dup_z=False,
                          term_id=0, pane_id_base=0, pty_fd=None, row0_text=None):
            sess_p = (put_varint(1) + struct.pack("<I", 0) + put_str("s") + b"\x00" +
                      struct.pack("<qqqqqqqqi", 0, 0, 0, 0, 0, 0, 0, 0, 0) +
                      b"\x00" + struct.pack("<I", 0) + b"\x00" + b"\x00\x00" +
                      struct.pack("<i", 0) + put_varint(0) + put_varint(1) +
                      struct.pack("<iIi", 0, 0, 0))
            porder = put_varint(pane_count) + b"".join(struct.pack("<I", pane_id_base + i) for i in range(pane_count))
            zorder = (put_varint(2) + struct.pack("<II", pane_id_base, pane_id_base)) if dup_z else porder
            wind_p = (put_varint(1) + struct.pack("<I", 0) + put_str("w") +
                      struct.pack("<qqqqqqIIIIIIi", 0, 0, 0, 0, 0, 0, 80, 24, 80, 24, 8, 16, -1) +
                      b"\x00" + struct.pack("<i", 0) + b"\x00" +
                      b"\x01" + struct.pack("<I", pane_id_base) + b"\x00\x00\x00" +
                      porder + put_varint(0) + zorder)
            saved_cell = struct.pack("<BB1sHBiiiB", 1, 1, b" ", 0, 0, 8, 8, 8, 0)
            fd_slot = 0 if pty_fd is not None else -1
            is_live = 1 if pty_fd is not None else 0
            live_pid = os.getpid() if pty_fd is not None else -1
            term_p = (put_varint(1) + struct.pack("<IBBq", term_id, 1, is_live, live_pid) + put_str("") +
                      struct.pack("<i", 0) + b"\x00\x00" +
                      struct.pack("<iqqQqqqqi", 0, 0, 0, 0, 0, 0, 0, 0, fd_slot) +
                      b"\x00" + struct.pack("<iiiB", 0, 8, 8, 0) +
                      b"\x00\x00" + put_varint(0) +
                      struct.pack("<IIiiiiIIiiII", 0, 0, 0, 0, 0, 0, 0, 23, 0, 0, 0, 0) +
                      saved_cell + struct.pack("<i", 0) + put_varint(0) +
                      struct.pack("<iiB", 0, 0, 0))
            panes_b = bytearray(put_varint(pane_count))
            for idx in range(pane_count):
                pid = pane_id_base + idx
                panes_b += struct.pack("<IIIIIIiii", pid, 0, term_id, idx + 1, 80, 24, 0, 0, 0)
                panes_b += b"\x00\x00\x00" + struct.pack("<ii", -1, -1) + b"\x00" + struct.pack("<i", 0)
            ov = {
                b"SESS": (1, 1, sess_p),
                b"WIND": (1, 1, wind_p),
                b"TERM": (1, 1, term_p),
                b"PANE": (1, 1, bytes(panes_b)),
            }
            if with_layt:
                if pane_count == 1:
                    lnode = struct.pack("<BiIIiiIIiiBI", 2, 0, 80, 24, 0, 0, 0, 0, 0, 0, 1, pane_id_base)
                else:
                    lnode = struct.pack("<BiIIiiIIii", 0, 0, 80, 24, 0, 0, 0, 0, 0, 0) + put_varint(pane_count)
                    for idx in range(pane_count):
                        lnode += struct.pack("<BiIIiiIIiiBI", 2, 0, 40, 24, idx * 40, 0, 0, 0, 0, 0, 1, pane_id_base + idx)
                ov[b"LAYT"] = (1, 1, put_varint(1) + struct.pack("<IB", 0, 1) + lnode + b"\x00")
            if pty_fd is not None:
                # FDMN: count=1, term_id(u32), pid(i64), fd(i32), flags(u32)
                ov[b"FDMN"] = (1, 1, put_varint(1) + struct.pack("<IqiI", term_id, live_pid, pty_fd, 0))
            if with_grid:
                # 1 valid 80x24 primary grid (matching rlower=23 & pane 80x24!)
                if row0_text is not None:
                    tb = row0_text.encode("ascii")
                    row0 = bytearray(struct.pack("<HIHH", 0, 0, len(tb), len(tb)))
                    row0 += struct.pack("<BBHBiii", 0x01, 0, 0, 0, 8, 8, 8) + put_varint(0)
                    row0 += b"\x03" + put_varint(len(tb)) + tb
                else:
                    row0 = bytearray(struct.pack("<HIHH", 0, 0, 1 if tab_width else 0, 1 if tab_width else 0))
                    if tab_width is not None:
                        row0 += struct.pack("<BBHBiii", 0x01, 0, 0, 0, 8, 8, 8) + put_varint(0)
                        row0 += struct.pack("<BB", 0x0a, tab_width)
                empty_row = struct.pack("<HIHH", 0, 0, 0, 0)
                grid_p = (put_varint(1) + struct.pack("<IBIIIIIIH", term_id, 0, 0, 80, 24, 0, 2000, 0, 24) +
                          bytes(row0) + (empty_row * 23))
                ov[b"GRID"] = (1, 1, grid_p)
            return ov

        # 9. Valid 1:1 80x24 graph with valid TAB width=8 -> MUST PASS!
        r_ok_g = run_check(build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=True, tab_width=8)))
        assert r_ok_g.returncode == 0, f"Minimal valid graph failed: {r_ok_g.stderr}"

        # 10. Missing primary GRID -> MUST FAIL during probe!
        r_nogrid = run_check(build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=False)))
        assert r_nogrid.returncode != 0 and b"missing primary GRID" in r_nogrid.stderr, r_nogrid.stderr

        # 11. N:1 Mirror (2 panes -> 1 term) -> MUST FAIL during probe!
        r_mirror = run_check(build_ckpt(overrides=minimal_graph(pane_count=2, with_grid=True)))
        assert r_mirror.returncode != 0 and b"1:1 TERM-to-PANE" in r_mirror.stderr, r_mirror.stderr

        # 12. Oversized TAB width (64 > UTF8_SIZE=32) -> MUST FAIL during probe!
        r_tab = run_check(build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=True, tab_width=64)))
        assert r_tab.returncode != 0 and b"TAB_CELL width" in r_tab.stderr, r_tab.stderr

        # 13. Malformed IMGD (root blob too small for geometry) -> MUST FAIL!
        sw_bits = struct.unpack("<Q", struct.pack("<d", 10.0))[0]
        bad_imgd = (put_varint(1) +
                    struct.pack("<IiIIIIIIIIIIQQIIQ",
                                1, 0, 0, 1, 0, 0, 10, 10, 10, 10, 0, 0,
                                sw_bits, sw_bits, 2, 2, 40) +
                    put_varint(16) + (b"\x00" * 16))
        r_imgd = run_check(build_ckpt(extra_chunks=[(b"IMGD", 2, 1, bad_imgd)]))
        assert r_imgd.returncode != 0 and b"root blob size" in r_imgd.stderr, r_imgd.stderr

        # 14. Bad INPT blob (inconsistent utf8 started=1, have=2, size=1) -> MUST FAIL!
        empty_icell = struct.pack("<BBBBHBiiiBiii", 0, 0, 0, 0, 0, 0, 8, 8, 8, 0, 0, 0, 0)
        bad_inpt_blob = (
            struct.pack("<BBII", 1, 0, 0, 0) +
            empty_icell + empty_icell +
            struct.pack("<IIIBBI", 0, 0, 0, 0, 0, 0) +
            struct.pack("<B", 0) +  # INPUT_END_ST
            struct.pack("<BBBB2sB", 2, 1, 0, 2, b"ab", 1) +  # utf8started=1, have=2 >= size=1 -> INVALID!
            struct.pack("<BBBBIBBII", 0, 0, 0, 0, 0, 0, 0, 1024, 0)
        )
        ov_inpt = minimal_graph(pane_count=1, with_grid=True)
        ov_inpt[b"INPT"] = (1, 1, put_varint(1) + struct.pack("<I", 0) + put_varint(len(bad_inpt_blob)) + bad_inpt_blob)
        r_inpt = run_check(build_ckpt(overrides=ov_inpt))
        assert r_inpt.returncode != 0 and b"utf8" in r_inpt.stderr, r_inpt.stderr

        # 15. Bad KEYS syntax -> MUST FAIL during probe!
        bad_keys = (put_varint(1) + put_str("prefix") + put_varint(1) +
                    struct.pack("<QB", ord("x"), 0) + b"\x00" + put_str("no-such-tmux-command-xyz"))
        r_keys = run_check(build_ckpt(overrides={b"KEYS": (1, 1, bad_keys)}))
        assert r_keys.returncode != 0 and b"invalid key binding" in r_keys.stderr, r_keys.stderr

        # 16. Bad OS66 referencing missing alt grid -> MUST FAIL during probe!
        os66_style = struct.pack("<BB1sHBiiiB", 1, 1, b" ", 0, 0, 8, 8, 8, 0)
        bad_os66 = (put_varint(1) +
                    struct.pack("<IBIIIBBBBBB", 0, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0) +
                    os66_style + put_varint(2) + b"hi")
        ov_o66 = minimal_graph(pane_count=1, with_grid=True)
        r_o66 = run_check(build_ckpt(overrides=ov_o66, extra_chunks=[(b"OS66", 2, 1, bad_os66)]))
        assert r_o66.returncode != 0 and b"OS66" in r_o66.stderr, r_o66.stderr

        # 17. Duplicate WAIT channel name -> MUST FAIL during probe!
        dup_wait = put_varint(2) + put_str("ch") + b"\x01\x00" + put_str("ch") + b"\x01\x00"
        r_wait = run_check(build_ckpt(overrides={b"WAIT": (1, 1, dup_wait)}))
        assert r_wait.returncode != 0 and b"duplicate WAIT" in r_wait.stderr, r_wait.stderr

        # 18. Duplicate z_index pane -> MUST FAIL during probe!
        r_z = run_check(build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=True, dup_z=True)))
        assert r_z.returncode != 0 and b"duplicate pane" in r_z.stderr, r_z.stderr

        # 19. Logical >1 GiB PAST budget (5 x 220 MiB = 1.1 GiB, valid CRC32 + END0) MUST be rejected in streaming probe!
        blob_sz = 220 * 1024 * 1024
        nbufs = 5
        chunk_1m = b"\x00" * (1024 * 1024)
        past_prefix = struct.pack("<II", 0, 0) + put_varint(nbufs)
        item_hdrs = [put_str(f"p{k}") + b"\x00" + struct.pack("<Iq", k, 0) + put_varint(blob_sz) for k in range(nbufs)]
        past_len = len(past_prefix) + sum(len(h) + blob_sz for h in item_hdrs)
        # Compute real IEEE CRC32 over the exact 1.1 GiB PAST payload without allocating 1.1 GiB!
        past_crc = zlib.crc32(past_prefix) & 0xffffffff
        for ih in item_hdrs:
            past_crc = zlib.crc32(ih, past_crc) & 0xffffffff
            for _ in range(blob_sz // len(chunk_1m)):
                past_crc = zlib.crc32(chunk_1m, past_crc) & 0xffffffff
        hdr = bytearray(b"TMUXCKPT")
        hdr += struct.pack("<HHHHQI", 1, 0, 1, 0, int(time.time()), 1)
        hdr += struct.pack("<I", zlib.crc32(hdr) & 0xffffffff)
        glob_p = struct.pack("<IIIIQqqB", 1, 1, 1, 1, 0x123456789abcdef0, 0, 0, 0) + b"\x00\x00\x00\x00\x00"
        pre_chunks = [
            make_chunk(b"FDMN", 1, 1, b"\x00"),
            make_chunk(b"GLOB", 1, 1, glob_p),
            make_chunk(b"WAIT", 1, 1, b"\x00"),
            make_chunk(b"KEYS", 1, 1, b"\x00"),
            make_chunk(b"HOOK", 1, 1, b"\x00\x00"),
        ]
        past_hdr = b"PAST" + struct.pack("<HHQII", 1, 1, past_len, past_crc, 0)
        post_chunks = [
            make_chunk(b"SESS", 1, 1, b"\x00"),
            make_chunk(b"WIND", 1, 1, b"\x00"),
            make_chunk(b"LAYT", 1, 1, b"\x00"),
            make_chunk(b"TERM", 1, 1, b"\x00"),
            make_chunk(b"PANE", 1, 1, b"\x00"),
            make_chunk(b"GRID", 1, 1, b"\x00"),
            make_chunk(b"PDIO", 1, 1, b"\x00"),
            make_chunk(b"INPT", 1, 1, b"\x00"),
        ]
        chain = 0
        for ch, _ in pre_chunks:
            chain = zlib.crc32(ch, chain) & 0xffffffff
        chain = zlib.crc32(past_hdr, chain) & 0xffffffff
        for ch, _ in post_chunks:
            chain = zlib.crc32(ch, chain) & 0xffffffff
        ech, epl = make_chunk(b"END0", 1, 1, struct.pack("<QII", len(pre_chunks) + 1 + len(post_chunks), chain, 0))

        e_probe = dict(os.environ, TMUX_RESTART_CHECK="budgetnonce")
        p_bud = subprocess.Popen([tmux_bin, "-S", "/dev/null", "has-session"],
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, env=e_probe)
        try:
            p_bud.stdin.write(bytes(hdr))
            for ch, pl in pre_chunks:
                p_bud.stdin.write(ch + pl)
            p_bud.stdin.write(past_hdr)
            p_bud.stdin.write(past_prefix)
            for ih in item_hdrs:
                p_bud.stdin.write(ih)
                for _ in range(blob_sz // len(chunk_1m)):
                    p_bud.stdin.write(chunk_1m)
            for ch, pl in post_chunks:
                p_bud.stdin.write(ch + pl)
            p_bud.stdin.write(ech + epl)
            p_bud.stdin.close()
        except BrokenPipeError:
            pass
        _, bud_err = p_bud.communicate(timeout=20)
        assert p_bud.returncode != 0 and b"budget exceeded" in bud_err, (
            f"Streaming probe did not reject >1 GiB logical PAST budget: rc={p_bud.returncode} err={bud_err!r}"
        )

        # 20. PROBE == REAL-RESTORE PARITY, FROZEN V1 FIXTURE, REAL PTY ROUND-TRIP & PTY-SLAVE REJECTION!
        import socket as pysock

        def run_real_restore(ckpt_bytes, extra_fd=None, post_check=None):
            rsock = os.path.join(env.td, f"restore_{time.monotonic_ns()}.sock")
            ls = pysock.socket(pysock.AF_UNIX, pysock.SOCK_STREAM)
            ls.bind(rsock)
            ls.listen(8)
            cfd = os.memfd_create("ckpt_parity", 0)
            os.write(cfd, ckpt_bytes)
            os.lseek(cfd, 0, os.SEEK_SET)
            lfd = ls.fileno()
            pass_fds = [lfd, cfd]
            if extra_fd is not None:
                pass_fds.append(extra_fd)
            e_r = dict(os.environ, TMUX_RESTART_HANDOFF=f"v1:{lfd}:{cfd}:1")
            p = subprocess.Popen(
                [tmux_bin, "-D", "-f", "/dev/null", "-S", rsock],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                env=e_r, pass_fds=tuple(pass_fds),
            )
            os.close(cfd)
            ls.close()
            try:
                if post_check is not None:
                    deadline = time.monotonic() + 8.0
                    ready = False
                    while time.monotonic() < deadline:
                        if p.poll() is not None:
                            _, serr = p.communicate(timeout=2)
                            raise AssertionError(f"Real restore exited early rc={p.returncode}: {serr!r}")
                        r_lp = subprocess.run([tmux_bin, "-S", rsock, "list-panes", "-a", "-F", "#{pane_id}:#{pane_dead}"],
                                              capture_output=True, text=True, timeout=3)
                        if r_lp.returncode == 0:
                            ready = True
                            break
                        time.sleep(0.05)
                    assert ready, "Real restore server never became ready"
                    post_check(rsock)
                    subprocess.run([tmux_bin, "-S", rsock, "kill-server"], capture_output=True, timeout=5)
                    p.wait(timeout=5)
                    return p.returncode, b""
                else:
                    _, serr = p.communicate(timeout=10)
                    return p.returncode, serr
            finally:
                if p.poll() is None:
                    subprocess.run([tmux_bin, "-S", rsock, "kill-server"], capture_output=True, timeout=5)
                    try:
                        p.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        p.kill()
                        p.wait(timeout=3)
                try:
                    os.unlink(rsock)
                except OSError:
                    pass

        # 20a: Static frozen V1 binary fixture on disk (dead pane %7 with LAYT + FROZEN_V1_ROW0 + XFOO)
        # MUST be accepted identically by BOTH probe AND real restore!
        fixture_path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                    "fixtures", "v1_frozen_dead_pane.ckpt")
        assert os.path.exists(fixture_path), f"Missing static frozen V1 fixture: {fixture_path}"
        with open(fixture_path, "rb") as ff:
            frozen_bytes = ff.read()
        r_frz = run_check(frozen_bytes)
        assert r_frz.returncode == 0 and b"TMUX_RESTART_OK" in r_frz.stdout, f"Probe rejected frozen V1: {r_frz.stderr}"

        def check_frozen_live(rsock):
            lp_out = subprocess.run(
                [tmux_bin, "-S", rsock, "list-panes", "-a", "-F", "#{pane_id}:#{pane_dead}:#{pane_dead_status}"],
                capture_output=True, text=True, check=True, timeout=5).stdout.strip()
            assert lp_out == "%7:1:42", f"Frozen dead-pane fixture state mismatch: {lp_out!r}"
            cap = subprocess.run([tmux_bin, "-S", rsock, "capture-pane", "-t", "%7", "-p"],
                                 capture_output=True, text=True, check=True, timeout=5).stdout
            assert "FROZEN_V1_ROW0" in cap, f"Frozen fixture content lost: {cap!r}"
            # Verify layout_cell is genuinely wired: split-window on %7 MUST succeed (no NULL layout_cell!)
            r_sp = subprocess.run([tmux_bin, "-S", rsock, "split-window", "-t", "%7", "sleep 30"],
                                  capture_output=True, text=True, timeout=5)
            assert r_sp.returncode == 0, f"split-window on restored frozen pane failed: {r_sp.stderr!r}"

        rc_frz, err_frz = run_real_restore(frozen_bytes, post_check=check_frozen_live)
        assert rc_frz == 0, f"Real restore failed on static frozen V1 fixture: rc={rc_frz} err={err_frz!r}"

        # 20b: Live-PTY V1 fixture (term_id=42 != pane_id=7 + openpty() master + LAYT + XFOO)
        # Prove genuine bidirectional PTY master wiring via send-keys -> pty_slave AND pty_slave -> capture-pane!
        pty_m, pty_s = pty.openpty()
        try:
            attrs = termios.tcgetattr(pty_s)
            attrs[3] &= ~(termios.ECHO | termios.ICANON)
            termios.tcsetattr(pty_s, termios.TCSANOW, attrs)
            os.set_blocking(pty_s, False)
            golden_ckpt = build_ckpt(
                overrides=minimal_graph(pane_count=1, with_grid=True, with_layt=True, tab_width=8,
                                        term_id=42, pane_id_base=7, pty_fd=pty_m),
                extra_chunks=[(b"XFOO", 2, 1, b"v1_future_ancillary")],
            )
            r_gp = run_check(golden_ckpt)
            assert r_gp.returncode == 0 and b"TMUX_RESTART_OK" in r_gp.stdout, f"Probe rejected golden V1: {r_gp.stderr}"

            def check_pty_roundtrip(rsock):
                # 1. Server -> PTY master -> pty_s (outbound write)
                subprocess.run([tmux_bin, "-S", rsock, "send-keys", "-t", "%7", "PING42"],
                               capture_output=True, check=True, timeout=5)
                got = b""
                for _ in range(60):
                    r_r, _, _ = select.select([pty_s], [], [], 0.05)
                    if r_r:
                        got += os.read(pty_s, 1024)
                        if b"PING42" in got:
                            break
                assert b"PING42" in got, f"Restored pane %7 did not write to inherited PTY master: {got!r}"
                # 2. pty_s -> PTY master -> Server screen (inbound read)
                os.write(pty_s, b"PONG_FROM_SLAVE\r\n")
                ok_in = False
                for _ in range(60):
                    cap = subprocess.run([tmux_bin, "-S", rsock, "capture-pane", "-t", "%7", "-p"],
                                         capture_output=True, text=True, check=True, timeout=5).stdout
                    if "PONG_FROM_SLAVE" in cap:
                        ok_in = True
                        break
                    time.sleep(0.05)
                assert ok_in, "Restored pane %7 did not read from inherited PTY master!"

            rc_gr, err_gr = run_real_restore(golden_ckpt, extra_fd=pty_m, post_check=check_pty_roundtrip)
            assert rc_gr == 0, f"Real restore failed on live PTY V1: rc={rc_gr} err={err_gr!r}"

            # 20c: PTY SLAVE FD (/dev/pts/N) in FDMN -> MUST be rejected by real restore (TIOCGPTN check!)
            slave_ckpt = build_ckpt(
                overrides=minimal_graph(pane_count=1, with_grid=True, with_layt=True,
                                        term_id=42, pane_id_base=7, pty_fd=pty_s),
            )
            rc_sl, err_sl = run_real_restore(slave_ckpt, extra_fd=pty_s)
            assert rc_sl == 1 and b"failed to claim" in err_sl, (
                f"Real restore did not cleanly reject PTY slave FD: rc={rc_sl} err={err_sl!r}"
            )
        finally:
            os.close(pty_m)
            os.close(pty_s)

        # 20d: Non-TTY pipe FD in FDMN -> MUST be rejected cleanly by real restore (rc=1 + expected message)
        pr_fd, pw_fd = os.pipe()
        try:
            nontty_ckpt = build_ckpt(
                overrides=minimal_graph(pane_count=1, with_grid=True, with_layt=True,
                                        term_id=42, pane_id_base=7, pty_fd=pr_fd),
            )
            rc_nt, err_nt = run_real_restore(nontty_ckpt, extra_fd=pr_fd)
            assert rc_nt == 1 and b"not a TTY" in err_nt, (
                f"Real restore did not cleanly reject pipe FD: rc={rc_nt} err={err_nt!r}"
            )
        finally:
            os.close(pr_fd)
            os.close(pw_fd)

        # 20e: Parity on rejected fixtures (assert exact exit code 1 + expected reason on BOTH probe & real restore!)
        def make_inpt_blob(sid, timer_rem_ms):
            u8_empty = b"\x00\x00\x00\x00"
            icell = u8_empty + struct.pack("<HBIIIBIII", 0, 0, 8, 8, 8, 0, 0, 0, 0)
            return (struct.pack("<BBII", 1, sid, 0, 0) + icell + icell +
                    struct.pack("<IIIBBI", 0, 0, 0, 0, 0, 0) +
                    b"\x00" + u8_empty + b"\x00" + u8_empty +
                    struct.pack("<IBBII", 0, 0, 0, 128, timer_rem_ms))

        ov_unzoom_slr = minimal_graph(pane_count=1, with_grid=True, with_layt=True)
        lnode_one = struct.pack("<BiIIiiIIiiBI", 2, 0, 80, 24, 0, 0, 0, 0, 0, 0, 1, 0)
        ov_unzoom_slr[b"LAYT"] = (1, 1, put_varint(1) + struct.pack("<IB", 0, 1) + lnode_one + b"\x01" + lnode_one)

        ov_empty_leaf = minimal_graph(pane_count=1, with_grid=True, with_layt=True)
        lnode_bad = (struct.pack("<BiIIiiIIii", 0, 0, 80, 24, 0, 0, 0, 0, 0, 0) + put_varint(2) +
                     struct.pack("<BiIIiiIIiiBI", 2, 0, 40, 24, 0, 0, 0, 0, 0, 0, 1, 0) +
                     struct.pack("<BiIIiiIIiiB", 2, 0, 40, 24, 40, 0, 0, 0, 0, 0, 0))
        ov_empty_leaf[b"LAYT"] = (1, 1, put_varint(1) + struct.pack("<IB", 0, 1) + lnode_bad + b"\x00")

        ov_inpt_gt = minimal_graph(pane_count=1, with_grid=True, with_layt=True)
        blob_gt = make_inpt_blob(0, 1000)
        ov_inpt_gt[b"INPT"] = (1, 1, put_varint(1) + struct.pack("<I", 0) + put_varint(len(blob_gt)) + blob_gt)

        ov_inpt_osc0 = minimal_graph(pane_count=1, with_grid=True, with_layt=True)
        blob_osc0 = make_inpt_blob(13, 0)
        ov_inpt_osc0[b"INPT"] = (1, 1, put_varint(1) + struct.pack("<I", 0) + put_varint(len(blob_osc0)) + blob_osc0)

        parity_bad_cases = [
            ("unknown_critical", build_ckpt(extra_chunks=[(b"XCRT", 1, 1, b"bad")]), b"unknown critical"),
            ("missing_wait", build_ckpt(omit=[b"WAIT"]), b"missing required"),
            ("bad_os66", build_ckpt(overrides=ov_o66, extra_chunks=[(b"OS66", 2, 1, bad_os66)]), b"OS66"),
            ("dup_z_index", build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=True, dup_z=True)), b"duplicate pane"),
            ("missing_layt", build_ckpt(overrides=minimal_graph(pane_count=1, with_grid=True, with_layt=False)), b"missing layout_root"),
            ("unzoomed_saved_layt", build_ckpt(overrides=ov_unzoom_slr), b"saved_layout_root"),
            ("empty_leaf_layt", build_ckpt(overrides=ov_empty_leaf), b"missing pane"),
            ("inpt_ground_with_timer", build_ckpt(overrides=ov_inpt_gt), b"unexpected ground timer"),
            ("inpt_osc_missing_timer", build_ckpt(overrides=ov_inpt_osc0), b"missing ground timer"),
        ]
        for cname, cbytes, needle in parity_bad_cases:
            rp = run_check(cbytes)
            assert rp.returncode == 1 and needle in rp.stderr, (
                f"Probe mismatch on {cname}: rc={rp.returncode} err={rp.stderr!r}"
            )
            rc_rr, err_rr = run_real_restore(cbytes)
            assert rc_rr == 1 and needle in err_rr, (
                f"Real restore mismatch on {cname}: rc={rc_rr} err={err_rr!r}"
            )

        # 20f: Legacy 6697aefd dormant window-scope monitor (has_target_session=0) MUST be accepted
        # by probe (cross-version V1 compatibility) AND skipped on real restore (never revived as s=NULL)!
        ov_legacy_hk = minimal_graph(pane_count=1, with_grid=True, with_layt=True)
        hk_p = (put_varint(0) + put_varint(1) +
                struct.pack("<BIB", 4, 0, 0) + put_str("@legacy_dorm") +
                struct.pack("<ii", 4, -1) + put_str("#{window_name}") + struct.pack("<i", 0))
        ov_legacy_hk[b"HOOK"] = (1, 1, hk_p)
        legacy_hk_ckpt = build_ckpt(overrides=ov_legacy_hk)
        r_lhk = run_check(legacy_hk_ckpt)
        assert r_lhk.returncode == 0 and b"TMUX_RESTART_OK" in r_lhk.stdout, f"Probe rejected legacy HOOK: {r_lhk.stderr}"

        def check_legacy_hook_skipped(rsock):
            r_sh = subprocess.run([tmux_bin, "-S", rsock, "show-hooks", "-w", "-t", "@0", "-B"],
                                  capture_output=True, text=True, check=True, timeout=5).stdout
            assert "@legacy_dorm" not in r_sh, f"Legacy unbound window monitor was revived on restore! {r_sh!r}"

        rc_lhk, err_lhk = run_real_restore(legacy_hk_ckpt, post_check=check_legacy_hook_skipped)
        assert rc_lhk == 0, f"Real restore failed on legacy HOOK fixture: rc={rc_lhk} err={err_lhk!r}"

        return {"ok": True, "wire_cases": 33, "probe_restore_parity_ok": True,
                "frozen_fixture_ok": True, "pty_roundtrip_ok": True,
                "legacy_dormant_hook_skipped": True, "fifo_nonblocking": True}
    finally:
        env.close()


def test_f07_concurrent_child_exit_sigchld(tmux_bin, _prod):
    """F07: Pane children exiting right during the quiesce/exec gap are cleanly reaped (0 zombies)."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f07-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f7", "sh -c 'sleep 60'")
        env.run("new-window", "-t", "f7", "-n", "dying_keep", "sh -c 'sleep 0.15; exit 7'")
        env.run("set-window-option", "-t", "f7:dying_keep", "remain-on-exit", "on")
        env.run("new-window", "-t", "f7", "-n", "dying_drop", "sh -c 'sleep 0.15; exit 0'")
        time.sleep(0.05)

        env.run("restart-server")
        assert env.wait_server()
        time.sleep(0.4)

        spid = env.server_pid()
        info = env.run("list-panes", "-t", "f7:dying_keep", "-F", "#{pane_dead}:#{pane_dead_status}").stdout.strip()
        assert info == "1:7", f"Expected dead:7, got {info!r}"
        wins = env.run("list-windows", "-t", "f7", "-F", "#{window_name}").stdout.splitlines()
        assert "dying_drop" not in wins, f"dying_drop should have closed: {wins}"

        zombies = []
        for entry in os.listdir("/proc"):
            if not entry.isdigit():
                continue
            try:
                with open(f"/proc/{entry}/stat") as f:
                    st = f.read()
                rp = st.rfind(")")
                fields = st[rp + 2:].split()
                state, ppid = fields[0], int(fields[1])
                if ppid == spid and state == "Z":
                    zombies.append(int(entry))
            except OSError:
                pass
        assert not zombies, f"Found zombie children: {zombies}"
        return {"ok": True}
    finally:
        env.close()


def test_f08_client_matrix_and_grace(tmux_bin, _prod):
    """F08: Normal + readonly + ignore-size (verified) + old client + -C & -CC control + exit-unattached on."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f08-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "s1", "-x", "100", "-y", "30", "sleep 60")
        env.run("new-session", "-d", "-s", "s2", "-x", "100", "-y", "30", "sleep 60")

        c_rw, _ = env.spawn_client(["attach-session", "-t", "s1"], rows=30, cols=100)
        c_ro, _ = env.spawn_client(["attach-session", "-r", "-t", "s2"], rows=30, cols=100)
        # Smaller client with ignore-size must NOT shrink s1 window below 100x30!
        c_ig, _ = env.spawn_client(["attach-session", "-f", "ignore-size", "-t", "s1"], rows=15, cols=50)
        c_old, _ = env.spawn_client(["attach-session", "-t", "s1"], binpath=OLD_TMUX)
        c_c = subprocess.Popen([tmux_bin, "-S", env.sock, "-C", "attach-session", "-t", "s1"],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        c_cc, _ = env.spawn_client(["-CC", "attach-session", "-t", "s1"], rows=30, cols=100)
        time.sleep(0.5)
        env.drain_clients()
        env.run("set-option", "-g", "exit-unattached", "on")

        r = env.run("restart-server")
        assert r.returncode == 0

        for _ in range(150):
            env.drain_clients(0.02)
            lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}:#{client_readonly}:#{client_flags}", check=False)
            if lc.returncode == 0 and len([x for x in lc.stdout.splitlines() if x]) == 3:
                break
            time.sleep(0.02)

        lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}:#{client_readonly}:#{client_flags}").stdout.splitlines()
        assert any(x.startswith(f"{c_rw.pid}:s1:0:") for x in lc), lc
        assert any(x.startswith(f"{c_ro.pid}:s2:1:") for x in lc), lc
        assert any(x.startswith(f"{c_ig.pid}:s1:0:") and "ignore-size" in x for x in lc), lc
        # Verify ignore-size actually prevented s1 from shrinking to 50x15
        wdim = env.run("display-message", "-t", "s1:0", "-p", "#{window_width}x#{window_height}").stdout.strip()
        assert wdim == "100x29" or wdim == "100x30", f"ignore-size failed, window shrunk to {wdim}"

        c_old.wait(timeout=3)
        assert c_old.returncode == 0
        c_c.wait(timeout=3)
        assert c_c.returncode == 0
        c_cc.wait(timeout=3)
        assert c_cc.returncode == 0
        return {"reattached": 3, "window_dim": wdim}
    finally:
        env.close()


def test_f09_zero_fd_leak_10x(tmux_bin, _prod):
    """F09: 10 consecutive upgrades verify exact FD identities, CLOEXEC flags, and 0 leftover temp files."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f09-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f9", "sleep 60")
        for _ in range(3):
            env.run("split-window", "-t", "f9:0", "sleep 60")
        time.sleep(0.2)
        spid = env.server_pid()

        def fd_snapshot(pid):
            snap = {}
            for name in os.listdir(f"/proc/{pid}/fd"):
                if not name.isdigit():
                    continue
                fdn = int(name)
                try:
                    tgt = os.readlink(f"/proc/{pid}/fd/{name}")
                    cloexec = False
                    with open(f"/proc/{pid}/fdinfo/{name}") as f:
                        for line in f:
                            if line.startswith("flags:"):
                                fl = int(line.split()[1], 8)
                                cloexec = bool(fl & 0o2000000)  # O_CLOEXEC
                    snap[fdn] = (tgt, cloexec)
                except OSError:
                    pass
            return snap

        snap0 = fd_snapshot(spid)
        fd0 = len(snap0)
        pty_fds_0 = {fd for fd, (tgt, _) in snap0.items() if "ptmx" in tgt}
        assert len(pty_fds_0) == 4, f"Expected 4 PTY master FDs, got {snap0}"

        for _ in range(10):
            env.run("restart-server")
            assert env.wait_server()
            assert env.server_pid() == spid

        assert env.generation() == 10
        snap10 = fd_snapshot(spid)
        fd10 = len(snap10)
        pty_fds_10 = {fd for fd, (tgt, _) in snap10.items() if "ptmx" in tgt}
        assert pty_fds_10 == pty_fds_0, f"PTY FD identities drifted: {pty_fds_0} -> {pty_fds_10}"
        # Verify EVERY inherited PTY master FD and listening socket restored FD_CLOEXEC!
        for fd in pty_fds_10:
            assert snap10[fd][1], f"PTY FD {fd} missing FD_CLOEXEC after restore!"
        for fd, (tgt, clo) in snap10.items():
            if fd >= 3 and tgt.startswith("socket:"):
                assert clo, f"Socket FD {fd} ({tgt}) missing FD_CLOEXEC after restore!"
        leftover = [x for x in os.listdir(env.td) if ".restart." in x]
        assert fd10 <= fd0, f"FD leak detected: before={fd0}, after 10x={fd10}"
        assert not leftover, f"Leftover temp files: {leftover}"
        return {"fds_before": fd0, "fds_after_10x": fd10, "pty_fds_exact": True, "cloexec_ok": True, "gen": 10}
    finally:
        env.close()


def test_f10_cross_io_modes(tmux_bin, _prod):
    """F10: Real cross-orchestrator-mode chain batch -> ring -> off -> batch (Firewall 1)."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f10-")
    try:
        w_batch = build_mode_wrapper(env.td, "wrap_batch", tmux_bin, "batch")
        w_ring = build_mode_wrapper(env.td, "wrap_ring", tmux_bin, "ring")
        w_off = build_mode_wrapper(env.td, "wrap_off", tmux_bin, "off")

        e_batch = dict(os.environ, TMUX_IO_MODE="batch")
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f10",
                "sh -c 'seq 1 2000; echo MODE_BASE; sleep 60'", env=e_batch)
        wait_for_text(env, "f10:0", "MODE_BASE")
        spid = env.server_pid()
        cap0 = env.run("capture-pane", "-t", "f10:0", "-p", "-S", "-").stdout

        chain = [("ring", w_ring), ("off", w_off), ("batch", w_batch)]
        for expected_gen, (mode, wrapper) in enumerate(chain, start=1):
            env.run("restart-server", wrapper)
            assert env.wait_server()
            assert env.server_pid() == spid
            assert env.generation() == expected_gen
            with open(f"/proc/{spid}/environ", "rb") as f:
                senv = f.read()
            assert f"TMUX_IO_MODE={mode}".encode() in senv, (
                f"Server did not switch to TMUX_IO_MODE={mode}"
            )
            assert env.run("capture-pane", "-t", "f10:0", "-p", "-S", "-").stdout == cap0

        return {"chain": ["batch", "ring", "off", "batch"], "gen": 3}
    finally:
        env.close()


# =========================================================================
# Targeted Codex P0 & P1 Regression Tests (F11 - F16)
# =========================================================================

def test_f11_bidirectional_pty_backpressure_and_ordering(tmux_bin, _prod):
    """F11 (P0-2/P0-1): Slow-reader PTY outbound write buffer + query reply ordering in batch/ring/off."""
    reader_py = r"""
import os, sys, termios, time
gate = sys.argv[1]
da1_gate = sys.argv[2]
out_path = sys.argv[3]
# Raw stdin so bytes aren't cooked or echoed
fd = sys.stdin.fileno()
attrs = termios.tcgetattr(fd)
attrs[0] &= ~(termios.ICRNL | termios.IXON)
attrs[3] &= ~(termios.ICANON | termios.ECHO | termios.ISIG)
termios.tcsetattr(fd, termios.TCSANOW, attrs)
sys.stdout.write("READER_READY\n")
sys.stdout.flush()
da1_sent = False
while not os.path.exists(gate):
    if not da1_sent and os.path.exists(da1_gate):
        sys.stdout.write("\x1b[c")
        sys.stdout.flush()
        da1_sent = True
    time.sleep(0.01)
buf = bytearray()
os.set_blocking(fd, False)
deadline = time.monotonic() + 5.0
while time.monotonic() < deadline:
    try:
        chunk = os.read(fd, 65536)
        if chunk:
            buf.extend(chunk)
            if b"__AFTER_UPGRADE__" in buf:
                break
    except BlockingIOError:
        time.sleep(0.01)
with open(out_path, "wb") as f:
    f.write(buf)
sys.stdout.write(f"READER_DONE {len(buf)}\n")
sys.stdout.flush()
time.sleep(30)
"""
    results = {}
    for mode in ["batch", "ring", "off"]:
        env = TmuxEnv(tmux_bin, f"tmux-lu-f11-{mode}-")
        try:
            script = os.path.join(env.td, "reader.py")
            gate = os.path.join(env.td, "go.gate")
            da1_gate = os.path.join(env.td, "da1.gate")
            out_path = os.path.join(env.td, "got.bin")
            with open(script, "w") as f:
                f.write(reader_py)
            em = dict(os.environ, TMUX_IO_MODE=mode)
            env.run("-f", "/dev/null", "new-session", "-d", "-s", "bp",
                    f"python3 {script} {gate} {da1_gate} {out_path}", env=em)
            wait_for_text(env, "bp:0", "READER_READY")

            # Construct 93 KiB deterministic payload (> 4 KiB kernel PTY buffer so wp->event->output MUST queue!)
            payload_lines = [f"L{i:05d}_" + ("A" * 54) + "\n" for i in range(1500)]
            payload = "".join(payload_lines) + "__END_PAYLOAD__\n"
            pay_file = os.path.join(env.td, "pay.txt")
            with open(pay_file, "w") as f:
                f.write(payload)

            env.run("load-buffer", "-b", "big", pay_file)
            env.run("paste-buffer", "-r", "-b", "big", "-t", "bp:0")
            time.sleep(0.12)
            # Trigger DA1 query AFTER user paste is queued so query reply MUST trail user paste!
            with open(da1_gate, "w") as f:
                f.write("1")
            time.sleep(0.05)

            # Upgrade while 80+ KiB + DA1 reply are sitting inside wp->event->output (frozen front in libevent)!
            env.run("restart-server", env=em)
            assert env.wait_server()
            assert env.generation() == 1

            # Also emit a post-restore keystroke marker to verify strict FIFO order after queued bytes!
            env.run("send-keys", "-t", "bp:0", "-l", "__AFTER_UPGRADE__")
            with open(gate, "w") as f:
                f.write("go")
            wait_for_text(env, "bp:0", "READER_DONE", timeout=15.0)
            with open(out_path, "rb") as f:
                got = f.read().decode("ascii")
            assert got.startswith(payload), (
                f"Mode {mode}: PTY outbound payload corrupted/reordered! len={len(got)}"
            )
            tail = got[len(payload):]
            # Verify EXACTLY ONE DA1 reply strictly between paste and post-upgrade marker!
            m_tail = re.fullmatch(r"\x1b\[\?[0-9;]+c__AFTER_UPGRADE__", tail)
            assert m_tail is not None, (
                f"Mode {mode}: tail must be exact single DA1 reply + marker, got tail={tail!r}"
            )
            results[mode] = {"paste_bytes": len(payload), "total_bytes": len(got)}
        finally:
            env.close()
    return results


def test_f12_env_hygiene_inpt_osc_and_dead_empty_ictx(tmux_bin, _prod):
    """F12 (P0-3/P0-4/P0-5): No TMUX_RESTART_HANDOFF leak, deleted global env stays deleted, long/split OSC, dead/empty capture -P."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f12-")
    try:
        fifo = os.path.join(env.td, "osc.fifo")
        os.mkfifo(fifo)
        e0 = dict(os.environ, DELETE_ME_VAR="initial_value")
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f12",
                f"sh -c 'exec 3<>\"{fifo}\"; cat <&3; sleep 60'", env=e0)
        # Remove DELETE_ME_VAR from global_environ before upgrade
        env.run("set-environment", "-gu", "DELETE_ME_VAR")

        # Dead remain-on-exit pane + empty pane (no process)
        env.run("set-window-option", "-g", "remain-on-exit", "on")
        env.run("new-window", "-t", "f12", "-n", "deadw", "sh -c 'echo DEAD12; exit 0'")
        env.run("set-window-option", "-t", "f12:deadw", "remain-on-exit", "on")
        env.run("set-window-option", "-gu", "remain-on-exit")
        for _ in range(100):
            if env.run("display-message", "-t", "f12:deadw", "-p", "#{pane_dead}").stdout.strip() == "1":
                break
            time.sleep(0.05)
        # Send a 4 KiB OSC title (expands input_buf) and finish it (returns to ground -> shrinks to 32B!)
        fd = os.open(fifo, os.O_WRONLY)
        long_title = "T" * 4096
        os.write(fd, f"\x1b]0;{long_title}\x07".encode("ascii"))
        time.sleep(0.15)
        # Upgrade #1 right in ground after long OSC! (Tests P0-3 input_len reset!)
        env.run("restart-server")
        assert env.wait_server()

        # Now send HALF of a new OSC title (leaves parser in OSC state, non-NUL wire payload!)
        os.write(fd, b"\x1b]0;SPLIT_OSC_")
        time.sleep(0.1)
        # Upgrade #2 mid-OSC! (Tests P0-3 NUL-termination + ground timer re-arm!)
        env.run("restart-server")
        assert env.wait_server()

        # Complete OSC title and verify clean NUL-terminated string
        os.write(fd, b"OK_42\x07")
        time.sleep(0.15)
        title = env.run("display-message", "-t", "f12:0", "-p", "#{pane_title}").stdout.strip()
        assert title == "SPLIT_OSC_OK_42", f"Split OSC title corrupted: {title!r}"

        # Half-long OSC (> 600 KiB inside default 1 MiB input-buffer-size) MUST NOT trip INPUT_DISCARD!
        big_half = "A" * 600000
        os.write(fd, f"\x1b]0;{big_half}".encode("ascii"))
        time.sleep(0.25)
        env.run("restart-server")
        assert env.wait_server()
        os.write(fd, b"END_600K\x07")
        time.sleep(0.25)
        long_res = env.run("display-message", "-t", "f12:0", "-p", "#{pane_title}").stdout.strip()
        assert long_res.endswith("END_600K") and len(long_res) == 600008, (
            f"Half-600KiB OSC discarded/corrupted across upgrade: len={len(long_res)} tail={long_res[-20:]!r}"
        )

        # Lowered input-buffer-size AFTER expanding input_space to 2 MiB: upgrade mid-1.5MiB OSC,
        # then append 100 KiB + terminator -> MUST NOT trigger INPUT_DISCARD!
        env.run("set-option", "-g", "input-buffer-size", "2097152")
        os.write(fd, ("\x1b]0;" + "B" * 1500000).encode("ascii"))
        time.sleep(0.3)
        env.run("set-option", "-g", "input-buffer-size", "1048576")
        env.run("restart-server")
        assert env.wait_server()
        os.write(fd, ("C" * 100000 + "END_1600K\x07").encode("ascii"))
        time.sleep(0.3)
        os.close(fd)
        lowered_res = env.run("display-message", "-t", "f12:0", "-p", "#{pane_title}").stdout.strip()
        assert lowered_res.endswith("END_1600K") and len(lowered_res) == 1600009, (
            f"Lowered-limit 1.6MiB OSC discarded across upgrade: len={len(lowered_res)}"
        )

        # P0-4: capture-pane -P on dead pane AND on an empty pane must NEVER crash server!
        r_dead_p = env.run("capture-pane", "-t", "f12:deadw", "-P", "-p")
        assert r_dead_p.returncode == 0
        # Also test empty pane (tmux new-window with empty command via '')
        env.run("new-window", "-t", "f12", "-n", "emptyw", "")
        time.sleep(0.15)
        env.run("restart-server")
        assert env.wait_server()
        r_emp_p = env.run("capture-pane", "-t", "f12:emptyw", "-P", "-p")
        assert r_emp_p.returncode == 0

        # P0-5: deleted global env var MUST NOT resurrect; TMUX_RESTART_HANDOFF MUST NOT leak!
        genv = env.run("show-environment", "-g").stdout
        assert "TMUX_RESTART_HANDOFF" not in genv, f"HANDOFF leaked into global_environ: {genv}"
        assert "TMUX_RESTART_CHECK" not in genv
        assert "DELETE_ME_VAR=" not in genv, f"Deleted global env resurrected: {genv}"

        # Spawn a brand new pane AFTER upgrade, dump env, AND run tmux CLI inside it!
        env.run("new-window", "-t", "f12", "-n", "envchk",
                f"sh -c 'env | grep TMUX_RESTART || echo NO_LEAK; {tmux_bin} -S {env.sock} list-sessions >/dev/null && echo CLI_INSIDE_OK; sleep 60'")
        out = wait_for_text(env, "f12:envchk", "CLI_INSIDE_OK", timeout=10.0)
        assert "NO_LEAK" in out and "TMUX_RESTART_HANDOFF" not in out, f"Leaked into new pane: {out!r}"

        # Accidental TMUX_RESTART_CHECK in CLI env (isolated via TMUX_TMPDIR & stripped TMUX) must NOT enter probe!
        e_chk = dict(os.environ, TMUX_RESTART_CHECK="accidental", TMUX_TMPDIR=env.td)
        e_chk.pop("TMUX", None)
        r_cli = env.run("list-sessions", env=e_chk)
        assert r_cli.returncode == 0 and "f12:" in r_cli.stdout
        r_zero = subprocess.run([tmux_bin], input=b"not a checkpoint",
                                capture_output=True, env=e_chk, timeout=5)
        assert b"TMUX_RESTART_OK" not in r_zero.stdout and b"checkpoint" not in r_zero.stderr, (
            f"0-arg tmux hijacked into probe mode! out={r_zero.stdout!r} err={r_zero.stderr!r}"
        )
        # Clean up any default server created inside isolated TMUX_TMPDIR
        subprocess.run([tmux_bin, "kill-server"], capture_output=True, env=e_chk, timeout=5)

        return {"ok": True, "title": title, "long_osc_len": len(long_res), "lowered_limit_osc_len": len(lowered_res)}
    finally:
        env.close()


def test_f13_multi_destroy_unattached_and_key_bindings(tmux_bin, _prod):
    """F13 (P0-1/P1-4): Two destroy-unattached sessions + default key rebind/unbind preserved."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f13-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "du1", "sleep 60")
        env.run("new-session", "-d", "-s", "du2", "sleep 60")
        c1, m1 = env.spawn_client(["attach-session", "-t", "du1"])
        c2, _ = env.spawn_client(["attach-session", "-t", "du2"])
        time.sleep(0.4)
        env.drain_clients()

        # Enable destroy-unattached on BOTH sessions!
        env.run("set-option", "-t", "du1", "destroy-unattached", "on")
        env.run("set-option", "-t", "du2", "destroy-unattached", "on")

        # Rebind default 'c', unbind default '&', add command-alias + binding using it
        env.run("bind-key", "c", "new-window", "-n", "REBOUND_C")
        env.run("unbind-key", "&")
        env.run("set-option", "-gs", "command-alias[20]", "myalias=display-message ALIAS_OK")
        env.run("bind-key", "F12", "myalias")

        # Pause c2 BEFORE triggering restart-server so c2 is genuinely paused across commit & restore,
        # forcing c1 to reattach FIRST while du2 genuinely has session_attached == 0!
        os.kill(c2.pid, signal.SIGSTOP)
        try:
            env.run("restart-server")
            # Wait for c1 to reattach alone while du2 is still stopped & unattached!
            c1_ok = False
            for _ in range(200):
                env.drain_clients(0.02)
                lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
                if lc.returncode == 0 and f"{c1.pid}:du1" in lc.stdout:
                    c1_ok = True
                    break
                time.sleep(0.02)
            assert c1_ok, "c1 did not reattach to du1!"
            # Explicitly verify du1 is attached (1) while du2 is STILL unattached (0), then wait 0.8s!
            att = dict(line.split(":") for line in env.run(
                "list-sessions", "-F", "#{session_name}:#{session_attached}").stdout.splitlines())
            assert att.get("du1") == "1" and att.get("du2") == "0", (
                f"Expected staggered attach state du1=1,du2=0; got {att}"
            )
            time.sleep(0.8)
            mid_sessions = env.run("list-sessions", "-F", "#{session_name}").stdout.splitlines()
            assert "du2" in mid_sessions, f"du2 destroyed when c1 reattached first! {mid_sessions}"
        finally:
            os.kill(c2.pid, signal.SIGCONT)

        # Wait for staggered c2 to finish reattaching
        ok = False
        for _ in range(200):
            env.drain_clients(0.02)
            lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
            if lc.returncode == 0 and f"{c1.pid}:du1" in lc.stdout and f"{c2.pid}:du2" in lc.stdout:
                ok = True
                break
            time.sleep(0.02)
        assert ok, "One or both destroy-unattached sessions lost during staggered multi-client reattach!"
        assert env.generation() == 1
        sessions = env.run("list-sessions", "-F", "#{session_name}").stdout.splitlines()
        assert "du1" in sessions and "du2" in sessions, f"Sessions lost: {sessions}"

        # Verify key bindings were NOT overwritten/resurrected AND actually execute rebound 'C-b c'!
        keys = env.run("list-keys", "-T", "prefix").stdout
        assert "REBOUND_C" in keys, f"Rebound default key 'c' was overwritten: {keys}"
        assert re.search(r"-T prefix\s+\\?&(\s|$)", keys) is None, (
            f"Unbound default key '&' resurrected!\n{keys}"
        )
        assert "F12" in keys and "ALIAS_OK" in keys, f"Alias key binding lost: {keys}"
        os.write(m1, b"\x02c")
        time.sleep(0.25)
        env.drain_clients()
        wnames = env.run("list-windows", "-t", "du1", "-F", "#{window_name}").stdout.splitlines()
        assert "REBOUND_C" in wnames, f"Pressing C-b c did not execute rebound command: {wnames}"
        return {"ok": True, "sessions": sessions, "staggered_grace_ok": True, "rebound_exec_ok": True}
    finally:
        env.close()


def test_f14_wait_for_job_closed_and_unrelated_cli(tmux_bin, _prod):
    """F14 (P0-11/P1-3): wait-for lock preserved, blocked waiter & JOB_CLOSED refused, unrelated CLI non-zero."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f14-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "f14", "sleep 60")

        # 1. Acquire named AND empty-name wait-for locks, plus pre-signaled wait-for -S, then upgrade!
        env.run("wait-for", "-L", "crit_lock")
        env.run("wait-for", "-L", "")
        env.run("restart-server")
        assert env.wait_server()
        assert env.generation() == 1

        # Second locker on BOTH named and empty-name channels MUST block until unlocked!
        p_lock2 = subprocess.Popen([tmux_bin, "-S", env.sock, "wait-for", "-L", "crit_lock"],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        p_elock = subprocess.Popen([tmux_bin, "-S", env.sock, "wait-for", "-L", ""],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        time.sleep(0.25)
        assert p_lock2.poll() is None, "Named wait-for lock was LOST across upgrade!"
        assert p_elock.poll() is None, "Empty-name wait-for lock was LOST across upgrade!"

        # 2. Active blocked waiter/locker MUST cause restart-server without -f to refuse!
        r_ref = env.run("restart-server", check=False)
        assert r_ref.returncode != 0 and "wait-for" in r_ref.stderr, r_ref.stderr

        # Unlock both -> waiting lockers acquire and exit 0; then release them cleanly
        env.run("wait-for", "-U", "crit_lock")
        env.run("wait-for", "-U", "")
        p_lock2.wait(timeout=5)
        p_elock.wait(timeout=5)
        assert p_lock2.returncode == 0 and p_elock.returncode == 0
        env.run("wait-for", "-U", "crit_lock")
        env.run("wait-for", "-U", "")

        # 2b. Compound CLI command `restart-server ; new-window` MUST be refused (no fake rc=0)!
        r_cmp = env.run("restart-server", ";", "new-window", check=False)
        assert r_cmp.returncode != 0 and "queued commands" in r_cmp.stderr, (
            f"Compound restart-server should fail: rc={r_cmp.returncode} err={r_cmp.stderr!r}"
        )

        # 2c. Delayed background run-shell -b -d 5 MUST be refused without -f!
        env.run("run-shell", "-b", "-d", "5", "echo DELAYED_SHOULD_NOT_RUN")
        r_del = env.run("restart-server", check=False)
        assert r_del.returncode != 0 and "job" in r_del.stderr, (
            f"Delayed run-shell was NOT refused: rc={r_del.returncode} err={r_del.stderr!r}"
        )
        # Force cancels the pending delayed timer cleanly
        env.run("restart-server", "-f")
        assert env.wait_server()

        # 3. JOB_CLOSED background job (closes stdout/stderr immediately while sleeping) MUST be refused!
        env.run("run-shell", "-b", "exec >/dev/null 2>&1; sleep 20")
        time.sleep(0.2)
        r_jc = env.run("restart-server", check=False)
        assert r_jc.returncode != 0 and "job" in r_jc.stderr, (
            f"JOB_CLOSED background job was NOT refused: rc={r_jc.returncode}, err={r_jc.stderr!r}"
        )

        # 4. Unrelated blocked CLI client must get NON-ZERO exit (not fake 0!) on forced restart!
        p_wait = subprocess.Popen([tmux_bin, "-S", env.sock, "wait-for", "never_signaled"],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(0.2)
        assert p_wait.poll() is None
        r_force = env.run("restart-server", "-f")
        assert r_force.returncode == 0
        assert env.wait_server()
        _, werr = p_wait.communicate(timeout=5)
        assert p_wait.returncode != 0, f"Unrelated waiting CLI received fake rc=0! stderr={werr!r}"

        return {"ok": True, "unrelated_rc": p_wait.returncode}
    finally:
        env.close()


def test_f15_images_limit_kitty_and_instance_check(tmux_bin, _prod):
    """F15 (P0-10/P1-7/P1-2): Lowered image limit non-hang + Kitty upload/re-place/delete + instance mismatch."""
    env = TmuxEnv(tmux_bin, "tmux-lu-f15-")
    try:
        fifo = os.path.join(env.td, "img.fifo")
        os.mkfifo(fifo)
        reply_out = os.path.join(env.td, "kitty_replies.bin")
        # Child prints Sixel + Kitty images and captures Kitty OK/ENOENT replies from stdin!
        child_py = r"""
import os, sys, termios, time
fifo, out_path = sys.argv[1], sys.argv[2]
fd = sys.stdin.fileno()
attrs = termios.tcgetattr(fd)
attrs[0] &= ~(termios.ICRNL | termios.IXON)
attrs[3] &= ~(termios.ICANON | termios.ECHO | termios.ISIG)
termios.tcsetattr(fd, termios.TCSANOW, attrs)
os.set_blocking(fd, False)
sys.stdout.write("IMG_READY\n")
sys.stdout.flush()
rfd = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
buf = bytearray()
while True:
    try:
        cmd = os.read(rfd, 65536)
        if cmd:
            if b"QUIT" in cmd:
                break
            sys.stdout.buffer.write(cmd)
            sys.stdout.buffer.flush()
    except BlockingIOError:
        pass
    try:
        rep = os.read(fd, 65536)
        if rep:
            buf.extend(rep)
            with open(out_path, "wb") as f:
                f.write(buf)
    except BlockingIOError:
        pass
    time.sleep(0.01)
"""
        script = os.path.join(env.td, "imgchild.py")
        with open(script, "w") as f:
            f.write(child_py)

        env.run("-f", "/dev/null", "new-session", "-d", "-s", "img", "-x", "100", "-y", "30",
                f"python3 {script} {fifo} {reply_out}")
        wait_for_text(env, "img:0", "IMG_READY")

        # Dedicated window for anonymous Kitty placement (i=79, p=0) so we can verify
        # grid rendering BEFORE and AFTER `a=d,d=I,i=79` via a -T sixel client!
        fifo_anon = os.path.join(env.td, "img_anon.fifo")
        reply_anon = os.path.join(env.td, "img_anon_reply.bin")
        os.mkfifo(fifo_anon)
        env.run("new-window", "-t", "img", "-n", "anon", f"python3 {script} {fifo_anon} {reply_anon}")
        wait_for_text(env, "img:anon", "IMG_READY")
        env.run("set-option", "-g", "image-total-count-limit", "10")

        wfd = os.open(fifo, os.O_WRONLY)
        wfd_anon = os.open(fifo_anon, os.O_WRONLY)
        # Send 2 Sixel + Kitty uploaded-only (i=77) + Kitty named placement (i=78,p=1) on img:0,
        # and Kitty ANONYMOUS placement (i=79, no p= -> p=0) on img:anon!
        px = base64.b64encode(bytes([255, 0, 0] * 4)).decode("ascii")  # 2x2 RGB24
        os.write(wfd, b"\x1bPq#0;2;100;0;0#0~~~~~~\x1b\\\n")
        os.write(wfd, b"\x1bPq#0;2;0;100;0#0~~~~~~\x1b\\\n")
        os.write(wfd, f"\x1b_Ga=t,i=77,f=24,s=2,v=2;{px}\x1b\\".encode("ascii"))
        os.write(wfd, f"\x1b_Ga=T,i=78,p=1,f=24,s=2,v=2;{px}\x1b\\".encode("ascii"))
        os.write(wfd_anon, b"ANON_MARKER_79\r\n")
        os.write(wfd_anon, f"\x1b_Ga=T,i=79,f=24,s=2,v=2;{px}\x1b\\".encode("ascii"))
        time.sleep(0.35)

        # Lower image-total-count-limit to 1 while 5+ images exist (previously hung forever in P0-10!)
        env.run("set-option", "-g", "image-total-count-limit", "1")
        t0 = time.monotonic()
        env.run("restart-server", timeout=10)
        assert env.wait_server(timeout=10)
        dt_ms = (time.monotonic() - t0) * 1000.0
        assert env.generation() == 1

        def capture_sixel_render(win_target):
            env.run("select-window", "-t", win_target)
            m_s, s_s = pty.openpty()
            fcntl.ioctl(s_s, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 800, 480))
            e_s = dict(os.environ, TERM="xterm-256color")
            e_s.pop("TMUX", None)
            p_s = subprocess.Popen([tmux_bin, "-S", env.sock, "-T", "sixel", "attach-session", "-t", "img"],
                                   stdin=s_s, stdout=s_s, stderr=s_s, env=e_s, close_fds=True)
            os.close(s_s)
            out_b = bytearray()
            try:
                end_t = time.monotonic() + 0.6
                while time.monotonic() < end_t:
                    if select.select([m_s], [], [], 0.05)[0]:
                        try:
                            chunk = os.read(m_s, 65536)
                            if chunk:
                                out_b.extend(chunk)
                        except OSError:
                            break
                env.run("detach-client", "-s", "img", check=False)
                try:
                    p_s.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p_s.kill()
                    p_s.wait(timeout=2)
            finally:
                os.close(m_s)
            return bytes(out_b)

        # Before deleting i=79: img:anon MUST render BOTH its visible text marker AND a Sixel frame!
        anon_before = capture_sixel_render("img:anon")
        assert b"ANON_MARKER_79" in anon_before, (
            f"Sixel client did not render img:anon frame before delete! len={len(anon_before)}"
        )
        assert re.search(rb"\x1bP[0-9;]*q", anon_before), (
            f"Restored anonymous Kitty placement (i=79,p=0) did not render on img:anon! len={len(anon_before)}"
        )

        # Restore limit to 10 so Kitty can allocate a new child placement for previously uploaded i=77!
        env.run("set-option", "-g", "image-total-count-limit", "10")
        if os.path.exists(reply_out):
            os.truncate(reply_out, 0)
        if os.path.exists(reply_anon):
            os.truncate(reply_anon, 0)
        os.write(wfd, b"\x1b_Ga=p,i=77,p=2\x1b\\")
        os.write(wfd, b"\x1b_Ga=d,d=I,i=77\x1b\\")
        os.write(wfd, b"\x1b_Ga=p,i=77,p=3\x1b\\")
        os.write(wfd_anon, b"\x1b_Ga=d,d=I,i=79\x1b\\")
        os.write(wfd_anon, b"\x1b_Ga=p,i=79,p=5\x1b\\")
        time.sleep(0.35)

        # After deleting i=79 (while img:anon is still alive!): client MUST render ANON_MARKER_79 with 0 Sixel frames!
        anon_after = capture_sixel_render("img:anon")
        assert b"ANON_MARKER_79" in anon_after, (
            f"Sixel client did not render img:anon frame after delete! len={len(anon_after)}"
        )
        assert not re.search(rb"\x1bP[0-9;]*q", anon_after), (
            "Anonymous Kitty placement (i=79,p=0) remained orphaned on grid after a=d,d=I,i=79!"
        )

        os.write(wfd, b"QUIT")
        os.close(wfd)
        os.write(wfd_anon, b"QUIT")
        os.close(wfd_anon)

        with open(reply_out, "rb") as f:
            replies = f.read()
        with open(reply_anon, "rb") as f:
            replies_anon = f.read()
        assert b"i=77,p=2;OK" in replies, f"Kitty re-place after upgrade failed: {replies!r}"
        assert b"i=77,p=3;ENOENT" in replies, f"Kitty delete did not remove i=77: {replies!r}"
        assert b"i=79,p=5;ENOENT" in replies_anon, f"Kitty delete did not remove anonymous-placement i=79: {replies_anon!r}"

        # P1-2: Instance ID mismatch MUST be rejected by client after blind MSG_RESTART_ACK (0 FDs/env sent)!
        e_bad = dict(os.environ, TMUX_RESTART_EXPECT=f"deadbeefcafebabe:2:{os.getuid()}")
        r_mis = env.run("attach-session", "-t", "img", env=e_bad, check=False)
        assert r_mis.returncode != 0 and "instance mismatch" in r_mis.stderr, (
            f"Expected instance mismatch error, got rc={r_mis.returncode} err={r_mis.stderr!r}"
        )
        # Also verify kernel peer UID mismatch is rejected immediately BEFORE sending any bytes!
        e_uid = dict(os.environ, TMUX_RESTART_EXPECT=f"deadbeefcafebabe:2:{os.getuid() + 12345}")
        r_uid = env.run("attach-session", "-t", "img", env=e_uid, check=False)
        assert r_uid.returncode != 0 and "peer UID mismatch" in r_uid.stderr, (
            f"Expected peer UID mismatch error, got rc={r_uid.returncode} err={r_uid.stderr!r}"
        )

        return {"ms": round(dt_ms, 1), "kitty_replace_ok": True, "kitty_delete_enoent_ok": True,
                "kitty_anon_grid_render_and_clear_ok": True, "instance_check_ok": True, "peer_uid_check_ok": True}
    finally:
        env.close()


def test_f16_live_fire_all_three_io_modes(tmux_bin, producer_bin):
    """F16 (P0-1): Active streaming output + client attached + upgrade under off, ring, and batch."""
    out = {}
    for mode in ["off", "ring", "batch"]:
        env = TmuxEnv(tmux_bin, f"tmux-lu-f16-{mode}-")
        try:
            em = dict(os.environ, TMUX_IO_MODE=mode)
            prog = os.path.join(env.td, "prog.txt")
            nlines = 12000
            env.run("-f", "/dev/null", "new-session", "-d", "-s", "m16", "-x", "140", "-y", "35",
                    f"{producer_bin} --mode ascii --tag M --lines {nlines} --rate-mib 0.8 --progress-file {prog} --hold 60",
                    env=em)
            env.run("set-option", "-g", "history-limit", "30000")
            c, _ = env.spawn_client(["attach-session", "-t", "m16"], env=em)
            # Wait until producer is actively mid-stream (at least 1000 lines, < 8000 lines)
            for _ in range(100):
                env.drain_clients(0.02)
                if os.path.exists(prog):
                    try:
                        v = int(open(prog).read().strip() or "0")
                        if v >= 1000:
                            break
                    except ValueError:
                        pass
                time.sleep(0.02)
            seq_before = int(open(prog).read().strip())
            assert 500 <= seq_before < nlines - 1000, f"Producer not mid-stream: {seq_before}"

            env.run("restart-server", env=em)
            assert env.wait_server()
            assert env.generation() == 1
            for _ in range(100):
                env.drain_clients(0.02)
                lc = env.run("list-clients", "-F", "#{client_pid}", check=False)
                if lc.returncode == 0 and str(c.pid) in lc.stdout:
                    break
                time.sleep(0.02)
            assert c.poll() is None

            cap = wait_for_text(env, "m16:0", f"DONE_M COUNT={nlines}", timeout=25.0, history=True)
            pat = re.compile(r"^(M SEQ=(\d{10}) .+) CHK=([0-9a-f]{8})$", re.MULTILINE)
            matches = list(pat.finditer(cap))
            assert len(matches) == nlines, f"{mode}: got {len(matches)}/{nlines} lines"
            for idx, m in enumerate(matches):
                assert int(m.group(2)) == idx, f"{mode}: break at {idx} got {m.group(2)}"
                want_chk = f"{fnv1a32(m.group(1).encode('utf-8')):08x}"
                assert m.group(3) == want_chk, f"{mode}: full-line checksum corruption on line {idx}"
            out[mode] = {"seq_at_upgrade": seq_before, "verified_lines": nlines}
        finally:
            env.close()
    return out


def test_f17_exec_fail_rollback_and_client_trust(tmux_bin, producer_bin):
    """F17: Deterministic post-commit exec-fail rollback (2 destroy-unattached sessions) + probe rollback + untrusted socket abort."""
    import socket as pysock

    env = TmuxEnv(tmux_bin, "tmux-lu-f17-")
    try:
        # Subtest A: Post-commit exec-failure rollback via native C ELF wrapper that updates its own mtime during
        # TMUX_RESTART_CHECK probe! This exercises the FULL fail_exec_env / fail_partial path AFTER clearing
        # FD_CLOEXEC and setting TMUX_RESTART_HANDOFF right before fexecve()!
        tamper_c = os.path.join(env.td, "tamper_tmux.c")
        tamper_bin = os.path.join(env.td, "tamper_tmux")
        with open(tamper_c, "w") as f:
            f.write(f"""
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
int main(int argc, char **argv) {{
    (void)argc;
    if (getenv("TMUX_RESTART_CHECK") != NULL) {{
        struct stat st;
        if (stat("{tamper_bin}", &st) == 0) {{
            struct timespec ts[2];
            ts[0] = st.st_atim;
            ts[1] = st.st_mtim;
            ts[1].tv_sec += 2;
            utimensat(AT_FDCWD, "{tamper_bin}", ts, 0);
        }}
    }}
    execv("{tmux_bin}", argv);
    return 127;
}}
""")
        subprocess.run(["gcc", "-O2", "-o", tamper_bin, tamper_c], check=True, timeout=15)

        env.run("-f", "/dev/null", "new-session", "-d", "-s", "ef1", "sh -c 'echo EF1_ALIVE; sleep 60'")
        env.run("new-session", "-d", "-s", "ef2", "sh -c 'echo EF2_ALIVE; sleep 60'")
        c1, _ = env.spawn_client(["attach-session", "-t", "ef1"])
        c2, _ = env.spawn_client(["attach-session", "-t", "ef2"])
        time.sleep(0.4)
        env.drain_clients()
        env.run("set-option", "-t", "ef1", "destroy-unattached", "on")
        env.run("set-option", "-t", "ef2", "destroy-unattached", "on")
        spid = env.server_pid()
        ino_orig = os.stat(f"/proc/{spid}/exe").st_ino

        # Pause c2 BEFORE triggering restart-server so c2 is genuinely paused while c1 reconnects first!
        os.kill(c2.pid, signal.SIGSTOP)
        t_rb1_start = time.monotonic()
        try:
            env.run("restart-server", tamper_bin)
            c1_ok = False
            for _ in range(200):
                env.drain_clients(0.02)
                lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
                if lc.returncode == 0 and f"{c1.pid}:ef1" in lc.stdout:
                    c1_ok = True
                    break
                time.sleep(0.02)
            assert c1_ok, "c1 failed to reconnect to rolled-back old server after exec failure!"
            att = dict(line.split(":") for line in env.run(
                "list-sessions", "-F", "#{session_name}:#{session_attached}").stdout.splitlines())
            assert att.get("ef1") == "1" and att.get("ef2") == "0", (
                f"Expected staggered attach state ef1=1,ef2=0 after exec-fail rollback; got {att}"
            )
            time.sleep(0.8)
            mid_sess = env.run("list-sessions", "-F", "#{session_name}").stdout.splitlines()
            assert "ef1" in mid_sess and "ef2" in mid_sess, (
                f"destroy-unattached session lost after exec-fail rollback! {mid_sess}"
            )
        finally:
            os.kill(c2.pid, signal.SIGCONT)

        both_ok = False
        for _ in range(150):
            env.drain_clients(0.02)
            lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
            if lc.returncode == 0 and f"{c1.pid}:ef1" in lc.stdout and f"{c2.pid}:ef2" in lc.stdout:
                both_ok = True
                break
            time.sleep(0.02)
        assert both_ok, "c2 failed to reconnect after exec-fail rollback!"
        # Verify fail_partial cleanup restored FD_CLOEXEC on EVERY PTY master FD of rolled-back server!
        for fd_name in os.listdir(f"/proc/{spid}/fd"):
            try:
                tgt = os.readlink(f"/proc/{spid}/fd/{fd_name}")
            except OSError:
                continue
            if tgt.endswith("/ptmx"):
                with open(f"/proc/{spid}/fdinfo/{fd_name}") as f:
                    fi = f.read()
                m_fl = re.search(r"^flags:\s*([0-7]+)", fi, re.MULTILINE)
                assert m_fl and (int(m_fl.group(1), 8) & 0o2000000), (
                    f"fail_partial did not restore FD_CLOEXEC on PTY fd {fd_name}: {fi}"
                )
        # Immediately run a SECOND consecutive exec-fail rollback while the 5s grace_timer from rollback #1
        # is STILL pending! Measure full wall time from BEFORE rollback #1 through full post-rollback #2
        # recovery (both clients reattached, same PID/inode, gen=0)!
        env.run("restart-server", tamper_bin)
        both_ok2 = False
        for _ in range(150):
            env.drain_clients(0.02)
            lc = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
            if lc.returncode == 0 and f"{c1.pid}:ef1" in lc.stdout and f"{c2.pid}:ef2" in lc.stdout:
                both_ok2 = True
                break
            time.sleep(0.02)
        assert both_ok2, "Second consecutive exec-fail rollback while grace_timer pending failed!"
        # Old server MUST still be the exact same PID, same exe inode, gen STILL 0!
        assert env.server_pid() == spid
        assert os.stat(f"/proc/{spid}/exe").st_ino == ino_orig
        assert env.generation() == 0, f"Expected gen=0 after 2x exec-fail rollback, got {env.generation()}"
        dt_rb2 = time.monotonic() - t_rb1_start
        assert dt_rb2 < 4.5, f"Full 2x rollback recovery ({dt_rb2:.3f}s) exceeded 5s grace_timer!"

        # Subtest B: Quiesced probe-failure rollback under active streaming -> 0 lost bytes + subsequent upgrade succeeds!
        env.run("set-option", "-g", "history-limit", "10000")
        env.run("new-window", "-t", "ef1", "-n", "stream",
                f"{producer_bin} --mode ascii --tag RB --lines 4000 --rate-mib 0.8 --hold 60")
        time.sleep(0.15)
        r_bad = env.run("restart-server", "/bin/true", check=False)
        assert r_bad.returncode != 0
        assert env.server_pid() == spid and env.generation() == 0
        cap_rb = wait_for_text(env, "ef1:stream", "DONE_RB COUNT=4000", timeout=20.0, history=True)
        pat_rb = re.compile(r"^(RB SEQ=(\d{10}) .+) CHK=([0-9a-f]{8})$", re.MULTILINE)
        m_rb = list(pat_rb.finditer(cap_rb))
        assert len(m_rb) == 4000, f"Probe-fail rollback lost lines: {len(m_rb)}/4000"
        for idx, m in enumerate(m_rb):
            assert int(m.group(2)) == idx
            assert m.group(3) == f"{fnv1a32(m.group(1).encode('utf-8')):08x}"

        # Subsequent real upgrade MUST still succeed cleanly (gen=1)!
        env.run("restart-server")
        assert env.wait_server()
        assert env.generation() == 1

        # Subtest C: Untrusted replacement socket MUST NOT see client's secret instance_id (wire sends 0!),
        # and echoing a forged MSG_RESTART_ACK (or fake MSG_READY) MUST abort with ZERO FDs/environ leaked!
        fake_sock = os.path.join(env.td, "fake.sock")
        srv = pysock.socket(pysock.AF_UNIX, pysock.SOCK_STREAM)
        srv.bind(fake_sock)
        srv.listen(4)
        received_types = []
        received_fds = []
        sent_inst_ids = []
        sent_gens = []
        sent_flags = []

        def fake_server():
            try:
                srv.settimeout(5.0)
                conn, _ = srv.accept()
                conn.settimeout(1.5)
                data, ancdata, _, _ = conn.recvmsg(4096, pysock.CMSG_SPACE(16))
                for cmsg_level, cmsg_type, cmsg_data in ancdata:
                    if cmsg_level == pysock.SOL_SOCKET and cmsg_type == pysock.SCM_RIGHTS:
                        received_fds.append(len(cmsg_data))
                off = 0
                while off + 16 <= len(data):
                    mtype, mlen = struct.unpack_from("<IH", data, off)
                    received_types.append(mtype)
                    if mtype == 113 and mlen >= 32:
                        inst_wire, gen_wire, fl_wire = struct.unpack_from("<QII", data, off + 16)
                        sent_inst_ids.append(inst_wire)
                        sent_gens.append(gen_wire)
                        sent_flags.append(fl_wire)
                    if mlen < 16:
                        break
                    off += mlen
                # Even if an impostor echoes back what it saw in a forged MSG_RESTART_ACK (type=220)
                # followed immediately by real MSG_READY (type=207) in the same packet, the client MUST abort
                # on the forged ACK as a terminal state and leak ZERO FDs/commands!
                forged_ack = struct.pack("<IHHIIQII", 220, 32, 0, 8, 0,
                                         sent_inst_ids[0] if sent_inst_ids else 0, 2, 0)
                forged_ready = struct.pack("<IHHII", 207, 16, 0, 8, 0)
                conn.sendall(forged_ack + forged_ready)
                try:
                    more, anc2, _, _ = conn.recvmsg(4096, pysock.CMSG_SPACE(16))
                    for cmsg_level, cmsg_type, cmsg_data in anc2:
                        if cmsg_level == pysock.SOL_SOCKET and cmsg_type == pysock.SCM_RIGHTS:
                            received_fds.append(len(cmsg_data))
                    off = 0
                    while off + 16 <= len(more):
                        mtype, mlen = struct.unpack_from("<IH", more, off)
                        received_types.append(mtype)
                        if mlen < 16:
                            break
                        off += mlen
                except (TimeoutError, pysock.timeout, OSError):
                    pass
                conn.close()
            finally:
                srv.close()

        th = threading.Thread(target=fake_server, daemon=True)
        th.start()
        e_fake = dict(os.environ, TMUX_RESTART_EXPECT=f"1122334455667788:2:{os.getuid()}",
                      TMUX_RESTART_REATTACH_MS="1500")
        r_fake = subprocess.run([tmux_bin, "-N", "-S", fake_sock, "attach-session", "-t", "$0"],
                                capture_output=True, text=True, env=e_fake, timeout=5)
        th.join(timeout=5)
        assert r_fake.returncode != 0 and "instance mismatch" in r_fake.stderr, (
            f"Client accepted forged ACK from impostor! rc={r_fake.returncode} err={r_fake.stderr!r}"
        )
        assert sent_inst_ids == [0], f"Client leaked secret instance_id on the wire before ACK! {sent_inst_ids}"
        assert sent_gens == [2] and sent_flags == [1], (
            f"Unexpected MSG_IDENTIFY_RESTART_EXPECT gen/flags: gens={sent_gens} flags={sent_flags}"
        )
        assert not received_fds, f"Client leaked stdin/stdout FDs BEFORE instance ACK! fds={received_fds}"
        assert received_types == [111, 113], (
            f"Unexpected pre-ACK ordered messages sent to unverified server: {received_types}"
        )

        # Subtest C2: Isolated endpoints —
        # (a) 7 malformed/overflow/missing-UID TMUX_RESTART_EXPECT values against dedicated fake_mal.sock,
        #     synchronously draining non-blocking accept() after every client exit -> strictly 0 connections;
        # (b) wrong peer UID against its own dedicated fake_uid.sock -> strictly 1 connection with clean ("eof", 0, 0)!
        fake_mal = os.path.join(env.td, "fake_mal.sock")
        srv_mal = pysock.socket(pysock.AF_UNIX, pysock.SOCK_STREAM)
        srv_mal.bind(fake_mal)
        srv_mal.listen(16)
        srv_mal.setblocking(False)
        mal_accepted = 0
        try:
            bad_expects = (
                "badformat",
                "1122334455667788:2:baduid",
                "0:2:1000",
                " 1122334455667788:2:1000",
                "+1122334455667788:2:1000",
                "1122334455667788:2:4294967296",
                "1122334455667788:2",
            )
            for bad_val in bad_expects:
                r_mal = subprocess.run([tmux_bin, "-N", "-S", fake_mal, "attach-session", "-t", "$0"],
                                       capture_output=True, text=True,
                                       env=dict(os.environ, TMUX_RESTART_EXPECT=bad_val), timeout=5)
                assert r_mal.returncode != 0 and "invalid TMUX_RESTART_EXPECT" in r_mal.stderr, (
                    f"Malformed TMUX_RESTART_EXPECT={bad_val!r} did not fail fast: rc={r_mal.returncode} err={r_mal.stderr!r}"
                )
                while True:
                    try:
                        c_m, _ = srv_mal.accept()
                        mal_accepted += 1
                        c_m.close()
                    except BlockingIOError:
                        break
        finally:
            srv_mal.close()
        assert mal_accepted == 0, f"Malformed TMUX_RESTART_EXPECT accepted {mal_accepted} connections!"

        fake_uid = os.path.join(env.td, "fake_uid.sock")
        srv_uid = pysock.socket(pysock.AF_UNIX, pysock.SOCK_STREAM)
        srv_uid.bind(fake_uid)
        srv_uid.listen(4)
        uid_events = []

        def fake_uid_server():
            try:
                srv_uid.settimeout(5.0)
                conn, _ = srv_uid.accept()
                conn.settimeout(1.5)
                try:
                    bdata, anc, _, _ = conn.recvmsg(4096, pysock.CMSG_SPACE(16))
                    kind = "eof" if len(bdata) == 0 and len(anc) == 0 else "data"
                    uid_events.append((kind, len(bdata), len(anc)))
                except (TimeoutError, pysock.timeout):
                    uid_events.append(("timeout", -1, -1))
                except OSError as exc:
                    uid_events.append(("oserror", exc.errno or -1, -1))
                conn.close()
            finally:
                srv_uid.close()

        th_uid = threading.Thread(target=fake_uid_server, daemon=True)
        th_uid.start()
        r_uid2 = subprocess.run(
            [tmux_bin, "-N", "-S", fake_uid, "attach-session", "-t", "$0"],
            capture_output=True, text=True,
            env=dict(os.environ, TMUX_RESTART_EXPECT=f"1122334455667788:2:{os.getuid() + 12345}"),
            timeout=5,
        )
        th_uid.join(timeout=5)
        assert r_uid2.returncode != 0 and "peer UID mismatch" in r_uid2.stderr, (
            f"Peer UID mismatch failed unexpectedly: rc={r_uid2.returncode} err={r_uid2.stderr!r}"
        )
        assert uid_events == [("eof", 0, 0)], f"Client did not close with clean 0-byte/0-FD EOF on peer UID mismatch! {uid_events}"

        # Subtest C3: Handshake MSG_EXIT (type=203) followed by matching MSG_RESTART_ACK (type=220)
        # in the SAME read batch MUST be terminal (client exits with retval=42 and sends 0 follow-up messages/FDs)!
        fake_sock3 = os.path.join(env.td, "fake3.sock")
        srv3 = pysock.socket(pysock.AF_UNIX, pysock.SOCK_STREAM)
        srv3.bind(fake_sock3)
        srv3.listen(4)
        c3_after = []

        def fake_server3():
            try:
                srv3.settimeout(5.0)
                conn, _ = srv3.accept()
                conn.settimeout(1.5)
                conn.recvmsg(4096, pysock.CMSG_SPACE(16))
                # MSG_EXIT (203) with 4-byte retval=42 + matching MSG_RESTART_ACK (220) in one write!
                msg_exit = struct.pack("<IHHIIi", 203, 20, 0, 8, 0, 42)
                valid_ack = struct.pack("<IHHIIQII", 220, 32, 0, 8, 0, 0x1122334455667788, 2, 0)
                conn.sendall(msg_exit + valid_ack)
                b2, anc2, _, _ = conn.recvmsg(4096, pysock.CMSG_SPACE(16))
                c3_after.append((len(b2), len(anc2)))
                conn.close()
            finally:
                srv3.close()

        th3 = threading.Thread(target=fake_server3, daemon=True)
        th3.start()
        r_c3 = subprocess.run(
            [tmux_bin, "-N", "-S", fake_sock3, "attach-session", "-t", "$0"],
            capture_output=True, text=True,
            env=dict(os.environ, TMUX_RESTART_EXPECT=f"1122334455667788:2:{os.getuid()}",
                     TMUX_RESTART_REATTACH_MS="1500"),
            timeout=5,
        )
        th3.join(timeout=5)
        assert r_c3.returncode == 42, f"Expected rc=42 from handshake MSG_EXIT, got rc={r_c3.returncode} err={r_c3.stderr!r}"
        assert c3_after == [(0, 0)], f"Client sent post-MSG_EXIT messages/FDs on same-batch ACK! {c3_after}"

        # Subtest D: Group-writable target binary MUST NOT be exec'd by client_open_trusted_target,
        # AND client c1 MUST actually reattach on its trusted local binary!
        gw_bin = os.path.join(env.td, "tmux_gw")
        shutil.copy2(tmux_bin, gw_bin)
        os.chmod(gw_bin, 0o775)  # S_IWGRP set!
        ino_gw = os.stat(gw_bin).st_ino
        env.run("restart-server", gw_bin)
        assert env.wait_server()
        assert os.stat(f"/proc/{spid}/exe").st_ino == ino_gw
        c1_reattached_gw = False
        for _ in range(150):
            env.drain_clients(0.02)
            lc = env.run("list-clients", "-F", "#{client_pid}", check=False)
            if lc.returncode == 0 and str(c1.pid) in lc.stdout:
                c1_reattached_gw = True
                break
            time.sleep(0.02)
        assert c1_reattached_gw, "Client c1 failed to reattach on trusted fallback binary!"
        assert os.stat(f"/proc/{c1.pid}/exe").st_ino != ino_gw, (
            "Client exec'd group-writable target binary!"
        )

        # Subtest E: SIGTERM during observed COMMITTED client drain (direct -D server child wait status == 0)!
        td_sig = tempfile.mkdtemp(prefix="tmux-lu-f17sig-")
        sock_sig = os.path.join(td_sig, "sock")
        conf_sig = os.path.join(td_sig, "sig.conf")
        with open(conf_sig, "w") as f:
            f.write("set-option -s exit-empty off\nnew-session -d -s sig 'sleep 60'\n")
        p_srv = subprocess.Popen(
            [tmux_bin, "-D", "-f", conf_sig, "-S", sock_sig],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        m_sig = None
        c_sig = None
        try:
            # Wait for -D server to accept commands
            ready_sig = False
            for _ in range(100):
                if subprocess.run([tmux_bin, "-S", sock_sig, "has-session", "-t", "sig"],
                                  capture_output=True, timeout=2).returncode == 0:
                    ready_sig = True
                    break
                time.sleep(0.03)
            assert ready_sig, "-D server failed to start"
            m_sig, s_sig = pty.openpty()
            e_csig = dict(os.environ, TERM="xterm-256color", TMUX_RESTART_REATTACH_MS="500")
            e_csig.pop("TMUX", None)
            c_sig = subprocess.Popen([tmux_bin, "-S", sock_sig, "attach-session", "-t", "sig"],
                                     stdin=s_sig, stdout=s_sig, stderr=s_sig,
                                     env=e_csig, close_fds=True)
            os.close(s_sig)
            # Wait until c_sig is genuinely attached!
            csig_att = False
            for _ in range(100):
                while select.select([m_sig], [], [], 0.01)[0]:
                    try:
                        os.read(m_sig, 65536)
                    except OSError:
                        break
                r_lc = subprocess.run([tmux_bin, "-S", sock_sig, "list-clients", "-F", "#{client_pid}"],
                                      capture_output=True, text=True, timeout=2)
                if r_lc.returncode == 0 and str(c_sig.pid) in r_lc.stdout:
                    csig_att = True
                    break
                time.sleep(0.02)
            assert csig_att, f"c_sig did not attach to -D server! poll={c_sig.poll()}"
            # SIGSTOP client so restart-server enters COMMITTED drain waiting 2s for c_sig.
            # Waiting for p_rst to exit 0 guarantees the server has ALREADY committed and entered
            # COMMITTED client drain (p_rst receives MSG_EXIT(0) inside server_restart_commit)!
            os.kill(c_sig.pid, signal.SIGSTOP)
            p_rst = subprocess.Popen([tmux_bin, "-S", sock_sig, "restart-server"],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            _, rst_err = p_rst.communicate(timeout=5)
            assert p_rst.returncode == 0, f"restart-server failed before drain: rc={p_rst.returncode} err={rst_err!r}"
            assert p_srv.poll() is None, "Server exited before SIGTERM!"
            # Confirm server is actively held in COMMITTED drain (accept paused -> list-sessions blocks)!
            drain_blocked = False
            try:
                subprocess.run([tmux_bin, "-S", sock_sig, "list-sessions"],
                               capture_output=True, timeout=0.2)
            except subprocess.TimeoutExpired:
                drain_blocked = True
            assert drain_blocked, "Server was not paused in COMMITTED drain after restart-server committed!"
            # Deliver SIGTERM to foreground -D server while in observed COMMITTED drain!
            os.kill(p_srv.pid, signal.SIGTERM)
            rc_srv = p_srv.wait(timeout=5)
            assert rc_srv == 0, f"Server did not exit cleanly (rc=0) on SIGTERM during drain: rc={rc_srv}"
            os.kill(c_sig.pid, signal.SIGCONT)
            c_sig.kill()
            c_sig.wait(timeout=5)
        finally:
            if c_sig is not None and c_sig.poll() is None:
                try:
                    os.kill(c_sig.pid, signal.SIGCONT)
                except OSError:
                    pass
                c_sig.kill()
                c_sig.wait(timeout=3)
            if m_sig is not None:
                try:
                    os.close(m_sig)
                except OSError:
                    pass
            if p_srv.poll() is None:
                p_srv.kill()
                p_srv.wait(timeout=3)
            shutil.rmtree(td_sig, ignore_errors=True)

        return {
            "exec_fail_rollback_2x_ok": True,
            "rollback_1_to_2_total_s": round(dt_rb2, 3),
            "fail_partial_cloexec_restored": True,
            "probe_fail_rollback_lines": 4000,
            "fake_server_blind_zero_fd_leak": True,
            "malformed_expect_zero_conn": True,
            "uid_mismatch_clean_eof_zero_bytes": True,
            "handshake_msg_exit_terminal": True,
            "group_writable_rejected_reattached": True,
            "sigterm_during_observed_drain_rc": 0,
        }
    finally:
        env.close()


# =========================================================================
# Upgrade-Process Stress & Performance Benchmarks (S01 - S05)
# =========================================================================

def run_live_fire_stress(tmux_bin, producer_bin, mode, total_rate_mib, panes, upgrades):
    """S01 helper: live-fire high-throughput flood with N consecutive upgrades + active-boundary + checksum."""
    env = TmuxEnv(tmux_bin, f"tmux-lu-s01-{mode}-")
    try:
        per_pane_rate = total_rate_mib / panes
        # Calibrate verified panes so they stay actively streaming across ALL 5 upgrades (~5-7s)
        verify_rate = 0.55 if mode == "ascii" else 0.70
        lines_verify = 30000 if mode == "ascii" else 16000
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "lf", "-x", "160", "-y", "40",
                "sleep 120")
        env.run("set-option", "-g", "history-limit", "50000")

        pane_targets = []
        prog_files = []
        for i in range(panes):
            wname = f"p{i}"
            if i < 3:
                pf = os.path.join(env.td, f"prog_{i}.txt")
                prog_files.append(pf)
                cmd = (f"{producer_bin} --mode {mode} --tag V{i} "
                       f"--lines {lines_verify} --rate-mib {verify_rate:.2f} "
                       f"--progress-file {pf} --hold 120")
            else:
                cmd = (f"{producer_bin} --mode {mode} --tag F{i} "
                       f"--duration 10.0 --rate-mib {per_pane_rate:.2f} --hold 120")
            env.run("new-window", "-t", "lf", "-n", wname, cmd)
            pane_targets.append(f"lf:{wname}")

        # Wait until all 3 verified producers have started writing
        for pf in prog_files:
            for _ in range(100):
                if os.path.exists(pf) and int(open(pf).read().strip() or "0") > 100:
                    break
                time.sleep(0.02)

        spid0 = env.server_pid()
        ppids0 = env.run("list-panes", "-a", "-F", "#{pane_id}:#{pane_pid}").stdout
        rss0 = env.rss_mib(spid0)

        latencies = []
        active_crossings = 0
        for u in range(upgrades):
            seqs_before = [int(open(pf).read().strip() or "0") for pf in prog_files]
            t0 = time.monotonic()
            env.run("restart-server")
            assert env.wait_server(timeout=20.0), f"Server lost on upgrade {u}"
            dt_ms = (time.monotonic() - t0) * 1000.0
            latencies.append(dt_ms)
            assert env.server_pid() == spid0
            assert env.generation() == u + 1
            time.sleep(0.35)
            seqs_after = [int(open(pf).read().strip() or "0") for pf in prog_files]
            for sb, sa in zip(seqs_before, seqs_after):
                if 0 < sb < lines_verify and sa > sb:
                    active_crossings += 1

        assert active_crossings >= 3, (
            f"{mode}: expected verified producers actively writing across upgrades, got {active_crossings}"
        )

        # Wait for the 3 verified panes to finish writing all lines & verify exact-once + full-line checksum!
        for i in range(3):
            out = wait_for_text(env, pane_targets[i], f"DONE_V{i} COUNT={lines_verify}",
                                timeout=35.0, history=True)
            pat = re.compile(rf"^(V{i} SEQ=(\d{{10}}) .+) CHK=([0-9a-f]{{8}})$", re.MULTILINE)
            matches = list(pat.finditer(out))
            assert len(matches) == lines_verify, (
                f"{mode} V{i}: expected {lines_verify} lines, got {len(matches)}"
            )
            for idx, m in enumerate(matches):
                val = int(m.group(2))
                if idx != val:
                    raise AssertionError(
                        f"{mode} V{i}: exact-once order break at idx={idx}, got SEQ={val}")
                want_chk = f"{fnv1a32(m.group(1).encode('utf-8')):08x}"
                if m.group(3) != want_chk:
                    raise AssertionError(
                        f"{mode} V{i}: full-line payload corruption at idx={idx}: got {m.group(3)} != {want_chk}")

        ppids1 = env.run("list-panes", "-a", "-F", "#{pane_id}:#{pane_pid}").stdout
        assert ppids0 == ppids1, "Producer PIDs changed during live-fire upgrades!"
        rss1 = env.rss_mib(spid0)
        configured_rate = round(3 * round(verify_rate, 2) + (panes - 3) * round(per_pane_rate, 2), 2)
        return {
            "mode": mode,
            "panes": panes,
            "configured_rate_mib_s": configured_rate,
            "upgrades": upgrades,
            "verified_panes": 3,
            "verified_lines_per_pane": lines_verify,
            "active_boundary_crossings": active_crossings,
            "exact_once_errors": 0,
            "checksum_errors": 0,
            "pause_ms_p50": round(statistics.median(latencies), 1),
            "pause_ms_max": round(max(latencies), 1),
            "rss_before_mib": round(rss0, 1),
            "rss_after_mib": round(rss1, 1),
        }
    finally:
        env.close()


def test_s01_live_fire_ascii_and_rich(tmux_bin, producer_bin):
    """S01: 64 MiB/s x 15 panes live-fire exact-once + per-line checksum (ASCII + Rich)."""
    r_ascii = run_live_fire_stress(tmux_bin, producer_bin, "ascii", 64.0, 15, 5)
    r_rich = run_live_fire_stress(tmux_bin, producer_bin, "rich", 32.0, 15, 5)
    return {"ascii": r_ascii, "rich": r_rich}


def test_s02_heavy_history_200k_rows(tmux_bin, producer_bin):
    """S02: 40 panes x 200,000+ rich rows scale benchmark (pause latency + real peak RSS + multi-pane diff)."""
    env = TmuxEnv(tmux_bin, "tmux-lu-s02-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "heavy", "-x", "160", "-y", "40",
                "sleep 180")
        env.run("set-option", "-g", "history-limit", "70000")

        for i in range(40):
            nlines = 60000 if i < 2 else 2200
            cmd = f"{producer_bin} --mode rich --tag H{i} --lines {nlines} --hold 180"
            env.run("new-window", "-t", "heavy", "-n", f"w{i}", cmd)

        wait_for_text(env, "heavy:w0", "DONE_H0 COUNT=60000", timeout=60.0)
        wait_for_text(env, "heavy:w1", "DONE_H1 COUNT=60000", timeout=60.0)
        wait_for_text(env, "heavy:w39", "DONE_H39 COUNT=2200", timeout=60.0)
        time.sleep(0.5)

        spid = env.server_pid()
        rss_before = env.rss_mib(spid)
        total_hist = sum(int(x) for x in env.run("list-panes", "-a", "-F", "#{history_size}").stdout.splitlines())
        sample_wins = ["w0", "w1", "w10", "w25", "w39"]
        caps_before = {
            w: env.run("capture-pane", "-t", f"heavy:{w}", "-e", "-p", "-S", "-").stdout
            for w in sample_wins
        }

        sampler = PeakRssSampler(spid)
        sampler.start()
        t0 = time.monotonic()
        env.run("restart-server")
        assert env.wait_server(timeout=30.0)
        dt_ms = (time.monotonic() - t0) * 1000.0
        sampler.stop()

        assert env.server_pid() == spid
        assert env.generation() == 1
        rss_after = env.rss_mib(spid)
        total_hist_after = sum(int(x) for x in env.run("list-panes", "-a", "-F", "#{history_size}").stdout.splitlines())
        assert total_hist == total_hist_after, f"History count mismatch: {total_hist} vs {total_hist_after}"

        for w in sample_wins:
            ca = env.run("capture-pane", "-t", f"heavy:{w}", "-e", "-p", "-S", "-").stdout
            assert caps_before[w] == ca, f"Rich pane {w} diff mismatch!"

        return {
            "panes": 41,
            "total_history_rows": total_hist,
            "pause_ms": round(dt_ms, 1),
            "rss_before_mib": round(rss_before, 1),
            "rss_peak_server_mib": round(sampler.peak_server_mib, 1),
            "rss_peak_total_mib": round(sampler.peak_total_mib, 1),
            "rss_after_mib": round(rss_after, 1),
            "byte_exact_panes_checked": len(sample_wins),
        }
    finally:
        env.close()


def test_s03_rapid_25x_upgrade_storm(tmux_bin, _prod):
    """S03: 25 consecutive back-to-back upgrades alternating bin A <-> bin B with 4 attached clients + gen & inode."""
    env = TmuxEnv(tmux_bin, "tmux-lu-s03-")
    try:
        bin_a = os.path.join(env.td, "tmux-a")
        bin_b = os.path.join(env.td, "tmux-b")
        shutil.copy2(tmux_bin, bin_a)
        shutil.copy2(tmux_bin, bin_b)
        ino_a = os.stat(bin_a).st_ino
        ino_b = os.stat(bin_b).st_ino
        assert ino_a != ino_b
        env.bin = bin_a
        ACTIVE_SOCKS.append((bin_a, env.sock))

        env.run("-f", "/dev/null", "new-session", "-d", "-s", "st0", "-x", "100", "-y", "30",
                "sh -c 'seq 1 2000; sleep 180'")
        env.run("new-session", "-d", "-s", "st1", "-x", "100", "-y", "30",
                "sh -c 'seq 1 2000; sleep 180'")
        for _ in range(3):
            env.run("split-window", "-t", "st0:0", "sleep 180")
            env.run("split-window", "-t", "st1:0", "sleep 180")

        cs = []
        for idx in range(4):
            c, _ = env.spawn_client(["attach-session", "-t", f"st{idx % 2}"], binpath=bin_a)
            cs.append(c)
        time.sleep(0.5)
        env.drain_clients()

        spid = env.server_pid()
        fd0 = env.fd_count(spid)
        rss0 = env.rss_mib(spid)
        latencies = []

        for step in range(25):
            target = bin_b if (step % 2 == 0) else bin_a
            want_ino = ino_b if (step % 2 == 0) else ino_a
            t0 = time.monotonic()
            env.run("restart-server", target, binpath=target)
            ok = False
            for _ in range(200):
                env.drain_clients(0.01)
                r = subprocess.run([target, "-S", env.sock, "list-clients", "-F", "#{client_pid}"],
                                   capture_output=True, text=True, timeout=5)
                if r.returncode == 0 and len([x for x in r.stdout.splitlines() if x]) == 4:
                    ok = True
                    break
                time.sleep(0.01)
            dt_ms = (time.monotonic() - t0) * 1000.0
            assert ok, f"Clients failed to reattach on storm iteration {step}"
            assert env.server_pid(binpath=target) == spid
            assert env.generation(binpath=target) == step + 1
            assert os.stat(os.readlink(f"/proc/{spid}/exe")).st_ino == want_ino
            latencies.append(dt_ms)

        fd25 = env.fd_count(spid)
        rss25 = env.rss_mib(spid)
        assert fd25 <= fd0 + 1, f"FD leak across 25x storm: {fd0} -> {fd25}"
        for c in cs:
            assert c.poll() is None, "Attached client died during 25x storm"
        latencies_sorted = sorted(latencies)
        p95 = latencies_sorted[int(0.95 * (len(latencies_sorted) - 1))]
        return {
            "iterations": 25,
            "gen": 25,
            "attached_clients": 4,
            "min_ms": round(min(latencies), 1),
            "p50_ms": round(statistics.median(latencies), 1),
            "p95_ms": round(p95, 1),
            "max_ms": round(max(latencies), 1),
            "fds_before": fd0,
            "fds_after": fd25,
            "rss_before_mib": round(rss0, 1),
            "rss_after_mib": round(rss25, 1),
        }
    finally:
        env.close()


def test_s04_16_client_reattach_storm(tmux_bin, _prod):
    """S04: 16 simultaneous interactive PTY clients auto-reattaching across 4 sessions."""
    env = TmuxEnv(tmux_bin, "tmux-lu-s04-")
    try:
        for s in range(4):
            env.run("-f", "/dev/null", "new-session", "-d", "-s", f"cs{s}",
                    "-x", "100", "-y", "30", "sleep 120")
        cs = []
        for i in range(16):
            c, _ = env.spawn_client(["attach-session", "-t", f"cs{i % 4}"])
            cs.append((c, f"cs{i % 4}"))
        time.sleep(0.8)
        env.drain_clients()
        assert len(env.run("list-clients").stdout.splitlines()) == 16

        spid = env.server_pid()
        t0 = time.monotonic()
        env.run("restart-server")

        ok = False
        for _ in range(300):
            env.drain_clients(0.01)
            r = env.run("list-clients", "-F", "#{client_pid}:#{session_name}", check=False)
            if r.returncode == 0 and len([x for x in r.stdout.splitlines() if x]) == 16:
                ok = True
                break
            time.sleep(0.01)
        dt_ms = (time.monotonic() - t0) * 1000.0
        assert ok, "Not all 16 clients reattached!"
        assert env.server_pid() == spid
        assert env.generation() == 1
        got = set(env.run("list-clients", "-F", "#{client_pid}:#{session_name}").stdout.splitlines())
        for c, sname in cs:
            assert c.poll() is None
            assert f"{c.pid}:{sname}" in got
        return {"clients": 16, "total_reattach_ms": round(dt_ms, 1)}
    finally:
        env.close()


def test_s05_concurrent_resize_and_huge_kill_chaos(tmux_bin, producer_bin):
    """S05: Debounced resize + kernel TIOCSWINSZ sync + killing 50k-row pane right before restart."""
    env = TmuxEnv(tmux_bin, "tmux-lu-s05-")
    try:
        env.run("-f", "/dev/null", "new-session", "-d", "-s", "chaos", "-x", "160", "-y", "40",
                f"sh -c '{producer_bin} --mode rich --tag BIG1 --lines 50000; exec sh'")
        env.run("set-option", "-g", "history-limit", "60000")
        env.run("split-window", "-h", "-t", "chaos:0",
                f"{producer_bin} --mode rich --tag BIG2 --lines 50000 --hold 120")
        env.run("new-window", "-t", "chaos", "-n", "tokill",
                f"{producer_bin} --mode rich --tag KILLME --lines 50000 --hold 120")
        wait_for_text(env, "chaos:0.0", "DONE_BIG1 COUNT=50000", timeout=40.0)
        wait_for_text(env, "chaos:0.1", "DONE_BIG2 COUNT=50000", timeout=40.0)
        wait_for_text(env, "chaos:tokill", "DONE_KILLME COUNT=50000", timeout=40.0)

        spid = env.server_pid()
        env.run("resize-pane", "-t", "chaos:0.0", "-L", "15")
        env.run("resize-pane", "-t", "chaos:0.0", "-L", "10")
        env.run("kill-window", "-t", "chaos:tokill")
        t0 = time.monotonic()
        env.run("restart-server")
        assert env.wait_server(timeout=20.0)
        dt_ms = (time.monotonic() - t0) * 1000.0

        assert env.server_pid() == spid
        assert env.generation() == 1
        dims = env.run("list-panes", "-t", "chaos:0", "-F", "#{pane_width}x#{pane_height}").stdout.splitlines()
        assert dims == ["55x40", "104x40"], f"Debounced resize dims mismatch: got {dims}"
        w0 = 55

        # Verify the kernel PTY winsize of the surviving shell inside pane 0 matches w0!
        env.run("send-keys", "-t", "chaos:0.0", "printf 'KSIZE=%s\\n' \"$(stty size)\"", "Enter")
        m = None
        out = ""
        for _ in range(100):
            out = env.run("capture-pane", "-t", "chaos:0.0", "-p").stdout
            m = re.search(r"^KSIZE=(\d+)\s+(\d+)$", out, re.MULTILINE)
            if m is not None:
                break
            time.sleep(0.05)
        assert m is not None, f"Could not read stty size: {out!r}"
        kcols = int(m.group(2))
        assert kcols == w0, f"Kernel PTY cols ({kcols}) != restored pane width ({w0})!"
        return {"pause_ms": round(dt_ms, 1), "dims_after": dims, "kernel_cols": kcols}
    finally:
        env.close()


TESTS = [
    ("F01", test_f01_default_noarg_atomic_replace),
    ("F02", test_f02_trigger_from_inside_attached_client),
    ("F03", test_f03_complex_topology_zoom_float_dead_hooks),
    ("F04", test_f04_rich_parser_bce_osc8_osc66_sixel),
    ("F05", test_f05_policy_pipe_pane_and_jobs),
    ("F06", test_f06_preflight_rollback_and_corrupt_wire),
    ("F07", test_f07_concurrent_child_exit_sigchld),
    ("F08", test_f08_client_matrix_and_grace),
    ("F09", test_f09_zero_fd_leak_10x),
    ("F10", test_f10_cross_io_modes),
    ("F11", test_f11_bidirectional_pty_backpressure_and_ordering),
    ("F12", test_f12_env_hygiene_inpt_osc_and_dead_empty_ictx),
    ("F13", test_f13_multi_destroy_unattached_and_key_bindings),
    ("F14", test_f14_wait_for_job_closed_and_unrelated_cli),
    ("F15", test_f15_images_limit_kitty_and_instance_check),
    ("F16", test_f16_live_fire_all_three_io_modes),
    ("F17", test_f17_exec_fail_rollback_and_client_trust),
    ("S01", test_s01_live_fire_ascii_and_rich),
    ("S02", test_s02_heavy_history_200k_rows),
    ("S03", test_s03_rapid_25x_upgrade_storm),
    ("S04", test_s04_16_client_reattach_storm),
    ("S05", test_s05_concurrent_resize_and_huge_kill_chaos),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tmux", required=True)
    ap.add_argument("--producer", required=True)
    ap.add_argument("--only", default="", help="Comma-separated test IDs")
    ap.add_argument("--out-json", default="")
    ap.add_argument("--san-log-dir", default="", help="Optional sanitizer log directory to inventory into JSON")
    args = ap.parse_args()

    valid_ids = {tid for tid, _ in TESTS}
    only = set(x.strip() for x in args.only.split(",") if x.strip())
    if only:
        unknown = sorted(only - valid_ids)
        if unknown:
            print(f"ERROR: unknown test IDs in --only: {unknown}", file=sys.stderr)
            sys.exit(2)

    results = {}
    failed = []

    for tid, fn in TESTS:
        if only and tid not in only:
            continue
        t0 = time.monotonic()
        try:
            detail = fn(args.tmux, args.producer)
            dt = time.monotonic() - t0
            results[tid] = {"status": "PASS", "elapsed_s": round(dt, 2), "detail": detail}
            print(f"[PASS] {tid} ({dt:.2f}s) {json.dumps(detail)}")
            sys.stdout.flush()
        except Exception as e:
            dt = time.monotonic() - t0
            results[tid] = {"status": "FAIL", "elapsed_s": round(dt, 2), "error": str(e)}
            failed.append(tid)
            print(f"[FAIL] {tid} ({dt:.2f}s): {e}")
            sys.stdout.flush()

    if not results:
        print("ERROR: 0 tests executed!", file=sys.stderr)
        sys.exit(2)

    if args.san_log_dir:
        if not os.path.isdir(args.san_log_dir):
            results["_sanitizer_inventory"] = {
                "log_dir": args.san_log_dir,
                "dir_exists": False,
                "log_files": [],
                "log_count": -1,
            }
            print(f"ERROR: Sanitizer log directory does not exist: {args.san_log_dir}", file=sys.stderr)
            failed.append("_sanitizer_inventory")
        else:
            san_files = sorted(os.listdir(args.san_log_dir))
            results["_sanitizer_inventory"] = {
                "log_dir": args.san_log_dir,
                "dir_exists": True,
                "log_files": san_files,
                "log_count": len(san_files),
            }
            if san_files:
                print(f"ERROR: Found {len(san_files)} sanitizer log files: {san_files}", file=sys.stderr)
                failed.append("_sanitizer_inventory")

    if args.out_json:
        with open(args.out_json, "w") as f:
            json.dump(results, f, indent=2)

    test_count = sum(1 for k in results if not k.startswith("_"))
    fail_count = sum(1 for k in failed if not k.startswith("_"))
    print(f"\nSUMMARY: {test_count - fail_count}/{test_count} PASS")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
