#!/usr/bin/env python3
"""High-concurrency torture test for pane-actor-v2 (ASan+UBSan+LSan & TSan)."""
import argparse
import glob
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time


FLOOD_SCRIPT = r"""
import os, sys, time
mode = sys.argv[1]
duration = float(sys.argv[2])
t_end = time.monotonic() + duration
fd = 1
i = 0
ascii_chunk = (b"ASCII_FLOOD_LINE_" + b"0123456789abcdef" * 4 + b"\n") * 64
rich_chunk = (
    b"\x1b[38;2;255;128;64;48;2;10;20;30;1m"
    b"\xe4\xb8\xad\xe6\x96\x87UTF8_\xf0\x9f\x9a\x80_"
    b"\x1b]8;id=l1;https://example.com/a\x07LINK\x1b]8;;\x07"
    b"\x1b[0m "
    b"\x1b]2;TITLE_RUN\x07\x1b]9;4;1;55\x07\x1b]7;file://h/tmp\x07"
    b"\x1b]133;A\x07\x1b]133;C;echo hi\x07"
    b"payload_line_rich_0123456789abcdef\n"
    b"\x1b]133;D;0\x07"
) * 8
barrier_seq = (
    b"\x1b[?2026hSYNC_FRAME_LINE\n\x1b[?2026l"
    b"\x1b]66;s=2;BIG\x07\n"
    b"\x1b[6n"
    b"\x1b[?1049hALT_SCREEN_CONTENT\x1b[?1049l"
    b"\x1b]104;\x07"
    b"\x07"
)
while time.monotonic() < t_end:
    try:
        if mode == "ascii":
            os.write(fd, ascii_chunk)
        elif mode == "rich":
            os.write(fd, rich_chunk)
            if (i & 31) == 0:
                os.write(fd, barrier_seq)
        else:
            os.write(fd, ascii_chunk[:2048])
            os.write(fd, rich_chunk[:1024])
            if (i & 15) == 0:
                os.write(fd, barrier_seq)
            if (i & 63) == 63:
                os.write(fd, b"\x1bcAFTER_RIS\n")
        i += 1
    except OSError:
        break
    if (i & 3) == 0:
        time.sleep(0.001)
try:
    os.write(fd, b"\nTORTURE_DONE_MARKER\n")
except OSError:
    pass
time.sleep(30)
"""


def run_tmux(tmux, sock, args, env, check=False, timeout=15):
    return subprocess.run(
        [tmux, "-S", sock, "-f", "/dev/null"] + args,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=check,
        timeout=timeout,
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tmux", required=True)
    ap.add_argument("--san-log-dir", required=True)
    ap.add_argument("--mode", choices=["asan", "tsan", "release"], default="asan")
    ap.add_argument("--duration", type=float, default=8.0)
    ap.add_argument("--panes", type=int, default=12)
    args = ap.parse_args()

    os.makedirs(args.san_log_dir, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix=f"pa2-torture-{args.mode}.")
    sock = os.path.join(tmp, "sock")
    flood_py = os.path.join(tmp, "flood.py")
    with open(flood_py, "w") as f:
        f.write(FLOOD_SCRIPT)

    env = os.environ.copy()
    env.pop("TMUX", None)
    env.pop("EDITOR", None)
    env.pop("VISUAL", None)
    log_prefix = os.path.join(args.san_log_dir, f"{args.mode}.log")
    if args.mode == "asan":
        env["ASAN_OPTIONS"] = (
            f"detect_leaks=1:halt_on_error=1:abort_on_error=0:exitcode=77:"
            f"log_path={log_prefix}"
        )
        env["UBSAN_OPTIONS"] = f"halt_on_error=1:print_stacktrace=1:log_path={log_prefix}"
    elif args.mode == "tsan":
        env["TSAN_OPTIONS"] = (
            f"halt_on_error=1:second_deadlock_stack=1:exitcode=77:"
            f"log_path={log_prefix}"
        )

    attached_proc = None
    master_fd = None
    try:
        # 1. Start session with history-limit 20000 to exercise radix history + P4 reflow
        r = run_tmux(args.tmux, sock, [
            "new-session", "-d", "-s", "t", "-x", "100", "-y", "30",
            sys.executable, flood_py, "mixed", str(args.duration)
        ], env, check=True)
        run_tmux(args.tmux, sock, ["set-option", "-g", "history-limit", "20000"], env, check=True)
        run_tmux(args.tmux, sock, ["set-option", "-g", "window-size", "manual"], env, check=True)

        # Attach a real PTY client so P1 Focused / P2 Visible / V-pool are heavily exercised!
        pid, master_fd = os.forkpty()
        if pid == 0:
            os.environ.update(env)
            os.environ["TERM"] = "xterm-256color"
            os.execl(args.tmux, args.tmux, "-S", sock, "-f", "/dev/null", "attach", "-t", "t")
        os.set_blocking(master_fd, False)
        attached_proc = pid

        # Drain attached PTY in background thread so client doesn't block
        stop_drain = threading.Event()
        def drain_pty():
            while not stop_drain.is_set():
                try:
                    data = os.read(master_fd, 65536)
                    if not data:
                        break
                except BlockingIOError:
                    time.sleep(0.01)
                except OSError:
                    break
        t_drain = threading.Thread(target=drain_pty, daemon=True)
        t_drain.start()

        # 2. Spawn remaining panes across 4 windows (mixed ASCII, rich, barrier)
        modes = ["ascii", "rich", "mixed"]
        for idx in range(1, args.panes):
            m = modes[idx % len(modes)]
            if idx % 3 == 0:
                run_tmux(args.tmux, sock, [
                    "new-window", "-d", "-t", "t:",
                    sys.executable, flood_py, m, str(args.duration)
                ], env, check=True)
            else:
                run_tmux(args.tmux, sock, [
                    "split-window", "-d", "-t", f"t:{idx // 3}",
                    sys.executable, flood_py, m, str(args.duration)
                ], env)

        # Wait briefly to build up >=4096 history lines so P4 async reflow triggers!
        time.sleep(min(1.5, args.duration * 0.25))

        # 3. Hammer concurrent barriers, resizes, visibility switches, copy-mode, pipe-pane, churn!
        t_end = time.monotonic() + args.duration
        step = 0
        pipe_out = os.path.join(tmp, "pipe.out")
        while time.monotonic() < t_end:
            win_idx = step % max(1, (args.panes + 2) // 3)
            run_tmux(args.tmux, sock, ["select-window", "-t", f"t:{win_idx}"], env)
            run_tmux(args.tmux, sock, ["capture-pane", "-p", "-S", "-200", "-t", f"t:{win_idx}.0"], env)
            run_tmux(args.tmux, sock, [
                "display-message", "-p", "-t", f"t:{win_idx}.0",
                "#{history_size}|#{history_limit}|#{pane_tabs}|#{cursor_x},#{cursor_y}|#{cursor_character}|#{pane_private_modes}|#{pane_pb_progress}|#{alternate_on}|#{history_generation}"
            ], env)
            # Rapid width resize triggers 48ms debounce + cooperative cancel + P4 reflow!
            w = 70 + (step % 5) * 12
            h = 22 + (step % 3) * 4
            run_tmux(args.tmux, sock, ["resize-window", "-t", f"t:{win_idx}", "-x", str(w), "-y", str(h)], env)
            if step % 3 == 0:
                run_tmux(args.tmux, sock, ["copy-mode", "-t", f"t:{win_idx}.0"], env)
                run_tmux(args.tmux, sock, ["resize-window", "-t", f"t:{win_idx}", "-x", str(w + 5), "-y", str(h)], env)
                run_tmux(args.tmux, sock, ["send-keys", "-t", f"t:{win_idx}.0", "-X", "cancel"], env)
            if step % 4 == 1:
                run_tmux(args.tmux, sock, ["clear-history", "-t", f"t:{win_idx}.0"], env)
                run_tmux(args.tmux, sock, ["send-keys", "-t", f"t:{win_idx}.0", "-R"], env)
            if step % 5 == 2:
                run_tmux(args.tmux, sock, ["pipe-pane", "-t", f"t:{win_idx}.0", f"cat >> {pipe_out}"], env)
                time.sleep(0.03)
                run_tmux(args.tmux, sock, ["pipe-pane", "-t", f"t:{win_idx}.0"], env)
            if step % 4 == 3:
                # Rapid spawn + kill flooding pane (EPOLL_CMD_DEL + UAF torture!)
                cr = run_tmux(args.tmux, sock, [
                    "new-window", "-d", "-P", "-F", "#{pane_id}", "-t", "t:",
                    sys.executable, flood_py, "rich", "2.0"
                ], env)
                if cr.returncode == 0 and cr.stdout.strip():
                    time.sleep(0.05)
                    run_tmux(args.tmux, sock, ["kill-pane", "-t", cr.stdout.strip()], env)
            step += 1

        # 4. Trigger live restart-server under active load!
        rr = run_tmux(args.tmux, sock, ["restart-server"], env, timeout=20)
        assert rr.returncode == 0, f"restart-server failed: {rr.stderr}"
        time.sleep(0.6)
        gen = run_tmux(args.tmux, sock, ["display-message", "-p", "#{server_restart_generation}"], env, check=True).stdout.strip()
        assert gen == "1", f"expected generation=1, got {gen!r}"

        # Post-restart verification
        run_tmux(args.tmux, sock, ["new-window", "-d", "-t", "t:", "-n", "post", "echo POST_TORTURE_OK; sleep 5"], env, check=True)
        time.sleep(0.4)
        cap = run_tmux(args.tmux, sock, ["capture-pane", "-p", "-t", "t:post.0"], env, check=True).stdout
        assert "POST_TORTURE_OK" in cap, f"post-restart capture missing marker: {cap!r}"

        # Clean shutdown so LSan checks ALL allocations at exit(0)!
        stop_drain.set()
        if attached_proc is not None:
            try:
                os.kill(attached_proc, 1)
            except OSError:
                pass
            try:
                os.waitpid(attached_proc, 0)
            except OSError:
                pass
            attached_proc = None
        if master_fd is not None:
            os.close(master_fd)
            master_fd = None

        run_tmux(args.tmux, sock, ["kill-server"], env)
        time.sleep(0.5)

        san_logs = sorted(glob.glob(f"{log_prefix}*"))
        non_empty = []
        for lf in san_logs:
            sz = os.path.getsize(lf)
            if sz > 0:
                non_empty.append((lf, sz))
        print(f"TORTURE [{args.mode}] COMPLETED steps={step} gen={gen} san_logs={len(san_logs)} non_empty={non_empty}")
        if non_empty:
            for lf, _ in non_empty[:3]:
                print(f"--- {lf} ---")
                with open(lf, errors="replace") as f:
                    print(f.read()[:4000])
            sys.exit(1)
    finally:
        if attached_proc is not None:
            try:
                os.kill(attached_proc, 9)
                os.waitpid(attached_proc, 0)
            except OSError:
                pass
        if master_fd is not None:
            try:
                os.close(master_fd)
            except OSError:
                pass
        run_tmux(args.tmux, sock, ["kill-server"], env)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
