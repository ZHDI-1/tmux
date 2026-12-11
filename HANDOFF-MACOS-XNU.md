# macOS / XNU Native Adaptation Handoff (`feat/adapt-xnu`)

- **Base Commit**: `ff2d9a062a1573b9371af24c970170319e2b779b` (`v3.9-io256.5`, `next-3.9-alpha1.v5+ff2d9a06`)
- **Branch**: `feat/adapt-xnu` on `ZHDI-1/tmux`
- **Architecture Spec (bundled)**: [`handoff/xnu/reference/08-pane-actor-v2-orchestrator-design.md`](handoff/xnu/reference/08-pane-actor-v2-orchestrator-design.md)
- **Bundled Test & Benchmark Suites**: [`handoff/xnu/suites/`](handoff/xnu/suites/) (Matrix v2.0, PaneActor Torture & Targeted Tests, C-Producer Scaling, Live Upgrade Suite)

> **Housekeeping rule**: Everything under `handoff/` and `HANDOFF-MACOS-XNU.md` is temporary handoff/benchmark scaffolding for this branch. Keep your final macOS benchmark & verification report in `handoff/xnu/MACOS-XNU-REPORT.md` and push to `feat/adapt-xnu`; we will run Linux cross-verification and drop `handoff/` + `HANDOFF-MACOS-XNU.md` before merging into `perf/output-parse-grid` and cutting `v3.9-io256.6`.

---

## 1. Problem Statement & Root Cause

Users on macOS noticed `v3.9-io256.5` feels noticeably sluggish/janky. Source audit identified **three concrete platform gaps** that caused macOS to lose almost all Linux concurrency and fork-latency optimizations (and actually **regress** from `v3.9-io256.4` back to pure single-threaded execution):

1. **Critical — `pane-actor.c` compiled to no-op stubs on macOS (`0` worker threads!)**:
   - `pane-actor.c:36-46` gates the entire M:N dual-pool orchestrator behind:
     ```c
     #if defined(HAVE_SYS_EPOLL_H) && defined(HAVE_SYS_EVENTFD_H) && \
         defined(HAVE_EPOLL_CREATE1) && defined(HAVE_EVENTFD)
     #define PANE_ACTOR_EPOLL_BACKEND 1
     ```
   - Because macOS/XNU has `kqueue` (`<sys/event.h>`) instead of `epoll`/`eventfd`, `PANE_ACTOR_EPOLL_BACKEND` evaluated to `0` and fell through to the empty stub block (`pane-actor.c:4900-5066`).
   - Meanwhile, legacy v1 `pane-io.c` (`poll`) and `pane-worker.c` (`pipe`) were deleted in `v3.9-io256.5`.
   - **Impact**: On macOS, **100% of PTY reading, rich VT parsing, 100k-row width reflow, copy-mode resize reflow, and large-grid retirement fell back to synchronous execution on the single Main thread**.
2. **High — `job.c` `posix_spawn` fast path disabled on macOS**:
   - `job.c:30-34` gates `JOB_HAVE_SPAWN` on `HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP && HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP`.
   - macOS has `posix_spawn_file_actions_addchdir_np` (since macOS 10.15) and **`POSIX_SPAWN_CLOEXEC_DEFAULT`**, NOT `addclosefrom_np`.
   - **Impact**: Every status-bar `#(...)`, plugin, and `run-shell` job on macOS fell back to `fork()`, duplicating the server's page tables on every tick.
3. **High — `xmalloc.c` 2 MiB `DONTFORK` chunk pool & per-thread slab cache disabled on macOS**:
   - `xmalloc.c:358-420` gates `xpool_chunk` (2 MiB `mmap` chunks + `MADV_DONTFORK` + 16-slot per-thread `slab_cache`) on `defined(__linux__) && defined(MADV_DONTFORK)`.
   - macOS's native kernel equivalent is **`minherit(mem, XPOOL_CHUNK_BYTES, VM_INHERIT_NONE)`**.
   - **Impact**: No per-thread slab caching (more allocator contention once workers run), no fast `munmap()` chunk return on pane kill (`NV-04`), and full COW page-table duplication on `forkpty()` (`spawn_pane()`).
4. **Medium (Hardening / Ergonomics)**:
   - `restart-exec.c:679` (`restart_probe_target()`): uses `posix_spawn_file_actions_addclosefrom_np` when available; on macOS, enable `POSIX_SPAWN_CLOEXEC_DEFAULT` so the Live Upgrade preflight probe child never inherits stray server FDs.
   - `pane-actor.c:1702, 1819, 2186`: thread naming only uses Linux `prctl(PR_SET_NAME, ...)`. On `__APPLE__`, use `pthread_setname_np(name)` (1-argument Darwin signature) so `ps -M` / Activity Monitor / Instruments cleanly show `tmux-kqueue`, `tmux-v0..`, `tmux-b0..`.

---

## 2. Implementation Requirements & XNU Gotchas

### Workstream A — Native `kqueue` Backend for `pane-actor.c` (+ `configure.ac`)

`pane-actor.c` is 5,066 lines, and **>95% is pure POSIX pthreads + C11/GCC atomics**. Only ~120 lines touch Linux `epoll`/`eventfd`. Do **not** fork or duplicate `pane-actor.c`! Instead, replace `PANE_ACTOR_EPOLL_BACKEND` with a clean two-backend selector:

```c
#if defined(HAVE_SYS_EPOLL_H) && defined(HAVE_SYS_EVENTFD_H) && \
    defined(HAVE_EPOLL_CREATE1) && defined(HAVE_EVENTFD)
#define PANE_ACTOR_BACKEND_EPOLL 1
#define PANE_ACTOR_ENABLED 1
#elif defined(HAVE_SYS_EVENT_H) && defined(HAVE_KQUEUE)
#define PANE_ACTOR_BACKEND_KQUEUE 1
#define PANE_ACTOR_ENABLED 1
#else
#define PANE_ACTOR_ENABLED 0
#endif
```

- **`configure.ac`**: Add `sys/event.h` to `AC_CHECK_HEADERS` and `kqueue` to `AC_CHECK_FUNCS` (keep existing `sys/epoll.h`, `sys/eventfd.h`, `epoll_create1`, `eventfd` intact!).
- **Preserve Linux behavior 100%**: Keep the exact Linux `epoll` + `eventfd` codepath working identically without introducing extra syscalls or regressions on Linux. Keep the `!PANE_ACTOR_ENABLED` stub block compiling cleanly too.
- **Exact touchpoints in `pane-actor.c` to abstract cleanly**:
  1. **Poller lifecycle** (`pool.epoll_fd` / `pool.epoll_wake_efd` → `pool.poll_fd` + backend-specific wake state, lines 274–282, 2384–2442, 2465–2467, 4814–4825, 4885–4890):
     - **XNU Trap #1 — No `kqueue1(O_CLOEXEC)` on macOS**: Call `kqueue()`, then **immediately** `fcntl(fd, F_SETFD, FD_CLOEXEC)` (fail & close if `fcntl` fails).
     - **Dispatcher wakeup**: Prefer native **`EVFILT_USER`** (`ident = 1`, registered once at startup with `EV_ADD | EV_CLEAR`, woken by `EV_SET(&ev, 1, EVFILT_USER, EV_ENABLE, NOTE_TRIGGER, 0, NULL); kevent(kq, &ev, 1, NULL, 0, NULL);`). Zero extra FDs, coalescing, thread-safe, and `EV_CLEAR` resets automatically upon delivery.
       - *Alternative*: non-blocking `FD_CLOEXEC` `pipe()` (if you use a pipe, remember macOS has **no `pipe2()`**, so call `pipe()` + `fcntl(F_SETFD, FD_CLOEXEC)` + `fcntl(F_SETFL, O_NONBLOCK)` on **both** ends, drain until `EAGAIN`, and include both FDs in `pane_actor_verify_cloexec()`).
  2. **Main notification channel** (`pool.main_efd`, lines 304–312, 364–388, 628, 2296, 2388, 2419–2428, 3582, 3688, 4822–4825, 4889):
     - On `PANE_ACTOR_BACKEND_KQUEUE`, replace `eventfd` with a non-blocking, `FD_CLOEXEC` `pipe()` (`main_pipe[2]`):
       - Register `main_pipe[0]` with libevent `event_set(&pool.main_event, main_pipe[0], EV_READ | EV_PERSIST, pane_actor_main_drain_cb, NULL)`.
       - `pane_actor_main_notify_poke()`: write 1 byte (`""`) to `main_pipe[1]`, retrying on `EINTR`, ignoring `EAGAIN`/`EWOULDBLOCK` (full pipe guarantees reader wake).
       - `pane_actor_main_notify_drain()`: **MUST loop `read(main_pipe[0], buf, sizeof buf)` (e.g. `char buf[64]`) until `n <= 0 && (errno == EAGAIN || errno == EWOULDBLOCK)`** (unlike `eventfd` where 1 read drains all).
       - **CRITICAL ordering**: Keep `pane_actor_main_drain_cb()` draining the pipe **before** `__atomic_store_n(&pool.main_notified_efd, 0, __ATOMIC_SEQ_CST)` and **before** locking `pool.main_ready_mutex` so no wakeup can ever be lost.
       - Close **both** `main_pipe[0]` and `main_pipe[1]` in `pane_actor_quiesce_pool()` and on startup error paths; verify `FD_CLOEXEC` on **both** in `pane_actor_verify_cloexec()`.
  3. **Actor registration / removal / rearm** (`pane_epoll_process_cmds` lines 2131–2177, `pane_actor_rearm_epoll` lines 429–444):
     - **XNU Trap #2 — `EV_ONESHOT` auto-deletes the kevent when it fires!**
       - Unlike `epoll` (`EPOLL_CTL_ADD` once, then `EPOLL_CTL_MOD` with `EPOLLONESHOT`), in `kqueue` an `EV_ONESHOT` event is **removed from the kqueue by the kernel upon delivery**.
       - Therefore `rearm` MUST submit `EV_SET(&kev, actor->pty_fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, actor); kevent(kq, &kev, 1, NULL, 0, NULL);`. (`EV_ADD` is idempotent: if already registered disabled, it enables+arms it; if auto-deleted after firing, it re-adds+arms it.)
       - And `EPOLL_CMD_DEL` submits `EV_SET(&kev, actor->pty_fd, EVFILT_READ, EV_DELETE, 0, 0, NULL); (void)kevent(kq, &kev, 1, NULL, 0, NULL);`, **ignoring `ENOENT`** (expected whenever the previous `EV_ONESHOT` already fired and was not re-armed).
     - **XNU Trap #3 — `EPOLL_CMD_ADD` pre-validation contract**:
       - `pane_actor_handover_to_pool()` (`pane-actor.c:2800`) calls `CMD_ADD` **before** disabling libevent `EV_READ` so any registration error rolls back cleanly on Main, while `actor->state` is still `PA_MAIN_OWNED` (so we must NOT deliver readable events yet!).
       - Register with `EV_SET(&kev, actor->pty_fd, EVFILT_READ, EV_ADD | EV_DISABLE, 0, 0, actor);` and check `kevent(kq, &kev, 1, NULL, 0, NULL) == 0`.
       - **Verify on real macOS XNU**: confirm `EV_ADD | EV_DISABLE` succeeds on Darwin `/dev/ptmx` PTY master FDs, delivers zero spurious events while disabled, and that subsequent `EV_ADD | EV_ENABLE | EV_ONESHOT` delivers `EVFILT_READ` immediately when buffered bytes are already waiting in the PTY!
     - **XNU Trap #4 — `EV_EOF` on Darwin PTY slave close**:
       - When a child closes the PTY slave on macOS, `kevent` fires `EVFILT_READ` with `flags & EV_EOF` (often `data == 0`). Our worker `read()` returns `0` (or `-1`/`EIO`), which already pushes `SE_EOF` and sets `eof_seen = 1` (`pane-actor.c:1142-1165`). Verify this explicitly in tests so closing panes never spins or hangs!
     - **XNU Trap #5 — `kevent()` `timespec` timeout & `EV_ERROR`**:
       - Pass `NULL` for `timeout_ms < 0`, else `struct timespec ts = { timeout_ms / 1000, (timeout_ms % 1000) * 1000000L }`.
       - In the `events[i]` dispatch loop: if `events[i].filter == EVFILT_USER` (or wake pipe), continue (no drain needed for `EVFILT_USER` with `EV_CLEAR`). If `events[i].flags & EV_ERROR`, ignore/handle cleanly (do not treat `events[i].udata` as a corrupt pointer!).
     - **XNU Trap #6 — Thread exit / shutdown race with `EVFILT_USER`**:
       - `pane_actor_quiesce_pool()` sets `pool.stopping = 1` (`SEQ_CST`) then calls `pane_actor_wake_poller()`. Verify `kevent()` immediately wakes from infinite wait (`NULL` timeout) and joins cleanly under both normal shutdown and 25× consecutive `restart-server` (`S03`).
     - **XNU Trap #7 — `kqueue` FD is NOT inherited across `fork()`**:
       - That's actually helpful for `forkpty()`, AND `FD_CLOEXEC` protects `execve()`/`fexecve()`. Still verify `lsof -p` shows exact FD parity across 10×/25× Live Upgrades (`F09` / `S03`).
  4. **Thread naming** (`pane-actor.c:1702, 1819, 2186`):
     ```c
     static void
     pane_actor_set_thread_name(const char *name)
     {
     #if defined(__linux__) && defined(HAVE_PRCTL)
         prctl(PR_SET_NAME, name, 0, 0, 0);
     #elif defined(__APPLE__)
         pthread_setname_np(name);
     #else
         (void)name;
     #endif
     }
     ```
     Name the poller thread `"tmux-kqueue"` (on kqueue) or `"tmux-epoll"` (on epoll), visible workers `"tmux-v%u"`, background workers `"tmux-b%u"`.
  5. **Keep Lock Ordering Levels 1–5 strictly acyclic** (see header comment in `pane-actor.c:7-18` and `handoff/xnu/reference/08-pane-actor-v2-orchestrator-design.md`). Never hold `actor->ctrl_mutex` across `kevent()` blocking waits or `CMD_ADD`/`CMD_DEL`.

---

### Workstream B — `job.c` & `restart-exec.c` macOS `posix_spawn` (`POSIX_SPAWN_CLOEXEC_DEFAULT`)

1. **`job.c`** (lines 30–35 & 105–134):
   - Currently:
     ```c
     #if defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP) && \
         defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
     #include <spawn.h>
     #define JOB_HAVE_SPAWN
     #endif
     ```
   - **Important header-order note**: `POSIX_SPAWN_CLOEXEC_DEFAULT` is a macro in `<spawn.h>`, NOT an autoconf macro unless you check it in `configure.ac`. Either include `<spawn.h>` first (guarded by `HAVE_SPAWN_H` or `HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP`) and then check `defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) || defined(POSIX_SPAWN_CLOEXEC_DEFAULT)`, OR add an `AC_CHECK_DECL([POSIX_SPAWN_CLOEXEC_DEFAULT], ...)` check in `configure.ac`.
   - In `job_spawn_shell()`:
     - When using `POSIX_SPAWN_CLOEXEC_DEFAULT` (and not `addclosefrom_np`):
       - Include `POSIX_SPAWN_CLOEXEC_DEFAULT` in `posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_CLOEXEC_DEFAULT)`.
       - Skip `posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1)` — `POSIX_SPAWN_CLOEXEC_DEFAULT` automatically closes every FD except those targeted by `adddup2`/`addopen` (`0`, `1`, `2`).
       - Keep `adddup2(fd, STDIN_FILENO)`, `adddup2(fd, STDOUT_FILENO)`, and `adddup2(fd, STDERR_FILENO)` / `addopen(STDERR_FILENO, _PATH_DEVNULL, ...)` intact (on XNU, `adddup2(fd, target)` explicitly clears close-on-exec for `target` even if `fd == target`).
     - Verify `job.c` works for: `#()` status commands, `run-shell`, `if-shell`, non-existent `cwd` fallback (`cwd -> $HOME -> /`), `JOB_SHOWSTDERR` on & off, and that child inherits **zero** FDs >= 3 (`lsof`).
2. **`restart-exec.c`** (lines 650–720):
   - In `restart_probe_target()`: when `!defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)` and `defined(POSIX_SPAWN_CLOEXEC_DEFAULT)`, add `POSIX_SPAWN_CLOEXEC_DEFAULT` to `attr` flags (`posix_spawnattr_setflags`). Since `checkpoint_fd -> 0`, `outpipe[1] -> 1`, `errpipe[1] -> 2` are all explicitly `adddup2`'d, all other server FDs are closed cleanly in the probe child!

---

### Workstream C — `xmalloc.c` macOS `minherit(..., VM_INHERIT_NONE)` 2 MiB Chunk Pool

- Inspect `xmalloc.c:25-27`, `210-218`, `358-495`, `610-708`:
  - Replace `#if defined(__linux__) && defined(MADV_DONTFORK)` with a clean capability macro:
    ```c
    #if defined(__linux__)
    #include <sys/mman.h>
    #if defined(MADV_DONTFORK)
    #define XPOOL_USE_CHUNKS 1
    #endif
    #elif defined(__APPLE__)
    #include <sys/mman.h>
    #include <mach/vm_inherit.h>
    #if defined(VM_INHERIT_NONE)
    #define XPOOL_USE_CHUNKS 1
    #endif
    #endif
    ```
  - Use `MAP_ANONYMOUS` with `#ifndef MAP_ANONYMOUS / #define MAP_ANONYMOUS MAP_ANON / #endif`.
  - Immediately after `mmap(...)` in `xpool_chunk_alloc_slab()`:
    ```c
    #if defined(__linux__) && defined(MADV_DONTFORK)
        (void)madvise(mem, XPOOL_CHUNK_BYTES, MADV_DONTFORK);
    #elif defined(__APPLE__) && defined(VM_INHERIT_NONE)
        (void)minherit(mem, XPOOL_CHUNK_BYTES, VM_INHERIT_NONE);
    #endif
    ```
  - **Double-check child safety**: Confirm no `fork()` / `forkpty()` child path touches any `xpool`-allocated grid memory before `execve()`/`_exit()`. (In tmux, `spawn_pane()` calls `fdforkpty()` and immediately sets up stdio/env/exec; `job_run()` with `JOB_PTY` likewise immediately execs; `restart-exec.c` uses `posix_spawn` + `execve`.) Still verify thoroughly under macOS stress (`split-window` / `new-window` / `respawn-pane` / `run-shell` with 100k+ rich scrollback active!).
  - **Verify `jemalloc` interplay**: The macOS shipping release links static `jemalloc` (`--enable-jemalloc`). Test with **both** system malloc AND `--enable-jemalloc`, and verify `NV-04` RSS reclamation drops immediately via `munmap()` when large panes are killed.

---

### Workstream D — Investigate Any Remaining macOS-Specific Lag

Once Workstreams A, B, C are in place, **measure on real Apple Silicon macOS** (comparing baseline `ff2d9a062` vs your adapted build!). If anything still feels laggy or misses Matrix v2 gates on macOS, profile with `sample` / `xctrace` / `dtrace` and check:
- macOS PTY buffer sizes & `tty.c` write batching / `TTY_BLOCK` thresholds on outer terminal (Ghostty / iTerm2 / Terminal.app / Alacritty);
- `sysconf(_SC_NPROCESSORS_ONLN)` on Apple Silicon (P-cores + E-cores: check whether default `bg_max = clamp(nproc, 4, 32)` and `vis_max = 8` behave well on M-series Macs without E-core throttling);
- `clock_gettime(CLOCK_MONOTONIC, ...)` overhead on Darwin (fast commpage call, should be ~15–30 ns — verify no surprise overhead in `mono_ns()`).

---

## 3. Mandatory Build, Test & Benchmark Verification Plan

> **Socket & temp cleanup discipline**: Always isolate every test/benchmark server behind a dedicated `-S <path>` inside a run-owned temp dir (never touch live user tmux servers!). After every run, confirm `ps -ef | grep tmux` has zero orphaned test servers and remove temp socket dirs.

### Step 0 — Baseline Capture (Before Editing!)
Build baseline `ff2d9a062` cleanly on macOS (e.g. out-of-tree `/tmp/build-baseline`) so you have exact **Before vs After** numbers on the same Mac:
- Record baseline `tmux -V`, `ps -M` thread count (should be 1 thread on `ff2d9a062`), Matrix v2 Tier 1 (or Tier 2), and `run_scaling_v2.py` (`1, 4, 8, 15` panes).

### Step 1 — Build Matrix on macOS (`feat/adapt-xnu`)
Build and verify **all 3+ targets**:
1. **Release build** (matching `release/build.py` macOS shipping flags as closely as possible: `clang -O2 -g -fno-omit-frame-pointer -pthread`, `--disable-debug --enable-utf8proc`, plus `--enable-images` and `--enable-jemalloc` if installed via Homebrew).
2. **ASan + UBSan build**: `CC=clang CFLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined" LDFLAGS="-fsanitize=address,undefined"`.
3. **TSan build**: `CC=clang CFLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=thread" LDFLAGS="-fsanitize=thread"`.
4. **Syntax check of Linux epoll + fallback stubs**: Verify `-DPANE_ACTOR_ENABLED=0` stub path compiles cleanly with `-Wall -Wextra -Wshadow -Wmissing-prototypes -Wstrict-prototypes` and double-check all `#ifdef PANE_ACTOR_BACKEND_EPOLL` blocks didn't break syntax or leave unused variables/functions.

Verify thread topology on live test server:
- Start isolated server with 2+ panes -> `ps -M -p <pid>` / `sample <pid> 1` MUST show `tmux-kqueue`, `tmux-v0..`, `tmux-b0..` threads alive and active!

### Step 2 — Concurrency, Torture & macOS-Specific Unit Verification (`handoff/xnu/suites/pane-actor/`)
1. **Targeted Concurrency & Edge-Case Suite (14 tests under `TMUX_WORKER_THREADS=1`)**:
   ```bash
   python3 handoff/xnu/suites/pane-actor/test_codex_fixes.py --tmux <asan-bin> --mode asan --san-dir /tmp/xnu-san-codex-asan
   python3 handoff/xnu/suites/pane-actor/test_codex_fixes.py --tmux <tsan-bin> --mode tsan --san-dir /tmp/xnu-san-codex-tsan
   ```
   **Gate**: **14/14 PASS** on BOTH ASan+UBSan and TSan, **0 sanitizer errors**.
2. **High-Concurrency Torture Suite**:
   ```bash
   python3 handoff/xnu/suites/pane-actor/torture_pane_actor.py --tmux <asan-bin> --mode asan --san-log-dir /tmp/xnu-san-torture-asan
   python3 handoff/xnu/suites/pane-actor/torture_pane_actor.py --tmux <tsan-bin> --mode tsan --san-log-dir /tmp/xnu-san-torture-tsan
   ```
   **Gate**: **PASS** on BOTH ASan+UBSan and TSan, **0 sanitizer errors**.
3. **Dedicated XNU Verification Script** (write under `handoff/xnu/suites/pane-actor/verify_xnu.py` and run on Release + ASan + TSan):
   - `kqueue` `EV_ADD | EV_DISABLE` -> `EV_ADD | EV_ENABLE | EV_ONESHOT` immediate delivery of pre-buffered PTY data;
   - `kqueue` `EV_EOF` on sudden pane exit & rapid create/kill churn (50 panes);
   - `job.c` `posix_spawn` + `POSIX_SPAWN_CLOEXEC_DEFAULT`: `#()` status command + `run-shell` with `cwd` fallback + `lsof` asserting child has ONLY fds 0/1/2 (zero leaked kqueue/pipe/PTY/socket FDs);
   - `xmalloc.c` `minherit(VM_INHERIT_NONE)`: 100k+ rich scrollback + 20× `split-window`/`new-window` (`forkpty`) + `kill-pane` RSS drop check (`ps -o rss=`).

### Step 3 — Benchmark Matrix v2.0 (`handoff/xnu/suites/matrix-v2/`)
> **Small Darwin harness adaptation needed first**:
> - `handoff/xnu/suites/matrix-v2/run_v2.py:382`: guard `os.sched_getaffinity(0)` with `sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else list(range(os.cpu_count() or 1))`.
> - `handoff/xnu/suites/matrix-v2/instrumentation/proc.py`: add Darwin fallback (using `ps -axo pid,ppid,rss,utime,stime,comm` / `lsof` instead of `/proc` & `/sys/fs/cgroup`).
> - Check `suites/v2_common.py` / `suites/nav_lifecycle.py` for any other `/proc` assumptions if hit.

Run full **Tier 2** (`100k` rich rows, `--realistic-config`, all 23 checks):
```bash
python3 handoff/xnu/suites/matrix-v2/run_v2.py \
  --binary <release-bin> --tier 2 --realistic-config /tmp/xnu-matrix-tier2
```
Also run baseline `ff2d9a062` (`--tier 1` or `--tier 2`) for direct A/B comparison!
- **Gate**: **23/23 PASS**, `client_discarded = 0`, verify `RS-01`, `RS-04`, `CM-01..06`, `UI-01..03`, `MC-01..02`, `NV-01..04`, `AGENT-CTRL`, `CAP-RICH-16M/32M/64M` all green with dramatic improvement over single-threaded `ff2d9a062`.

### Step 4 — C-Producer Peak & Horizontal Scaling (`handoff/xnu/suites/pane-actor/`)
> **Small Darwin harness adaptation needed first**:
> - `run_scaling_v2.py:31-45`: replace `/proc/{pid}/status` & `/proc/{pid}/task` with macOS `ps -M` / `ps -o rss=,nlwp=` (or `proc_pidinfo` via ctypes) so RSS, thread count, and CPU work on Darwin.
> - Compile `c_producer.c`: `clang -O2 -o /tmp/c_producer handoff/xnu/suites/pane-actor/c_producer.c`.

Run Before (`ff2d9a062`) vs After (`feat/adapt-xnu`):
```bash
python3 handoff/xnu/suites/pane-actor/run_scaling_v2.py \
  --binary <release-bin> --producer /tmp/c_producer \
  --panes 1,2,4,8,15,32 --out-dir /tmp/xnu-scaling
```
- **Verify**: Multi-core linear scaling across `1 -> 2 -> 4 -> 8 -> 15` panes on Apple Silicon (both Pure ASCII and Ultra-Rich `R1+R2+R3`), sub-ms / low-ms FG P50/P99 latency, and bounded thread count (`1 kqueue + V + M`).

### Step 5 — Live Upgrade Suite on macOS (`handoff/xnu/suites/live-upgrade/`)
> **Small Darwin harness adaptation needed first**:
> - `run_live_upgrade_suite.py` reads `/proc/{pid}/fd`, `/proc/{pid}/exe`, `/proc/{pid}/status`, and calls `os.memfd_create` in `F06`. Add clean Darwin helpers (`lsof -p <pid>` for FD count/targets, `ps -o rss=` for RSS, `tempfile.TemporaryFile` fallback for `memfd_create`; skip Linux-only `/proc/<pid>/exe` inode assertions cleanly where Darwin lacks them or verify via `display-message -p '#{version}'` + `#{server_restart_generation}`).
> - Compile `producer.c`: `clang -O2 -o /tmp/lu_producer handoff/xnu/suites/live-upgrade/producer.c`.

Run the Live Upgrade suite (especially `F01`, `F02`, `F06`, `F09` exact FD count across 10 upgrades proving `kqueue` + `main_pipe` have zero FD leaks, `F10..F17`, `S01..S05`) + upgrade from `ff2d9a062` (`v3.9-io256.5`) → `feat/adapt-xnu`!

### Step 6 — Upstream `regress/*.sh`
Run from `cd regress/`:
- Run all non-image regression scripts (`sh <test>.sh`, or full set if `libpng` enabled) and compare against `ff2d9a062` baseline.
- **Gate**: **0 new regressions**.

### Step 7 — Review, Report & Push
1. Review your full `git diff ff2d9a062..HEAD -- ':!handoff' ':!HANDOFF-MACOS-XNU.md'` carefully (and run Codex review if available on the Mac!) checking:
   - Zero race conditions on `kqueue` `EV_ONESHOT` / `EV_DELETE` / `quiesce_pool` / `main_pipe`;
   - Zero FD leaks (`FD_CLOEXEC` on every kqueue/pipe fd + `POSIX_SPAWN_CLOEXEC_DEFAULT` in `job.c` and `restart-exec.c`);
   - Zero regressions to the Linux `PANE_ACTOR_BACKEND_EPOLL` path;
   - `git diff --check` clean (no trailing whitespace / conflict markers).
2. Write a concise, data-backed summary report to **`handoff/xnu/MACOS-XNU-REPORT.md`** containing:
   - Exact macOS machine / OS / CPU / compiler / jemalloc details;
   - Summary of code changes & any XNU-specific discoveries;
   - Before (`ff2d9a062`) vs After (`feat/adapt-xnu`) tables for:
     - Benchmark Matrix v2.0 Tier 2 (all 23 cases);
     - C-Producer Single Visible + Horizontal Scaling (`1..32P` ASCII & Ultra-Rich);
     - Concurrency Torture + Targeted 14-test ASan/UBSan & TSan results;
     - Live Upgrade + `verify_xnu.py` + `regress/*.sh` results.
3. Commit cleanly on `feat/adapt-xnu` (separate commits for tmux C changes vs harness Darwin tweaks & report, so we can cleanly cherry-pick or drop `handoff/` before merging to `perf/output-parse-grid`!) and push `feat/adapt-xnu` to `ZHDI-1/tmux`.
