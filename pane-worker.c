/* Sequential screen work for one pane. The server owns every published screen. */

#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "tmux.h"
#include "pane-runtime.h"

struct pane_retired_grid {
	struct grid			*grid;
	struct pane_retired_grid	*next;
};

struct pane_work {
	struct pane_worker *worker;
	struct screen	 screen;
	struct input_ctx *input;
	const u_char	*bytes; /* Borrowed from the held gather slot. */
	size_t		 size;
	size_t		 used;
	u_int		 sx;
	u_int		 sy;
	int		 scroll_on_clear;
	time_t		 time;
	uint64_t	 copy_token;
	u_int		 anchor_x, anchor_y;
	u_int		 mapped_x, mapped_y;
	int		 cancelled;
	int		 trace;
	uint64_t	 snapshot_ns, snapshot_bytes, snapshot_retains;
	uint64_t	 queued_ns, started_ns, completed_ns, parse_cpu_ns, taken_ns;
	struct grid_job_metrics metrics;
};

struct pane_worker {
	struct window_pane *pane;	/* Coordinator only. */
	struct event	 event;	/* Coordinator only. */
	int		 busy;	/* Coordinator only. */

	pthread_t	 thread;
	int		 notify[2];
	pthread_mutex_t	 mutex;
	pthread_cond_t	 work;
	pthread_cond_t	 done;
	int		 stop;
	int		 detached;
	int		 cancel_resize;
	void		*retired_buffer;
	struct pane_retired_grid *retired_grids;
	struct pane_work *pending;
	struct pane_work *complete;
};

static pthread_mutex_t pane_worker_count_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pane_worker_count_cond = PTHREAD_COND_INITIALIZER;
static u_int pane_worker_live_threads;

int grid_memory_enabled;
__thread int pane_worker_thread;
__thread time_t pane_worker_time;

void
pane_workers_init(void)
{
	const char *value = getenv("TMUX_GRID_MEMORY");

	grid_memory_enabled = value != NULL && strcmp(value, "1") == 0;
}

void
pane_worker_discard(struct pane_work *work)
{
	if (work == NULL)
		return;
	if (work->screen.grid != NULL)
		grid_destroy(work->screen.grid);
	if (work->screen.hyperlinks != NULL)
		hyperlinks_free(work->screen.hyperlinks);
	free(work->screen.tabs);
	input_worker_free(work->input);
	free(work);
}

static uint64_t
pane_worker_clock(clockid_t clock)
{
	struct timespec ts;

	if (clock_gettime(clock, &ts) != 0)
		return (0);
	return ((uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec);
}

static void
pane_worker_record(struct pane_work *work, FILE *f, int accepted)
{
	const struct grid_job_metrics *m = &work->metrics;

	if (f == NULL || !work->trace)
		return;
	fprintf(f, "{\"accepted\":%d,\"submitted\":%zu,\"consumed\":%zu"
	    ",\"snapshot_cpu_ns\":%" PRIu64 ",\"snapshot_bytes\":%" PRIu64
	    ",\"retains\":%" PRIu64 ",\"queue_ns\":%" PRIu64
	    ",\"parse_cpu_ns\":%" PRIu64 ",\"completion_ns\":%" PRIu64
	    ",\"commit_ns\":%" PRIu64 ",\"shared_rows_touched\":%" PRIu64
	    ",\"rows_copied\":%" PRIu64 ",\"packed_bytes\":%" PRIu64
	    ",\"extended_bytes\":%" PRIu64 ",\"probes\":%" PRIu64
	    ",\"promotions\":%" PRIu64 ",\"full_clears\":%" PRIu64
	    ",\"growth_bytes\":%" PRIu64 ",\"allocations\":%" PRIu64
	    ",\"tail_slot_appends\":%" PRIu64 ",\"tail_forks\":%" PRIu64
	    ",\"leaf_allocations\":%" PRIu64 ",\"branch_allocations\":%" PRIu64
	    ",\"wrap_materializations\":%" PRIu64 "}\n", accepted,
	    work->size, work->used, work->snapshot_ns, work->snapshot_bytes,
	    work->snapshot_retains, work->started_ns - work->queued_ns,
	    work->parse_cpu_ns, work->taken_ns - work->completed_ns,
	    pane_worker_clock(CLOCK_MONOTONIC) - work->taken_ns, m->touched,
	    m->copied_rows, m->packed_bytes, m->extended_bytes, m->probes,
	    m->promotions, m->full_clears, m->growth_bytes, m->allocations,
	    m->shared_appends, m->tail_forks, m->leaf_allocations,
	    m->branch_allocations, m->wrap_materializations);
}

static int
pane_worker_retire_grid(struct pane_worker *worker, struct grid *gd)
{
	struct pane_retired_grid *node;

	if (worker == NULL || gd == NULL || gd->hsize < 4096 ||
	    gd->sized_text != NULL)
		return (0);
#ifdef ENABLE_IMAGES
	if (gd->images != NULL)
		return (0);
#endif
	node = xmalloc(sizeof *node);
	node->grid = gd;
	pthread_mutex_lock(&worker->mutex);
	if (worker->stop) {
		pthread_mutex_unlock(&worker->mutex);
		free(node);
		return (0);
	}
	node->next = worker->retired_grids;
	worker->retired_grids = node;
	pthread_cond_signal(&worker->work);
	pthread_mutex_unlock(&worker->mutex);
	return (1);
}

static void
pane_worker_drain_retired(struct pane_retired_grid *list)
{
	struct pane_retired_grid *next;

	while (list != NULL) {
		next = list->next;
		grid_destroy(list->grid);
		free(list);
		list = next;
	}
}

void
pane_worker_reject(struct pane_work *work, struct window_pane *wp, FILE *trace)
{
	if (work->input != NULL)
		grid_rows_return_tail(wp->base.grid, work->screen.grid);
	else if (work->screen.grid != NULL &&
	    pane_worker_retire_grid(work->worker, work->screen.grid))
		work->screen.grid = NULL;
	pane_worker_record(work, trace, 0);
	pane_worker_discard(work);
}

static void
pane_worker_notify(struct pane_worker *worker)
{
	ssize_t n;

	do
		n = write(worker->notify[1], "W", 1);
	while (n == -1 && errno == EINTR);
}

static void *
pane_worker_run(void *arg)
{
	struct pane_worker *worker = arg;
	struct pane_work *work;
	struct pane_retired_grid *retired;
	int detached;
	uint64_t cpu = 0;

	pane_worker_thread = 1;
#ifdef __linux__
	prctl(PR_SET_NAME, "tmux-pane", 0, 0, 0);
#endif
	pthread_mutex_lock(&worker->mutex);
	for (;;) {
		while (!worker->stop && worker->pending == NULL &&
		    worker->retired_grids == NULL)
			pthread_cond_wait(&worker->work, &worker->mutex);
		if (worker->stop)
			break;
		work = worker->pending;
		if (work != NULL) {
			__atomic_store_n(&worker->pending, NULL,
			    __ATOMIC_RELAXED);
			pthread_mutex_unlock(&worker->mutex);
		} else {
			retired = worker->retired_grids;
			worker->retired_grids = NULL;
			pthread_mutex_unlock(&worker->mutex);
			pane_worker_drain_retired(retired);
			while (grid_rows_reclaim(64)) {
				if (__atomic_load_n(&worker->pending,
				    __ATOMIC_RELAXED) != NULL)
					break;
			}
			xpool_worker_drain();
			pthread_mutex_lock(&worker->mutex);
			continue;
		}

		pane_worker_time = work->time;
		if (work->input != NULL) {
			if (work->trace) {
				work->started_ns = pane_worker_clock(CLOCK_MONOTONIC);
				cpu = pane_worker_clock(CLOCK_THREAD_CPUTIME_ID);
				grid_job_metrics = &work->metrics;
			}
			work->used = input_worker_parse(work->input, &work->screen,
			    work->bytes, work->size, work->scroll_on_clear);
			screen_write_free_list(&work->screen);
			if (work->trace) {
				grid_job_metrics = NULL;
				work->parse_cpu_ns = pane_worker_clock(CLOCK_THREAD_CPUTIME_ID) - cpu;
				work->completed_ns = pane_worker_clock(CLOCK_MONOTONIC);
			}
		} else if (work->copy_token != 0) {
			struct screen *s = &work->screen;
			u_int wx, wy;
			int reflow = screen_size_x(s) != work->sx;

			work->mapped_x = work->anchor_x;
			work->mapped_y = work->anchor_y;
			if (reflow)
				grid_wrap_position(s->grid, work->anchor_x,
				    work->anchor_y, &wx, &wy);
			grid_reflow_cancel_ptr = &worker->cancel_resize;
			screen_resize_cursor(s, work->sx, work->sy, 1, 0, 0);
			grid_reflow_cancel_ptr = NULL;
			if (grid_reflow_cancelled)
				work->cancelled = 1;
			else if (reflow)
				grid_unwrap_position(s->grid,
				    &work->mapped_x, &work->mapped_y, wx, wy);
		} else {
			grid_reflow_cancel_ptr = &worker->cancel_resize;
			screen_resize(&work->screen, work->sx, work->sy, 1);
			grid_reflow_cancel_ptr = NULL;
			if (grid_reflow_cancelled)
				work->cancelled = 1;
		}

		pthread_mutex_lock(&worker->mutex);
		worker->complete = work;
		pthread_cond_broadcast(&worker->done);
		if (!worker->stop)
			pane_worker_notify(worker);
		pthread_mutex_unlock(&worker->mutex);

		/* Every tree here is already unreachable from the worker screen. */
		while (grid_rows_reclaim(64))
			;
		xpool_worker_drain();
		pthread_mutex_lock(&worker->mutex);
	}

	retired = worker->retired_grids;
	worker->retired_grids = NULL;
	detached = worker->detached;
	pthread_mutex_unlock(&worker->mutex);
	pane_worker_discard(worker->pending);
	pane_worker_discard(worker->complete);
	pane_worker_drain_retired(retired);
	free(worker->retired_buffer);
	while (grid_rows_reclaim(64))
		;
	screen_write_worker_cleanup();
	xpool_worker_cleanup();
	if (detached) {
		close(worker->notify[0]);
		close(worker->notify[1]);
		pthread_cond_destroy(&worker->done);
		pthread_cond_destroy(&worker->work);
		pthread_mutex_destroy(&worker->mutex);
		free(worker);
	}
	pthread_mutex_lock(&pane_worker_count_mutex);
	pane_worker_live_threads--;
	if (pane_worker_live_threads == 0)
		pthread_cond_broadcast(&pane_worker_count_cond);
	pthread_mutex_unlock(&pane_worker_count_mutex);
	return (NULL);
}

static void
pane_worker_ready(int fd, __unused short events, void *arg)
{
	struct pane_worker *worker = arg;
	char byte;

	while (read(fd, &byte, 1) == 1)
		;
	pane_io_worker_ready(worker->pane);
}

struct pane_worker *
pane_worker_create(struct window_pane *wp)
{
	struct pane_worker *worker;
	sigset_t all, saved;
	int i, error;

	worker = xcalloc(1, sizeof *worker);
	if (pipe(worker->notify) != 0) {
		free(worker);
		return (NULL);
	}
	worker->pane = wp;
	for (i = 0; i < 2; i++) {
		setblocking(worker->notify[i], 0);
		if (fcntl(worker->notify[i], F_SETFD, FD_CLOEXEC) == -1)
			fatal("pane worker cloexec");
	}
	if (pthread_mutex_init(&worker->mutex, NULL) != 0 ||
	    pthread_cond_init(&worker->work, NULL) != 0 ||
	    pthread_cond_init(&worker->done, NULL) != 0)
		fatalx("pane worker synchronization init failed");
	pthread_mutex_lock(&pane_worker_count_mutex);
	pane_worker_live_threads++;
	pthread_mutex_unlock(&pane_worker_count_mutex);
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &saved);
	error = pthread_create(&worker->thread, NULL, pane_worker_run, worker);
	pthread_sigmask(SIG_SETMASK, &saved, NULL);
	if (error != 0) {
		pthread_mutex_lock(&pane_worker_count_mutex);
		pane_worker_live_threads--;
		if (pane_worker_live_threads == 0)
			pthread_cond_broadcast(&pane_worker_count_cond);
		pthread_mutex_unlock(&pane_worker_count_mutex);
		close(worker->notify[0]);
		close(worker->notify[1]);
		pthread_cond_destroy(&worker->done);
		pthread_cond_destroy(&worker->work);
		pthread_mutex_destroy(&worker->mutex);
		free(worker);
		log_debug("pane worker create: %s", strerror(error));
		return (NULL);
	}
	event_set(&worker->event, worker->notify[0], EV_READ|EV_PERSIST,
	    pane_worker_ready, worker);
	if (event_add(&worker->event, NULL) != 0)
		fatalx("pane worker event add failed");
	return (worker);
}

void
pane_worker_destroy(struct pane_worker *worker, void *buffer)
{
	if (worker == NULL) {
		free(buffer);
		return;
	}
	event_del(&worker->event);
	pthread_mutex_lock(&worker->mutex);
	/* Detach before releasing the worker to exit and free itself. */
	pthread_detach(worker->thread);
	worker->retired_buffer = buffer;
	worker->detached = 1;
	worker->stop = 1;
	pthread_cond_signal(&worker->work);
	pthread_mutex_unlock(&worker->mutex);
}

struct pane_work *
pane_worker_wait_complete(struct pane_worker *worker)
{
	struct pane_work *work;

	if (!pane_worker_busy(worker))
		return (NULL);
	pthread_mutex_lock(&worker->mutex);
	while (worker->complete == NULL)
		pthread_cond_wait(&worker->done, &worker->mutex);
	work = worker->complete;
	worker->complete = NULL;
	pthread_mutex_unlock(&worker->mutex);
	worker->busy = 0;
	if (work->trace)
		work->taken_ns = pane_worker_clock(CLOCK_MONOTONIC);
	return (work);
}

void
pane_worker_quiesce_join(struct pane_worker *worker)
{
	if (worker == NULL)
		return;
	event_del(&worker->event);
	pthread_mutex_lock(&worker->mutex);
	worker->detached = 0;
	worker->stop = 1;
	pthread_cond_signal(&worker->work);
	pthread_mutex_unlock(&worker->mutex);
	if (pthread_join(worker->thread, NULL) != 0)
		fatalx("pane worker join failed");
	close(worker->notify[0]);
	close(worker->notify[1]);
	pthread_cond_destroy(&worker->done);
	pthread_cond_destroy(&worker->work);
	pthread_mutex_destroy(&worker->mutex);
	free(worker);
}

void
pane_worker_wait_all_zero(void)
{
	pthread_mutex_lock(&pane_worker_count_mutex);
	while (pane_worker_live_threads != 0)
		pthread_cond_wait(&pane_worker_count_cond,
		    &pane_worker_count_mutex);
	pthread_mutex_unlock(&pane_worker_count_mutex);
}

u_int
pane_worker_active_threads(void)
{
	u_int n;

	pthread_mutex_lock(&pane_worker_count_mutex);
	n = pane_worker_live_threads;
	pthread_mutex_unlock(&pane_worker_count_mutex);
	return (n);
}

int
pane_worker_busy(struct pane_worker *worker)
{
	return (worker != NULL && worker->busy);
}

void
pane_worker_cancel_resize(struct pane_worker *worker)
{
	if (worker != NULL)
		__atomic_store_n(&worker->cancel_resize, 1, __ATOMIC_RELEASE);
}

int
pane_worker_cancelled(const struct pane_work *work)
{
	return (work != NULL && work->cancelled);
}

static struct pane_work *
pane_worker_snapshot(struct screen *src)
{
	struct pane_work *work = xcalloc(1, sizeof *work);
	struct screen *dst;
	size_t tabs_size;

	work->time = current_time;
	dst = &work->screen;
	dst->cx = src->cx;
	dst->cy = src->cy;
	dst->rupper = src->rupper;
	dst->rlower = src->rlower;
	dst->mode = src->mode;
	dst->grid = grid_create(0, 0, src->grid->hlimit);
	grid_share_lines(dst->grid, src->grid);
	dst->grid->flags = src->grid->flags;
	dst->grid->scroll_generation = src->grid->scroll_generation;
	dst->grid->scroll_added = src->grid->scroll_added;
	dst->grid->scroll_collected = src->grid->scroll_collected;
	dst->hyperlinks = hyperlinks_copy(src->hyperlinks);

	tabs_size = bitstr_size(screen_size_x(src)) * sizeof *src->tabs;
	dst->tabs = xmalloc(tabs_size);
	memcpy(dst->tabs, src->tabs, tabs_size);
	return (work);
}

static void
pane_worker_queue(struct pane_worker *worker, struct pane_work *work)
{
	work->worker = worker;
	worker->busy = 1;
	pthread_mutex_lock(&worker->mutex);
	__atomic_store_n(&worker->pending, work, __ATOMIC_RELEASE);
	pthread_cond_signal(&worker->work);
	pthread_mutex_unlock(&worker->mutex);
}

int
pane_worker_submit(struct pane_worker *worker, struct window_pane *wp,
    const u_char *bytes, size_t size, u_int sx, u_int sy, int trace)
{
	struct screen *src = &wp->base;
	struct input_ctx *input = NULL;
	struct pane_work *work;
	uint64_t cpu = 0;
	u_int y;

	/* Grid overlays are owned by the coordinator. */
	if (worker == NULL || worker->busy || !grid_worker_eligible(src->grid) ||
	    SCREEN_IS_ALTERNATE(src) || src->sel != NULL ||
	    (bytes == NULL && (src->mode & MODE_SYNC)))
		return (0);
	if (bytes != NULL) {
		input = input_worker_clone(wp->ictx);
		if (input == NULL)
			return (0);
	}
	if (trace)
		cpu = pane_worker_clock(CLOCK_THREAD_CPUTIME_ID);
	work = pane_worker_snapshot(src);
	if (trace) {
		work->trace = 1;
		work->snapshot_ns = pane_worker_clock(CLOCK_THREAD_CPUTIME_ID) - cpu;
		work->snapshot_bytes = src->grid->sy * sizeof(struct grid_line);
		for (y = 0; y < src->grid->sy; y++) {
			work->snapshot_retains += (src->grid->viewport[y].celldata != NULL);
			work->snapshot_retains += (src->grid->viewport[y].extddata != NULL);
		}
	}
	work->input = input;
	work->sx = sx;
	work->sy = sy;
	if (bytes != NULL) {
		grid_rows_handoff(work->screen.grid, src->grid);
		work->bytes = bytes;
		work->size = size;
		work->scroll_on_clear = TAILQ_EMPTY(&wp->modes) &&
		    options_get_number(wp->options, "scroll-on-clear");
	}

	if (bytes == NULL)
		__atomic_store_n(&worker->cancel_resize, 0, __ATOMIC_RELAXED);
	if (trace)
		work->queued_ns = pane_worker_clock(CLOCK_MONOTONIC);
	pane_worker_queue(worker, work);
	return (1);
}

int
pane_worker_submit_copy(struct pane_worker *worker, struct screen *src,
    u_int sx, u_int sy, u_int cx, u_int cy, uint64_t token)
{
	struct pane_work *work;

	if (worker == NULL || worker->busy || !grid_worker_eligible(src->grid))
		return (0);
	work = pane_worker_snapshot(src);
	work->sx = sx;
	work->sy = sy;
	work->anchor_x = cx;
	work->anchor_y = cy;
	work->copy_token = token;
	__atomic_store_n(&worker->cancel_resize, 0, __ATOMIC_RELAXED);
	pane_worker_queue(worker, work);
	return (1);
}

uint64_t
pane_worker_copy_token(const struct pane_work *work)
{
	return (work->copy_token);
}

struct pane_work *
pane_worker_take(struct pane_worker *worker)
{
	struct pane_work *work;

	if (!pane_worker_busy(worker))
		return (NULL);
	pthread_mutex_lock(&worker->mutex);
	work = worker->complete;
	worker->complete = NULL;
	pthread_mutex_unlock(&worker->mutex);
	if (work != NULL) {
		worker->busy = 0;
		if (work->trace)
			work->taken_ns = pane_worker_clock(CLOCK_MONOTONIC);
	}
	return (work);
}

static void
pane_worker_swap_screen(struct pane_worker *worker, struct screen *dst,
    struct screen *src, int async_retire)
{
	u_int	hlimit = dst->grid->hlimit;

	if (dst->write_list != NULL &&
	    (screen_size_x(src) != screen_size_x(dst) ||
	    screen_size_y(src) != screen_size_y(dst)))
		screen_write_free_list(dst);
	if (!async_retire || !pane_worker_retire_grid(worker, dst->grid))
		grid_destroy(dst->grid);
	dst->grid = src->grid;
	src->grid = NULL;
	if (dst->grid->hlimit != hlimit) {
		dst->grid->hlimit = hlimit;
		if (dst->grid->hsize > hlimit)
			grid_collect_history(dst->grid, 1);
	}
	dst->cx = src->cx;
	dst->cy = src->cy;
	dst->rupper = src->rupper;
	dst->rlower = src->rlower;
	free(dst->tabs);
	dst->tabs = src->tabs;
	src->tabs = NULL;
}

void
pane_worker_apply_copy(struct pane_work *work, struct screen *dst,
    u_int *cx, u_int *cy, u_int *mx, u_int *my)
{
	u_int wx, wy, mwx, mwy;

	if (*cx == work->anchor_x && *cy == work->anchor_y) {
		*cx = work->mapped_x;
		*cy = work->mapped_y;
	} else if (screen_size_x(dst) != work->sx) {
		/* A navigation key may have moved the anchor while we reflowed. */
		grid_wrap_position(dst->grid, *cx, *cy, &wx, &wy);
		grid_unwrap_position(work->screen.grid, cx, cy, wx, wy);
	}
	if (mx != NULL && my != NULL && screen_size_x(dst) != work->sx) {
		if (*my >= dst->grid->hsize + dst->grid->sy)
			*my = dst->grid->hsize + dst->grid->sy - 1;
		grid_wrap_position(dst->grid, *mx, *my, &mwx, &mwy);
		grid_unwrap_position(work->screen.grid, mx, my, mwx, mwy);
	}
	pane_worker_swap_screen(work->worker, dst, &work->screen, 1);
	pane_worker_discard(work);
}

size_t
pane_worker_apply(struct pane_work *work, struct window_pane *wp, FILE *trace)
{
	struct screen *dst = &wp->base;
	struct window_mode_entry *wme;
	size_t used = work->used;
	u_int previous = dst->grid->scroll_added;

	if (work->input == NULL || used != 0) {
		pane_worker_swap_screen(work->worker, dst, &work->screen,
		    work->input == NULL);

		if (work->input != NULL) {
			input_worker_commit(wp, work->input);
			hyperlinks_gc();
			/* Unpublishing the previous root retires it on main. */
			grid_rows_reclaim_scrolled(dst->grid->scroll_added - previous);
		} else {
			/* A mode may have opened after layout changed. */
			wme = TAILQ_FIRST(&wp->modes);
			if (wme != NULL && wme->mode->resize != NULL &&
			    (screen_size_x(wp->screen) != wp->sx ||
			    screen_size_y(wp->screen) != wp->sy))
				wme->mode->resize(wme, wp->sx, wp->sy);
		}
		if (TAILQ_EMPTY(&wp->modes)) {
			if (dst->mode & MODE_SYNC)
				screen_write_sync_worker_dirty(wp);
			else
				wp->flags |= PANE_REDRAW|PANE_REDRAWSCROLLBAR;
		}
	} else
		grid_rows_return_tail(dst->grid, work->screen.grid);
	pane_worker_record(work, trace, 1);
	pane_worker_discard(work);
	return (used);
}
