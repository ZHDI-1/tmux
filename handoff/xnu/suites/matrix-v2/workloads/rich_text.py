#!/usr/bin/env python3
"""Deterministic ultra-rich terminal content generators (R1-R5) and PTY apps.

Content profiles:
  - ascii:   plain ASCII lines (v1 baseline compatibility)
  - rich:    R1 (24-bit Truecolor SGR) + R2 (CJK + 4B Emoji + ZWJ + combining) + R3 (OSC 8/133)
  - extreme: rich + R3 OSC 66 text-sizing + R5 Sixel/Kitty placeholders

Standalone PTY roles (argv: <root> <role> <token> [json_config]):
  - rich-history : pre-fills N rows of rich history and responds to commands/pings
  - rich-flood   : paced rich-text stream with optional DSR checkpoints
  - slow-tui     : alt-screen DEC 2026 (R4) TUI with configurable slow SIGWINCH redraw
  - agent-burst  : pulse-style Codex/Claude/agy output with RGB diff, Emoji, OSC 8, DEC 2026
  - build-flood  : colored compiler/test log with long wrapped lines & \\r progress bars
  - echo-probe   : interactive key echo probe with optional same-pane rich self-flood
"""
import hashlib
import json
import os
from pathlib import Path
import re
import select
import signal
import sys
import threading
import time
import tty

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from harness.protocol import NS

# ---------------------------------------------------------------------------
# Deterministic R1-R5 generators
# ---------------------------------------------------------------------------

_PALETTE_FG = (
    (251, 73, 52),   # gruvbox red
    (184, 187, 38),  # gruvbox green
    (250, 189, 47),  # gruvbox yellow
    (131, 165, 152), # gruvbox blue
    (211, 134, 155), # gruvbox purple
    (142, 192, 124), # gruvbox aqua
    (254, 128, 25),  # gruvbox orange
)

_PALETTE_BG = (
    (40, 40, 40),
    (50, 48, 47),
    (60, 56, 54),
    (29, 32, 33),
)

_CJK_WORDS = (
    "终端渲染路径",
    "并发锁竞争",
    "历史快照回收",
    "超富文本压测",
    "动态宽字符折行",
    "异步工作线程",
)

_EMOJIS = (
    "🚀",
    "⚡",
    "🔥",
    "🧪",
    "👨‍👩‍👧‍👦",
    "👩‍💻",
)


def clock():
    return time.monotonic_ns()


def wait_until(target_ns):
    delay = target_ns - clock()
    if delay > 0:
        time.sleep(delay / NS)


def full_write(data):
    view = memoryview(data)
    while view:
        try:
            n = os.write(1, view)
            view = view[n:]
        except BlockingIOError:
            select.select([], [1], [], 0.01)


def _tag(pane, seq):
    h = hashlib.blake2b(f"{pane}:{seq}".encode(), digest_size=6).hexdigest()
    return h


def gen_ascii_line(seq, pane=0, width_pad=90):
    """Plain ASCII deterministic line (matches v1 width ~110 cols)."""
    prefix = f"A0-{pane:02d}-{seq:08d}-{_tag(pane, seq)} "
    body = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
    needed = max(0, width_pad - len(prefix))
    reps = (needed // len(body)) + 1
    return (prefix + (body * reps)[:needed]).encode("ascii")


def gen_r1_line(seq, pane=0):
    """R1: Dense 24-bit Truecolor fg/bg/underline + SGR attributes (bat/delta diff style)."""
    f1 = _PALETTE_FG[seq % len(_PALETTE_FG)]
    f2 = _PALETTE_FG[(seq + 2) % len(_PALETTE_FG)]
    f3 = _PALETTE_FG[(seq + 4) % len(_PALETTE_FG)]
    b1 = _PALETTE_BG[seq % len(_PALETTE_BG)]
    u1 = _PALETTE_FG[(seq + 5) % len(_PALETTE_FG)]
    tag = _tag(pane, seq)
    s = (
        f"\x1b[1;38;2;{f1[0]};{f1[1]};{f1[2]};48;2;{b1[0]};{b1[1]};{b1[2]}m"
        f"R1-{pane:02d}-{seq:08d}"
        f"\x1b[0;3;38;2;{f2[0]};{f2[1]};{f2[2]}m "
        f"diff --git a/grid_reflow_{seq % 97:02d}.c b/grid_reflow_{seq % 97:02d}.c "
        f"\x1b[4:3;58;2;{u1[0]};{u1[1]};{u1[2]};38;2;{f3[0]};{f3[1]};{f3[2]}m"
        f"+struct grid_cell gc={{{tag},0x{seq:06x}}}; /* rgb-extd */"
        f"\x1b[0m"
    )
    return s.encode("utf-8")


def gen_r2_line(seq, pane=0):
    """R2: CJK double-width + 4B Emoji + ZWJ + combining accents + Tab."""
    cjk1 = _CJK_WORDS[seq % len(_CJK_WORDS)]
    cjk2 = _CJK_WORDS[(seq + 3) % len(_CJK_WORDS)]
    emo1 = _EMOJIS[seq % len(_EMOJIS)]
    emo2 = _EMOJIS[(seq + 1) % len(_EMOJIS)]
    f1 = _PALETTE_FG[(seq + 1) % len(_PALETTE_FG)]
    f2 = _PALETTE_FG[(seq + 3) % len(_PALETTE_FG)]
    b1 = _PALETTE_BG[(seq + 1) % len(_PALETTE_BG)]
    tag = _tag(pane, seq)
    # Combining acute accent on e (e\u0301) forces multi-codepoint utf8data storage.
    s = (
        f"\x1b[38;2;{f1[0]};{f1[1]};{f1[2]};48;2;{b1[0]};{b1[1]};{b1[2]}m"
        f"R2-{pane:02d}-{seq:08d}\t"
        f"{emo1} {cjk1} re\u0301sume\u0301 "
        f"\x1b[38;2;{f2[0]};{f2[1]};{f2[2]}m"
        f"{cjk2} {emo2} [tag={tag}] wide-wrap-boundary-check-{seq % 1000:03d}"
        f"\x1b[0m"
    )
    return s.encode("utf-8")


def gen_r3_line(seq, pane=0, with_osc66=False):
    """R3: OSC 8 hyperlinks + OSC 133 prompt marks + optional OSC 66 text sizing."""
    f1 = _PALETTE_FG[seq % len(_PALETTE_FG)]
    tag = _tag(pane, seq)
    osc133 = "\x1b]133;A\x1b\\" if (seq % 16 == 0) else ""
    osc8 = (
        f"\x1b]8;id=r3-{pane}-{seq};https://bench.local/src/pane{pane}/line/{seq}\x1b\\"
        f"\x1b[4;38;2;{f1[0]};{f1[1]};{f1[2]}msrc/grid_{seq % 31:02d}.c:{seq}\x1b[0m"
        f"\x1b]8;;\x1b\\"
    )
    body = f"{osc133}R3-{pane:02d}-{seq:08d} {osc8} 链接校验-{tag} 🚀"
    if with_osc66:
        # OSC 66 text sizing: scale=2 header block
        body += f" \x1b]66;s=2;SIZED-{seq:06d}\x1b\\"
    return body.encode("utf-8")


def gen_r4_frame(frame_id, cols, rows, marker_prefix="TUI"):
    """R4: DEC 2026 synchronized-update alt-screen TUI frame."""
    out = [b"\x1b[?2026h\x1b[H"]
    f_hdr = _PALETTE_FG[frame_id % len(_PALETTE_FG)]
    hdr = (
        f"\x1b[1;38;2;{f_hdr[0]};{f_hdr[1]};{f_hdr[2]};48;2;40;40;40m"
        f"{marker_prefix}-{cols}x{rows}-F{frame_id:06d} "
        f"⚡ 同步重绘窗口 / DEC2026"
    )
    out.append(hdr.encode("utf-8"))
    out.append(b"\x1b[K\x1b[0m")
    visible_body = max(1, rows - 2)
    for r in range(2, visible_body + 1):
        fg = _PALETTE_FG[(frame_id + r) % len(_PALETTE_FG)]
        cjk = _CJK_WORDS[(frame_id + r) % len(_CJK_WORDS)]
        line = (
            f"\x1b[{r};1H\x1b[38;2;{fg[0]};{fg[1]};{fg[2]}m"
            f"{r:03d} │ fn step_{r:02d}(f={frame_id:05d}) // {cjk} 🚀\x1b[K\x1b[0m"
        )
        out.append(line.encode("utf-8"))
    out.append(
        f"\x1b[{rows};1H\x1b[48;2;60;56;54;38;2;250;189;47m"
        f" STATUS {marker_prefix} SIZE={cols}x{rows} FRAME={frame_id:06d} \x1b[K\x1b[0m"
        f"\x1b[?2026l".encode("utf-8")
    )
    return b"".join(out)


def gen_r5_image_sixel(seq):
    """R5: Tiny valid Sixel 8x6 colored stripe placeholder."""
    r = (seq * 37) % 100
    g = (seq * 53) % 100
    b = (seq * 71) % 100
    return f"\x1bPq#0;2;{r};{g};{b}#0!16~-\x1b\\".encode("ascii")


def gen_rich_history_row(seq, pane=0, profile="rich", long_wrap=False,
                         osc66_rows=None, image_rows=None):
    """Generate one deterministic history row for the requested profile.

    Every row starts with an easily searchable unique marker:
      ROW-{seq:08d}- (or R1/R2/R3 prefix embedded right after) so exact lookup,
      search, and capture-pane verification remain unambiguous.
    """
    if profile == "ascii":
        base = f"ROW-{seq:08d}-".encode("ascii") + gen_ascii_line(seq, pane, width_pad=140 if long_wrap else 88)
        return base

    mod = seq % 3
    if mod == 0:
        core = gen_r1_line(seq, pane)
    elif mod == 1:
        core = gen_r2_line(seq, pane)
    else:
        want_osc66 = bool(osc66_rows and seq in osc66_rows) or (profile == "extreme" and seq % 500 == 0)
        core = gen_r3_line(seq, pane, with_osc66=want_osc66)

    prefix = f"\x1b[38;2;250;189;47mROW-{seq:08d}\x1b[0m ".encode("ascii")
    row = prefix + core
    if long_wrap:
        # Push well past 120 columns so reflow wraps/unwraps across multiple rows.
        extra = (
            f" \x1b[38;2;131;165;152m[WRAP-{seq:08d} "
            f"{_CJK_WORDS[seq % len(_CJK_WORDS)]} 🚀 "
            f"0123456789abcdef0123456789abcdef0123456789abcdef]\x1b[0m"
        ).encode("utf-8")
        row += extra
    if image_rows and seq in image_rows:
        row += b" " + gen_r5_image_sixel(seq)
    return row


def strip_ansi(data):
    """Strip ANSI CSI/OSC/DCS sequences for plain-text assertions."""
    text = data.decode("utf-8", errors="replace") if isinstance(data, (bytes, bytearray)) else data
    # Strip OSC ... BEL/ST, DCS ... ST, CSI ... final
    text = re.sub(r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)", "", text)
    text = re.sub(r"\x1bP.*?\x1b\\", "", text, flags=re.S)
    text = re.sub(r"\x1b\[[0-9;:?]*[ -/]*[@-~]", "", text)
    return text


def gen_rich_stream_batch(pane, batch_idx, profile="rich", target_bytes=4096):
    """Build a ~target_bytes rich chunk for paced producers."""
    parts = []
    size = 0
    seq = batch_idx * 32
    while size < target_bytes:
        line = gen_rich_history_row(seq, pane=pane, profile=profile, long_wrap=False) + b"\r\n"
        parts.append(line)
        size += len(line)
        seq += 1
    return b"".join(parts)


# ---------------------------------------------------------------------------
# Standalone PTY application roles
# ---------------------------------------------------------------------------

def _jsonl(fh, obj):
    fh.write(json.dumps(obj, separators=(",", ":")) + "\n")


def _wait_config(root, name="start.json"):
    path = root / name
    while not path.exists():
        time.sleep(0.003)
    return json.loads(path.read_text())


def role_rich_history(root, token, cfg, log):
    """Pre-fill N rows of rich history, then serve live pings / extra fills."""
    full_write(b"\x1b[2J\x1b[HREADY-" + token.encode())
    rows = int(cfg.get("rows", 0))
    profile = cfg.get("profile", "rich")
    long_wrap = bool(cfg.get("long_wrap", True))
    osc66_rows = set(cfg.get("osc66_rows", []))
    image_rows = set(cfg.get("image_rows", []))
    needles = cfg.get("needles", {})  # {row_idx_str: "NEEDLE_TEXT"}
    offset = 0

    def emit_rows(count):
        nonlocal offset
        start = clock()
        if offset == 0:
            full_write(b"\x1b[H\x1b[K")
        batch = []
        for i in range(offset, offset + count):
            line = gen_rich_history_row(
                i, pane=0, profile=profile, long_wrap=long_wrap,
                osc66_rows=osc66_rows, image_rows=image_rows,
            )
            needle = needles.get(str(i))
            if needle:
                line += (" " + needle).encode("utf-8")
            batch.append(line + b"\r\n")
            if len(batch) >= 64:
                full_write(b"".join(batch))
                batch.clear()
        if batch:
            full_write(b"".join(batch))
        offset += count
        marker = f"RICH-HISTORY-{token}-{offset:09d}".encode()
        full_write(marker + b"\r\n")
        _jsonl(log, dict(event="filled", offset=offset, start_ns=start, end_ns=clock()))

    if rows > 0:
        emit_rows(rows)

    cmd_path = root / f"history-cmd-{cfg.get('id', 'default')}.json"
    gen = 0
    while not (root / "stop").exists():
        if select.select([0], [], [], 0.01)[0]:
            data = os.read(0, 4096)
            if not data:
                return
            for ch in data:
                if ch == ord("~"):
                    sz = os.get_terminal_size(1)
                    full_write(f"\x1b[2;1H\x1b[KPING-{token}-{sz.columns}x{sz.lines}".encode())
                    _jsonl(log, dict(event="ping", cols=sz.columns, rows=sz.lines, ns=clock()))
        if cmd_path.exists():
            try:
                cmd = json.loads(cmd_path.read_text())
            except Exception:
                continue
            if cmd.get("generation", 0) > gen:
                gen = cmd["generation"]
                emit_rows(int(cmd["rows"]))


def role_rich_flood(root, role_name, token, cfg, log):
    """Paced rich-text background producer with optional DSR checkpoints."""
    full_write(b"\x1b[2J\x1b[HREADY-" + token.encode())
    pane_id = int(cfg.get("pane_id", 0))
    profile = cfg.get("profile", "rich")
    rate_bps = int(cfg.get("rate_bps", 2 << 20))
    batch_bytes = int(cfg.get("batch_bytes", 4096))
    with_dsr = bool(cfg.get("dsr_checkpoints", False))
    checkpoint_every = int(cfg.get("checkpoint_every", 64))
    wait_start = bool(cfg.get("wait_start", False))

    if wait_start:
        start_cfg = _wait_config(root, cfg.get("start_file", "start.json"))
        base = start_cfg["start_ns"] - start_cfg.get("warmup_ns", 0)
        end_ns = start_cfg["start_ns"] + start_cfg["duration_ns"]
        rate_bps = int(start_cfg.get("per_pane_rate_bps", rate_bps))
    else:
        base = clock()
        duration_s = float(cfg.get("duration_s", 3600))
        end_ns = base + int(duration_s * NS)

    # Pre-generate a rotating ring of 64 distinct rich batches to avoid Python CPU bottleneck
    ring = [gen_rich_stream_batch(pane_id, i, profile=profile, target_bytes=batch_bytes) for i in range(64)]
    avg_len = sum(len(x) for x in ring) / len(ring)

    cpr_re = re.compile(rb"\x1b\[(\d+);(\d+)R")
    pending = []
    lock = threading.Lock()
    done = threading.Event()

    def reader():
        buf = b""
        while not done.is_set():
            if not select.select([0], [], [], 0.05)[0]:
                continue
            ts = clock()
            chunk = os.read(0, 4096)
            if not chunk:
                return
            buf += chunk
            while (m := cpr_re.search(buf)) is not None:
                with lock:
                    pt = pending.pop(0) if pending else None
                    _jsonl(log, dict(kind="confirmed", pane=pane_id, offset=pt,
                                     confirmed_ns=ts, cpr=m[0].decode()))
                buf = buf[m.end():]
            buf = buf[-128:]

    t = None
    if with_dsr:
        t = threading.Thread(target=reader, daemon=True)
        t.start()

    sent_bytes = 0
    batch_idx = 0
    while not (root / "stop").exists():
        now_ns = clock()
        if now_ns >= end_ns:
            break
        if rate_bps > 0:
            due = base + int((sent_bytes / rate_bps) * NS)
            wait_until(due)
        chunk = ring[batch_idx & 63]
        attempt = clock()
        full_write(chunk)
        written = clock()
        sent_bytes += len(chunk)
        batch_idx += 1
        if with_dsr and (batch_idx % checkpoint_every == 0):
            with lock:
                req = not pending
                _jsonl(log, dict(kind="checkpoint", pane=pane_id, offset=sent_bytes,
                                 planned_ns=due if rate_bps > 0 else attempt,
                                 written_ns=written, requested=req))
                if req:
                    pending.append(sent_bytes)
            if req:
                full_write(b"\x1b[6n")
        elif batch_idx % 256 == 0:
            _jsonl(log, dict(kind="progress", pane=pane_id, bytes=sent_bytes,
                             batches=batch_idx, avg_batch=avg_len, ns=written))

    _jsonl(log, dict(kind="done", pane=pane_id, bytes=sent_bytes, batches=batch_idx, ns=clock()))
    while not (root / "stop").exists():
        time.sleep(0.03)
    done.set()
    if t:
        t.join(1)


def role_slow_tui(root, token, cfg, log):
    """Alt-screen DEC 2026 TUI with configurable slow SIGWINCH response (Neovim/agy sim)."""
    delay_ms = float(cfg.get("sigwinch_delay_ms", 80.0))
    idle_fps = float(cfg.get("idle_fps", 4.0))
    prefix = cfg.get("marker_prefix", "SLOWTUI")
    winch_event = threading.Event()
    winch_count = 0

    def on_winch(_sig, _frame):
        nonlocal winch_count
        winch_count += 1
        winch_event.set()

    signal.signal(signal.SIGWINCH, on_winch)
    full_write(b"\x1b[?1049h\x1b[?25l")
    sz = os.get_terminal_size(1)
    frame_id = 0
    full_write(gen_r4_frame(frame_id, sz.columns, sz.lines, marker_prefix=f"READY-{token}-{prefix}"))
    _jsonl(log, dict(event="init", cols=sz.columns, rows=sz.lines, ns=clock()))

    next_idle = clock() + int((1.0 / max(0.2, idle_fps)) * NS)
    while not (root / "stop").exists():
        if winch_event.is_set():
            winch_event.clear()
            got_ns = clock()
            # Simulate heavy TUI relayout (e.g. Neovim/agy treesitter/layout) before redraw
            if delay_ms > 0:
                time.sleep(delay_ms / 1000.0)
            sz = os.get_terminal_size(1)
            frame_id += 1
            full_write(gen_r4_frame(frame_id, sz.columns, sz.lines, marker_prefix=prefix))
            _jsonl(log, dict(event="winch-redraw", winch=winch_count, frame=frame_id,
                             cols=sz.columns, rows=sz.lines, got_ns=got_ns, done_ns=clock()))
            next_idle = clock() + int((1.0 / max(0.2, idle_fps)) * NS)
            continue

        timeout = max(0.005, min(0.05, (next_idle - clock()) / NS))
        if select.select([0], [], [], timeout)[0]:
            data = os.read(0, 1024)
            if not data:
                break
            for ch in data:
                frame_id += 1
                sz = os.get_terminal_size(1)
                full_write(f"\x1b[2;1H\x1b[KKEY-{token}-{ch:02x}-F{frame_id:05d}".encode())
                _jsonl(log, dict(event="key", key=ch, frame=frame_id, ns=clock()))
        if clock() >= next_idle:
            frame_id += 1
            sz = os.get_terminal_size(1)
            full_write(gen_r4_frame(frame_id, sz.columns, sz.lines, marker_prefix=prefix))
            next_idle = clock() + int((1.0 / max(0.2, idle_fps)) * NS)

    full_write(b"\x1b[?25h\x1b[?1049l")


def role_agent_burst(root, token, cfg, log):
    """Codex/Claude/agy pulse stream: quiet think -> burst of rich Markdown/diff/OSC8/DEC2026."""
    full_write(b"\x1b[2J\x1b[HREADY-" + token.encode() + b"\r\n")
    pane_id = int(cfg.get("pane_id", 0))
    think_ms = float(cfg.get("think_ms", 450.0))
    burst_bytes = int(cfg.get("burst_bytes", 256 << 10))
    with_osc66 = bool(cfg.get("osc66", True))
    profile = cfg.get("profile", "rich")

    burst_idx = 0
    seq = 0
    while not (root / "stop").exists():
        time.sleep(think_ms / 1000.0)
        if (root / "stop").exists():
            break
        start = clock()
        # Optional OSC 66 header + DEC 2026 thinking status banner
        header = (
            f"\x1b[?2026h\x1b[1;38;2;250;189;47m=== Agent #{pane_id} Burst {burst_idx:04d} 🚀 ===\x1b[0m"
            + (f" \x1b]66;s=2;STEP-{burst_idx:04d}\x1b\\" if with_osc66 else "")
            + "\r\n\x1b[?2026l"
        ).encode("utf-8")
        full_write(header)
        emitted = len(header)
        while emitted < burst_bytes and not (root / "stop").exists():
            chunk = gen_rich_stream_batch(pane_id, seq, profile=profile, target_bytes=4096)
            full_write(chunk)
            emitted += len(chunk)
            seq += 1
        _jsonl(log, dict(event="burst", pane=pane_id, burst=burst_idx,
                         bytes=emitted, start_ns=start, end_ns=clock()))
        burst_idx += 1


def role_build_flood(root, token, cfg, log):
    """Colored compiler/test log with long wrapped lines and \\r progress updates."""
    full_write(b"\x1b[2J\x1b[HREADY-" + token.encode() + b"\r\n")
    pane_id = int(cfg.get("pane_id", 0))
    rate_bps = int(cfg.get("rate_bps", 1 << 20))
    sent = 0
    start = clock()
    step = 0
    while not (root / "stop").exists():
        if rate_bps > 0:
            wait_until(start + int((sent / rate_bps) * NS))
        # In-place progress bar followed by long colored gcc/cargo diagnostic line
        bar = f"\r\x1b[38;2;184;187;38m[{step % 100:3d}%]\x1b[0m Building target_{step % 64:02d}.o ".encode()
        diag = gen_rich_history_row(step, pane=pane_id, profile="rich", long_wrap=True) + b"\r\n"
        payload = bar + diag
        full_write(payload)
        sent += len(payload)
        step += 1
        if step % 200 == 0:
            _jsonl(log, dict(event="build", step=step, bytes=sent, ns=clock()))


def role_echo_probe(root, token, cfg, log):
    """Interactive foreground echo probe with optional same-pane rich output flood (NV-01)."""
    full_write(b"\x1b[2J\x1b[HREADY-" + token.encode())
    self_flood_bps = int(cfg.get("self_flood_bps", 0))
    profile = cfg.get("profile", "rich")
    stop_flag = threading.Event()
    write_lock = threading.Lock()

    def flooder():
        seq = 0
        sent = 0
        t0 = clock()
        while not stop_flag.is_set() and not (root / "stop").exists():
            if self_flood_bps > 0:
                wait_until(t0 + int((sent / self_flood_bps) * NS))
            # Write on rows 12..38 so rows 1..10 stay reserved for echo markers
            line = gen_rich_history_row(seq, pane=9, profile=profile, long_wrap=False)
            row = 12 + (seq % 26)
            frame = f"\x1b[{row};1H\x1b[2K".encode() + line[:180]
            with write_lock:
                full_write(frame)
            sent += len(frame)
            seq += 1

    ft = None
    if self_flood_bps > 0:
        ft = threading.Thread(target=flooder, daemon=True)
        ft.start()

    count = 0
    try:
        while not (root / "stop").exists():
            if not select.select([0], [], [], 0.05)[0]:
                continue
            data = os.read(0, 4096)
            if not data:
                break
            recv_ns = clock()
            for ch in data:
                row = 3 + (count % 8)
                marker = f"ECHO-{token}-{count:06d}-{ch:02x}".encode()
                with write_lock:
                    full_write(f"\x1b[{row};1H\x1b[2K".encode() + marker)
                _jsonl(log, dict(sequence=count, key=ch, row=row,
                                 received_ns=recv_ns, reply_ns=clock()))
                count += 1
    finally:
        stop_flag.set()
        if ft:
            ft.join(1)


def main():
    root = Path(sys.argv[1])
    role = sys.argv[2]
    token = sys.argv[3]
    cfg = json.loads(sys.argv[4]) if len(sys.argv) > 4 else {}

    tty.setraw(0, when=tty.TCSANOW)
    size = os.get_terminal_size(1)
    ready = root / f"{role}.ready"
    tmp = ready.with_suffix(".tmp")
    tmp.write_text(json.dumps(dict(pid=os.getpid(), cols=size.columns, rows=size.lines)))
    tmp.replace(ready)

    with (root / f"app-{role}.jsonl").open("w", buffering=1) as log:
        if role.startswith("rich-history"):
            role_rich_history(root, token, cfg, log)
        elif role.startswith("rich-flood"):
            role_rich_flood(root, role, token, cfg, log)
        elif role.startswith("slow-tui"):
            role_slow_tui(root, token, cfg, log)
        elif role.startswith("agent-burst"):
            role_agent_burst(root, token, cfg, log)
        elif role.startswith("build-flood"):
            role_build_flood(root, token, cfg, log)
        elif role.startswith("echo-probe"):
            role_echo_probe(root, token, cfg, log)
        else:
            raise ValueError(f"Unknown rich_text role: {role}")


if __name__ == "__main__":
    main()
