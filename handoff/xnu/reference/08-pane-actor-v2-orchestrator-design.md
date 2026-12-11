# 第 8 篇：M:N `PaneActor` 线程编排器与物理双池调度架构设计（`pane-actor-v2`）

> **文档状态**：Architecture Design v1.1（**Approved / Locked** — 2026-12-11）  
> **开发基线**：先将 `feat/upstream-sync-20261209`（`4a7a7faf`）快进合入 `checkouts/main`（`perf/output-parse-grid`），随后切出独立工作树 `checkouts/pane-actor-v2`（分支 `feat/pane-actor-v2`）迭代实施。  
> **定位**：彻底重构 `io256` Layer 4 线程模型与调度核心，完整替代并清理旧版 `pane-io.c` + `pane-worker.c` 的 `2N` 线程“W 形双跳”实现，落位为 [pane-runtime.h](file:///home/zhdi/build_part/tmux/checkouts/main/pane-runtime.h) 之后的第二代运行时后端 **`pane-actor-v2`**。  
> **前置关联**：[05-io256-pane-workers-bugs-and-frontier.md](file:///home/zhdi/build_part/tmux/audit/architecture-guide/05-io256-pane-workers-bugs-and-frontier.md) · [06-io256-live-upgrade-and-runtime-decoupling.md](file:///home/zhdi/build_part/tmux/audit/architecture-guide/06-io256-live-upgrade-and-runtime-decoupling.md) · [Scaling 基线报告](file:///home/zhdi/build_part/tmux/audit/scaling-20261208/out-v2/SCALING-REPORT.md)

---

## 0. 执行摘要、已锁定决策与目标指标

### 0.1 已锁定核心架构决策（Locked）

| # | 架构维度 | 已锁定方案 | 核心依据 |
|---|---|---|---|
| **D1** | **开发基线** | 先将 `feat/upstream-sync-20261209` (`4a7a7faf`) 合入 `checkouts/main`，再从 `main` 切出 `feat/pane-actor-v2`（同时保留 `4a7a7faf` 预编译二进制作为跨版本双向热升级 `v1 ↔ v2` 对照基准） | 避免长期分叉；合入后可直接在 `feat/pane-actor-v2` 彻底清理老 `v1` 遗留代码 |
| **D2** | **物理双池（`V + M`）与规模** | **可见专用快车道池 `V`**（懒启动，按峰值可见 Pane 数增长并封顶于 `clamp(N_vis_peak, 2, 8)`，可由 `TMUX_VISIBLE_WORKERS` 覆盖；**绝不承接任何 `P3` 隐藏或 `P4` 后台 Reflow 任务**）+ **后台池 `M = clamp(nproc, 4, 32)`**（可由 `TMUX_WORKER_THREADS` 覆盖） | 99.9% 常见布局（≤8 可见分屏）下物理等价于可见 Pane 1:1 独占核级隔离；切窗只需改原子 `qos_tier`，0 线程启停/迁移竞态；32–64 核机可充分释放隐藏多 Pane 吞吐 |
| **D3** | **I/O 多路复用拓扑** | **`1` 个独立轻量 `epoll` 派发线程**（`EPOLLONESHOT`）+ `V + M` 双池 Worker（外加既有按需单发 `server_trim_thread` ≤ 1，全服总后台线程严格封顶 **`≤ V + M + 2`**） | 消除静态分片下的热点倾斜与长 Reflow 饿死同核焦点 Pane 问题 |
| **D4** | **Headless 极限 2 拷贝优化** | 在 `SCREEN_WRITE_HEADLESS` 下绕过 `s->write_list`（消除 `screen_write_collect_ascii_store` 的 `cl->data` 中间 `memcpy` 与 `citem` 链表分配/丢弃开销），从 `read` 栈缓冲直写 `grid_view_set_cells()` | 将普通 ASCII / 彩色 SGR / UTF-8 路径从 **3 次拷贝压到理论极限 2 次拷贝**（1 次 Kernel→L1 栈 `read` + 1 次解码写 `xpool` `grid`） |
| **D5** | **可见 Pane 发布策略** | **Viewport-Only 不可变帧**（`struct pane_render_frame` 仅拷贝 `sy` 个行描述符并 `xpool_retain` 非空 cell，**绝不碰历史 Radix Tree `gd->rows`**；超载时 Worker 原子覆盖直接丢弃未绘制旧帧） | 可见 Pane 200+ MiB/s 暴吐滚屏时历史 Radix Tree 全程维持 `refs == 1`（0 Radix Branch COW），且 Main 按外层能力自动合帧 |
| **D6** | **推进节奏与老代码清理** | **Wave 1 合并落地 `M1 + M2` 核心**（双池 + 持久 `ictx` + `input_host_ops` + Headless 直写 + 隐藏 Pane 原地直读 + 同步屏障 + Global Tick Budget/QoS）→ **Wave 2 落地 `M3` 可见合帧 + 原生 BSU/ESU + 彻底删除老 `v1` 架构全部代码与废弃字段** | 快速到达完整目标态，拒绝新旧两套并发框架长期并存带来的维护与回归债务 |

### 0.2 现状瓶颈基线 vs 目标指标

基于 `4a7a7faf` 的 [SCALING-REPORT.md](file:///home/zhdi/build_part/tmux/audit/scaling-20261208/out-v2/SCALING-REPORT.md)（32 物理核，无节流 C 生产者，`120×40`，`history=10000`）：

| 维度 | 旧版 `pane-io-v1` 实测 | 物理根因 | `pane-actor-v2` 目标 |
|---|---|---|---|
| **纯 ASCII 横向扩展** | `1P 79.0` → `8P 261.0` → **`32P 260.7 MiB/s`**（`3.30×` 横盘；Main **91.8%**，Worker `4.70c`） | 每 4–64 KiB 槽位走“Reader → Main → Worker → Main”W 形双跳；每次 `snapshot` + `input_worker_clone` (`evbuffer_new`/`xmalloc`) + 两次 pipe 唤醒打满单核 Main | 隐藏 Pane 数据面 0 过 Main，32P 聚合冲击 **`≥ 800 MiB/s – 1.5+ GiB/s`**，Main CPU **`< 10%`** |
| **超富文本 (`R1+R2+R3`) 扩展** | `1P 27.4` → `15P 113.5` → **`32P 127.1 MiB/s`**（`4.64×`；Main **89.0%**，Worker `7.62c`） | 同上 + 跨 64 KiB 槽尾切包回 Main + `write_list` 中间拷贝与 `citem` 抖动 | 32P 聚合冲击 **`≥ 350–600+ MiB/s`**，单 Pane 富文本吞吐同步提升 |
| **32P 洪峰前台延迟（FG P99）** | ASCII **`15.3 ms`** / Rich **`33.63 ms`**（随 `N` 线性恶化） | 每 Pane 独立回调无全局 Tick 预算，无可见/后台物理隔离 | 32P / 64P 满载下 FG P99 **`≤ 3.0 ms`**（ASCII & Rich），与 `N` 完全解耦 |
| **线程数与 TLS 内存驻留** | **`2N + 2`**（100 Pane ≈ 202 线程、100 份 `xpool` TLS cache） | 1 Pane 死绑 1 Gather 线程 + 1 Worker 线程 | **常数有界 `≤ V + M + 2`**，开 500 Pane 也恒定封顶 |
| **热升级兼容性** | `v1` 22/22 PASS，停顿 < 1s | — | **V1 线格式 0 行改动**，支持 **`v1 (4a7a7faf)` ↔ `v2` 双向跨架构热升级** |
| **历史 OSC 66 资格退化** | 历史深处残留 1 条 OSC 66 即永久退回主线程 | `grid_worker_eligible()` 静态一刀切禁用 | 无图片时允许 OSC 66 在 `PaneActor` 内直接解析与异步 reflow |

---

## 1. 顶层架构：逻辑 4 层树，物理 2 层并发 + `V + M` 物理双池

### 1.1 为什么是“逻辑 4 层树 + 物理 2 层并发”？

从对象归属看，tmux 保持 `Server → Session → Window → Pane` 四级逻辑层次；从物理并发看，**不把 `Session`/`Window` 拆成独立并发 Worker**，而是严格分为 **Control/Render 平面（Main）** 与 **Terminal Data 平面（`N` 个无线程 `PaneActor`）**：

- `Session`/`Window` 控制面 CPU 占比 `< 0.5%`，且 tmux 中 `link-window` 允许 **1 个 Window 同时挂在多个 Session 下（N:M，并非严格树）**，未来 `Mirror Pane` 也允许 1 个终端跨多 Window/Session；保留 Main 单线程控制面可让全部 `cmd-*.c` / `layout.c` / `format.c` 保持零锁原子性，杜绝分布式多 Actor 死锁。
- 95%+ CPU 全部来自 Pane 数据面（PTY 读、VT/UTF-8 解析、Grid/History 写入与淘汰、大历史 Reflow），由 **`V` 个可见专用 Worker + `M` 个后台 Worker** 并发消化。

### 1.2 全景双平面 + 物理双池拓扑

```mermaid
flowchart TB
    subgraph PTY["Kernel PTY Masters (N active panes)"]
        FD0["pty_fd (Focused / P1)"]
        FD1["pty_fd (Visible / P2)"]
        FDN["pty_fd (Hidden / P3)"]
    end

    subgraph IO["Epoll Dispatcher Thread (1 thread, FD_CLOEXEC)"]
        EP["epoll_wait (EPOLLONESHOT) -> Route by atomic qos_tier"]
    end

    subgraph VPOOL["Visible Fast-Lane Pool (V = clamp(N_vis_peak, 2, 8) threads)"]
        direction LR
        VQ["Visible Queue: P1 Focused / P2 Visible ONLY (NEVER P3/P4)"]
        VW0["VisWorker #0..V-1 + xpool TLS + retired_rows TLS"]
        VQ <--> VW0
    end

    subgraph BPOOL["Background Pool (M = clamp(nproc, 4, 32) threads)"]
        direction LR
        BW["BgWorker #0..M-1: Local P3 RR Queue + Work-Stealing + P4 Reflow/Retire"]
    end

    subgraph ACTORS["N PaneActors (Pure Heap Structs, 0 Dedicated Threads)"]
        PA["struct pane_actor: pty_fd + persistent ictx + live_screen + row_tail + se_ring + pending_frame"]
    end

    subgraph MAIN["Main Coordinator (1 libevent Thread, Global Tick Budget 350us)"]
        M0["P0: Client Keys / cmdq / Sessions / Windows / Layouts / Hooks"]
        M1["Unified Drain Pass (1 shared eventfd): P1 -> P2 -> P3 RR"]
        M2["Visible Renderer (tty-draw.c) + Serialized PTY Outbound (wp->event EV_WRITE)"]
        M3["Live Upgrade Firewall 1: struct pane_runtime_ops (pane-actor-v2)"]
    end

    FD0 --> EP
    FD1 --> EP
    FDN --> EP
    EP -->|"P1 / P2"| VQ
    EP -->|"P3"| BW
    VPOOL <-->|"CAS PA_RUNNING: read(pty_fd) -> direct grid write (2 copies)"| ACTORS
    BPOOL <-->|"CAS PA_RUNNING: read(pty_fd) -> direct grid write (2 copies)"| ACTORS
    BPOOL -.->|"Assist P1/P2 if VPOOL saturated (>V visible splits)"| VQ
    PA -->|"Visible frame ready OR side_effect OR barrier ack (1 shared eventfd)"| MAIN
    PA -.->|"Hidden pure screen-local: 0 wakeup to Main, direct re-arm EPOLLONESHOT"| EP
    MAIN -->|"Sub-ms Barrier (sync_screen / acquire_main / resize / quiesce)"| ACTORS
    MAIN -->|"Serialized PTY Write (send-keys + SE_PTY_REPLY)"| PTY
```

### 1.3 端到端数据拷贝审计（Headless Direct-to-Grid 极限 2 拷贝）

| 路径 | 旧版 `pane-io-v1` 拷贝次数 | `pane-actor-v2` 拷贝次数 | 详细说明 |
|---|---|---|---|
| **纯 ASCII 整行快路径** (`input_try_lines` → `grid_scroll_history_lines`) | 2 次（且 64 KiB slot 跨核迁徙） | **2 次（同核 L1/L2 热栈）** | #1 Kernel→栈 `read(64 KiB)`；#2 解码展开写 `xpool` `gl->celldata`（Radix 仅值拷 40B 描述符） |
| **普通 ASCII / SGR 彩色 / UTF-8 路径** (`input_parse` → `screen_write_collect_*`) | **3 次 + 全量 `citem` 分配/丢弃**（`read` → `write_list[cy].data` → `celldata`，最后 HEADLESS 全部 `discard`！） | **2 次（0 `write_list` / 0 `citem`！）** | **Headless Direct-to-Grid**：`SCREEN_WRITE_HEADLESS` 下在 `screen_write_collect_add_ascii()` 与 `screen_write_collect_add_utf8()` 直接调 `grid_view_set_cells()` + 推进 `s->cx`，彻底跳过 `s->write_list` 与 `citem` |
| **进入 Grid 后 → 隐藏 Pane** | 每次 64 KiB 拷贝 `sy` 行 viewport + `tabs` + `ictx` | **0 次** | 权威 `live_screen` 原地驻留 Worker，不发布任何快照 |
| **进入 Grid 后 → 可见 Pane 渲染** | 每次 64 KiB 拷贝 + 抬升 `gd->rows` 引用触发 Radix COW | **仅每帧拷贝 `sy` 行描述符（~1.6 KiB），cell 正文 0 拷贝，0 历史 Radix COW** | `pane_render_frame` 仅 `xpool_retain` 非空视口行，不触碰 `gd->rows`，未画旧帧在 Worker 原地覆盖释放 |

---

## 2. 核心数据结构与所有权矩阵

### 2.1 状态所有权铁律

| 对象 / 字段组 | `PA_MAIN_OWNED` 写者 | `PA_ACTOR_OWNED` 写者 | 跨线程只读 / 交互方式 |
|---|---|---|---|
| `clients`, `sessions`, `windows`, `layout_cell`, `cmdq`, `options`, `hooks`, `paste_stack` | Main | Main | Worker **严禁解引用 `actor->wp`**；仅读不可变 `actor->cfg` 快照 |
| `wp->base.title`, `titles`, `path`, `progress_bar`, `wp->program_*`, `wp->cmd_*`, `wp->palette`, `wp->flags` | Main | Main | Worker 经 `se_ring` 异步上抛由 Main 应用 |
| `wp->event` (`EV_WRITE`), `ictx->requests` | Main | Main | Worker 回复经 `SE_PTY_REPLY` 由 Main 串行入队，0 `pty_fd` 并发写 |
| `actor->live_screen`（`grid`, `row_tail`, `cx/cy`, `cstyle/ccolour`, `mode`, `rupper/rlower`, `tabs`, `hyperlinks`, `sized_text`） | Main（已挂回 `wp->base`） | **当前 CAS 持有 `PA_RUNNING` 的唯一 Worker** | 可见渲染读 `pending_frame`；控制面读调 `pane_actor_sync_screen()`；控制面写调 `pane_actor_acquire_main()` |
| `actor->ictx`（完整 17 态 FSM、`since_ground`、`input_buf`、`old_cell/cx/cy/mode`、`ground_deadline_ns`） | Main（已挂回 `wp->ictx`） | **唯一 `PA_RUNNING` Worker** | 仅在 `PA_MAIN_OWNED` 或屏障后由 Main 读取 |
| `actor->pub_meta`（`hsize`, `cx`, `cy`, `mode`, `cstyle`, `ccolour`, `bytes_received`, `scroll_generation`, `last_output_ns`） | Main | Worker 量子尾 `RELEASE` 更新 | Main 任意时刻原子无锁读（供 `format.c`、滚动条、按键模式判断） |
| `wp->base.grid`（`PA_ACTOR_OWNED` 期间） | Main | **仅 Main 写（存放渲染帧视口或同步快照）** | 严格满足结构自洽：`wp->base.grid->hsize` 恒等于 `wp->base.grid->rows` 实际行数（viewport-only 态下 `hsize == 0 && rows == NULL`）；滚动条与 `#{history_size}` 统一走 `window_pane_history_size(wp)` |

### 2.2 核心结构体设计（`pane-actor.h`）

```c
enum pane_qos_tier {
	PANE_QOS_FOCUSED    = 0, /* P1: Active pane on >=1 attached client -> Visible Pool */
	PANE_QOS_VISIBLE    = 1, /* P2: Other visible pane on >=1 attached client -> Visible Pool */
	PANE_QOS_BACKGROUND = 2, /* P3: Hidden window / detached session -> Background Pool */
	PANE_QOS_REFLOW     = 3, /* P4: Heavy async width reflow / large-grid retire -> Background Pool */
};

enum pane_actor_state {
	PA_MAIN_OWNED   = 0, /* Authoritative screen+ictx live on wp->base/wp->ictx */
	PA_IDLE         = 1, /* Actor-owned, sleeping (fd armed in epoll or EOF) */
	PA_QUEUED       = 2, /* Actor-owned, enqueued in visible or background runqueue */
	PA_RUNNING      = 3, /* Exclusively executing on 1 worker thread */
	PA_HANDOFF_MAIN = 4, /* Paused on Class-(d) barrier sequence waiting for Main */
	PA_QUIESCED     = 5, /* Quiesced for live upgrade or teardown */
};

struct pane_actor_config {
	uint32_t	gen;
	uint8_t		scroll_on_clear;
	uint8_t		extended_keys;       /* 0 / 1 / 2 */
	uint8_t		set_clipboard;       /* 0 / 1 / 2 */
	uint8_t		cursor_style;
	uint8_t		allow_set_title;
	uint8_t		allow_rename;
	uint8_t		allow_passthrough;
	uint8_t		has_pipe_or_control; /* Forces Main-owned raw delivery */
	u_int		xpixel, ypixel;
	size_t		input_buffer_size;
};

struct pane_actor_pub_meta {
	u_int		hsize;
	u_int		cx, cy;
	int		mode;
	int		cstyle, ccolour;
	uint64_t	bytes_received;
	uint64_t	scroll_generation;
	uint64_t	last_output_ns;
	uint64_t	frame_seq;
};

/* Viewport-Only immutable render frame: does NOT touch gd->rows! */
struct pane_render_frame {
	u_int			 sx, sy;
	u_int			 cx, cy;
	u_int			 rupper, rlower;
	int			 mode;
	int			 cstyle, ccolour;
	u_int			 hsize_hint;
	uint64_t		 frame_seq;
	struct hyperlinks	*hyperlinks;  /* Owned copy/ref */
	struct grid_line	*viewport;    /* sy entries; celldata/extddata xpool_retained */
	uint64_t		 dirty_lo, dirty_hi;
	int			 full_redraw;
};

enum pane_side_effect_type {
	SE_ACTIVITY,          /* Coalesced (<=1 per 200ms per hidden pane) */
	SE_BELL,              /* C0 BEL */
	SE_TITLE_SET,         /* OSC 0/2 / APC title */
	SE_TITLE_PUSH,        /* CSI 22t */
	SE_TITLE_POP,         /* CSI 23t */
	SE_PATH_SET,          /* OSC 7 / OSC 9;9 */
	SE_PROGRESS_SET,      /* OSC 9;4 */
	SE_PROGRAM_STATUS,    /* OSC 7501 set/clear */
	SE_OSC133_PROMPT,     /* OSC 133 A/N (flags: 2-bit prompt_seen) */
	SE_OSC133_CMD_START,  /* OSC 133 C (+ cmd_line + ts) */
	SE_OSC133_CMD_END,    /* OSC 133 D (+ exit_status + ts) */
	SE_WINDOW_RENAME,     /* ESC k ... ST */
	SE_THEME_MODE,        /* CSI ?2031 h/l */
	SE_RAWSTRING,         /* DCS tmux;... */
	SE_PTY_REPLY,         /* Class (c) exact-offset reply -> Main input_reply() */
	SE_BARRIER_REQUIRED,  /* Class (d) hit: actor paused in PA_HANDOFF_MAIN */
	SE_EOF,               /* PTY EOF / fatal errno */
};

struct pane_side_effect {
	enum pane_side_effect_type	 type;
	uint32_t			 flags;
	int				 status;
	time_t				 ts;
	size_t				 len;
	u_char				*payload;
	u_char				 inline_buf[64];
};
```

---

## 3. 物理双池调度器、亲和窃取与全局 Tick Budget

### 3.1 `V + M` 双池运行规则

1. **可见专用快车道池（`V` 线程，`tmux-v0 .. tmux-v{V-1}`）**：
   - 服务器启动时按需懒启（初始 0 或 2 线程，随着同时可见 Pane 数自动扩容至上限 `V_max = 8`，可由 `TMUX_VISIBLE_WORKERS` 调整）。
   - **硬规则**：可见 Worker **只消费 `pool->vis_q[P1_FOCUSED]` 和 `pool->vis_q[P2_VISIBLE]`**，**永不拉取 `P3` 隐藏 Pane，永不执行 `P4` 大历史 Reflow 或大网格淘汰**！
   - 切窗 / 缩放 / 切焦点时，Main 仅需重算受影响 Pane 的原子 `qos_tier`（0 线程创建、0 跨模型状态迁移）：新进入 `P1/P2` 的 Pane 下一次唤醒自然落入 `vis_q`；退回 `P3` 的 Pane 自然落回 `bg_workers[preferred].local_q`。
2. **后台工作池（`M` 线程，`tmux-b0 .. tmux-b{M-1}`）**：
   - 默认 **`M = clamp(nproc, 4, 32)`**（`TMUX_WORKER_THREADS` 可覆盖），按需懒启或随活跃 Pane 增长至 `min(active_panes, M)`（避免仅开 1 个 pane 时白白启动 32 个空线程，同时在 32–64 pane 压测时立刻铺满全 32 个后台核！）。
   - **拉取优先级**：
     1. 若 `pool->vis_q` 积压超过 `V`（例如极端 16 分屏同时暴吐），空闲后台 Worker 可协助消费 `vis_q`；
     2. 本 Worker 本地 `local_bg_q`（Preferred-Worker 亲和，严格 FIFO Round-Robin，99% 走 `xpool` 1A `owner == self` 零 CAS 本地释放）；
     3. 顺时针 **Work-Stealing** 窃取其他忙 Worker 的 `local_bg_q`（消除热点核倾斜）；
     4. `pool->reflow_q`（`P4` 大历史宽度 Reflow 与 `retired_grids` 大网格异步销毁；每 256 行检查 `CANCEL_RESIZE`，且后台池内并发 Reflow 槽位不超过 `max(1, M - 1)`）。
3. **单量子预算（Quantum Budgeting）与零唤醒快路径**：
   - 每次 Worker 持 `PA_RUNNING`，在**栈上 64 KiB 缓冲**循环执行 `read(pty_fd)` → `input_actor_parse()`：
     - **量子上限**：可见 Pane（`P1/P2`）为 **`128 KiB` 或 `350 µs`**（低帧延迟）；隐藏 Pane（`P3`）为 **`256 KiB` 或 `500 µs`**（高吞吐批处理）；
     - **零唤醒快路径**：隐藏 Pane 量子结束时若仅消化了 Class (a) 纯屏幕流量（`SE_ACTIVITY` 按每 Pane `200 ms` 节流），**不戳 `main_efd`、不发布渲染帧**；若未遇 `EAGAIN` 直接回 `local_bg_q` 队尾（RR），若遇 `EAGAIN` 则 CAS `PA_RUNNING → PA_IDLE` 并 `epoll_ctl(EPOLL_CTL_MOD, EPOLLIN | EPOLLONESHOT)`；
     - **每量子有界回收**：执行 `grid_rows_reclaim(budget)` + 周期 `xpool_worker_drain()`。

### 3.2 Main 线程统一 Coordinator Drain Pass（`350 µs` 全局硬预算）

全服仅挂 **1 个共享 `eventfd`（`pool->main_efd`，带 `EFD_NONBLOCK | EFD_CLOEXEC`）** 到 libevent：
- `pane_actor_main_drain()` 每次唤醒记录 `t0 = monotonic_ns()`，严格按 **`P1 Focused → P2 Visible → P3 Background (跨 tick Round-Robin 游标)`** 消费：
  1. 排干 `actor->se_ring`（每 actor 单轮上限 32 条，防单 Pane 垄断）；
  2. 若 `actor->pending_frame != NULL` 且仍可见，原子取走最新帧、替换 `wp->base.grid->viewport` 并标 `PANE_REDRAW`；
  3. 每处理完一个 actor 检查 `now - t0 >= 350 µs`，超时立刻 `break` 并回写 `main_efd`，把 CPU 立刻交还 **`P0`（客户端按键、`cmdq`、`tty_write_callback`）**！

### 3.3 Retired 内存硬水位背压

将 [grid-lines.c:35](file:///home/zhdi/build_part/tmux/checkouts/main/grid-lines.c#L35) 的 `queued_nodes` 改为常开轻量原子计数（不依赖 `TMUX_GRID_MEMORY=1`）：
- **软水位（`4096` 节点）**：Worker 内联与量子尾回收预算自动提档（`2 → 8` / `64 → 512`）；
- **硬水位（`16384` 节点）**：`epoll` 线程暂缓 `P3` 隐藏 Pane 入队，迫使后台 Worker 先排空 `retired_rows` 与 `xpool_worker_drain()`，通过内核 PTY 缓冲区自然对生产者施加背压，彻底杜绝突发 OOM。

---

## 4. `PaneActor` 状态机、主线程同步屏障与死锁自由证明

### 4.1 原子状态机

```mermaid
stateDiagram-v2
    [*] --> PA_MAIN_OWNED : window_pane_create / attach_restored_io
    PA_MAIN_OWNED --> PA_IDLE : handover_to_pool (base+ictx, arm epoll)
    PA_IDLE --> PA_QUEUED : epoll EPOLLIN or resize/sync wake (CAS)
    PA_QUEUED --> PA_RUNNING : Pool Worker dequeue (CAS)
    PA_RUNNING --> PA_IDLE : EAGAIN + re-arm EPOLLONESHOT
    PA_RUNNING --> PA_QUEUED : Quantum expired -> RR requeue
    PA_RUNNING --> PA_HANDOFF_MAIN : Hit Class-d sequence -> SE_BARRIER_REQUIRED
    PA_HANDOFF_MAIN --> PA_MAIN_OWNED : Main adopts live_screen+ictx, runs 1 step
    PA_RUNNING --> PA_MAIN_OWNED : Main acquire_main acked at chunk boundary
    PA_IDLE --> PA_MAIN_OWNED : Main fast-path CAS (~1us)
    PA_QUEUED --> PA_MAIN_OWNED : Worker sees pause_req immediately on pop
    PA_MAIN_OWNED --> PA_QUIESCED : quiesce_all / pane_destroy
    PA_QUIESCED --> PA_MAIN_OWNED : resume_all (rollback)
    PA_QUIESCED --> [*] : destroy / execve
```

### 4.2 两种亚毫秒主线程同步原语

1. **只读完整快照 `pane_actor_sync_screen(wp, need_history)`**：供 `capture-pane`、`window_copy_init`、`window_pane_search`、`choose-tree` 预览使用——空闲时 Main 直接 CAS `~2 µs` `grid_rows_share` 完成；运行中发 `PAUSE_SYNC_SNAP` 等 Worker 在当前 `≤64 KiB` 切片边界构建 COW 完整快照（**Worker 保留 `row_tail` 不移交**，可继续并发追加新行零竞争）。
2. **权威所有权回收 `pane_actor_acquire_main(wp)` / `pane_actor_release_main(wp)`**：供 `clear-history`、`send-keys -R`、`resize-pane -T`、同步 `resize`、Alt-screen、`pipe-pane`/Control Mode、Class (d) 序列、`respawn`/`destroy` 和 `quiesce_all` 使用——摘除 `epoll` 监听、等在途 `≤64 KiB` 切片让出（≤500 µs）、排干 `se_ring`、将权威 `live_screen` + `ictx`（含把剩余 `ground_deadline_ns` 转为 libevent `ground_timer`）交还 `wp->base`/`wp->ictx`。

```mermaid
sequenceDiagram
    participant M as Main Thread
    participant A as PaneActor (atomic + ctrl_mutex)
    participant W as Pool Worker

    M->>A: Check atomic state
    alt state == PA_IDLE (Fast Path, ~2us)
        M->>A: CAS PA_IDLE -> PA_MAIN_OWNED
        M->>M: grid_rows_share(wp->base.grid, actor->live_screen.grid) + copy viewport
        M->>A: Restore PA_IDLE + re-arm epoll if needed
    else state == PA_RUNNING or PA_QUEUED (Bounded <=500us)
        M->>A: atomic_fetch_or(pause_req, PAUSE_SYNC_SNAP)
        M->>A: Lock ctrl_mutex + cond_wait(sync_snapshot != NULL)
        W->>A: Finish current <=64KiB chunk, see PAUSE_SYNC_SNAP
        W->>W: Build COW full snapshot (grid_rows_share + viewport, keep row_tail)
        W->>A: Lock ctrl_mutex, store sync_snapshot, cond_signal, unlock
        W->>W: Continue or yield quantum
        M->>M: Install sync_snapshot onto wp->base (hsize matches rows)
    end
```

### 4.3 死锁自由证明（Strict Lock Ordering）

全系统严格遵循 5 级有向无环锁序（绝不反向加锁）：
1. `actor->ctrl_mutex`（同步/配置/副作用环，持锁绝不阻塞 I/O 或调池锁）
2. `pool->vis_mutex` / `pool->reflow_mutex`（全局可见/Reflow 队列锁）
3. `bg_worker[i].local_mutex`（单后台 Worker 本地队列锁，窃取时严禁同时持两把）
4. `pool->main_ready_mutex`（Main 就绪链表指针链接，极短临界区、零嵌套）
5. 底层叶子锁（`utf8_items_mutex` / `hyperlinks_mutex` / `xpool_chunk_mutex`）

**根除环形死锁**：当 `actor->se_ring` 满时，Worker **永不在 Worker 线程中阻塞等待 Main 排空**，而是直接主动结束当前量子（余量进 `unread_buf`，响应 `PAUSE_ACQUIRE_MAIN` 或切 `PA_HANDOFF_MAIN`），由 Main 排干后重新激活！

---

## 5. `input.c` 宿主副作用解耦（`input_host_ops`）与全量分类

通过注入 `const struct input_host_ops *host_ops` 将 `input.c` 与 `window_pane` 解耦（既服务 `pane-actor-v2`，又为未来 `P1-2 Mirror Pane` 铺路）：

| 分类 | 覆盖序列与机制 | Actor 侧处理方式 |
|---|---|---|
| **Class (a)：纯 Actor 原地消化（0 通知 Main）** | 全部 ASCII / 2–4B UTF-8 / ZWJ / VS16 / SGR / CUP / 移动 / 编辑 / 滚屏 / Tab / `DECSC`·`DECRC` / `SCP`·`RCP` / `SCS` / `DECSCUSR` / `OSC 8` / `OSC 12`·`112` / `OSC 133 P·B·I` / `ED`·`DECCOLM`（**修复 `screen_write_clearscreen` 补接 `SCREEN_WRITE_SCROLL_ON_CLEAR`**） / `CSI >4;m m`·`>4 n`（读 `cfg.extended_keys`） / **无图片时的 `OSC 66`** / **原生 `CSI ?2026 h/l`（1s `sync_deadline_ns`）** / **原生 `ground_deadline_ns`（5s）** | 直接在 Worker 操作 `actor->live_screen` + `actor->ictx`（配合 **Headless Direct-to-Grid** 直写 `grid`，0 `write_list` / `citem`） |
| **Class (b)：异步有序副作用（0 阻塞 Worker）** | `BEL`、`OSC 0/2` & 非 `G` APC 标题、`CSI 22t/23t` 标题栈、`OSC 7` / `OSC 9;9` CWD、`OSC 9;4` 进度条、`OSC 7501` 程序状态、`OSC 133 A/N/C/D`、`ESC k` 改窗名、`CSI ?2031 h/l` 主题模式、可选 `DCS tmux;`、200 ms 节流 `SE_ACTIVITY` | 打包进 `actor->se_ring`，Worker 不停顿继续解析后续字节 |
| **Class (c)：精确位点计算 + 经 Main 串行 PTY 回复** | `DA1/DA2/XTVERSION`、`DSR 5n/6n (CPR)`、`DECRQM`、`OSC 12;?`、`OSC 7501;?`、`WINOPS 14–19t`、`DECRQSS`、`SM_GRAPHICS` | Worker 在精确字节位点拼好回复串压入 `SE_PTY_REPLY`；Main 统一调 `input_reply()` 写入 `wp->event`（0 `pty_fd` 写竞争，100% 保持与 `ictx->requests` 和 `send-keys` 顺序一致） |
| **Class (d)：极罕见同步移交屏障** | `CSI ?47/1047/1049 h/l` Alt-screen、`ESC c` (`RIS`)、`OSC 4/10/11/104/110/111` 调色板读写与 `?` 查询、`OSC 52` 剪贴板、`CSI ?996 n` 主题查询、Sixel/Kitty 图片（`ENABLE_IMAGES`）、以及开启 `pipe-pane` / Control Mode (`-C`) 的 Pane | 保存未解析后缀到 `unread_buf`、推 `SE_BARRIER_REQUIRED` 切 `PA_HANDOFF_MAIN`；Main 消费完此 1 条后立刻交回 `ACTOR_OWNED` |

同时将 `input_buffer_size` 改为原子读，消灭选项热更新时的 TSan 竞争。

---

## 6. 热升级（Live Upgrade Firewall 1）零破坏契约与老架构彻底清理清单

### 6.1 `pane_runtime_v2_ops`（`pane-actor-v2`，0 行线格式改动）

完整实现 [pane-runtime.h:35-80](file:///home/zhdi/build_part/tmux/checkouts/main/pane-runtime.h#L35-L80) 的全部 7 个方法：
- `quiesce_all()`：禁用全部 `wp->event` → 对全部 Pane 调 `pane_actor_acquire_main()`（同步物化防抖宽度、排干 `se_ring` 将 `SE_PTY_REPLY` 刷进 `wp->event->output`、把权威 `live_screen` + `ictx` 及剩余 `ground_deadline_ns` 完整归还 `wp->base`/`wp->ictx`）→ 停止并 **`pthread_join`** 全部 `1 epoll + V + M` 线程（每 Worker 退出前排空 `retired_rows` + `xpool_worker_drain()`）→ `server_reclaim_quiesce()` → 断言 `active_bg_threads() == 0`。
- `export_pending_io()`：非破坏性按由旧到新拼接 `wp->input → wp->event->input → actor->unread_buf[unread_off..unread_len]` 为 `in_data`，`evbuffer_peek(wp->event->output) → input_export_queued_replies(wp->ictx)` 为 `out_data`，与 `v1` 生成 **100% 同构的 `PDIO` 字节流**。
- `resume_all()`：失败回滚时重启双池 + `epoll` 并把各 Pane 交回池中（含原封不动的 `unread_buf`），**0 字节丢失**。
- `prepare_exec_fds()`：审计 `epoll_fd`、`main_efd` 及所有唤醒/trace FD 均携带 `FD_CLOEXEC`。
- `attach_restored_pane()`：严格沿用 Exact-Once 4 步恢复序（建 IO → 写旧 `out_data` → 同步回放 `in_data` → 对齐 `TIOCSWINSZ` → 接入 `pane-actor-v2` 池），实现 **`v1 (4a7a7faf)` ↔ `v2` 双向无缝热升级**！

### 6.2 老 `v1` 架构彻底清理清单（Wave 2 收口必做）

在 `v2` 通过全量验证后，**彻底清理旧架构残留代码、结构体字段与构建项**（杜绝死代码与双轨维护负担）：
1. **删除旧模块文件**：移除 `pane-io.c`、`pane-worker.c` 及其在 `Makefile.am` 中的编译项；替换为 `pane-actor.h` / `pane-actor.c` + 精简后的 `pane-runtime.c`（`pane-actor-v2`）。
2. **清理 `struct window_pane`（`tmux.h`）与全局声明**：
   - 将 `struct pane_io *io` 替换为 `struct pane_actor *actor`；
   - 删除所有废弃的 `pane_io_*` / `pane_worker_*` 旧符号声明与 `pane-runtime.h` 中的 v1 内部钩子；
   - 清理 `input.c` 中废弃的一次性克隆/提交胶水函数（`input_worker_clone`、`input_worker_free`、`input_worker_parse`、`input_worker_commit`、`input_worker_ready`、`worker_prompt_seen` 等，全部由 `input_host_ops` + 持久 `ictx` 取代）；
   - 清理 `window.c` 中仅供 v1 slot 移交使用的残余分支，保持 `window_pane_io_*` 入口干净单一；
   - 清理 `pane-io.c` 旧环境变量兼容死分支（如旧 `TMUX_IO_MODE` / `TMUX_IO_BRIDGE` / 4-slot 遗留逻辑，保留 `TMUX_WORKER_THREADS` / `TMUX_VISIBLE_WORKERS` / `TMUX_GRID_MEMORY` 现代配置）。

---

## 7. 实施波次与全量验收门槛

1. **Wave 0（基线合入与前置准备）**：
   - 将 `feat/upstream-sync-20261209` (`4a7a7faf`) fast-forward 合入 `checkouts/main`；
   - 留存一份 `4a7a7faf` Release 二进制于 `audit/pane-actor-v2-20261211/ref-v1/tmux` 专供后续 `v1 ↔ v2` 跨架构双向热升级验证；
   - 从 `main` 创建 `checkouts/pane-actor-v2`（分支 `feat/pane-actor-v2`）。
2. **Wave 1（合并 `M1 + M2` 核心实现）**：
   - 修复 `screen_write_clearscreen` `SCREEN_WRITE_SCROLL_ON_CLEAR`、`input_buffer_size` 原子化、`queued_nodes` 常开计数；
   - 实现 **Headless Direct-to-Grid**（`screen-write.c` 绕过 `write_list`/`citem`）；
   - 实现 `pane-actor.h/.c`：`V + M` 物理双池 + `1 epoll` 派发线程 + Preferred-Worker 亲和/窃取 + 持久 `ictx`/`live_screen` + 隐藏 Pane 原地直读 + `input_host_ops` & `se_ring` + 亚毫秒 `sync_screen`/`acquire_main` 屏障 + Main `350 µs` Drain Pass + Retired 内存硬水位背压 + 异步 Resize/Copy Reflow + 解除无图片 OSC 66 降级。
3. **Wave 2（`M3` 可见合帧 + 热升级接入 + 彻底清理老 `v1` 架构）**：
   - 可见 Pane 全面接入 Worker 原地直读 + `pane_render_frame` Viewport-Only 原子合帧；
   - Actor 原生 DEC 2026 `MODE_SYNC`（BSU/ESU + 1s monotonic deadline）；
   - 切换 `pane-runtime.c` 至 `pane_runtime_v2_ops` 并按第 6.2 节彻底清理老 `v1` 代码与死字段。
4. **Wave 3（全量极限压测、消毒剂与 Codex Astra Ultra 复审）**：
   - **Gate 1 — 回归测试**：`regress/*.sh` 零新回归；
   - **Gate 2 — ASan + UBSan**：Live Upgrade 22/22 + 高压并发屏障测试（0 告警）；
   - **Gate 3 — LSan (`detect_leaks=1`)**：全生命周期与热升级 0 泄漏；
   - **Gate 4 — TSan (`halt_on_error=1`)**：多 Pane 洪峰 + 并发 `capture-pane`/`copy-mode`/`resize`/`clear-history`/`send-keys -R`/OSC/DSR + Live Upgrade 0 数据竞争；
   - **Gate 5 — 全量极限压测套件**：
     - Benchmark Matrix v2.0 Tier 1 & Tier 2（含 `CAP-RICH-64M`、`RS-01..04`、`CM-01..06`、`UI-01..03`、`MC-01..02`、`NV-01..04`、`AGENT-CTRL`）；
     - 180s Ceiling 持久压测（`64 / 96 / 128 / 256 MiB/s × 180s`，3 GiB cgroup 内存零漂移）；
     - 无节流 C 生产者缩放基准（`1 / 2 / 4 / 8 / 15 / 32 / 64` Pane，纯 ASCII & 极富文本 `R1+R2+R3`，可见 + 隐藏，验证吞吐、Main CPU、线程数封顶与 FG P99）；
   - **Gate 6 — 双向跨版本热升级**：`v2 ↔ v2` 22/22 + **`v1 (4a7a7faf) ↔ v2`** 双向跨架构热升级全部 PASS；
   - **Gate 7 — Codex `gpt-6.2-astra` (`reasoning_effort=ultra`) 对抗性复审**：全量代码/并发协议/边界条件审查并闭环所有发现。
