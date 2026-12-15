/* $OpenBSD$ */

/*
 * Firewall 4: Handoff transport abstraction (V1: in-place execve + unlinked
 * checkpoint FD + TMUX_RESTART_CHECK=1 preflight probe).
 */

#ifndef TMUX_RESTART_EXEC_H
#define TMUX_RESTART_EXEC_H

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

struct client;

#define RESTART_ENV_CHECK	"TMUX_RESTART_CHECK"
#define RESTART_ENV_HANDOFF	"TMUX_RESTART_HANDOFF"

enum restart_activation_kind {
	RESTART_ACT_NONE = 0,
	RESTART_ACT_RESTORE = 1
};

struct restart_fd_entry {
	uint32_t	 term_id;
	pid_t		 pid;
	int		 fd;
	uint32_t	 flags;
	int		 claimed;
};

struct restart_activation {
	enum restart_activation_kind	 kind;
	int				 listen_fd;
	int				 state_fd;
	uint32_t			 generation;
	struct restart_fd_entry		*fds;
	size_t				 fd_count;
};

struct restart_transport_ops {
	const char *name;

	int (*detect_activation)(uint64_t, struct restart_activation **, int *,
	    char **);
	int (*check_target)(const char *, char **);
	int (*checkpoint_create)(int *, char **);
	int (*probe_target)(const char *, const char *, int, char **);
	int (*arm)(int, int, const struct restart_fd_entry *, size_t, uint32_t,
	    char **);
	const char *(*armed_target_path)(void);
	void (*disarm)(void);
	int (*exec_handoff)(char **);
	int (*claim_fd)(struct restart_activation *, uint32_t, pid_t, int *);
	void (*finish_activation)(struct restart_activation *);
};

const struct restart_transport_ops *restart_exec_get_ops(void);

void		 restart_exec_set_binary_path(const char *);
const char	*restart_exec_default_binary_path(void);
int		 restart_exec_resolve_target(struct client *, const char *,
		     char **, char **, char **);
void		 restart_exec_set_server_flags(uint64_t);
void		 restart_exec_consume_startup_env(int, char **);
int		 restart_exec_checking(void);
int		 restart_exec_activated(void);
int		 restart_exec_check_mode(void);
void		 restart_activation_set_fds(struct restart_activation *,
		     struct restart_fd_entry *, size_t);
void		 restart_activation_free(struct restart_activation *);

#endif /* TMUX_RESTART_EXEC_H */
