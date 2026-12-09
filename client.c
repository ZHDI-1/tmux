/* $OpenBSD: client.c,v 1.169 2026/10/27 08:38:40 nicm Exp $ */

/*
 * Copyright (c) 2007 Nicholas Marriott <nicholas.marriott@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/file.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "tmux.h"
#include "restart-exec.h"

#define CLIENT_ENV_REATTACH_MS	"TMUX_RESTART_REATTACH_MS"
#define CLIENT_ENV_REATTACH_ID	"TMUX_RESTART_EXPECT"

static struct tmuxproc	*client_proc;
static struct tmuxpeer	*client_peer;
static uint64_t		 client_flags;
static int		 client_suspended;
static enum {
	CLIENT_EXIT_NONE,
	CLIENT_EXIT_DETACHED,
	CLIENT_EXIT_DETACHED_HUP,
	CLIENT_EXIT_LOST_TTY,
	CLIENT_EXIT_TERMINATED,
	CLIENT_EXIT_LOST_SERVER,
	CLIENT_EXIT_EXITED,
	CLIENT_EXIT_SERVER_EXITED,
	CLIENT_EXIT_MESSAGE_PROVIDED
} client_exitreason = CLIENT_EXIT_NONE;
static int		 client_exitflag;
static int		 client_exitval;
static enum msgtype	 client_exittype;
static const char	*client_exitsession;
static char		*client_exitmessage;
static const char	*client_execshell;
static const char	*client_execcmd;
static int		 client_attached;
static uint32_t		 client_restart_sid;
static uint32_t		 client_restart_gen;
static uint64_t		 client_restart_instance;
static uint64_t		 client_restart_flags;
static uint32_t		 client_restart_timeout_ms;
static int		 client_restart_peer_same_uid;
static int		 client_restart_have_peer_uid;
static uid_t		 client_restart_peer_uid;
static char		*client_restart_sname;
static char		*client_restart_target;
static uint32_t		 client_reattach_wait_ms;
static uint64_t		 client_reattach_deadline;
static int		 client_expect_set;
static int		 client_expect_have_uid;
static uid_t		 client_expect_uid;
static int		 client_awaiting_restart_ack;
static int		 client_protocol_failed;
static uint64_t		 client_expect_instance;
static uint32_t		 client_expect_gen;
static struct event	 client_reattach_timer;
static char		*client_feat_override;
static struct client_files client_files = RB_INITIALIZER(&client_files);

struct client_pending_identify {
	char		*ttynam;
	char		*termname;
	char		**caps;
	u_int		 ncaps;
	char		*cwd;
	int		 feat;
	enum msgtype	 msg;
	int		 argc;
	char		**argv;
};
static struct client_pending_identify	 client_pending_id;

static void
client_pending_id_clear(void)
{
	int	i;

	free(client_pending_id.ttynam);
	free(client_pending_id.termname);
	if (client_pending_id.caps != NULL)
		tty_term_free_list(client_pending_id.caps,
		    client_pending_id.ncaps);
	free(client_pending_id.cwd);
	for (i = 0; i < client_pending_id.argc; i++)
		free(client_pending_id.argv[i]);
	free(client_pending_id.argv);
	memset(&client_pending_id, 0, sizeof client_pending_id);
}

static void
client_pending_id_save(const char *ttynam, const char *termname, char **caps,
    u_int ncaps, const char *cwd, int feat, enum msgtype msg, int argc,
    char **argv)
{
	int	i;

	client_pending_id_clear();
	client_pending_id.ttynam = xstrdup(ttynam != NULL ? ttynam : "");
	client_pending_id.termname = xstrdup(termname != NULL ? termname : "");
	client_pending_id.caps = caps;
	client_pending_id.ncaps = ncaps;
	client_pending_id.cwd = xstrdup(cwd != NULL ? cwd : "");
	client_pending_id.feat = feat;
	client_pending_id.msg = msg;
	client_pending_id.argc = argc;
	if (argc > 0) {
		client_pending_id.argv = xcalloc((size_t)argc,
		    sizeof *client_pending_id.argv);
		for (i = 0; i < argc; i++)
			client_pending_id.argv[i] = xstrdup(argv[i]);
	}
}

static int
client_send_initial_command(enum msgtype msg, int argc, char **argv)
{
	struct msg_command	*data;
	size_t			 size;
	int			 i;

	if (msg == MSG_COMMAND) {
		size = 0;
		for (i = 0; i < argc; i++)
			size += strlen(argv[i]) + 1;
		if (size > MAX_IMSGSIZE - (sizeof *data)) {
			fprintf(stderr, "command too long\n");
			return (-1);
		}
		data = xmalloc((sizeof *data) + size);
		data->argc = argc;
		if (cmd_pack_argv(argc, argv, (char *)(data + 1), size) != 0) {
			fprintf(stderr, "command too long\n");
			free(data);
			return (-1);
		}
		size += sizeof *data;
		if (proc_send(client_peer, msg, -1, data, size) != 0) {
			fprintf(stderr, "failed to send command\n");
			free(data);
			return (-1);
		}
		free(data);
	} else if (msg == MSG_SHELL)
		proc_send(client_peer, msg, -1, NULL, 0);
	return (0);
}

void
client_add_feat_override(const char *s)
{
	char	*next;

	if (s == NULL || *s == '\0')
		return;
	if (client_feat_override == NULL)
		client_feat_override = xstrdup(s);
	else {
		xasprintf(&next, "%s,%s", client_feat_override, s);
		free(client_feat_override);
		client_feat_override = next;
	}
}

static void
client_abort_reattach(const char *msg)
{
	client_protocol_failed = 1;
	client_awaiting_restart_ack = 0;
	client_exittype = 0;
	if (event_initialized(&client_reattach_timer))
		evtimer_del(&client_reattach_timer);
	client_pending_id_clear();
	client_exitreason = CLIENT_EXIT_MESSAGE_PROVIDED;
	free(client_exitmessage);
	client_exitmessage = xstrdup(msg);
	client_exitval = 1;
	proc_abort(client_proc);
}

static int
client_parse_restart_expect(const char *s, uint64_t *out_inst,
    uint32_t *out_gen, int *out_have_uid, uid_t *out_uid)
{
	const char		*p = s, *q;
	char			*end = NULL;
	unsigned long long	 inst, gen, uid_v;
	uid_t			 u;

	/* Field 1: 1..16 raw hex digits (no whitespace, sign, or 0x prefix). */
	for (q = p; (*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') ||
	    (*q >= 'A' && *q <= 'F'); q++)
		;
	if (q == p || q - p > 16 || *q != ':')
		return (-1);
	errno = 0;
	inst = strtoull(p, &end, 16);
	if (errno != 0 || end != q || inst == 0)
		return (-1);

	/* Field 2: 1..10 raw decimal digits (0..UINT32_MAX). */
	p = q + 1;
	for (q = p; *q >= '0' && *q <= '9'; q++)
		;
	if (q == p || q - p > 10)
		return (-1);
	errno = 0;
	gen = strtoull(p, &end, 10);
	if (errno != 0 || end != q || gen > UINT32_MAX)
		return (-1);

	if (*q == '\0') {
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || defined(HAVE_GETPEERUCRED)
		return (-1);
#else
		*out_inst = (uint64_t)inst;
		*out_gen = (uint32_t)gen;
		*out_have_uid = 0;
		*out_uid = (uid_t)-1;
		return (0);
#endif
	}
	if (*q != ':')
		return (-1);

	/* Field 3: 1..20 raw decimal digits, lossless uid_t check, != -1. */
	p = q + 1;
	for (q = p; *q >= '0' && *q <= '9'; q++)
		;
	if (q == p || q - p > 20 || *q != '\0')
		return (-1);
	errno = 0;
	uid_v = strtoull(p, &end, 10);
	if (errno != 0 || end != q)
		return (-1);
	u = (uid_t)uid_v;
	if ((unsigned long long)u != uid_v || u == (uid_t)-1)
		return (-1);

	*out_inst = (uint64_t)inst;
	*out_gen = (uint32_t)gen;
	*out_have_uid = 1;
	*out_uid = u;
	return (0);
}

static void
client_reattach_timeout_cb(__unused int fd, __unused short events,
    __unused void *arg)
{
	if (client_attached || client_protocol_failed)
		return;
	client_abort_reattach("server restart reattach timed out");
}

static __dead void	 client_exec(const char *,const char *);
static void		 client_try_exec_reattach(void);
static int		 client_get_lock(char *);
static int		 client_connect(struct event_base *, const char *,
			     uint64_t);
static void		 client_send_identify(const char *, const char *,
			     char **, u_int, const char *, int);
static void		 client_send_identify_rest(const char *, const char *,
			     char **, u_int, const char *, int);
static void		 client_send_restart_expect(void);
static void		 client_signal(int);
static void		 client_dispatch(struct imsg *, void *);
static void		 client_dispatch_attached(struct imsg *);
static void		 client_dispatch_wait(struct imsg *);
static const char	*client_exit_message(void);

/*
 * Get server create lock. If already held then server start is happening in
 * another client, so block until the lock is released and return -2 to
 * retry. Return -1 on failure to continue and start the server anyway.
 */
static int
client_get_lock(char *lockfile)
{
	int lockfd;

	log_debug("lock file is %s", lockfile);

	if ((lockfd = open(lockfile, O_WRONLY|O_CREAT, 0600)) == -1) {
		log_debug("open failed: %s", strerror(errno));
		return (-1);
	}

	if (flock(lockfd, LOCK_EX|LOCK_NB) == -1) {
		log_debug("flock failed: %s", strerror(errno));
		if (errno != EAGAIN)
			return (lockfd);
		while (flock(lockfd, LOCK_EX) == -1 && errno == EINTR)
			/* nothing */;
		close(lockfd);
		return (-2);
	}
	log_debug("flock succeeded");

	return (lockfd);
}

/* Connect client to server. */
static int
client_connect(struct event_base *base, const char *path, uint64_t flags)
{
	struct sockaddr_un	sa;
	size_t			size;
	int			fd, lockfd = -1, locked = 0, saved_errno = 0;
	char		       *lockfile = NULL;
	uint64_t		deadline = 0;
	u_int			backoff_ms = 15;

	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	size = strlcpy(sa.sun_path, path, sizeof sa.sun_path);
	if (size >= sizeof sa.sun_path) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	log_debug("socket is %s", path);
	if ((flags & CLIENT_NOSTARTSERVER) && client_reattach_wait_ms != 0) {
		deadline = client_reattach_deadline != 0 ?
		    client_reattach_deadline :
		    get_timer() + client_reattach_wait_ms;
		client_reattach_deadline = deadline;
	}

retry:
	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1)
		return (-1);

	log_debug("trying connect");
	if (deadline != 0)
		setblocking(fd, 0);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == -1) {
		if (deadline != 0 && errno == EINPROGRESS) {
			struct pollfd	pfd;
			int		soerr = 0, prc, rem;
			socklen_t	solen = sizeof soerr;
			uint64_t	now = get_timer();

			if (now >= deadline) {
				saved_errno = ETIMEDOUT;
				goto failed;
			}
			rem = (int)(deadline - now);
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			prc = poll(&pfd, 1, rem);
			if (prc > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR,
			    &soerr, &solen) == 0 && soerr == 0)
				goto connected;
			errno = prc == 0 ? ETIMEDOUT :
			    (soerr != 0 ? soerr : errno);
		}
		saved_errno = errno;
		log_debug("connect failed: %s", strerror(saved_errno));
		if (deadline != 0 &&
		    (saved_errno == ECONNREFUSED || saved_errno == ENOENT ||
		    saved_errno == EAGAIN) && get_timer() < deadline) {
			struct timespec	ts;

			close(fd);
			ts.tv_sec = backoff_ms / 1000;
			ts.tv_nsec = (long)(backoff_ms % 1000) * 1000000L;
			nanosleep(&ts, NULL);
			if (backoff_ms < 100)
				backoff_ms = backoff_ms < 50 ? 30 : 100;
			goto retry;
		}
		if (saved_errno != ECONNREFUSED && saved_errno != ENOENT)
			goto failed;
		if (flags & CLIENT_NOSTARTSERVER)
			goto failed;
		if (~flags & CLIENT_STARTSERVER)
			goto failed;
		close(fd);

		if (!locked) {
			xasprintf(&lockfile, "%s.lock", path);
			if ((lockfd = client_get_lock(lockfile)) < 0) {
				log_debug("didn't get lock (%d)", lockfd);

				free(lockfile);
				lockfile = NULL;

				if (lockfd == -2)
					goto retry;
			}
			log_debug("got lock (%d)", lockfd);

			/*
			 * Always retry at least once, even if we got the lock,
			 * because another client could have taken the lock,
			 * started the server and released the lock between our
			 * connect() and flock().
			 */
			locked = 1;
			goto retry;
		}

		if (lockfd >= 0 && unlink(path) != 0 && errno != ENOENT) {
			saved_errno = errno;
			free(lockfile);
			close(lockfd);
			errno = saved_errno;
			return (-1);
		}
		fd = server_start(client_proc, flags, base, lockfd, lockfile);
	}

connected:
	if (locked && lockfd >= 0) {
		free(lockfile);
		close(lockfd);
	}
	setblocking(fd, 0);
	return (fd);

failed:
	if (locked) {
		free(lockfile);
		close(lockfd);
	}
	close(fd);
	errno = saved_errno;
	return (-1);
}

/* Get exit string from reason number. */
const char *
client_exit_message(void)
{
	static char msg[256];

	switch (client_exitreason) {
	case CLIENT_EXIT_NONE:
		break;
	case CLIENT_EXIT_DETACHED:
		if (client_exitsession != NULL) {
			xsnprintf(msg, sizeof msg, "detached "
			    "(from session %s)", client_exitsession);
			return (msg);
		}
		return ("detached");
	case CLIENT_EXIT_DETACHED_HUP:
		if (client_exitsession != NULL) {
			xsnprintf(msg, sizeof msg, "detached and SIGHUP "
			    "(from session %s)", client_exitsession);
			return (msg);
		}
		return ("detached and SIGHUP");
	case CLIENT_EXIT_LOST_TTY:
		return ("lost tty");
	case CLIENT_EXIT_TERMINATED:
		return ("terminated");
	case CLIENT_EXIT_LOST_SERVER:
		return ("server exited unexpectedly");
	case CLIENT_EXIT_EXITED:
		return ("exited");
	case CLIENT_EXIT_SERVER_EXITED:
		return ("server exited");
	case CLIENT_EXIT_MESSAGE_PROVIDED:
		return (client_exitmessage);
	}
	return ("unknown reason");
}

/* Exit if all streams flushed. */
static void
client_exit(void)
{
	if (!file_write_left(&client_files))
		proc_exit(client_proc);
}

/* Client main loop. */
int
client_main(struct event_base *base, int argc, char **argv, uint64_t flags,
    int feat)
{
	struct cmd_parse_result	*pr;
	int			 fd;
	const char		*ttynam, *termname, *cwd, *reattach_env;
	pid_t			 ppid;
	enum msgtype		 msg;
	struct termios		 tio, saved_tio;
	char			**caps = NULL, *cause;
	u_int			 ncaps = 0;
	struct args_value	*values;

	if ((reattach_env = getenv(CLIENT_ENV_REATTACH_MS)) != NULL) {
		const char	*errstr;
		long long	 ms;

		ms = strtonum(reattach_env, 1, 60000, &errstr);
		if (errstr == NULL)
			client_reattach_wait_ms = (uint32_t)ms;
		unsetenv(CLIENT_ENV_REATTACH_MS);
	}
	if ((reattach_env = getenv(CLIENT_ENV_REATTACH_ID)) != NULL) {
		uint64_t	inst = 0;
		uint32_t	gen = 0;
		int		have_uid = 0, ok;
		uid_t		uid_v = (uid_t)-1;

		ok = (client_parse_restart_expect(reattach_env, &inst, &gen,
		    &have_uid, &uid_v) == 0);
		unsetenv(CLIENT_ENV_REATTACH_ID);
		if (!ok) {
			fprintf(stderr, "invalid %s\n", CLIENT_ENV_REATTACH_ID);
			return (1);
		}
		client_expect_set = 1;
		client_expect_instance = inst;
		client_expect_gen = gen;
		if (have_uid) {
			client_expect_have_uid = 1;
			client_expect_uid = uid_v;
		}
	}

	/* Set up the initial command. */
	if (shell_command != NULL) {
		msg = MSG_SHELL;
		flags |= CLIENT_STARTSERVER;
	} else if (argc == 0) {
		msg = MSG_COMMAND;
		flags |= CLIENT_STARTSERVER;
	} else {
		msg = MSG_COMMAND;

		/*
		 * It's annoying parsing the command string twice (in client
		 * and later in server) but it is necessary to get the start
		 * server flag.
		 */
		values = args_from_vector(argc, argv);
		pr = cmd_parse_from_arguments(values, argc, NULL);
		if (pr->status == CMD_PARSE_SUCCESS) {
			if (cmd_list_any_have(pr->cmdlist, CMD_STARTSERVER))
				flags |= CLIENT_STARTSERVER;
			cmd_list_free(pr->cmdlist);
		} else
			free(pr->error);
		args_free_values(values, argc);
		free(values);
	}

	/* Create client process structure (starts logging). */
	client_proc = proc_start("client");
	proc_set_signals(client_proc, client_signal);

	/* Save the flags and advertise auto-reattach for interactive tty. */
	client_flags = flags|CLIENT_WRITE_ACK;
	if (isatty(STDIN_FILENO) &&
	    !(flags & (CLIENT_CONTROL|CLIENT_CONTROLCONTROL)))
		client_flags |= CLIENT_CAP_RESTART_REATTACH;
	log_debug("flags are %#llx", (unsigned long long)client_flags);

	/* Initialize the client socket and start the server. */
#ifdef HAVE_SYSTEMD
	if (systemd_activated()) {
		/* socket-based activation, do not even try to be a client. */
		fd = server_start(client_proc, flags, base, -1, NULL);
	} else
#endif
	fd = client_connect(base, socket_path, client_flags);
	if (fd == -1) {
		if (errno == ECONNREFUSED) {
			fprintf(stderr, "no server running on %s\n",
			    socket_path);
		} else {
			fprintf(stderr, "error connecting to %s (%s)\n",
			    socket_path, strerror(errno));
		}
		return (1);
	}
	client_peer = proc_add_peer(client_proc, fd, client_dispatch, NULL);
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || defined(HAVE_GETPEERUCRED)
	if (client_expect_set) {
		uid_t	puid = proc_get_peer_uid(client_peer);

		if (!client_expect_have_uid || puid == (uid_t)-1 ||
		    puid != client_expect_uid) {
			fprintf(stderr,
			    "server peer UID mismatch during reattach\n");
			proc_remove_peer(client_peer);
			client_peer = NULL;
			return (1);
		}
	}
#endif

	/* Save these before pledge(). */
	if ((cwd = find_cwd()) == NULL && (cwd = find_home()) == NULL)
		cwd = "/";
	if ((ttynam = ttyname(STDIN_FILENO)) == NULL)
		ttynam = "";
	if ((termname = getenv("TERM")) == NULL)
		termname = "";

	/*
	 * Drop privileges for client. "proc exec" is needed for -c and for
	 * locking (which uses system(3)).
	 *
	 * "tty" is needed to restore termios(4) and also for some reason -CC
	 * does not work properly without it (input is not recognised).
	 *
	 * "sendfd" is dropped later in client_dispatch_wait().
	 */
	if (pledge(
	    "stdio rpath wpath cpath unix sendfd proc exec tty",
	    NULL) != 0)
		fatal("pledge failed");

	/* Load terminfo entry if any. */
	if (isatty(STDIN_FILENO) &&
	    *termname != '\0' &&
	    tty_term_read_list(termname, STDIN_FILENO, &caps, &ncaps,
	    &cause) != 0) {
		fprintf(stderr, "%s\n", cause);
		free(cause);
		return (1);
	}

	/* Free stuff that is not used in the client. */
	if (ptm_fd != -1)
		close(ptm_fd);
	options_free(global_options);
	options_free(global_s_options);
	options_free(global_w_options);
	environ_free(global_environ);

	/* Set up control mode. */
	if (client_flags & CLIENT_CONTROLCONTROL) {
		if (tcgetattr(STDIN_FILENO, &saved_tio) != 0) {
			fprintf(stderr, "tcgetattr failed: %s\n",
			    strerror(errno));
			return (1);
		}
		memcpy(&tio, &saved_tio, sizeof tio);
		cfmakeraw(&tio);
		tio.c_iflag = ICRNL|IXANY;
		tio.c_oflag = OPOST|ONLCR;
#ifdef NOKERNINFO
		tio.c_lflag = NOKERNINFO;
#endif
		tio.c_cflag = CREAD|CS8|HUPCL;
		tio.c_cc[VMIN] = 1;
		tio.c_cc[VTIME] = 0;
		cfsetispeed(&tio, cfgetispeed(&saved_tio));
		cfsetospeed(&tio, cfgetospeed(&saved_tio));
		tcsetattr(STDIN_FILENO, TCSANOW, &tio);
	}

	/*
	 * On restart reattach, verify server instance identity BEFORE sending
	 * stdin/stdout FDs, environment, or command, and keep all writes
	 * non-blocking under client_reattach_timer.
	 */
	if (client_expect_set) {
		client_pending_id_save(ttynam, termname, caps, ncaps, cwd, feat,
		    msg, argc, argv);
		client_send_restart_expect();
		client_awaiting_restart_ack = 1;
	} else {
		client_send_identify(ttynam, termname, caps, ncaps, cwd, feat);
		tty_term_free_list(caps, ncaps);
		if (client_reattach_deadline == 0)
			proc_flush_peer(client_peer);
		if (client_send_initial_command(msg, argc, argv) != 0)
			return (1);
	}

	/* Start main loop (loops only on in-process fallback reattach). */
	for (;;) {
		if (client_reattach_deadline != 0 && !client_attached) {
			uint64_t	now = get_timer();
			uint64_t	rem = now < client_reattach_deadline ?
					    client_reattach_deadline - now : 1;
			struct timeval	rtv;

			rtv.tv_sec = (time_t)(rem / 1000);
			rtv.tv_usec = (suseconds_t)((rem % 1000) * 1000);
			if (!event_initialized(&client_reattach_timer))
				evtimer_set(&client_reattach_timer,
				    client_reattach_timeout_cb, NULL);
			else
				evtimer_del(&client_reattach_timer);
			evtimer_add(&client_reattach_timer, &rtv);
		}
		proc_loop(client_proc, NULL);
		if (event_initialized(&client_reattach_timer))
			evtimer_del(&client_reattach_timer);
		client_pending_id_clear();
		client_awaiting_restart_ack = 0;

		if (client_exittype != MSG_RESTARTING)
			break;

		/* Decision 1-A: fexecve/execv into upgraded client binary if valid. */
		client_try_exec_reattach();

		/* Fallback: in-process reconnect without starting a server. */
		log_debug("execv reattach unavailable, falling back in-process");
		if (client_peer != NULL) {
			proc_remove_peer(client_peer);
			client_peer = NULL;
		}
		proc_reset_exit(client_proc);
		client_attached = 0;
		client_exitflag = 0;
		client_exitval = 0;
		client_protocol_failed = 0;
		client_exitreason = CLIENT_EXIT_NONE;
		client_exittype = 0;
		client_reattach_wait_ms = client_restart_timeout_ms != 0 ?
		    client_restart_timeout_ms : 10000;
		client_reattach_deadline = 0;
		if (client_restart_instance == 0) {
			client_exitreason = CLIENT_EXIT_MESSAGE_PROVIDED;
			free(client_exitmessage);
			client_exitmessage = xstrdup(
			    "missing server instance id during reattach");
			client_exitval = 1;
			break;
		}
		client_expect_set = 1;
		client_expect_instance = client_restart_instance;
		client_expect_gen = client_restart_gen;
		client_expect_have_uid = client_restart_have_peer_uid;
		client_expect_uid = client_restart_peer_uid;

		fd = client_connect(base, socket_path, CLIENT_NOSTARTSERVER);
		if (fd == -1) {
			fprintf(stderr,
			    "[server restart reattach failed: %s]\n",
			    strerror(errno));
			client_exitval = 1;
			break;
		}
		client_peer = proc_add_peer(client_proc, fd, client_dispatch,
		    NULL);
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || defined(HAVE_GETPEERUCRED)
		if (client_expect_set) {
			uid_t	puid = proc_get_peer_uid(client_peer);

			if (!client_expect_have_uid || puid == (uid_t)-1 ||
			    puid != client_expect_uid) {
				client_exitreason = CLIENT_EXIT_MESSAGE_PROVIDED;
				free(client_exitmessage);
				client_exitmessage = xstrdup(
				    "server peer UID mismatch during reattach");
				client_exitval = 1;
				proc_remove_peer(client_peer);
				client_peer = NULL;
				break;
			}
		}
#endif

		caps = NULL;
		ncaps = 0;
		if (isatty(STDIN_FILENO) && *termname != '\0')
			tty_term_read_list(termname, STDIN_FILENO, &caps,
			    &ncaps, &cause);
		client_flags = (flags & ~CLIENT_STARTSERVER) |
		    CLIENT_WRITE_ACK | CLIENT_CAP_RESTART_REATTACH |
		    client_restart_flags;

		{
			char	*rargv[8];
			char	 sidbuf[32];
			int	 rargc = 0;

			xsnprintf(sidbuf, sizeof sidbuf, "$%u",
			    client_restart_sid);
			rargv[rargc++] = (char *)"attach-session";
			rargv[rargc++] = (char *)"-t";
			rargv[rargc++] = sidbuf;
			if (client_restart_flags & CLIENT_READONLY)
				rargv[rargc++] = (char *)"-r";
			if (client_restart_flags & CLIENT_IGNORESIZE) {
				rargv[rargc++] = (char *)"-f";
				rargv[rargc++] = (char *)"ignore-size";
			}
			if (client_expect_set) {
				client_pending_id_save(ttynam, termname, caps,
				    ncaps, cwd, feat, MSG_COMMAND, rargc,
				    rargv);
				client_send_restart_expect();
				client_awaiting_restart_ack = 1;
			} else {
				client_send_identify(ttynam, termname, caps,
				    ncaps, cwd, feat);
				tty_term_free_list(caps, ncaps);
				if (client_send_initial_command(MSG_COMMAND,
				    rargc, rargv) != 0) {
					client_exitval = 1;
					break;
				}
			}
		}
	}

	/* Run command if user requested exec, instead of exiting. */
	if (client_exittype == MSG_EXEC) {
		if (client_flags & CLIENT_CONTROLCONTROL)
			tcsetattr(STDOUT_FILENO, TCSAFLUSH, &saved_tio);
		client_exec(client_execshell, client_execcmd);
	}

	/* Print the exit message, if any, and exit. */
	if (client_attached) {
		if (client_exitreason != CLIENT_EXIT_NONE)
			printf("[%s]\n", client_exit_message());

		ppid = getppid();
		if (client_exittype == MSG_DETACHKILL && ppid > 1)
			kill(ppid, SIGHUP);
	} else if (client_flags & CLIENT_CONTROL) {
		if (client_exitreason != CLIENT_EXIT_NONE)
			printf("%%exit %s\n", client_exit_message());
		else
			printf("%%exit\n");
		fflush(stdout);
		if (client_flags & CLIENT_CONTROL_WAITEXIT)
			control_wait_exit(STDIN_FILENO);
		if (client_flags & CLIENT_CONTROLCONTROL) {
			printf("\033\\");
			fflush(stdout);
			tcsetattr(STDOUT_FILENO, TCSAFLUSH, &saved_tio);
		}
	} else if (client_exitreason != CLIENT_EXIT_NONE)
		fprintf(stderr, "%s\n", client_exit_message());

	/* Restore the streams to blocking. */
	setblocking(STDIN_FILENO, 1);
	setblocking(STDOUT_FILENO, 1);
	setblocking(STDERR_FILENO, 1);

	return (client_exitval);
}

/*
 * Request server identity proof (MSG_RESTART_ACK) before delivering FDs,
 * environ, or command. Deliberately do NOT send our secret instance_id to an
 * unverified peer: the server must independently prove knowledge of its own
 * 64-bit instance_id in MSG_RESTART_ACK.
 */
static void
client_send_restart_expect(void)
{
	uint64_t			 flags = client_flags;
	struct msg_restart_expect	 re;

	proc_send(client_peer, MSG_IDENTIFY_LONGFLAGS, -1, &flags,
	    sizeof flags);
	memset(&re, 0, sizeof re);
	re.instance_id = 0;
	re.expected_generation = client_expect_gen;
	re.flags = 1; /* request blind server identity proof */
	proc_send(client_peer, MSG_IDENTIFY_RESTART_EXPECT, -1, &re,
	    sizeof re);
}

/* Send remaining identify messages after optional instance verification. */
static void
client_send_identify_rest(const char *ttynam, const char *termname, char **caps,
    u_int ncaps, const char *cwd, int feat)
{
	char	**ss;
	size_t	  sslen;
	int	  fd;
	pid_t	  pid;
	u_int	  i;

	proc_send(client_peer, MSG_IDENTIFY_TERM, -1, termname,
	    strlen(termname) + 1);
	proc_send(client_peer, MSG_IDENTIFY_FEATURES, -1, &feat, sizeof feat);

	proc_send(client_peer, MSG_IDENTIFY_TTYNAME, -1, ttynam,
	    strlen(ttynam) + 1);
	proc_send(client_peer, MSG_IDENTIFY_CWD, -1, cwd, strlen(cwd) + 1);

	for (i = 0; i < ncaps; i++) {
		proc_send(client_peer, MSG_IDENTIFY_TERMINFO, -1,
		    caps[i], strlen(caps[i]) + 1);
	}

	if ((fd = dup(STDIN_FILENO)) == -1)
		fatal("dup failed");
	proc_send(client_peer, MSG_IDENTIFY_STDIN, fd, NULL, 0);
	if ((fd = dup(STDOUT_FILENO)) == -1)
		fatal("dup failed");
	proc_send(client_peer, MSG_IDENTIFY_STDOUT, fd, NULL, 0);

	pid = getpid();
	proc_send(client_peer, MSG_IDENTIFY_CLIENTPID, -1, &pid, sizeof pid);

	for (ss = environ; *ss != NULL; ss++) {
		if (strncmp(*ss, "TMUX_RESTART_HANDOFF=", 21) == 0 ||
		    strncmp(*ss, "TMUX_RESTART_CHECK=", 19) == 0 ||
		    strncmp(*ss, CLIENT_ENV_REATTACH_MS "=",
		    strlen(CLIENT_ENV_REATTACH_MS) + 1) == 0 ||
		    strncmp(*ss, CLIENT_ENV_REATTACH_ID "=",
		    strlen(CLIENT_ENV_REATTACH_ID) + 1) == 0)
			continue;
		sslen = strlen(*ss) + 1;
		if (sslen > MAX_IMSGSIZE - IMSG_HEADER_SIZE)
			continue;
		proc_send(client_peer, MSG_IDENTIFY_ENVIRON, -1, *ss, sslen);
	}

	proc_send(client_peer, MSG_IDENTIFY_DONE, -1, NULL, 0);
}

/* Send identify messages to server (normal non-reattach path). */
static void
client_send_identify(const char *ttynam, const char *termname, char **caps,
    u_int ncaps, const char *cwd, int feat)
{
	uint64_t	flags = client_flags;

	proc_send(client_peer, MSG_IDENTIFY_LONGFLAGS, -1, &flags, sizeof flags);
	proc_send(client_peer, MSG_IDENTIFY_LONGFLAGS, -1, &client_flags,
	    sizeof client_flags);
	client_send_identify_rest(ttynam, termname, caps, ncaps, cwd, feat);
}

/*
 * Open and validate a target binary FD before self-upgrade exec:
 * require an absolute path, non-blocking O_RDONLY|O_CLOEXEC open, regular
 * file on fstat(fd), not group/world-writable, not setuid/setgid, owned by
 * our effective UID or root (0), and executable by us. Returning the pinned
 * FD eliminates path re-resolution TOCTOU between stat() and fexecve().
 */
static int
client_open_trusted_target(const char *path)
{
	struct stat	sb;
	uid_t		euid = geteuid();
	int		fd;

	if (path == NULL || path[0] != '/')
		return (-1);
	fd = open(path, O_RDONLY|O_NONBLOCK|O_CLOEXEC);
	if (fd == -1)
		return (-1);
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		close(fd);
		return (-1);
	}
#ifdef __linux__
	{
		unsigned char	magic[2];
		ssize_t		nr;

		/* Reject shebang scripts or unreadable targets before fexecve(). */
		nr = pread(fd, magic, sizeof magic, 0);
		if (nr < (ssize_t)sizeof magic ||
		    (magic[0] == '#' && magic[1] == '!')) {
			close(fd);
			return (-1);
		}
	}
#endif
	if ((sb.st_mode & (S_IWGRP|S_IWOTH|S_ISUID|S_ISGID)) != 0) {
		close(fd);
		return (-1);
	}
	if (sb.st_uid != euid && sb.st_uid != 0) {
		close(fd);
		return (-1);
	}
	if (sb.st_uid == euid) {
		if (!(sb.st_mode & S_IXUSR)) {
			close(fd);
			return (-1);
		}
	} else {
		if (!(sb.st_mode & S_IXOTH) && access(path, X_OK) != 0) {
			close(fd);
			return (-1);
		}
	}
	return (fd);
}

/*
 * Only trust a server-supplied binary path when the socket is owned by our
 * own UID (same trust domain). On cross-UID shared sockets, keep local binary.
 */
static int
client_socket_same_uid(void)
{
	struct stat	sb;

	if (socket_path == NULL)
		return (0);
	if (stat(socket_path, &sb) != 0)
		return (0);
	return (sb.st_uid == geteuid());
}

/* Attempt to fexecve()/execv() into the replacement client binary. */
static void
client_try_exec_reattach(void)
{
	extern char	**environ;
	const char	*target = NULL;
	char		*argv[20];
	char		 sidbuf[32], msbuf[32], idbuf[64];
	int		 argc = 0, target_fd = -1;

	if (client_restart_peer_same_uid && client_socket_same_uid()) {
		target_fd = client_open_trusted_target(client_restart_target);
		if (target_fd != -1)
			target = client_restart_target;
	}
	if (target_fd == -1) {
		target = restart_exec_default_binary_path();
		target_fd = client_open_trusted_target(target);
		if (target_fd == -1)
			return;
	}

	xsnprintf(sidbuf, sizeof sidbuf, "$%u", client_restart_sid);
	xsnprintf(msbuf, sizeof msbuf, "%u",
	    client_restart_timeout_ms != 0 ? client_restart_timeout_ms : 10000);
	if (setenv(CLIENT_ENV_REATTACH_MS, msbuf, 1) != 0) {
		close(target_fd);
		return;
	}
	if (client_restart_instance == 0) {
		unsetenv(CLIENT_ENV_REATTACH_MS);
		close(target_fd);
		return;
	}
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || defined(HAVE_GETPEERUCRED)
	if (!client_restart_have_peer_uid) {
		unsetenv(CLIENT_ENV_REATTACH_MS);
		close(target_fd);
		return;
	}
#endif
	if (client_restart_have_peer_uid) {
		xsnprintf(idbuf, sizeof idbuf, "%llx:%u:%lu",
		    (unsigned long long)client_restart_instance,
		    client_restart_gen,
		    (unsigned long)client_restart_peer_uid);
	} else {
		xsnprintf(idbuf, sizeof idbuf, "%llx:%u",
		    (unsigned long long)client_restart_instance,
		    client_restart_gen);
	}
	if (setenv(CLIENT_ENV_REATTACH_ID, idbuf, 1) != 0) {
		unsetenv(CLIENT_ENV_REATTACH_MS);
		unsetenv(CLIENT_ENV_REATTACH_ID);
		close(target_fd);
		return;
	}

	argv[argc++] = (char *)target;
	argv[argc++] = (char *)"-N";
	if (client_restart_flags & CLIENT_UTF8)
		argv[argc++] = (char *)"-u";
	if (client_feat_override != NULL && *client_feat_override != '\0') {
		argv[argc++] = (char *)"-T";
		argv[argc++] = client_feat_override;
	}
	if (socket_path != NULL) {
		argv[argc++] = (char *)"-S";
		argv[argc++] = (char *)socket_path;
	}
	argv[argc++] = (char *)"attach-session";
	argv[argc++] = (char *)"-t";
	argv[argc++] = sidbuf;
	if (client_restart_flags & CLIENT_READONLY)
		argv[argc++] = (char *)"-r";
	if (client_restart_flags & CLIENT_IGNORESIZE) {
		argv[argc++] = (char *)"-f";
		argv[argc++] = (char *)"ignore-size";
	}
	argv[argc] = NULL;

	/*
	 * Note: only close extra fds and reset signals right before exec;
	 * if fexecve/execv somehow fails we close target_fd and fall back.
	 */
	log_debug("%s: fexecve %s attach-session -t %s", __func__, target,
	    sidbuf);
	if (client_peer != NULL) {
		proc_remove_peer(client_peer);
		client_peer = NULL;
	}
	proc_clear_signals(client_proc, 1);
	setblocking(STDIN_FILENO, 1);
	setblocking(STDOUT_FILENO, 1);
	setblocking(STDERR_FILENO, 1);
	log_close();
#ifdef __linux__
	/*
	 * Execute the exact fstat-verified FD via fexecve(); never fall back
	 * to path re-resolution execv() on failure (fall back in-process).
	 */
	fexecve(target_fd, argv, environ);
#endif
	close(target_fd);
	unsetenv(CLIENT_ENV_REATTACH_MS);
	unsetenv(CLIENT_ENV_REATTACH_ID);
	log_open("client");
	proc_set_signals(client_proc, client_signal);
}

/* Run command in shell; used for -c. */
static __dead void
client_exec(const char *shell, const char *shellcmd)
{
	char	*argv0;

	log_debug("shell %s, command %s", shell, shellcmd);
	argv0 = shell_argv0(shell, !!(client_flags & CLIENT_LOGIN));
	setenv("SHELL", shell, 1);

	proc_clear_signals(client_proc, 1);

	setblocking(STDIN_FILENO, 1);
	setblocking(STDOUT_FILENO, 1);
	setblocking(STDERR_FILENO, 1);
	closefrom(STDERR_FILENO + 1);

	execl(shell, argv0, "-c", shellcmd, (char *) NULL);
	fatal("execl failed");
}

/* Callback to handle signals in the client. */
static void
client_signal(int sig)
{
	struct sigaction sigact;
	int		 status;
	pid_t		 pid;

	log_debug("%s: %s", __func__, strsignal(sig));
	if (sig == SIGCHLD) {
		for (;;) {
			pid = waitpid(WAIT_ANY, &status, WNOHANG);
			if (pid == 0)
				break;
			if (pid == -1) {
				if (errno == ECHILD)
					break;
				log_debug("waitpid failed: %s",
				    strerror(errno));
			}
		}
	} else if (!client_attached) {
		if (sig == SIGTERM || sig == SIGHUP)
			proc_exit(client_proc);
	} else {
		switch (sig) {
		case SIGHUP:
			client_exitreason = CLIENT_EXIT_LOST_TTY;
			client_exitval = 1;
			proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
			break;
		case SIGTERM:
			if (!client_suspended)
				client_exitreason = CLIENT_EXIT_TERMINATED;
			client_exitval = 1;
			proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
			break;
		case SIGWINCH:
			proc_send(client_peer, MSG_RESIZE, -1, NULL, 0);
			break;
		case SIGCONT:
			memset(&sigact, 0, sizeof sigact);
			sigemptyset(&sigact.sa_mask);
			sigact.sa_flags = SA_RESTART;
			sigact.sa_handler = SIG_IGN;
			if (sigaction(SIGTSTP, &sigact, NULL) != 0)
				fatal("sigaction failed");
			proc_send(client_peer, MSG_WAKEUP, -1, NULL, 0);
			client_suspended = 0;
			break;
		}
	}
}

/* Callback for file write error or close. */
static void
client_file_check_cb(__unused struct client *c, __unused const char *path,
    __unused int error, __unused int closed, __unused struct evbuffer *buffer,
    __unused void *data)
{
	if (client_exitflag)
		client_exit();
}

/* Callback for client read events. */
static void
client_dispatch(struct imsg *imsg, __unused void *arg)
{
	if (client_protocol_failed)
		return;

	if (imsg == NULL) {
		if (!client_exitflag) {
			client_exitreason = CLIENT_EXIT_LOST_SERVER;
			client_exitval = 1;
		}
		proc_exit(client_proc);
		return;
	}

	if (client_attached)
		client_dispatch_attached(imsg);
	else
		client_dispatch_wait(imsg);
}

/* Process an exit message. */
static void
client_dispatch_exit_message(char *data, size_t datalen)
{
	int	retval;

	if (datalen < sizeof retval && datalen != 0)
		fatalx("bad MSG_EXIT size");

	if (datalen >= sizeof retval) {
		memcpy(&retval, data, sizeof retval);
		client_exitval = retval;
	}

	if (datalen > sizeof retval) {
		datalen -= sizeof retval;
		data += sizeof retval;

		client_exitmessage = xmalloc(datalen);
		memcpy(client_exitmessage, data, datalen);
		client_exitmessage[datalen - 1] = '\0';

		client_exitreason = CLIENT_EXIT_MESSAGE_PROVIDED;
	}
}

/* Dispatch imsgs when in wait state (before MSG_READY). */
static void
client_dispatch_wait(struct imsg *imsg)
{
	char		*data;
	ssize_t		 datalen;
	static int	 pledge_applied;

	/*
	 * "sendfd" is no longer required once all of the identify messages
	 * have been sent. We know the server won't send us anything until that
	 * point (because we don't ask it to), so we can drop "sendfd" once we
	 * get the first message from the server.
	 */
	if (!pledge_applied) {
		if (pledge((client_flags & CLIENT_CAP_RESTART_REATTACH) ?
		    "stdio rpath wpath cpath unix sendfd proc exec tty" :
		    "stdio rpath wpath cpath unix proc exec tty",
		    NULL) != 0)
			fatal("pledge failed");
		pledge_applied = 1;
	}

	if (client_protocol_failed)
		return;

	data = imsg->data;
	datalen = imsg->hdr.len - IMSG_HEADER_SIZE;

	if (client_awaiting_restart_ack &&
	    imsg->hdr.type != MSG_RESTART_ACK &&
	    imsg->hdr.type != MSG_EXIT &&
	    imsg->hdr.type != MSG_SHUTDOWN &&
	    imsg->hdr.type != MSG_VERSION) {
		client_abort_reattach(
		    "unverified server instance during reattach");
		return;
	}

	switch (imsg->hdr.type) {
	case MSG_EXIT:
	case MSG_SHUTDOWN:
		client_dispatch_exit_message(data, datalen);
		client_exitflag = 1;
		if (client_awaiting_restart_ack) {
			client_protocol_failed = 1;
			client_awaiting_restart_ack = 0;
			client_exittype = 0;
			if (event_initialized(&client_reattach_timer))
				evtimer_del(&client_reattach_timer);
			client_pending_id_clear();
			proc_abort(client_proc);
		} else
			client_exit();
		break;
	case MSG_RESTART_ACK: {
		struct msg_restart_expect	ack;

		if (!client_awaiting_restart_ack || datalen != sizeof ack) {
			client_abort_reattach(
			    "invalid server restart ack during reattach");
			break;
		}
		memcpy(&ack, data, sizeof ack);
		if (ack.flags != 0 ||
		    ack.instance_id != client_expect_instance ||
		    (client_expect_gen > 1 &&
		    ack.expected_generation < client_expect_gen - 1)) {
			client_abort_reattach(
			    "server instance mismatch during reattach");
			break;
		}
		client_awaiting_restart_ack = 0;
		client_expect_set = 0;
		client_send_identify_rest(client_pending_id.ttynam,
		    client_pending_id.termname, client_pending_id.caps,
		    client_pending_id.ncaps, client_pending_id.cwd,
		    client_pending_id.feat);
		if (client_send_initial_command(client_pending_id.msg,
		    client_pending_id.argc, client_pending_id.argv) != 0) {
			client_exitval = 1;
			proc_exit(client_proc);
		}
		client_pending_id_clear();
		break;
	}
	case MSG_READY:
		if (datalen != 0)
			fatalx("bad MSG_READY size");
		if (client_awaiting_restart_ack) {
			client_abort_reattach(
			    "unverified server instance during reattach");
			break;
		}

		if (event_initialized(&client_reattach_timer))
			evtimer_del(&client_reattach_timer);
		client_reattach_deadline = 0;
		client_attached = 1;
		proc_send(client_peer, MSG_RESIZE, -1, NULL, 0);
		break;
	case MSG_VERSION:
		if (datalen != 0)
			fatalx("bad MSG_VERSION size");

		fprintf(stderr, "protocol version mismatch "
		    "(client %d, server %u)\n", PROTOCOL_VERSION,
		    imsg->hdr.peerid & 0xff);
		client_exitval = 1;
		if (client_awaiting_restart_ack) {
			client_protocol_failed = 1;
			client_awaiting_restart_ack = 0;
			client_exittype = 0;
			if (event_initialized(&client_reattach_timer))
				evtimer_del(&client_reattach_timer);
			client_pending_id_clear();
			proc_abort(client_proc);
		} else
			proc_exit(client_proc);
		break;
	case MSG_FLAGS:
		if (datalen != sizeof client_flags)
			fatalx("bad MSG_FLAGS string");

		memcpy(&client_flags, data, sizeof client_flags);
		log_debug("new flags are %#llx",
		    (unsigned long long)client_flags);
		break;
	case MSG_SHELL:
		if (datalen == 0 || data[datalen - 1] != '\0')
			fatalx("bad MSG_SHELL string");

		client_exec(data, shell_command);
		/* NOTREACHED */
	case MSG_DETACH:
	case MSG_DETACHKILL:
		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		break;
	case MSG_RESTARTING:
		client_dispatch_attached(imsg);
		break;
	case MSG_EXITED:
		proc_exit(client_proc);
		break;
	case MSG_READ_OPEN:
		file_read_open(&client_files, client_peer, imsg, 1,
		    !(client_flags & CLIENT_CONTROL), client_file_check_cb,
		    NULL);
		break;
	case MSG_READ_CANCEL:
		file_read_cancel(&client_files, imsg);
		break;
	case MSG_WRITE_OPEN:
		file_write_open(&client_files, client_peer, imsg, 1,
		    !(client_flags & CLIENT_CONTROL), client_file_check_cb,
		    NULL);
		break;
	case MSG_WRITE:
		file_write_data(&client_files, imsg);
		break;
	case MSG_WRITE_CLOSE:
		file_write_close(&client_files, imsg);
		break;
	case MSG_OLDSTDERR:
	case MSG_OLDSTDIN:
	case MSG_OLDSTDOUT:
		fprintf(stderr, "server version is too old for client\n");
		proc_exit(client_proc);
		break;
	default:
		log_debug("unknown message type %u", imsg->hdr.type);
		break;
	}
}

/* Dispatch imsgs in attached state (after MSG_READY). */
static void
client_dispatch_attached(struct imsg *imsg)
{
	struct sigaction	 sigact;
	char			*data;
	ssize_t			 datalen;

	data = imsg->data;
	datalen = imsg->hdr.len - IMSG_HEADER_SIZE;

	switch (imsg->hdr.type) {
	case MSG_FLAGS:
		if (datalen != sizeof client_flags)
			fatalx("bad MSG_FLAGS string");

		memcpy(&client_flags, data, sizeof client_flags);
		log_debug("new flags are %#llx",
		    (unsigned long long)client_flags);
		break;
	case MSG_DETACH:
	case MSG_DETACHKILL:
		if (datalen == 0 || data[datalen - 1] != '\0')
			fatalx("bad MSG_DETACH string");

		client_exitsession = xstrdup(data);
		client_exittype = imsg->hdr.type;
		if (imsg->hdr.type == MSG_DETACHKILL)
			client_exitreason = CLIENT_EXIT_DETACHED_HUP;
		else
			client_exitreason = CLIENT_EXIT_DETACHED;
		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		break;
	case MSG_RESTARTING: {
		struct msg_restarting	 mr;
		const char		*p, *end, *sname, *tpath = "";
		size_t			 slen;

		if ((size_t)datalen < sizeof mr + 2 || data[datalen - 1] != '\0')
			fatalx("bad MSG_RESTARTING payload");
		memcpy(&mr, data, sizeof mr);
		p = data + sizeof mr;
		end = data + datalen;
		sname = p;
		slen = strnlen(sname, (size_t)(end - p));
		if (p + slen >= end)
			fatalx("bad MSG_RESTARTING session name");
		p += slen + 1;
		if (p < end)
			tpath = p;

		if (mr.instance_id == 0) {
			client_abort_reattach(
			    "invalid server instance id in MSG_RESTARTING");
			break;
		}
		client_restart_sid = mr.session_id;
		client_restart_gen = mr.generation;
		client_restart_instance = mr.instance_id;
		client_restart_flags = mr.reattach_flags;
		client_restart_timeout_ms = mr.timeout_ms;
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || defined(HAVE_GETPEERUCRED)
		if (client_peer == NULL) {
			client_abort_reattach(
			    "cannot verify server peer UID during restart");
			break;
		} else {
			uid_t	puid = proc_get_peer_uid(client_peer);

			if (puid == (uid_t)-1) {
				client_abort_reattach(
				    "cannot verify server peer UID during "
				    "restart");
				break;
			}
			client_restart_have_peer_uid = 1;
			client_restart_peer_uid = puid;
			client_restart_peer_same_uid = (puid == geteuid());
		}
#else
		client_restart_have_peer_uid = 0;
		client_restart_peer_same_uid = 0;
#endif
		free(client_restart_sname);
		client_restart_sname = xstrdup(sname);
		free(client_restart_target);
		client_restart_target = xstrdup(tpath);

		client_exittype = MSG_RESTARTING;
		client_exitflag = 1;
		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		break;
	}
	case MSG_EXEC:
		if (datalen == 0 || data[datalen - 1] != '\0' ||
		    strlen(data) + 1 == (size_t)datalen)
			fatalx("bad MSG_EXEC string");
		client_execcmd = xstrdup(data);
		client_execshell = xstrdup(data + strlen(data) + 1);

		client_exittype = imsg->hdr.type;
		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		break;
	case MSG_EXIT:
		client_dispatch_exit_message(data, datalen);
		if (client_exitreason == CLIENT_EXIT_NONE)
			client_exitreason = CLIENT_EXIT_EXITED;
		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		break;
	case MSG_EXITED:
		if (datalen != 0)
			fatalx("bad MSG_EXITED size");

		proc_exit(client_proc);
		break;
	case MSG_SHUTDOWN:
		if (datalen != 0)
			fatalx("bad MSG_SHUTDOWN size");

		proc_send(client_peer, MSG_EXITING, -1, NULL, 0);
		client_exitreason = CLIENT_EXIT_SERVER_EXITED;
		client_exitval = 1;
		break;
	case MSG_SUSPEND:
		if (datalen != 0)
			fatalx("bad MSG_SUSPEND size");

		memset(&sigact, 0, sizeof sigact);
		sigemptyset(&sigact.sa_mask);
		sigact.sa_flags = SA_RESTART;
		sigact.sa_handler = SIG_DFL;
		if (sigaction(SIGTSTP, &sigact, NULL) != 0)
			fatal("sigaction failed");
		client_suspended = 1;
		kill(getpid(), SIGTSTP);
		break;
	case MSG_LOCK:
		if (datalen == 0 || data[datalen - 1] != '\0')
			fatalx("bad MSG_LOCK string");

		system(data);
		proc_send(client_peer, MSG_UNLOCK, -1, NULL, 0);
		break;
	default:
		log_debug("unknown message type %u", imsg->hdr.type);
		break;
	}
}
