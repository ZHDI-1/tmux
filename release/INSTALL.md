# tmux io256

The release pin in the fork identifies the source revision (`tmux -V` reports
`next-3.9-alpha1.v8+1bec96f2`) and includes:

- **Event-Loop Spin & Redraw Hotfix**: fixes the 100% CPU / PTY flood / 1 Hz
  `status-right` spin triggered when a non-rendered copy-mode pane receives
  `PANE_STYLECHANGED` (restoring `tty_default_colours()` on off-wire style
  updates and guarding invisible / zero-span / `status off` redraws before
  emitting DEC 2026 sync frames). Also resolves blocked-client `choose-*`
  mode-tree rebuild storms (`CLIENT_MODESUPDATED`), orphaned copy-mode
  `dragtimer` loops and dangling `drag_client` on client disconnect or
  `swap-pane` while preserving rectangular mouse drag copies, sticky
  `PANE_THEMECHANGED`, off-wire copy-mode viewport follow, `refresh-on` vs
  async search races, negative-coordinate floating-pane damage clipping,
  auto-wrap cursor occlusion, and `TTY_NOBLOCK`/`TTY_SYNCING` cleanup on block
  or suspend.
- **Unified `platform/` OS & Poller Abstraction + macOS Live Upgrade Fixes**:
  consolidates all OS-specific code (`os-linux.c`, `os-darwin.c`, `os-bsd.c`,
  `os-posix.c`, `posix.c`) and compile-time pollers (`epoll` with zero-overhead
  `poll()` overflow fallback, native macOS/BSD `kqueue` with `EVFILT_USER` +
  `EV_ONESHOT`, portable `poll`) behind a zero-`#ifdef` `os_*` interface. Fixes
  macOS/XNU `SO_ACCEPTCONN` (`ENOPROTOOPT`) via exact kernel `proc_pidfdinfo`
  socket verification, enables macOS client self-upgrade & PTY master checks,
  resolves `restart-server` targets from caller `PATH`/client `cwd` while
  preserving Homebrew/Nix symlinks across `execve()`, reports exact blocking
  background jobs / delayed `run-shell` timers on refusal, and fixes a
  non-NUL-terminated OSC 66 checkpoint string read in `text-sizing.c`.
- **Single-Track Actor-Only v3 & Main-Thread Ownership Decoupling**: removes
  legacy `EV_READ`/`vis_flood` fallback and `CLIENT_CONTROL` (`-C`/`-CC`) so
  100% of active PTYs run on the bounded `PaneActor` dual-pool runtime with
  `struct grid_dirty` coalesced incremental rendering (`1 B` median key echo,
  `p50 = 0.17 ms`), worker-side Sixel/Kitty image decoding & eviction, zero-lock
  `wp->base` fast reads for idle visible panes, and M-pool P4 offloading for
  large copy-mode searches (`42×` sibling P99 reduction), large `capture-pane`,
  `>= 4096`-row V-pool alt-screen exit reflows, and large Sixel pre-encoding.
- **Lossless Live Upgrade (`restart-server`)**: in-place `execve()`/`fexecve()`
  server upgrade supporting bidirectional
  `v3.9-io256.6 ↔ v3.9-io256.7 ↔ v3.9-io256.8` transitions while preserving live
  PTYs, split viewport/radix scrollback, parser state, OSC 66 text sizing, OSC
  7501 progress, decoded images, layouts, options, hooks, paste buffers, and key
  bindings with zero-protocol-bump automatic client reconnect and self-upgrade.
- **Split Grid, Zero-Contention Allocator & Upstream Sync**: per-thread `xpool`
  slabs backed by 2 MiB `MADV_DONTFORK`/`minherit(VM_INHERIT_NONE)` chunks with
  lock-free MPSC reclamation, Direct CUP / 32×2 RGB caching, ESGR, REP, automatic
  LTO, native OSC 66 text sizing, and OSC 9;9 / OSC 7501 support.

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
