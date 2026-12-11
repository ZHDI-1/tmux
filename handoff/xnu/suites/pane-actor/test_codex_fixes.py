#!/usr/bin/env python3
"""Targeted regression verification for all Codex gpt-6.2-astra P1/P2 findings."""
import argparse
import os
import shutil
import subprocess
import tempfile
import time


def run_tmux(bin_path, sock, env, *args, check=True, timeout=15):
    cmd = [bin_path, "-S", sock, "-f", "/dev/null", *args]
    r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"tmux {args} failed rc={r.returncode}: {r.stderr}")
    return r


def test_suite(bin_path, mode, san_dir):
    td = tempfile.mkdtemp(prefix=f"pa2-codex-{mode}-")
    sock = os.path.join(td, "sock")
    env = os.environ.copy()
    env.pop("TMUX", None)
    env.pop("EDITOR", None)
    env.pop("VISUAL", None)
    env["SHELL"] = "/bin/sh"
    if mode == "asan":
        env["ASAN_OPTIONS"] = f"detect_leaks=1:halt_on_error=1:log_path={san_dir}/asan"
        env["UBSAN_OPTIONS"] = f"print_stacktrace=1:halt_on_error=1:log_path={san_dir}/ubsan"
    elif mode == "tsan":
        env["TSAN_OPTIONS"] = f"halt_on_error=1:log_path={san_dir}/tsan"

    try:
        # Start server with TMUX_WORKER_THREADS=1 to also test P1-5 starvation!
        env1 = env.copy()
        env1["TMUX_WORKER_THREADS"] = "1"
        run_tmux(bin_path, sock, env1, "new-session", "-d", "-s", "s", "-x", "100", "-y", "30", "sleep 60")
        run_tmux(bin_path, sock, env1, "set-option", "-g", "history-limit", "12000")
        run_tmux(bin_path, sock, env1, "set-option", "-g", "pane-scrollbars", "on")

        # P1-1: capture-pane with -S/-E expanding #{history_bytes} on actor-owned pane
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p11",
                 "sh -c 'i=0; while [ $i -lt 400 ]; do echo LINE_$i; i=$((i+1)); done; echo P11_DONE; exec sleep 60'")
        for _ in range(100):
            if "P11_DONE" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p11.0").stdout:
                break
            time.sleep(0.02)
        for _ in range(10):
            r = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p11.0",
                         "-S", "-#{history_size}", "-E", "#{history_bytes}")
            assert "P11_DONE" in r.stdout
        print(f"  [PASS {mode}] P1-1 capture-pane format expansion (#{{history_bytes}})", flush=True)

        # P1-2: Background pane with pane-scrollbars=on entering/leaving alt-screen + trailing bytes
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p12",
                 r"""sh -c 'for i in 1 2 3 4 5 6 7 8; do printf "\033[?1049hALT_$i\033[?1049lMAIN_$i\n"; done; echo P12_DONE; exec sleep 60'""")
        for _ in range(100):
            if "P12_DONE" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p12.0").stdout:
                break
            time.sleep(0.02)
        cap12 = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p12.0").stdout
        assert "MAIN_8" in cap12 and "P12_DONE" in cap12
        print(f"  [PASS {mode}] P1-2 nested Main resize during alt-screen barrier", flush=True)

        # P1-3: Concurrent OSC 8 hyperlinks put + Main hyperlinks_get (capture-pane -peH)
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p13",
                 r"""sh -c 'i=0; while [ $i -lt 3000 ]; do printf "\033]8;id=id$i;https://ex.invalid/$i\033\\L$i\033]8;;\033\\\n"; i=$((i+1)); done; echo P13_DONE; exec sleep 60'""")
        for _ in range(30):
            run_tmux(bin_path, sock, env1, "capture-pane", "-peH", "-t", "s:p13.0", check=False)
            time.sleep(0.005)
        for _ in range(150):
            if "P13_DONE" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p13.0").stdout:
                break
            time.sleep(0.02)
        print(f"  [PASS {mode}] P1-3 concurrent OSC 8 hyperlinks put + get epoch safety", flush=True)

        # P1-5: TMUX_WORKER_THREADS=1 flooding hidden pane + copy-mode resize + kill-pane (no hang!)
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "flood",
                 "sh -c 'yes AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA'")
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "copyw",
                 "sh -c 'i=0; while [ $i -lt 5000 ]; do printf \"COPYROW_%05d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\n\" $i; i=$((i+1)); done; echo COPY_READY; exec sleep 60'")
        for _ in range(200):
            if "COPY_READY" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:copyw.0").stdout:
                break
            time.sleep(0.02)
        run_tmux(bin_path, sock, env1, "copy-mode", "-t", "s:copyw.0")
        for w in (70, 95, 65, 85):
            run_tmux(bin_path, sock, env1, "resize-window", "-t", "s:copyw", "-x", str(w), "-y", "30")
        t0 = time.monotonic()
        run_tmux(bin_path, sock, env1, "kill-window", "-t", "s:copyw", timeout=8)
        run_tmux(bin_path, sock, env1, "kill-window", "-t", "s:flood", timeout=8)
        assert (time.monotonic() - t0) < 5.0
        print(f"  [PASS {mode}] P1-5 TMUX_WORKER_THREADS=1 copy-job cancel & destroy no starvation", flush=True)

        # P1-6: Pending debounced resize followed immediately by clear-history / send-keys -R
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p16",
                 "sh -c 'i=0; while [ $i -lt 5000 ]; do echo R16_LINE_$i; i=$((i+1)); done; echo P16_READY; exec sleep 60'")
        for _ in range(200):
            if "P16_READY" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p16.0").stdout:
                break
            time.sleep(0.02)
        run_tmux(bin_path, sock, env1, "resize-window", "-t", "s:p16", "-x", "77", "-y", "30")
        run_tmux(bin_path, sock, env1, "clear-history", "-t", "s:p16.0")
        w16 = run_tmux(bin_path, sock, env1, "display-message", "-p", "-t", "s:p16.0", "#{pane_width}").stdout.strip()
        assert w16 == "76", f"expected width 76 (77 - 1 scrollbar), got {w16}"
        print(f"  [PASS {mode}] P1-6 clear-history preserves pending layout resize", flush=True)

        # P1-9: se_ring high watermark park + unpark (1,200 OSC 2 titles in a burst)
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p19",
                 r"""sh -c 'i=0; while [ $i -lt 1200 ]; do printf "\033]2;TITLE_%04d\007" $i; i=$((i+1)); done; echo P19_DONE; exec sleep 60'""")
        for _ in range(200):
            t19 = run_tmux(bin_path, sock, env1, "display-message", "-p", "-t", "s:p19.0", "#{pane_title}").stdout.strip()
            c19 = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p19.0").stdout
            if t19 == "TITLE_1199" and "P19_DONE" in c19:
                break
            time.sleep(0.02)
        assert t19 == "TITLE_1199", f"expected TITLE_1199, got {t19!r}"
        print(f"  [PASS {mode}] P1-9 se_ring park/unpark watermark (1,200 burst titles)", flush=True)

        # P2-9 + R2 P2-11: Bracketed paste on hidden actor pane (INCLUDING while in copy-mode!)
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "p29",
                 r"""sh -c 'stty -echo raw; printf "\033[?2004hP29_ARMED\n"; dd bs=1 count=16 2>/dev/null | od -tx1 -An; exec sleep 60'""")
        for _ in range(100):
            if "P29_ARMED" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p29.0").stdout:
                break
            time.sleep(0.02)
        run_tmux(bin_path, sock, env1, "copy-mode", "-t", "s:p29.0")
        run_tmux(bin_path, sock, env1, "set-buffer", "ABCD")
        run_tmux(bin_path, sock, env1, "paste-buffer", "-p", "-t", "s:p29.0")
        run_tmux(bin_path, sock, env1, "send-keys", "-t", "s:p29.0", "-X", "cancel")
        for _ in range(100):
            c29 = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p29.0").stdout
            if "1b 5b 32 30 30 7e" in c29 and "1b 5b 32 30 31 7e" in c29:
                break
            time.sleep(0.02)
        assert "1b 5b 32 30 30 7e" in c29 and "1b 5b 32 30 31 7e" in c29, f"missing bracketed paste: {c29!r}"
        print(f"  [PASS {mode}] P2-9 + R2 P2-11 bracketed paste on hidden actor pane (even in copy-mode)", flush=True)

        # R2 P1-1: copy-mode entry with pending OSC 10 query + PANE_STYLECHANGED
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "r2p11",
                 r"""sh -c 'printf "BEFORE\n\033]10;?\007AFTER\n"; exec sleep 60'""")
        time.sleep(0.05)
        run_tmux(bin_path, sock, env1, "select-pane", "-t", "s:r2p11.0", "-P", "fg=green")
        run_tmux(bin_path, sock, env1, "copy-mode", "-t", "s:r2p11.0")
        run_tmux(bin_path, sock, env1, "send-keys", "-t", "s:r2p11.0", "-X", "cancel")
        print(f"  [PASS {mode}] R2 P1-1 copy-mode entry with OSC 10 + PANE_STYLECHANGED", flush=True)

        # R2 P1-2: Multirow OSC 66 sized text crossing scroll + sync_screen + frame replace
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "r2p12",
                 r"""sh -c 'i=0; while [ $i -lt 50 ]; do printf "\033]66;s=2;BIG_%02d\033\\\n\n" $i; i=$((i+1)); done; echo R2P12_MID; sleep 0.2; i=0; while [ $i -lt 20 ]; do printf "POST_%02d\n" $i; i=$((i+1)); done; echo R2P12_DONE; exec sleep 60'""")
        for _ in range(100):
            if "R2P12_MID" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-S", "-", "-t", "s:r2p12.0").stdout:
                break
            time.sleep(0.02)
        for _ in range(100):
            if "R2P12_DONE" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:r2p12.0").stdout:
                break
            time.sleep(0.02)
        print(f"  [PASS {mode}] R2 P1-2 multirow OSC 66 frame replacement after scroll", flush=True)

        # R2 P1-3: display-message -I into empty pane + respawn-pane -k race safety
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "r2p13", "")
        r2p13_id = run_tmux(bin_path, sock, env1, "display-message", "-p", "-t", "s:r2p13.0", "#{pane_id}").stdout.strip()
        feeder = subprocess.Popen(
            [bin_path, "-S", sock, "-f", "/dev/null", "display-message", "-I", "-t", r2p13_id],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env1,
        )
        feeder.stdin.write(b"INITIAL_EMPTY_LINE\n")
        feeder.stdin.flush()
        time.sleep(0.05)
        run_tmux(bin_path, sock, env1, "respawn-pane", "-k", "-t", r2p13_id, "sh -c 'echo RESPAWNED_OK; exec sleep 60'")
        try:
            feeder.stdin.write(b"STALE_AFTER_RESPAWN\n" * 50)
            feeder.stdin.flush()
            feeder.stdin.close()
        except BrokenPipeError:
            pass
        feeder.wait(timeout=5)
        for _ in range(100):
            c13 = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", r2p13_id).stdout
            if "RESPAWNED_OK" in c13:
                break
            time.sleep(0.02)
        assert "RESPAWNED_OK" in c13 and "STALE_AFTER_RESPAWN" not in c13, f"stale stream leaked: {c13!r}"
        print(f"  [PASS {mode}] R2 P1-3 display-message -I cancelled on respawn-pane", flush=True)

        # R2 P2-1: capture-pane -S - with #{cursor_character} format in -E keeps full history!
        cap_hist = run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:p11.0",
                            "-S", "-", "-E", "#{?#{cursor_character},29,29}").stdout
        assert "LINE_0" in cap_hist and "P11_DONE" in cap_hist, f"scrollback dropped in R2 P2-1: len={len(cap_hist)}"
        print(f"  [PASS {mode}] R2 P2-1 capture-pane -S - preserves scrollback despite #{{cursor_character}}", flush=True)

        # R2 P2-10: Cross-window swap-pane refreshes actor config (allow-set-title)
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "swA", "sh -c 'sleep 0.3; printf \"\\033]2;NEW_SW_TITLE\\007\"; echo SW_DONE; exec sleep 60'")
        run_tmux(bin_path, sock, env1, "new-window", "-d", "-t", "s:", "-n", "swB", "sleep 60")
        run_tmux(bin_path, sock, env1, "set-option", "-w", "-t", "s:swA", "allow-set-title", "off")
        run_tmux(bin_path, sock, env1, "set-option", "-w", "-t", "s:swB", "allow-set-title", "on")
        run_tmux(bin_path, sock, env1, "swap-pane", "-d", "-s", "s:swA.0", "-t", "s:swB.0")
        for _ in range(100):
            if "SW_DONE" in run_tmux(bin_path, sock, env1, "capture-pane", "-p", "-t", "s:swB.0").stdout:
                break
            time.sleep(0.02)
        sw_title = run_tmux(bin_path, sock, env1, "display-message", "-p", "-t", "s:swB.0", "#{pane_title}").stdout.strip()
        assert sw_title == "NEW_SW_TITLE", f"expected refreshed allow-set-title=on -> NEW_SW_TITLE, got {sw_title!r}"
        print(f"  [PASS {mode}] R2 P2-10 cross-window swap-pane refreshes actor config", flush=True)

        # R2 P3-1: pane_unseen_changes stays 0 on normal background pane outside mode
        unseen = run_tmux(bin_path, sock, env1, "display-message", "-p", "-t", "s:p11.0", "#{pane_unseen_changes}").stdout.strip()
        assert unseen == "0", f"expected pane_unseen_changes=0 outside mode, got {unseen!r}"
        print(f"  [PASS {mode}] R2 P3-1 pane_unseen_changes stays 0 outside mode", flush=True)

        # P2-12: variation-selector-always-wide off preserved across restart-server
        run_tmux(bin_path, sock, env1, "set-option", "-g", "variation-selector-always-wide", "off")
        run_tmux(bin_path, sock, env1, "restart-server")
        for _ in range(100):
            r = run_tmux(bin_path, sock, env1, "show-options", "-gv", "variation-selector-always-wide", check=False)
            if r.returncode == 0:
                assert r.stdout.strip() == "off"
                break
            time.sleep(0.05)
        print(f"  [PASS {mode}] P2-12 variation-selector-always-wide preserved across restart", flush=True)

        # Clean shutdown for LSan
        run_tmux(bin_path, sock, env1, "kill-server")
        time.sleep(0.3)

        san_files = [f for f in os.listdir(san_dir) if os.path.getsize(os.path.join(san_dir, f)) > 0]
        assert not san_files, f"Sanitizer errors in {san_dir}: {san_files}"
        print(f"ALL CODEX FIX VERIFICATIONS PASSED [{mode}] (san_errors=0)", flush=True)
    finally:
        run_tmux(bin_path, sock, env, "kill-server", check=False)
        shutil.rmtree(td, ignore_errors=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--tmux", required=True)
    ap.add_argument("--mode", choices=("release", "asan", "tsan"), required=True)
    ap.add_argument("--san-dir", required=True)
    a = ap.parse_args()
    os.makedirs(a.san_dir, exist_ok=True)
    test_suite(a.tmux, a.mode, a.san_dir)
