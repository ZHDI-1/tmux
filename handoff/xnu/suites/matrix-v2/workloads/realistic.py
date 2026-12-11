"""Realistic multi-agent tmux workspace topology builder (Axis 2).

Spawns the 5 real-world roles inside one isolated tmux server:
  1. Agent Stream Panes (Codex/Claude/agy pulse output with RGB diff, Emoji, OSC 8, DEC 2026)
  2. Large-Project Neovim / Slow-SIGWINCH Alt-Screen TUI Pane
  3. Build / Test Log Flood Pane (wrapped colored logs + \\r progress)
  4. Heavy-History Idle Shell Pane (pre-filled R1+R2+R3 history)
  5. Optional realistic tmux.conf noise (status-interval 1 external command,
     mouse, focus-events, extended-keys, set-clipboard, extra idle panes)
"""
import json


def build_realistic_workspace(
    session,
    *,
    history_rows=20000,
    history_profile="rich",
    agent_panes=3,
    build_panes=1,
    extra_idle_panes=8,
    slow_tui_delay_ms=80,
    agent_burst_bytes=128 << 10,
    build_rate_bps=1 << 20,
):
    """Populate `session` (a TmuxSession) with the 5 real-world roles.

    Layout created in session `bench`:
      - Window `work` (active):
          left  pane (`work.0`): Heavy-History Idle Shell (`rich-history`)
          right pane (`work.1`): Slow-SIGWINCH Alt-Screen TUI (`slow-tui`)
      - Window `agents`: `agent_panes` agent-burst panes
      - Window `build`:  `build_panes` build-flood panes
      - Window `idle0..`: `extra_idle_panes` quiet shell/probe panes to simulate
        a 20-50 pane live server
    Returns dict of pane targets and readiness roles.
    """
    ready_roles = []

    # 1. Right split in main `work` window: Slow-SIGWINCH TUI
    tui_cfg = dict(sigwinch_delay_ms=slow_tui_delay_ms, idle_fps=4.0, marker_prefix="NVIM")
    session.tmux(
        "split-window", "-h", "-t", "bench:fore",
        "--", *session.rich_app("slow-tui-main", tui_cfg),
    )
    ready_roles.append("slow-tui-main")

    # 2. Agent burst windows
    for i in range(agent_panes):
        rname = f"agent-burst-{i}"
        cfg = dict(pane_id=i, think_ms=400 + i * 130, burst_bytes=agent_burst_bytes,
                   osc66=(i == 0), profile="rich")
        if i == 0:
            session.tmux("new-window", "-d", "-t", "bench", "-n", "agents",
                         "--", *session.rich_app(rname, cfg))
        else:
            session.tmux("split-window", "-d", "-t", "bench:agents",
                         "--", *session.rich_app(rname, cfg))
            session.tmux("select-layout", "-t", "bench:agents", "tiled")
        ready_roles.append(rname)

    # 3. Build flood windows
    for i in range(build_panes):
        rname = f"build-flood-{i}"
        cfg = dict(pane_id=10 + i, rate_bps=build_rate_bps)
        session.tmux("new-window", "-d", "-t", "bench", "-n", f"build{i}",
                     "--", *session.rich_app(rname, cfg))
        ready_roles.append(rname)

    # 4. Extra quiet panes for realistic pane-table scale
    for i in range(extra_idle_panes):
        rname = f"echo-probe-idle{i}"
        if i % 4 == 0:
            session.tmux("new-window", "-d", "-t", "bench", "-n", f"pool{i // 4}",
                         "--", *session.rich_app(rname, {}))
        else:
            session.tmux("split-window", "-d", "-t", f"bench:pool{i // 4}",
                         "--", *session.rich_app(rname, {}))
            session.tmux("select-layout", "-t", f"bench:pool{i // 4}", "tiled")
        ready_roles.append(rname)

    session.wait_ready(ready_roles, timeout=20)
    return dict(
        history_pane="bench:fore.0",
        tui_pane="bench:fore.1",
        ready_roles=ready_roles,
        history_rows=history_rows,
        history_profile=history_profile,
        total_panes=2 + agent_panes + build_panes + extra_idle_panes,
    )
