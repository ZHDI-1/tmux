/* $OpenBSD$ */

/*
 * CLI command: restart-server [-f] [binary-path]
 *
 * Performs an in-place live upgrade of the running tmux server, keeping its
 * PID, all running pane processes, PTYs, and socket alive across execve().
 */

#include <sys/types.h>

#include <stdlib.h>

#include "tmux.h"
#include "restart-staging.h"

static enum cmd_retval	cmd_restart_server_exec(struct cmd *,
			    struct cmdq_item *);

const struct cmd_entry cmd_restart_server_entry = {
	.name = "restart-server",
	.alias = NULL,

	.args = { "f", 0, 1, NULL },
	.usage = "[-f] [binary-path]",

	.flags = 0,
	.exec = cmd_restart_server_exec
};

static enum cmd_retval
cmd_restart_server_exec(struct cmd *self, struct cmdq_item *item)
{
	struct args	*args = cmd_get_args(self);
	const char	*target = NULL;
	char		*cause = NULL;
	int		 flags = 0;

	if (args_has(args, 'f'))
		flags |= RESTART_START_FORCE;
	if (args_count(args) == 1)
		target = args_string(args, 0);

	if (cmdq_has_trailing_commands(item)) {
		cmdq_error(item,
		    "restart-server cannot be followed by queued commands");
		return (CMD_RETURN_ERROR);
	}

	if (server_restart_start(cmdq_get_client(item), target, flags,
	    &cause) != 0) {
		cmdq_error(item, "%s",
		    cause != NULL ? cause : "restart-server failed");
		free(cause);
		return (CMD_RETURN_ERROR);
	}

	/* Clients are being released cleanly for execve(); do not reply again. */
	return (CMD_RETURN_WAIT);
}
