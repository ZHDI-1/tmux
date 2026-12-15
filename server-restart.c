/* $OpenBSD$ */

/*
 * Layer 1: Live Upgrade Transaction Coordinator.
 *
 * Drives NORMAL -> PREFLIGHT -> QUIESCED -> CHECKPOINTED -> PROBED ->
 * COMMITTING -> EXECING (with full rollback on every pre-commit error and
 * safe old-server recovery if execve() returns -1).
 *
 * Strictly decoupled from thread orchestrator internals (Firewall 1),
 * subsystem storage layouts (Firewall 2/3), and exec handoff mechanics
 * (Firewall 4).
 */

#include <sys/types.h>

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "pane-runtime.h"
#include "restart-exec.h"
#include "restart-format.h"
#include "restart-staging.h"

#define RESTART_GRACE_SECONDS	5
#define RESTART_DRAIN_SECONDS	2

enum server_restart_phase {
	RESTART_PHASE_NORMAL = 0,
	RESTART_PHASE_QUIESCING,
	RESTART_PHASE_QUIESCED,
	RESTART_PHASE_COMMITTED
};

struct server_restart_state {
	enum server_restart_phase	 phase;
	uint32_t			 generation;
	uint64_t			 instance_id;
	char				*target_path;
	struct pane_runtime_quiesce_ctx	*rt_ctx;
	sigset_t			 saved_sigmask;
	int				 sigchld_blocked;
	int				 sigchld_pending;

	struct event			 wake_ev;
	struct event			 drain_timer;
	struct event			 grace_timer;
	int				 in_grace;
	int				 abort_exit;
};

static struct server_restart_state	 restart_state;
static int				 sections_initialized;

void
restart_sections_init(void)
{
	if (sections_initialized)
		return;
	restart_codec_core_register();
	restart_codec_grid_register();
	restart_codec_input_register();
	restart_codec_osc66_register();
	restart_codec_images_register();
	restart_codec_prgs_register();
	sections_initialized = 1;
}

static void
restart_wake_cb(__unused int fd, __unused short events, __unused void *arg)
{
}

static void
restart_drain_timeout_cb(__unused int fd, __unused short events,
    __unused void *arg)
{
	struct client	*c, *c1;

	log_debug("%s: forcing remaining clients off before exec", __func__);
	TAILQ_FOREACH_SAFE(c, &clients, entry, c1)
		server_client_lost(c);
}

static void
restart_grace_cb(__unused int fd, __unused short events, __unused void *arg)
{
	restart_state.in_grace = 0;
	log_debug("%s: post-restore grace period ended", __func__);
	server_check_unattached();
}

int
server_restart_is_committed(void)
{
	return (restart_state.phase == RESTART_PHASE_COMMITTED);
}

int
server_restart_in_transaction(void)
{
	return (restart_state.phase != RESTART_PHASE_NORMAL);
}

void
server_restart_mark_sigchld_pending(void)
{
	restart_state.sigchld_pending = 1;
}

void
server_restart_request_abort_exit(void)
{
	struct client	*c, *c1;

	restart_state.abort_exit = 1;
	if (restart_state.phase == RESTART_PHASE_COMMITTED) {
		TAILQ_FOREACH_SAFE(c, &clients, entry, c1)
			server_client_lost(c);
	}
}

int
server_restart_abort_exit_requested(void)
{
	return (restart_state.abort_exit);
}

int
server_restart_in_grace_period(void)
{
	return (restart_state.in_grace);
}

void
server_restart_note_client_attached(void)
{
	/*
	 * Keep the bounded post-restore grace period active for its full
	 * duration so all sessions (including multiple destroy-unattached
	 * sessions) are protected until every client has reattached.
	 */
	log_debug("%s: client attached during post-restore grace", __func__);
}

uint64_t
server_restart_instance_id(void)
{
	if (restart_state.instance_id == 0) {
		uint64_t	v = 0;
		FILE		*f;

		f = fopen("/dev/urandom", "rb");
		if (f != NULL) {
			if (fread(&v, sizeof v, 1, f) != 1)
				v = 0;
			fclose(f);
		}
		if (v == 0)
			v = ((uint64_t)getpid() << 32) ^ get_timer() ^ 1ULL;
		restart_state.instance_id = v;
	}
	return (restart_state.instance_id);
}

void
server_restart_set_instance_id(uint64_t id)
{
	if (id != 0)
		restart_state.instance_id = id;
}

uint32_t
server_restart_generation(void)
{
	return (restart_state.generation);
}

const char *
server_restart_target_path(void)
{
	return (restart_state.target_path);
}

static void
restart_block_sigchld(void)
{
	sigset_t	set;

	if (restart_state.sigchld_blocked)
		return;
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	if (sigprocmask(SIG_BLOCK, &set, &restart_state.saved_sigmask) == 0)
		restart_state.sigchld_blocked = 1;
}

static void
restart_unblock_sigchld(void)
{
	if (!restart_state.sigchld_blocked)
		return;
	sigprocmask(SIG_SETMASK, &restart_state.saved_sigmask, NULL);
	restart_state.sigchld_blocked = 0;
}

/* Preflight checks before quiescing: binary valid + Decision 2-A policy. */
static int
restart_preflight_policy(const char *target, int flags, char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	struct window				*w;
	struct window_pane			*wp;

	if (restart_state.phase != RESTART_PHASE_NORMAL) {
		xasprintf(cause, "server restart already in progress");
		return (-1);
	}
	if (tr->check_target(target, cause) != 0)
		return (-1);

	/* Decision 2-A: refuse active pipe-pane, jobs, waiters, or modal edit unless -f. */
	if (!(flags & RESTART_START_FORCE)) {
		RB_FOREACH(w, windows, &windows) {
			TAILQ_FOREACH(wp, &w->panes, entry) {
				if (wp->pipe_fd != -1) {
					xasprintf(cause,
					    "pane %%%u has active pipe-pane "
					    "(use -f to force)", wp->id);
					return (-1);
				}
				if (wp->wait_item != NULL) {
					xasprintf(cause,
					    "pane %%%u has active waiting "
					    "command/popup (use -f to force)",
					    wp->id);
					return (-1);
				}
				if (wp->editor != NULL) {
					xasprintf(cause,
					    "pane %%%u has active editor "
					    "(use -f to force)", wp->id);
					return (-1);
				}
			}
		}
		{
			char	desc[160];

			if (job_describe_user_running(desc, sizeof desc) != 0) {
				xasprintf(cause,
				    "background job(s) running (%s) "
				    "(use -f to force)", desc);
				return (-1);
			}
			if (cmd_run_shell_describe_pending(desc,
			    sizeof desc) != 0) {
				xasprintf(cause,
				    "pending run-shell job/timer active (%s) "
				    "(use -f to force)", desc);
				return (-1);
			}
		}
		if (cmd_wait_for_has_waiters()) {
			xasprintf(cause,
			    "active wait-for waiter(s) blocked "
			    "(use -f to force)");
			return (-1);
		}
		if (pane_actor_has_pending_captures()) {
			xasprintf(cause,
			    "active async capture-pane job(s) running "
			    "(use -f to force)");
			return (-1);
		}
	}
	return (0);
}

static struct restart_fd_entry *
restart_collect_fds(size_t *out_count)
{
	struct window		*w;
	struct window_pane	*wp;
	struct restart_fd_entry	*fds = NULL;
	size_t			 count = 0, idx = 0;

	RB_FOREACH(w, windows, &windows) {
		TAILQ_FOREACH(wp, &w->panes, entry) {
			if (wp->fd != -1)
				count++;
		}
	}
	if (count != 0) {
		fds = xcalloc(count, sizeof *fds);
		RB_FOREACH(w, windows, &windows) {
			TAILQ_FOREACH(wp, &w->panes, entry) {
				if (wp->fd == -1)
					continue;
				fds[idx].term_id = wp->id;
				fds[idx].pid = wp->pid;
				fds[idx].fd = wp->fd;
				fds[idx].flags = 0;
				idx++;
			}
		}
	}
	*out_count = count;
	return (fds);
}

int
server_restart_start(struct client *initiator, const char *target_arg,
    int flags, char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	const struct pane_runtime_ops		*rt = pane_runtime_get_ops();
	const char				*armed_path;
	char					*target = NULL;
	char					*handoff_argv0 = NULL;
	struct client				*c, *c1;
	struct window				*w;
	struct window_pane			*wp;
	struct restart_fd_entry			*fds = NULL;
	struct restart_encode_ctx		 ectx;
	struct timeval				 tv;
	size_t					 fd_count = 0;
	int					 ckpt_fd = -1;
	uint32_t				 next_gen;
	uint64_t				 t0, t1, t2, t3;

	*cause = NULL;
	t0 = get_timer();

	if (restart_exec_resolve_target(initiator, target_arg, &target,
	    &handoff_argv0, cause) != 0)
		return (-1);

	if (restart_preflight_policy(target, flags, cause) != 0) {
		free(target);
		free(handoff_argv0);
		return (-1);
	}

	/* Pause accepting new clients and defer SIGCHLD before quiescing. */
	restart_state.phase = RESTART_PHASE_QUIESCING;
	restart_state.sigchld_pending = 0;
	restart_state.abort_exit = 0;
	server_add_accept(-1);
	TAILQ_FOREACH(c, &clients, entry)
		proc_set_peer_read(c->peer, 0);
	restart_block_sigchld();

	/* Firewall 1: establish true single-thread quiescent state. */
	if (rt->quiesce_all(&restart_state.rt_ctx, cause) != 0)
		goto rollback_pre_ckpt;
	restart_state.phase = RESTART_PHASE_QUIESCED;
	t1 = get_timer();

	/* Collect live PTY descriptor manifest. */
	fds = restart_collect_fds(&fd_count);

	/* Create 0600 unlinked checkpoint FD and stream-encode all sections. */
	if (tr->checkpoint_create(&ckpt_fd, cause) != 0)
		goto rollback;

	memset(&ectx, 0, sizeof ectx);
	ectx.runtime = rt;
	ectx.fds = fds;
	ectx.fd_count = fd_count;
	next_gen = restart_state.generation + 1;

	if (restart_format_encode_all(ckpt_fd, next_gen, &ectx, cause) != 0)
		goto rollback;
	t2 = get_timer();

	/* Fail-Closed Preflight: let the target binary validate the checkpoint! */
	if (tr->probe_target(target, handoff_argv0, ckpt_fd, cause) != 0)
		goto rollback;
	t3 = get_timer();
	log_debug("%s: quiesce=%llums encode=%llums probe=%llums", __func__,
	    (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1),
	    (unsigned long long)(t3 - t2));

	/* Arm transport with validated checkpoint, listen socket, & PTY FDs. */
	if (tr->arm(server_get_fd(), ckpt_fd, fds, fd_count, next_gen,
	    cause) != 0)
		goto rollback;

	close(ckpt_fd);
	ckpt_fd = -1;
	free(fds);
	fds = NULL;

	/* Point of commit: prepare client drain & transient cleanup. */
	free(restart_state.target_path);
	armed_path = tr->armed_target_path();
	restart_state.target_path = xstrdup(armed_path != NULL ? armed_path :
	    target);
	free(target);
	target = NULL;
	free(handoff_argv0);
	handoff_argv0 = NULL;
	restart_state.phase = RESTART_PHASE_COMMITTED;

	if (flags & RESTART_START_FORCE) {
		RB_FOREACH(w, windows, &windows) {
			TAILQ_FOREACH(wp, &w->panes, entry) {
				window_pane_close_pipe(wp);
			}
		}
	}
	/* Terminate any delayed run-shell timers, forced jobs, and transient jobs. */
	cmd_run_shell_cancel_pending();
	job_kill_all();

	/* Release every client cleanly (reattach for capable clients). */
	TAILQ_FOREACH_SAFE(c, &clients, entry, c1) {
		/* Stop all TTY reads/timers immediately so no late input mutates state. */
		tty_quiesce_input(&c->tty);
		if (c->flags & CLIENT_SUSPENDED) {
			server_client_lost(c);
			continue;
		}
		c->flags |= CLIENT_EXIT;
		if (c->session != NULL) {
			free(c->exit_session);
			c->exit_session = xstrdup(c->session->name);
			c->exit_session_id = c->session->id;
			if (c->flags & CLIENT_CAP_RESTART_REATTACH) {
				c->exit_type = CLIENT_EXIT_RESTART;
			} else {
				c->exit_type = CLIENT_EXIT_DETACH;
				c->exit_msgtype = MSG_DETACH;
			}
		} else {
			/*
			 * Only the client that invoked restart-server gets
			 * exit 0; unrelated waiting CLI clients must never
			 * receive a spurious success for unfinished commands.
			 */
			c->exit_type = CLIENT_EXIT_RETURN;
			free(c->exit_message);
			if (c == initiator) {
				c->retval = 0;
				c->exit_message = NULL;
			} else {
				c->retval = 1;
				c->exit_message = xstrdup("server restarting");
			}
		}
		proc_set_peer_read(c->peer, 1);
	}

	/* Arm bounded drain timer and wake event loop once to flush exits. */
	timerclear(&tv);
	tv.tv_sec = RESTART_DRAIN_SECONDS;
	if (!event_initialized(&restart_state.drain_timer))
		evtimer_set(&restart_state.drain_timer,
		    restart_drain_timeout_cb, NULL);
	else
		evtimer_del(&restart_state.drain_timer);
	evtimer_add(&restart_state.drain_timer, &tv);

	if (!event_initialized(&restart_state.wake_ev))
		evtimer_set(&restart_state.wake_ev, restart_wake_cb, NULL);
	else
		event_del(&restart_state.wake_ev);
	event_active(&restart_state.wake_ev, EV_TIMEOUT, 1);
	return (0);

rollback:
	if (ckpt_fd != -1)
		close(ckpt_fd);
	free(fds);
	tr->disarm();
	rt->resume_all(restart_state.rt_ctx);
	restart_state.rt_ctx = NULL;
rollback_pre_ckpt:
	free(target);
	free(handoff_argv0);
	restart_state.phase = RESTART_PHASE_NORMAL;
	restart_unblock_sigchld();
	if (restart_state.sigchld_pending) {
		restart_state.sigchld_pending = 0;
		server_child_sweep();
	}
	TAILQ_FOREACH(c, &clients, entry)
		proc_set_peer_read(c->peer, 1);
	server_add_accept(0);
	return (-1);
}

int
server_restart_exec_finish(char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();

	if (event_initialized(&restart_state.drain_timer))
		evtimer_del(&restart_state.drain_timer);
	if (event_initialized(&restart_state.wake_ev))
		event_del(&restart_state.wake_ev);

	return (tr->exec_handoff(cause));
}

static void
restart_arm_grace_timer(void)
{
	struct timeval	tv;

	restart_state.in_grace = 1;
	timerclear(&tv);
	tv.tv_sec = RESTART_GRACE_SECONDS;
	if (!event_initialized(&restart_state.grace_timer))
		evtimer_set(&restart_state.grace_timer, restart_grace_cb, NULL);
	else
		evtimer_del(&restart_state.grace_timer);
	evtimer_add(&restart_state.grace_timer, &tv);
}

void
server_restart_resume_after_exec_fail(void)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	const struct pane_runtime_ops		*rt = pane_runtime_get_ops();

	if (event_initialized(&restart_state.drain_timer))
		evtimer_del(&restart_state.drain_timer);
	if (event_initialized(&restart_state.wake_ev))
		event_del(&restart_state.wake_ev);

	tr->disarm();
	restart_state.phase = RESTART_PHASE_NORMAL;
	restart_state.abort_exit = 0;
	free(restart_state.target_path);
	restart_state.target_path = NULL;
	rt->resume_all(restart_state.rt_ctx);
	restart_state.rt_ctx = NULL;
	restart_unblock_sigchld();
	if (restart_state.sigchld_pending) {
		restart_state.sigchld_pending = 0;
		server_child_sweep();
	}

	/*
	 * Clients were drained at commit (decrementing session->attached);
	 * arm (or safely reschedule) the full 5s grace window identically to
	 * post-restore so multiple destroy-unattached sessions survive
	 * staggered client reconnects!
	 */
	restart_arm_grace_timer();

	server_add_accept(0);
}

int
server_restart_restore(struct restart_activation *act, char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	struct restart_staging			*st = NULL;
	uint32_t				 gen = 0;
	uint64_t				 t0, t1, t2;

	*cause = NULL;
	if (act == NULL || act->kind != RESTART_ACT_RESTORE)
		return (0);

	t0 = get_timer();
	st = restart_staging_create();
	if (restart_format_decode_all(act->state_fd, st, 0, &gen, cause) != 0) {
		restart_staging_free(st);
		return (-1);
	}
	if (gen != act->generation) {
		xasprintf(cause, "checkpoint generation %u != handoff %u",
		    gen, act->generation);
		restart_staging_free(st);
		return (-1);
	}
	t1 = get_timer();
	if (restart_staging_validate(st, act, 0, cause) != 0 ||
	    restart_staging_publish(st, act, cause) != 0) {
		restart_staging_free(st);
		return (-1);
	}
	t2 = get_timer();
	restart_staging_free(st);

	restart_state.generation = gen;
	tr->finish_activation(act);

	/* Arm 5s post-restore grace period so exit-unattached won't kill us. */
	restart_arm_grace_timer();

	log_debug("%s: live upgrade restore complete (gen=%u decode=%llums publish=%llums)",
	    __func__, gen, (unsigned long long)(t1 - t0),
	    (unsigned long long)(t2 - t1));
	return (0);
}
