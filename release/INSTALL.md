# tmux io256

The release pin in the fork identifies the source revision (`tmux -V` reports
`next-3.9-alpha1.v5+ff2d9a06`) and includes:

- **M:N `PaneActor` Dual-Pool Orchestrator (`pane-actor-v2`)**: replaces the
  legacy `2N` per-pane reader/worker threads and main-thread round-trip with a
  bounded `1 epoll + V visible fast-lane + M background` actor scheduler,
  headless 2-copy direct-to-grid parsing, Viewport-Only COW frame coalescing
  with native DEC 2026 BSU/ESU, per-set concurrent OSC 8 hyperlinks, global
  tick-budget QoS, and non-blocking debounced async reflow (scaling to
  `1,455 MiB/s` on 64 ASCII panes and `262 MiB/s` on 15 rich panes with sub-ms
  foreground P99).
- **Upstream Sync & Output Optimizations (110 commits)**: upstream memory-safety
  and rendering fixes, Direct CUP / 32×2 RGB caching, ESGR, REP (`CSI b`),
  automatic LTO, OSC 9;9 working directory, OSC 7501 progress bars (checkpointed
  across upgrades via `PRGS`), and Kitty graphics crop/compression/retain
  improvements.
- **Lossless Live Upgrade (`restart-server`)**: in-place `execve()`/`fexecve()`
  server upgrade supporting bidirectional `v3.9-io256.4 ↔ v3.9-io256.5`
  transitions while preserving live PTYs, split viewport/radix scrollback,
  parser state, OSC 66 text sizing, OSC 7501 progress, decoded images, layouts,
  options, hooks, paste buffers, and key bindings with zero-protocol-bump
  automatic client reconnect and self-upgrade.
- **Split Grid, Zero-Contention Allocator & UI Latency**: per-thread `xpool`
  slabs backed by 2 MiB `MADV_DONTFORK` chunks on Linux with lock-free MPSC
  reclamation, native OSC 66 text sizing, fast-path rich `grid_reflow`,
  coalesced `resize-pane`, async large-grid retirement, and fast copy-mode
  search/redraws.

The Linux executables link glibc and the third-party dependencies statically.
The macOS executables use Apple's system libraries and include the third-party
dependencies, including jemalloc. The macOS deployment target is 15.

Live-upgrade an already running `v3.9-io256.4+` server in place after replacing
the `tmux` binary on disk (or pass an explicit target binary path):

    tmux restart-server
    tmux restart-server /path/to/new/tmux

Start a separate server from an extracted archive:

    ./tmux -L io256 new-session

On Linux, if the system lacks a UTF-8 locale, point glibc at the bundled data:

    LOCPATH="$PWD/locale" ./tmux -L io256 new-session

The Linux binary uses the host's ordinary name-service configuration.
External NSS backends may require compatible host modules.

Install the fork from its Homebrew tap. If Homebrew already has stock tmux
installed, uninstall that formula first with `brew uninstall tmux`.

    brew install ZHDI-1/tmux/tmux

On Fedora, enable the Copr repository and install `tmux`.

    sudo dnf copr enable zhdi027/tmux-io256
    sudo dnf install tmux

If Fedora already has tmux installed, use `sudo dnf upgrade tmux`.

Launch it with `tmux`. To start a separate server, run `tmux -L io256 new-session`.
