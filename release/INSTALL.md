# tmux io256

The release pin in the fork identifies the source revision. This release builds
on the io256 alpha (`tmux -V` reports `next-3.9-alpha1-io256`) and includes:

- **Lossless Live Upgrade (`restart-server`)**: in-place `execve()`/`fexecve()`
  server upgrade preserving live PTYs, split viewport/radix scrollback, parser
  state, OSC 66 text sizing, decoded images/placements, layouts, options, hooks,
  paste buffers, and key bindings, with zero-protocol-bump automatic client
  reconnect and self-upgrade.
- **Unconditional Per-Pane Workers & Zero-Contention Allocator**: per-pane
  workers enabled by default (no `TMUX_PANE_WORKERS=1` flag required), keeping
  rich UTF-8, OSC 8 hyperlinks, OSC 133 prompts, and partial slots off the main
  thread; per-thread owned `xpool` slabs backed by 2 MiB `MADV_DONTFORK` chunks
  on Linux with lock-free MPSC reclamation and lock-free UTF-8 lookup.
- **Native OSC 66 Text Sizing & UI Latency Improvements**: native OSC 66 text
  sizing with bulk-scroll history support, fast-path rich `grid_reflow`,
  coalesced `resize-pane` commands, async large-grid retirement, fast literal
  copy-mode search, and batched copy-mode/obscured-pane redraws.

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
