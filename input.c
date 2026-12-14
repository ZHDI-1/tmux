/* $OpenBSD: input.c,v 1.297 2026/12/02 12:09:48 nicm Exp $ */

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

#include <netinet/in.h>

#include <ctype.h>
#include <resolv.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tmux.h"
#include "pane-actor.h"
#include "restart-staging.h"
#include <event2/buffer.h>

/*
 * Based on the description by Paul Williams at:
 *
 * https://vt100.net/emu/dec_ansi_parser
 *
 * With the following changes:
 *
 * - 7-bit only.
 *
 * - Support for UTF-8.
 *
 * - OSC (but not APC) may be terminated by \007 as well as ST.
 *
 * - A state for APC similar to OSC. Some terminals appear to use this to set
 *   the title.
 *
 * - A state for the screen \033k...\033\\ sequence to rename a window. This is
 *   pretty stupid but not supporting it is more trouble than it is worth.
 *
 * - Special handling for ESC inside a DCS to allow arbitrary byte sequences to
 *   be passed to the underlying terminals.
 */

/* Type of terminator. */
enum input_end_type {
	INPUT_END_ST,
	INPUT_END_BEL
};

/* Request sent by a pane. */
struct input_request {
	struct client			*c;
	struct input_ctx		*ictx;

	enum input_request_type		 type;
	uint64_t			 t;
	enum input_end_type		 end;

	int				 idx;
	void				*data;

	TAILQ_ENTRY(input_request)	 entry;
	TAILQ_ENTRY(input_request)	 centry;
};
#define INPUT_REQUEST_TIMEOUT 500

/* Input parser cell. */
struct input_cell {
	struct grid_cell	cell;
	int			set;
	int			g0set;	/* 1 if ACS */
	int			g1set;	/* 1 if ACS */
};

/* Input parser argument. */
struct input_param {
	enum {
		INPUT_MISSING,
		INPUT_NUMBER,
		INPUT_STRING
	}			type;
	union {
		int		num;
		char	       *str;
	};
};

/* Input parser context. */
struct input_ctx {
	struct window_pane	       *wp;
	struct screen_write_ctx		ctx;
	struct colour_palette	       *palette;

	struct input_cell		cell;
	struct input_cell		old_cell;
	u_int				old_cx;
	u_int				old_cy;
	int				old_mode;

	u_char				interm_buf[4];
	size_t				interm_len;

	u_char				param_buf[64];
	size_t				param_len;

#define INPUT_BUF_START 32
	u_char			       *input_buf;
	size_t				input_len;
	size_t				input_space;
	enum input_end_type		input_end;

	struct input_param		param_list[24];
	u_int				param_list_len;

	struct utf8_data		utf8data;
	int				utf8started;

	int				ch;
	struct utf8_data		last;

	const struct input_state       *state;
	int				flags;
#define INPUT_DISCARD 0x1
#define INPUT_LAST 0x2

	struct input_requests		 requests;
	u_int				 request_count;
	struct event			 request_timer;

	/*
	 * All input received since we were last in the ground state. Sent to
	 * control clients on connection.
	 */
	struct evbuffer			*since_ground;
	int				 since_ground_pending;
	struct event			 ground_timer;
	int				 ground_timer_armed;
	uint64_t			 ground_timer_deadline;
	struct pane_actor		*actor;
	struct pane_actor_config	 actor_cfg;
	int				 actor_yield;
#ifdef ENABLE_IMAGES
	void				*kitty_state;
#endif
};

static inline void
input_emit_se(struct input_ctx *ictx, enum pane_side_effect_type type,
    uint32_t flags, int status, time_t ts, const void *data, size_t len)
{
	if (pane_actor_push_se(ictx->actor, type, flags, status, ts,
	    data, len) > 0)
		ictx->actor_yield = 1;
}

/* Helper functions. */
struct input_transition;
static void	input_request_timer_callback(int, short, void *);
static void	input_start_request_timer(struct input_ctx *);
static struct input_request *input_make_request(struct input_ctx *,
		    enum input_request_type);
static void	input_free_request(struct input_request *);
static int	input_add_request_end(struct input_ctx *,
		    enum input_request_type, int, enum input_end_type);
static int	input_split(struct input_ctx *);
static int	input_get(struct input_ctx *, u_int, int, int);
static void	input_set_state(struct input_ctx *,
		    const struct input_transition *);
static void	input_reset_cell(struct input_ctx *);
static void	input_report_current_theme(struct input_ctx *);
static void	input_osc_4(struct input_ctx *, const char *);
static void	input_osc_4_ex(struct input_ctx *, const char *,
		    enum input_end_type, int);
static void	input_osc_7(struct input_ctx *, const char *);
static void	input_osc_8(struct input_ctx *, const char *);
static void	input_osc_9(struct input_ctx *, const char *);
static void	input_osc_9_9(struct input_ctx *, const char *);
static void	input_osc_10(struct input_ctx *, const char *);
static void	input_osc_10_ex(struct input_ctx *, const char *,
		    enum input_end_type, int);
static void	input_osc_11(struct input_ctx *, const char *);
static void	input_osc_11_ex(struct input_ctx *, const char *,
		    enum input_end_type, int);
static void	input_osc_12(struct input_ctx *, const char *);
static void	input_osc_52(struct input_ctx *, const char *);
static void	input_osc_52_end(struct input_ctx *, const char *,
		    enum input_end_type);
static void	input_osc_66(struct input_ctx *, const char *);
static void	input_osc_104(struct input_ctx *, const char *);
static void	input_osc_104_ex(struct input_ctx *, const char *, int);
static void	input_osc_110(struct input_ctx *, const char *);
static void	input_osc_110_ex(struct input_ctx *, const char *, int);
static void	input_osc_111(struct input_ctx *, const char *);
static void	input_osc_111_ex(struct input_ctx *, const char *, int);
static void	input_osc_112(struct input_ctx *, const char *);
static void	input_osc_133(struct input_ctx *, const char *);
static void	input_osc_7501(struct input_ctx *, const char *);

/* Transition entry/exit handlers. */
static void	input_clear(struct input_ctx *);
static void	input_ground(struct input_ctx *);
static void	input_enter_dcs(struct input_ctx *);
static void	input_enter_osc(struct input_ctx *);
static void	input_exit_osc(struct input_ctx *);
static void	input_enter_apc(struct input_ctx *);
static void	input_exit_apc(struct input_ctx *);
static void	input_enter_rename(struct input_ctx *);
static void	input_exit_rename(struct input_ctx *);

/* Input state handlers. */
static int	input_print(struct input_ctx *);
static int	input_intermediate(struct input_ctx *);
static int	input_parameter(struct input_ctx *);
static int	input_input(struct input_ctx *);
static int	input_c0_dispatch(struct input_ctx *);
static int	input_esc_dispatch(struct input_ctx *);
static int	input_csi_dispatch(struct input_ctx *);
static void	input_csi_dispatch_rm(struct input_ctx *);
static void	input_csi_dispatch_rm_private(struct input_ctx *);
static void	input_csi_dispatch_sm(struct input_ctx *);
static void	input_csi_dispatch_sm_private(struct input_ctx *);
static void	input_csi_dispatch_sm_graphics(struct input_ctx *);
static void	input_csi_dispatch_winops(struct input_ctx *);
static void	input_csi_dispatch_sgr_256(struct input_ctx *, int, u_int *);
static void	input_csi_dispatch_sgr_rgb(struct input_ctx *, int, u_int *);
static void	input_csi_dispatch_sgr(struct input_ctx *);
static void	input_csi_dispatch_sgr_numbers(struct input_ctx *, const int *, u_int);
static void	input_csi_dispatch_cup_args(struct input_ctx *, int, int);
static void	input_csi_dispatch_cup(struct input_ctx *);
static int	input_dcs_dispatch(struct input_ctx *);
static int	input_top_bit_set(struct input_ctx *);
static int	input_end_bel(struct input_ctx *);

/* Command table comparison function. */
static int	input_table_compare(const void *, const void *);

/* Command table entry. */
struct input_table_entry {
	int		ch;
	const char     *interm;
	int		type;
};

/* Escape commands. */
enum input_esc_type {
	INPUT_ESC_DECALN,
	INPUT_ESC_DECKPAM,
	INPUT_ESC_DECKPNM,
	INPUT_ESC_DECRC,
	INPUT_ESC_DECSC,
	INPUT_ESC_HTS,
	INPUT_ESC_IND,
	INPUT_ESC_NEL,
	INPUT_ESC_RI,
	INPUT_ESC_RIS,
	INPUT_ESC_SCSG0_OFF,
	INPUT_ESC_SCSG0_ON,
	INPUT_ESC_SCSG1_OFF,
	INPUT_ESC_SCSG1_ON,
	INPUT_ESC_ST
};

/* Escape command table. */
static const struct input_table_entry input_esc_table[] = {
	{ '0', "(", INPUT_ESC_SCSG0_ON },
	{ '0', ")", INPUT_ESC_SCSG1_ON },
	{ '7', "",  INPUT_ESC_DECSC },
	{ '8', "",  INPUT_ESC_DECRC },
	{ '8', "#", INPUT_ESC_DECALN },
	{ '=', "",  INPUT_ESC_DECKPAM },
	{ '>', "",  INPUT_ESC_DECKPNM },
	{ 'B', "(", INPUT_ESC_SCSG0_OFF },
	{ 'B', ")", INPUT_ESC_SCSG1_OFF },
	{ 'D', "",  INPUT_ESC_IND },
	{ 'E', "",  INPUT_ESC_NEL },
	{ 'H', "",  INPUT_ESC_HTS },
	{ 'M', "",  INPUT_ESC_RI },
	{ '\\', "", INPUT_ESC_ST },
	{ 'c', "",  INPUT_ESC_RIS },
};

/* Control (CSI) commands. */
enum input_csi_type {
	INPUT_CSI_CBT,
	INPUT_CSI_CHT,
	INPUT_CSI_CNL,
	INPUT_CSI_CPL,
	INPUT_CSI_CUB,
	INPUT_CSI_CUD,
	INPUT_CSI_CUF,
	INPUT_CSI_CUP,
	INPUT_CSI_CUU,
	INPUT_CSI_DA,
	INPUT_CSI_DA_TWO,
	INPUT_CSI_DCH,
	INPUT_CSI_DECSCUSR,
	INPUT_CSI_DECSTBM,
	INPUT_CSI_DL,
	INPUT_CSI_DSR,
	INPUT_CSI_DSR_PRIVATE,
	INPUT_CSI_ECH,
	INPUT_CSI_ED,
	INPUT_CSI_EL,
	INPUT_CSI_HPA,
	INPUT_CSI_ICH,
	INPUT_CSI_IL,
	INPUT_CSI_MODOFF,
	INPUT_CSI_MODSET,
	INPUT_CSI_QUERY,
	INPUT_CSI_QUERY_PRIVATE,
	INPUT_CSI_RCP,
	INPUT_CSI_REP,
	INPUT_CSI_RM,
	INPUT_CSI_RM_PRIVATE,
	INPUT_CSI_SCP,
	INPUT_CSI_SD,
	INPUT_CSI_SGR,
	INPUT_CSI_SM,
	INPUT_CSI_SM_GRAPHICS,
	INPUT_CSI_SM_PRIVATE,
	INPUT_CSI_SU,
	INPUT_CSI_TBC,
	INPUT_CSI_VPA,
	INPUT_CSI_WINOPS,
	INPUT_CSI_XDA
};

/* Control (CSI) command table. */
static const struct input_table_entry input_csi_table[] = {
	{ '@', "",  INPUT_CSI_ICH },
	{ 'A', "",  INPUT_CSI_CUU },
	{ 'B', "",  INPUT_CSI_CUD },
	{ 'C', "",  INPUT_CSI_CUF },
	{ 'D', "",  INPUT_CSI_CUB },
	{ 'E', "",  INPUT_CSI_CNL },
	{ 'F', "",  INPUT_CSI_CPL },
	{ 'G', "",  INPUT_CSI_HPA },
	{ 'H', "",  INPUT_CSI_CUP },
	{ 'I', "",  INPUT_CSI_CHT },
	{ 'J', "",  INPUT_CSI_ED },
	{ 'K', "",  INPUT_CSI_EL },
	{ 'L', "",  INPUT_CSI_IL },
	{ 'M', "",  INPUT_CSI_DL },
	{ 'P', "",  INPUT_CSI_DCH },
	{ 'S', "",  INPUT_CSI_SU },
	{ 'S', "?", INPUT_CSI_SM_GRAPHICS },
	{ 'T', "",  INPUT_CSI_SD },
	{ 'X', "",  INPUT_CSI_ECH },
	{ 'Z', "",  INPUT_CSI_CBT },
	{ '`', "",  INPUT_CSI_HPA },
	{ 'b', "",  INPUT_CSI_REP },
	{ 'c', "",  INPUT_CSI_DA },
	{ 'c', ">", INPUT_CSI_DA_TWO },
	{ 'd', "",  INPUT_CSI_VPA },
	{ 'f', "",  INPUT_CSI_CUP },
	{ 'g', "",  INPUT_CSI_TBC },
	{ 'h', "",  INPUT_CSI_SM },
	{ 'h', "?", INPUT_CSI_SM_PRIVATE },
	{ 'l', "",  INPUT_CSI_RM },
	{ 'l', "?", INPUT_CSI_RM_PRIVATE },
	{ 'm', "",  INPUT_CSI_SGR },
	{ 'm', ">", INPUT_CSI_MODSET },
	{ 'n', "",  INPUT_CSI_DSR },
	{ 'n', ">", INPUT_CSI_MODOFF },
	{ 'n', "?", INPUT_CSI_DSR_PRIVATE },
	{ 'p', "$",  INPUT_CSI_QUERY },
	{ 'p', "?$", INPUT_CSI_QUERY_PRIVATE },
	{ 'q', " ", INPUT_CSI_DECSCUSR },
	{ 'q', ">", INPUT_CSI_XDA },
	{ 'r', "",  INPUT_CSI_DECSTBM },
	{ 's', "",  INPUT_CSI_SCP },
	{ 't', "",  INPUT_CSI_WINOPS },
	{ 'u', "",  INPUT_CSI_RCP }
};

/* Input transition. */
struct input_transition {
	int				first;
	int				last;

	int				(*handler)(struct input_ctx *);
	const struct input_state       *state;
};

/* Input state. */
struct input_state {
	const char			*name;
	void				(*enter)(struct input_ctx *);
	void				(*exit)(struct input_ctx *);
	const struct input_transition	*transitions;
	const struct input_transition	*lookup[256];
	u_char				 collect[256];
};

/* State transitions available from all states. */
#define INPUT_STATE_ANYWHERE \
	{ 0x18, 0x18, input_c0_dispatch, &input_state_ground }, \
	{ 0x1a, 0x1a, input_c0_dispatch, &input_state_ground }, \
	{ 0x1b, 0x1b, NULL,		 &input_state_esc_enter }

/* Forward declarations of state tables. */
static const struct input_transition input_state_ground_table[];
static const struct input_transition input_state_esc_enter_table[];
static const struct input_transition input_state_esc_intermediate_table[];
static const struct input_transition input_state_csi_enter_table[];
static const struct input_transition input_state_csi_parameter_table[];
static const struct input_transition input_state_csi_intermediate_table[];
static const struct input_transition input_state_csi_ignore_table[];
static const struct input_transition input_state_dcs_enter_table[];
static const struct input_transition input_state_dcs_parameter_table[];
static const struct input_transition input_state_dcs_intermediate_table[];
static const struct input_transition input_state_dcs_handler_table[];
static const struct input_transition input_state_dcs_escape_table[];
static const struct input_transition input_state_dcs_ignore_table[];
static const struct input_transition input_state_osc_string_table[];
static const struct input_transition input_state_apc_string_table[];
static const struct input_transition input_state_rename_string_table[];
static const struct input_transition input_state_consume_st_table[];

/* ground state definition. */
static struct input_state input_state_ground = {
	"ground",
	input_ground, NULL,
	input_state_ground_table,
	{ 0 }
};

/* esc_enter state definition. */
static struct input_state input_state_esc_enter = {
	"esc_enter",
	input_clear, NULL,
	input_state_esc_enter_table,
	{ 0 }
};

/* esc_intermediate state definition. */
static struct input_state input_state_esc_intermediate = {
	"esc_intermediate",
	NULL, NULL,
	input_state_esc_intermediate_table,
	{ 0 }
};

/* csi_enter state definition. */
static struct input_state input_state_csi_enter = {
	"csi_enter",
	input_clear, NULL,
	input_state_csi_enter_table,
	{ 0 }
};

/* csi_parameter state definition. */
static struct input_state input_state_csi_parameter = {
	"csi_parameter",
	NULL, NULL,
	input_state_csi_parameter_table,
	{ 0 }
};

/* csi_intermediate state definition. */
static struct input_state input_state_csi_intermediate = {
	"csi_intermediate",
	NULL, NULL,
	input_state_csi_intermediate_table,
	{ 0 }
};

/* csi_ignore state definition. */
static struct input_state input_state_csi_ignore = {
	"csi_ignore",
	NULL, NULL,
	input_state_csi_ignore_table,
	{ 0 }
};

/* dcs_enter state definition. */
static struct input_state input_state_dcs_enter = {
	"dcs_enter",
	input_enter_dcs, NULL,
	input_state_dcs_enter_table,
	{ 0 }
};

/* dcs_parameter state definition. */
static struct input_state input_state_dcs_parameter = {
	"dcs_parameter",
	NULL, NULL,
	input_state_dcs_parameter_table,
	{ 0 }
};

/* dcs_intermediate state definition. */
static struct input_state input_state_dcs_intermediate = {
	"dcs_intermediate",
	NULL, NULL,
	input_state_dcs_intermediate_table,
	{ 0 }
};

/* dcs_handler state definition. */
static struct input_state input_state_dcs_handler = {
	"dcs_handler",
	NULL, NULL,
	input_state_dcs_handler_table,
	{ 0 }
};

/* dcs_escape state definition. */
static struct input_state input_state_dcs_escape = {
	"dcs_escape",
	NULL, NULL,
	input_state_dcs_escape_table,
	{ 0 }
};

/* dcs_ignore state definition. */
static struct input_state input_state_dcs_ignore = {
	"dcs_ignore",
	NULL, NULL,
	input_state_dcs_ignore_table,
	{ 0 }
};

/* osc_string state definition. */
static struct input_state input_state_osc_string = {
	"osc_string",
	input_enter_osc, input_exit_osc,
	input_state_osc_string_table,
	{ 0 }
};

/* apc_string state definition. */
static struct input_state input_state_apc_string = {
	"apc_string",
	input_enter_apc, input_exit_apc,
	input_state_apc_string_table,
	{ 0 }
};

/* rename_string state definition. */
static struct input_state input_state_rename_string = {
	"rename_string",
	input_enter_rename, input_exit_rename,
	input_state_rename_string_table,
	{ 0 }
};

/* consume_st state definition. */
static struct input_state input_state_consume_st = {
	"consume_st",
	input_enter_rename, NULL, /* rename also waits for ST */
	input_state_consume_st_table,
	{ 0 }
};

/* ground state table. */
static const struct input_transition input_state_ground_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch, NULL },
	{ 0x19, 0x19, input_c0_dispatch, NULL },
	{ 0x1c, 0x1f, input_c0_dispatch, NULL },
	{ 0x20, 0x7e, input_print,	 NULL },
	{ 0x7f, 0x7f, NULL,		 NULL },
	{ 0x80, 0xff, input_top_bit_set, NULL },

	{ -1, -1, NULL, NULL }
};

/* esc_enter state table. */
static const struct input_transition input_state_esc_enter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch,  NULL },
	{ 0x19, 0x19, input_c0_dispatch,  NULL },
	{ 0x1c, 0x1f, input_c0_dispatch,  NULL },
	{ 0x20, 0x2f, input_intermediate, &input_state_esc_intermediate },
	{ 0x30, 0x4f, input_esc_dispatch, &input_state_ground },
	{ 0x50, 0x50, NULL,		  &input_state_dcs_enter },
	{ 0x51, 0x57, input_esc_dispatch, &input_state_ground },
	{ 0x58, 0x58, NULL,		  &input_state_consume_st },
	{ 0x59, 0x59, input_esc_dispatch, &input_state_ground },
	{ 0x5a, 0x5a, input_esc_dispatch, &input_state_ground },
	{ 0x5b, 0x5b, NULL,		  &input_state_csi_enter },
	{ 0x5c, 0x5c, input_esc_dispatch, &input_state_ground },
	{ 0x5d, 0x5d, NULL,		  &input_state_osc_string },
	{ 0x5e, 0x5e, NULL,		  &input_state_consume_st },
	{ 0x5f, 0x5f, NULL,		  &input_state_apc_string },
	{ 0x60, 0x6a, input_esc_dispatch, &input_state_ground },
	{ 0x6b, 0x6b, NULL,		  &input_state_rename_string },
	{ 0x6c, 0x7e, input_esc_dispatch, &input_state_ground },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* esc_intermediate state table. */
static const struct input_transition input_state_esc_intermediate_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch,  NULL },
	{ 0x19, 0x19, input_c0_dispatch,  NULL },
	{ 0x1c, 0x1f, input_c0_dispatch,  NULL },
	{ 0x20, 0x2f, input_intermediate, NULL },
	{ 0x30, 0x7e, input_esc_dispatch, &input_state_ground },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* csi_enter state table. */
static const struct input_transition input_state_csi_enter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch,  NULL },
	{ 0x19, 0x19, input_c0_dispatch,  NULL },
	{ 0x1c, 0x1f, input_c0_dispatch,  NULL },
	{ 0x20, 0x2f, input_intermediate, &input_state_csi_intermediate },
	{ 0x30, 0x39, input_parameter,	  &input_state_csi_parameter },
	{ 0x3a, 0x3a, input_parameter,	  &input_state_csi_parameter },
	{ 0x3b, 0x3b, input_parameter,	  &input_state_csi_parameter },
	{ 0x3c, 0x3f, input_intermediate, &input_state_csi_parameter },
	{ 0x40, 0x7e, input_csi_dispatch, &input_state_ground },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* csi_parameter state table. */
static const struct input_transition input_state_csi_parameter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch,  NULL },
	{ 0x19, 0x19, input_c0_dispatch,  NULL },
	{ 0x1c, 0x1f, input_c0_dispatch,  NULL },
	{ 0x20, 0x2f, input_intermediate, &input_state_csi_intermediate },
	{ 0x30, 0x39, input_parameter,	  NULL },
	{ 0x3a, 0x3a, input_parameter,	  NULL },
	{ 0x3b, 0x3b, input_parameter,	  NULL },
	{ 0x3c, 0x3f, NULL,		  &input_state_csi_ignore },
	{ 0x40, 0x7e, input_csi_dispatch, &input_state_ground },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* csi_intermediate state table. */
static const struct input_transition input_state_csi_intermediate_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch,  NULL },
	{ 0x19, 0x19, input_c0_dispatch,  NULL },
	{ 0x1c, 0x1f, input_c0_dispatch,  NULL },
	{ 0x20, 0x2f, input_intermediate, NULL },
	{ 0x30, 0x3f, NULL,		  &input_state_csi_ignore },
	{ 0x40, 0x7e, input_csi_dispatch, &input_state_ground },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* csi_ignore state table. */
static const struct input_transition input_state_csi_ignore_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, input_c0_dispatch, NULL },
	{ 0x19, 0x19, input_c0_dispatch, NULL },
	{ 0x1c, 0x1f, input_c0_dispatch, NULL },
	{ 0x20, 0x3f, NULL,		 NULL },
	{ 0x40, 0x7e, NULL,		 &input_state_ground },
	{ 0x7f, 0xff, NULL,		 NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_enter state table. */
static const struct input_transition input_state_dcs_enter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, input_intermediate, &input_state_dcs_intermediate },
	{ 0x30, 0x39, input_parameter,	  &input_state_dcs_parameter },
	{ 0x3a, 0x3a, NULL,		  &input_state_dcs_ignore },
	{ 0x3b, 0x3b, input_parameter,	  &input_state_dcs_parameter },
	{ 0x3c, 0x3f, input_intermediate, &input_state_dcs_parameter },
	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_parameter state table. */
static const struct input_transition input_state_dcs_parameter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, input_intermediate, &input_state_dcs_intermediate },
	{ 0x30, 0x39, input_parameter,	  NULL },
	{ 0x3a, 0x3a, NULL,		  &input_state_dcs_ignore },
	{ 0x3b, 0x3b, input_parameter,	  NULL },
	{ 0x3c, 0x3f, NULL,		  &input_state_dcs_ignore },
	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_intermediate state table. */
static const struct input_transition input_state_dcs_intermediate_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, input_intermediate, NULL },
	{ 0x30, 0x3f, NULL,		  &input_state_dcs_ignore },
	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_handler state table. */
static const struct input_transition input_state_dcs_handler_table[] = {
	/* No INPUT_STATE_ANYWHERE */

	{ 0x00, 0x1a, input_input,  NULL },
	{ 0x1b, 0x1b, NULL,	    &input_state_dcs_escape },
	{ 0x1c, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_escape state table. */
static const struct input_transition input_state_dcs_escape_table[] = {
	/* No INPUT_STATE_ANYWHERE */

	{ 0x00, 0x5b, input_input,	  &input_state_dcs_handler },
	{ 0x5c, 0x5c, input_dcs_dispatch, &input_state_ground },
	{ 0x5d, 0xff, input_input,	  &input_state_dcs_handler },

	{ -1, -1, NULL, NULL }
};

/* dcs_ignore state table. */
static const struct input_transition input_state_dcs_ignore_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	{ 0x20, 0xff, NULL,	    NULL },

	{ -1, -1, NULL, NULL }
};

/* osc_string state table. */
static const struct input_transition input_state_osc_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x06, NULL,	     NULL },
	{ 0x07, 0x07, input_end_bel, &input_state_ground },
	{ 0x08, 0x17, NULL,	     NULL },
	{ 0x19, 0x19, NULL,	     NULL },
	{ 0x1c, 0x1f, NULL,	     NULL },
	{ 0x20, 0xff, input_input,   NULL },

	{ -1, -1, NULL, NULL }
};

/* apc_string state table. */
static const struct input_transition input_state_apc_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	{ 0x20, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* rename_string state table. */
static const struct input_transition input_state_rename_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	{ 0x20, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* consume_st state table. */
static const struct input_transition input_state_consume_st_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	{ 0x20, 0xff, NULL,	    NULL },

	{ -1, -1, NULL, NULL }
};

/* Maximum of bytes allowed to read in a single input. */
static size_t input_buffer_size = INPUT_BUF_DEFAULT_SIZE;

/* Input table compare. */
static int
input_table_compare(const void *key, const void *value)
{
	const struct input_ctx		*ictx = key;
	const struct input_table_entry	*entry = value;

	if (ictx->ch != entry->ch)
		return (ictx->ch - entry->ch);
	return (strcmp(ictx->interm_buf, entry->interm));
}

/* Stop UTF-8 and enter an invalid character. */
static void
input_stop_utf8(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	static struct utf8_data	 rc = { "\357\277\275", 3, 3, 1 };

	if (ictx->utf8started) {
		utf8_copy(&ictx->cell.cell.data, &rc);
		screen_write_collect_add(sctx, &ictx->cell.cell);
	}
	ictx->utf8started = 0;
}

/* Fire a title changed event. */
static void
input_fire_pane_title_changed(struct window_pane *wp, const char *title)
{
	struct event_payload	*ep;
	struct cmd_find_state	 fs;

	ep = event_payload_create();
	cmd_find_from_pane(&fs, wp, 0);
	event_payload_set_target(ep, &fs);
	event_payload_set_pane(ep, "pane", wp);
	event_payload_set_window(ep, "window", wp->window);
	event_payload_set_string(ep, "new_title", "%s", title);
	events_fire("pane-title-changed", ep);
}

/*
 * Timer - if this expires then have been waiting for a terminator for too
 * long, so reset to ground.
 */
static void
input_ground_timer_callback(__unused int fd, __unused short events, void *arg)
{
	struct input_ctx	*ictx = arg;

	log_debug("%s: %s expired" , __func__, ictx->state->name);
	ictx->ground_timer_armed = 0;
	ictx->ground_timer_deadline = 0;
	input_reset(ictx, 0);
}

/* Start the timer. */
static void
input_start_ground_timer(struct input_ctx *ictx)
{
	struct timeval	tv = { .tv_sec = 5, .tv_usec = 0 };

	if (ictx->actor != NULL) {
		ictx->ground_timer_armed = 1;
		ictx->ground_timer_deadline = get_timer() + 5000;
		return;
	}
	if (ictx->ctx.flags & SCREEN_WRITE_HEADLESS)
		return;
	event_add(&ictx->ground_timer, &tv);
	ictx->ground_timer_armed = 1;
	ictx->ground_timer_deadline = get_timer() + 5000;
}

/* Reset cell state to default. */
static void
input_reset_cell(struct input_ctx *ictx)
{
	memcpy(&ictx->cell.cell, &grid_default_cell, sizeof ictx->cell.cell);
	ictx->cell.set = 0;
	ictx->cell.g0set = ictx->cell.g1set = 0;

	memcpy(&ictx->old_cell, &ictx->cell, sizeof ictx->old_cell);
	ictx->old_cx = 0;
	ictx->old_cy = 0;
}

/* Save screen state. */
static void
input_save_state(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct screen		*s = sctx->s;

	memcpy(&ictx->old_cell, &ictx->cell, sizeof ictx->old_cell);
	ictx->old_cx = s->cx;
	ictx->old_cy = s->cy;
	ictx->old_mode = s->mode;
}

/* Restore screen state. */
static void
input_restore_state(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;

	memcpy(&ictx->cell, &ictx->old_cell, sizeof ictx->cell);
	if (ictx->old_mode & MODE_ORIGIN)
		screen_write_mode_set(sctx, MODE_ORIGIN);
	else
		screen_write_mode_clear(sctx, MODE_ORIGIN);
	screen_write_cursormove(sctx, ictx->old_cx, ictx->old_cy, 0);
}

/* Preserve the first matching transition for every state and byte. */
static void
input_init_lookup(void)
{
	static int			 initialized;
	struct input_state		*states[] = {
		&input_state_ground,
		&input_state_esc_enter,
		&input_state_esc_intermediate,
		&input_state_csi_enter,
		&input_state_csi_parameter,
		&input_state_csi_intermediate,
		&input_state_csi_ignore,
		&input_state_dcs_enter,
		&input_state_dcs_parameter,
		&input_state_dcs_intermediate,
		&input_state_dcs_handler,
		&input_state_dcs_escape,
		&input_state_dcs_ignore,
		&input_state_osc_string,
		&input_state_apc_string,
		&input_state_rename_string,
		&input_state_consume_st
	};
	const struct input_transition	*itr;
	u_int				 i, ch;

	if (initialized)
		return;
	for (i = 0; i < nitems(states); i++) {
		for (ch = 0; ch < 256; ch++) {
			itr = states[i]->transitions;
			while (itr->first != -1 && itr->last != -1) {
				if (ch >= (u_int)itr->first &&
				    ch <= (u_int)itr->last)
					break;
				itr++;
			}
			if (itr->first == -1 || itr->last == -1)
				fatalx("no transition from state");
			states[i]->lookup[ch] = itr;
			if (itr->state == NULL) {
				if (itr->handler == NULL)
					states[i]->collect[ch] = 1;
				else if (itr->handler == input_parameter)
					states[i]->collect[ch] = 2;
				else if (itr->handler == input_intermediate)
					states[i]->collect[ch] = 3;
				else if (itr->handler == input_input)
					states[i]->collect[ch] = 4;
			}
		}
	}
	initialized = 1;
}

/* Initialise input parser. */
struct input_ctx *
input_init(struct window_pane *wp, struct colour_palette *palette)
{
	struct input_ctx	*ictx;

	input_init_lookup();
	ictx = xcalloc(1, sizeof *ictx);
	ictx->wp = wp;
	ictx->palette = palette;

	ictx->input_space = INPUT_BUF_START;
	ictx->input_buf = xmalloc(INPUT_BUF_START);

	ictx->since_ground = evbuffer_new();
	if (ictx->since_ground == NULL)
		fatalx("out of memory");
	evtimer_set(&ictx->ground_timer, input_ground_timer_callback, ictx);

	TAILQ_INIT(&ictx->requests);
	evtimer_set(&ictx->request_timer, input_request_timer_callback, ictx);

	input_reset(ictx, 0);
	return (ictx);
}

/* Destroy input parser. */
void
input_free(struct input_ctx *ictx)
{
	struct input_request	*ir, *ir1;
	u_int			 i;

	for (i = 0; i < ictx->param_list_len; i++) {
		if (ictx->param_list[i].type == INPUT_STRING)
			free(ictx->param_list[i].str);
	}

	TAILQ_FOREACH_SAFE(ir, &ictx->requests, entry, ir1)
		input_free_request(ir);
	event_del(&ictx->request_timer);

	free(ictx->input_buf);
#ifdef ENABLE_IMAGES
	kitty_free_state(ictx->kitty_state);
#endif
	evbuffer_free(ictx->since_ground);
	event_del(&ictx->ground_timer);

	screen_write_stop_sync(ictx->wp);

	free(ictx);
}

/* Reset input state and clear screen. */
void
input_reset(struct input_ctx *ictx, int clear)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct window_pane	*wp = ictx->wp;

	input_reset_cell(ictx);

	if (clear && wp != NULL) {
		if (TAILQ_EMPTY(&wp->modes))
			screen_write_start_pane(sctx, wp, &wp->base);
		else
			screen_write_start(sctx, &wp->base);
		sctx->flags |= SCREEN_WRITE_INPUT;
		screen_write_reset(sctx);
		screen_write_stop(sctx);
	}

	input_clear(ictx);

	ictx->state = &input_state_ground;
	ictx->flags = 0;
}

/* Return pending data. */
struct evbuffer *
input_pending(struct input_ctx *ictx)
{
	if (ictx == NULL)
		return (NULL);
	return (ictx->since_ground);
}

/* Change input state. */
static void
input_set_state(struct input_ctx *ictx, const struct input_transition *itr)
{
	if (ictx->state->exit != NULL)
		ictx->state->exit(ictx);
	ictx->state = itr->state;
	if (ictx->state->enter != NULL)
		ictx->state->enter(ictx);
}

/* Completed colour SGR parameters are independent of a pane's current style. */
struct input_csi_cache {
	u_char key[64];
	u_int length, count;
	int compiled;
	union {
		int values[24];
		struct {
			u_int attr_and, attr_or;
			int fg, bg, us;
			u_char colours, reset;
		} op;
	} u;
};
static __thread struct input_csi_cache input_csi_cache[512];
static __thread u_int input_csi_cache_attempts, input_csi_cache_hits;
static __thread u_int input_csi_cache_bypass;

/* Unrepeated colour streams use the ordinary parser after a bounded probe. */
static void
input_csi_cache_note(int hit)
{
	input_csi_cache_hits += hit;
	if (++input_csi_cache_attempts == 512) {
		if (input_csi_cache_hits < 256)
			input_csi_cache_bypass = 8192;
		input_csi_cache_attempts = input_csi_cache_hits = 0;
	}
}

/* Numeric SGR consists of attribute bit operations and field assignments. */
static void
input_csi_cache_compile(struct input_csi_cache *cache)
{
	struct input_ctx scratch;
	struct grid_cell zero, ones;

	/* This handler reads and changes only cell.cell. Evaluate both bit poles. */
	memset(&scratch.cell.cell, 0, sizeof scratch.cell.cell);
	input_csi_dispatch_sgr_numbers(&scratch, cache->u.values, cache->count);
	zero = scratch.cell.cell;
	memset(&scratch.cell.cell, 0xff, sizeof scratch.cell.cell);
	input_csi_dispatch_sgr_numbers(&scratch, cache->u.values, cache->count);
	ones = scratch.cell.cell;
	cache->u.op.attr_and = zero.attr ^ ones.attr;
	cache->u.op.attr_or = zero.attr;
	cache->u.op.colours = (zero.fg == ones.fg ? 1 : 0) |
	    (zero.bg == ones.bg ? 2 : 0) | (zero.us == ones.us ? 4 : 0);
	cache->u.op.fg = zero.fg;
	cache->u.op.bg = zero.bg;
	cache->u.op.us = zero.us;
	cache->u.op.reset = zero.flags == ones.flags;
	cache->compiled = 1;
}

static void
input_csi_cache_apply(struct input_ctx *ictx, struct input_csi_cache *cache)
{
	struct grid_cell *gc = &ictx->cell.cell;
	u_int link;

	/* All cached keys have parameters; explicit SGR0 preserves the link. */
	if (cache->u.op.reset) {
		link = gc->link;
		*gc = grid_default_cell;
		gc->link = link;
	}
	gc->attr = (gc->attr & cache->u.op.attr_and) | cache->u.op.attr_or;
	if (cache->u.op.colours & 1)
		gc->fg = cache->u.op.fg;
	if (cache->u.op.colours & 2)
		gc->bg = cache->u.op.bg;
	if (cache->u.op.colours & 4)
		gc->us = cache->u.op.us;
}

/* Return a bounded cache candidate; a complete key comparison proves a hit. */
static struct input_csi_cache *
input_csi_cache_find(const u_char *buf, size_t len, size_t *length)
{
	const u_char *end;
	uint32_t a, b, c, d, hash;

	if (len < 12 || (buf[2] != '3' && buf[2] != '4' && buf[2] != '5') ||
	    buf[3] != '8' || buf[4] != ';' || log_get_level() != 0)
		return (NULL);
	if (input_csi_cache_bypass != 0) {
		input_csi_cache_bypass--;
		return (NULL);
	}
	if (len > sizeof input_csi_cache[0].key)
		len = sizeof input_csi_cache[0].key;
	end = memchr(buf + 2, 'm', len - 2);
	if (end == NULL)
		return (NULL);
	*length = end - buf + 1;
	if (*length < 12)
		return (NULL);
	/* Unaligned-safe samples; collisions are checked against every key byte. */
	memcpy(&a, buf + 4, sizeof a);
	memcpy(&b, buf + (*length - 4) / 2, sizeof b);
	memcpy(&c, buf + *length - 8, sizeof c);
	memcpy(&d, buf + *length / 4, sizeof d);
	hash = a + b * UINT32_C(0x9e3779b1) + *length;
	hash = (hash ^ c) * UINT32_C(0x85ebca6b);
	hash = (hash ^ d) * UINT32_C(0xc2b2ae35);
	hash ^= hash >> 16;
	return (&input_csi_cache[hash & (nitems(input_csi_cache) - 1)]);
}

/*
 * Parse complete ordinary SGR and CUP parameters while recognizing them.
 * Leave incomplete, complex and invalid sequences to the state machine,
 * without changing its state while looking ahead. With logging enabled,
 * use the state machine so its parameter diagnostics remain available.
 */
static size_t
input_try_csi(struct input_ctx *ictx, const u_char *buf, size_t len)
{
	int	 numbers[nitems(ictx->param_list)], present = 0;
	const int *values = numbers;
	struct input_csi_cache *cache;
	size_t cache_length = 0;
	int cache_hit = 0;
	uint64_t n = 0;
	u_char	 ch;
	u_int	 count = 0, i;
	size_t	 end;

	if (len < 3 || buf[1] != '[')
		return (0);
	cache = input_csi_cache_find(buf, len, &cache_length);
	if (cache != NULL) {
		cache_hit = cache->length == cache_length &&
		    memcmp(cache->key, buf, cache_length) == 0;
		input_csi_cache_note(cache_hit);
	}
	if (cache_hit) {
		if (!cache->compiled)
			input_csi_cache_compile(cache);
		end = cache_length - 1;
		ch = 'm';
		goto parsed;
	}
	for (end = 2; end < len; end++) {
		ch = buf[end];
		if (ch >= '0' && ch <= '9') {
			n = n * 10 + (ch - '0');
			if (n > INT_MAX)
				return (0);
			present = 1;
		} else if (ch == ';' || ch == 'm' || ch == 'H' || ch == 'f') {
			if (end != 2 || ch == ';') {
				if (count == nitems(numbers) - 1)
					return (0);
				numbers[count] = present ? (int)n : -1;
				count++;
			}
			if (ch != ';')
				break;
			n = 0;
			present = 0;
		} else
			return (0);
		if (end - 2 == sizeof ictx->param_buf - 1)
			return (0);
	}
	if (end == len || log_get_level() != 0)
		return (0);

	if (cache != NULL && ch == 'm' && end + 1 == cache_length) {
		cache->length = cache_length;
		cache->count = count;
		cache->compiled = 0;
		memcpy(cache->key, buf, cache_length);
		memcpy(cache->u.values, numbers, count * sizeof *numbers);
	}
parsed:
	if (ch == 'm')
		screen_write_collect_end(&ictx->ctx);
	input_clear(ictx);
	ictx->ch = ch;
	/* The raw parameter buffer is only needed by the state machine. */
	for (i = 0; i < ictx->param_list_len; i++) {
		if (ictx->param_list[i].type == INPUT_STRING)
			free(ictx->param_list[i].str);
	}
	/* Completed numeric commands do not need persistent split parameters. */
	ictx->param_list_len = 0;
	if (cache_hit)
		input_csi_cache_apply(ictx, cache);
	else if (ch == 'm')
		input_csi_dispatch_sgr_numbers(ictx, values, count);
	else
		input_csi_dispatch_cup_args(ictx,
		    count > 0 && values[0] > 1 ? values[0] : 1,
		    count > 1 && values[1] > 1 ? values[1] : 1);
	ictx->flags &= ~INPUT_LAST;
	input_ground(ictx);
	return (end + 1);
}

/* Leave combining, joiner, modifier and Jamo cases to the scalar path. */
static int
input_utf8_independent(u_int cp, u_int width)
{
	if (width == 0 || width > 2)
		return (0);
	if (cp < 0x800)
		return (1);
	if ((cp >= 0x1100 && cp <= 0x11ff) || cp == 0x200d ||
	    cp == 0x3164 || cp == 0xfe0f ||
	    (cp >= 0xa960 && cp <= 0xa97c) ||
	    (cp >= 0xd7b0 && cp <= 0xd7fb) ||
	    (cp >= 0x1f1e6 && cp <= 0x1f1ff) ||
	    (cp >= 0x1f3fb && cp <= 0x1f3ff))
		return (0);
	return (1);
}

/* Decode a run once and write its ordinary cells as one screen operation. */
static size_t
input_try_utf8(struct input_ctx *ictx, const u_char *buf, size_t len)
{
	struct screen		*s = ictx->ctx.s;
	utf8_char		 data[128];
	size_t			 off = 0;
	u_int			 n = 0, width = 0, available, cp, columns;

	if ((s->mode & MODE_INSERT) || s->sel != NULL || log_debug_active())
		return (0);
	screen_write_collect_end(&ictx->ctx);
	available = screen_size_x(s);
	if (~s->mode & MODE_WRAP)
		available--;
	if (s->cx >= available && (~s->mode & MODE_WRAP))
		return (0);
	available = s->cx < available ? available - s->cx : 0;
	while (off < len && n < nitems(data)) {
		data[n] = utf8_decode_inline(buf + off, len - off, &cp);
		if (data[n] == 0)
			break;
		columns = UTF8_GET_WIDTH(data[n]);
		if (n == 0 && columns > available && (s->mode & MODE_WRAP))
			available = screen_size_x(s);
		if (!input_utf8_independent(cp, columns) ||
		    columns > available - width)
			break;
		width += columns;
		off += UTF8_GET_SIZE(data[n]);
		n++;
	}
	if (n == 0 || !screen_write_collect_add_utf8(&ictx->ctx,
	    &ictx->cell.cell, data, n, width))
		return (0);
	ictx->ch = buf[off - 1];
	utf8_to_data(data[n - 1], &ictx->utf8data);
	utf8_copy(&ictx->cell.cell.data, &ictx->utf8data);
	utf8_copy(&ictx->last, &ictx->cell.cell.data);
	ictx->flags |= INPUT_LAST;
	return (off);
}

/* Recognize complete ordinary ASCII lines without crossing a control. */
static size_t
input_try_lines(struct input_ctx *ictx, const u_char *buf, size_t len,
    size_t *retry)
{
	struct screen	*s = ictx->ctx.s;
	size_t		 off = 0, start, complete = 0, size, first_size = 0;
	u_int		 lines = 0, width = screen_size_x(s);
	u_char		 last = 0;
	int		 uniform = 1;

	if (s->cx != 0 ||
	    s->cy != s->rlower || len < 4 * (size_t)screen_size_y(s) ||
	    (s->mode & MODE_INSERT) || s->sel != NULL || log_debug_active())
		return (0);
	while (off < len) {
		start = off;
		while (off < len && buf[off] >= 0x20 && buf[off] < 0x7f)
			off++;
		if (off - start > width)
			break;
		size = off - start;
		if (off < len && buf[off] == '\r' &&
		    off + 1 < len && buf[off + 1] == '\n') {
			if (off > start)
				last = buf[off - 1];
			off += 2;
		} else if (off < len && buf[off] == '\n' &&
		    (s->mode & MODE_CRLF)) {
			if (off > start)
				last = buf[off - 1];
			off++;
		} else
			break;
		if (lines == 0)
			first_size = size;
		else if (size != first_size || memcmp(buf, buf + start, size) != 0)
			uniform = 0;
		complete = off;
		lines++;
	}
	/*
	 * No suffix of these ordinary lines can fill the same scroll region.
	 * Do not recognize the same bytes again after consuming one line.
	 * The retry point stops before any other control, which may change
	 * the region or interpretation. It never survives this input buffer.
	 */
	if (lines < s->rlower - s->rupper + 1) {
		*retry = off;
		return (0);
	}
	if (lines == 0 || !screen_write_collect_lines(&ictx->ctx,
	    &ictx->cell.cell, buf, complete, lines, uniform)) {
		/* The scalar path still consumes every byte. Avoid rescanning
		 * this rejected ordinary-line prefix at every subsequent row.
		 * Stop suppression before any unrecognized control or tail. */
		*retry = complete;
		return (0);
	}
	if (last != 0) {
		utf8_set(&ictx->cell.cell.data, last);
		utf8_copy(&ictx->last, &ictx->cell.cell.data);
	}
	ictx->ch = '\n';
	ictx->flags &= ~INPUT_LAST;
	return (complete);
}

/*
 * Fuse self transitions whose actions only append bytes or ignore them.
 * Enter/exit actions, UTF-8 decoding and terminal effects remain ordered in
 * the ordinary dispatcher. Classes come from each byte's winning transition,
 * so equal classes have equal actions without changing state.
 */
static size_t
input_collect_span(struct input_ctx *ictx, const struct input_transition *itr,
    const u_char *buf, size_t len)
{
	size_t		 used = 1, copy, room, available;
	u_char		*dst;
	size_t		*length;
	u_char		 type = ictx->state->collect[buf[0]];

	if (type == 0)
		return (0);
	while (used < len && ictx->state->collect[buf[used]] == type)
		used++;
	if (used == 1)
		return (0);

	if (itr->handler == input_parameter ||
	    itr->handler == input_intermediate) {
		if (itr->handler == input_parameter) {
			dst = ictx->param_buf;
			length = &ictx->param_len;
			room = sizeof ictx->param_buf - 1 - *length;
		} else {
			dst = ictx->interm_buf;
			length = &ictx->interm_len;
			room = sizeof ictx->interm_buf - 1 - *length;
		}
		copy = used < room ? used : room;
		memcpy(dst + *length, buf, copy);
		*length += copy;
		dst[*length] = '\0';
		if (copy != used)
			ictx->flags |= INPUT_DISCARD;
	} else if (itr->handler == input_input) {
		available = ictx->input_space;
		while (used >= available - ictx->input_len) {
			if (available * 2 >
			    __atomic_load_n(&input_buffer_size, __ATOMIC_RELAXED))
				break;
			available *= 2;
		}
		if (available != ictx->input_space) {
			ictx->input_buf = xrealloc(ictx->input_buf, available);
			ictx->input_space = available;
		}
		room = available - 1 - ictx->input_len;
		copy = used < room ? used : room;
		memcpy(ictx->input_buf + ictx->input_len, buf, copy);
		ictx->input_len += copy;
		ictx->input_buf[ictx->input_len] = '\0';
		if (copy != used)
			ictx->flags |= INPUT_DISCARD;
	}
	ictx->ch = buf[used - 1];
	return (used);
}

/* Build the two ASCII state values without copying just-written data. */
static void
input_set_ascii_last(struct input_ctx *ictx, u_char ch)
{
 static const struct utf8_data empty = { { 0 }, 1, 1, 1 };

 /* Build both equal values directly. Copying the just-written35-byte
  * object creates overlapping loads across utf8_set's tail stores. */
 ictx->ch = ch;
 ictx->cell.cell.data = empty;
 ictx->last = empty;
 ictx->cell.cell.data.data[0] = ictx->last.data[0] = ch;
 ictx->flags |= INPUT_LAST;
}

/* Parse data. In PaneActor mode, pauses cleanly on Class-(d) barriers or se_ring watermark. */
static size_t
input_parse(struct input_ctx* ictx, const u_char* buf, size_t len)
{
	struct screen_write_ctx* sctx = &ictx->ctx;
	const struct input_transition* itr = NULL;
	size_t off = 0, since = 0, used;
	size_t line_retry = 0, retry;

	/* Parse the input. */
	while (off < len) {
		if (off >= line_retry && ictx->ctx.s->cx == 0
		    && ictx->ctx.s->cy == ictx->ctx.s->rlower
		    && ictx->state == &input_state_ground && buf[off] < 0x80
		    && !ictx->utf8started
		    && (ictx->cell.set == 0 ? ictx->cell.g0set
					    : ictx->cell.g1set)
			!= 1) {
			retry = 0;
			used = input_try_lines(ictx, buf + off, len - off, &retry);
			line_retry = off + retry;
			if (used != 0) {
				off += used;
				since = off;
				continue;
			}
		}
		if (ictx->state == &input_state_ground && !ictx->utf8started &&
		    buf[off] >= 0xc2 && buf[off] <= 0xf4 &&
		    (ictx->cell.set == 0 ? ictx->cell.g0set : ictx->cell.g1set) != 1) {
			used = input_try_utf8(ictx, buf + off, len - off);
			if (used != 0) {
				off += used;
				since = off;
				continue;
			}
		}
		if (ictx->state == &input_state_ground &&
		    buf[off] >= 0x20 && buf[off] < 0x7f &&
		    !ictx->utf8started &&
		    (ictx->cell.set == 0 ? ictx->cell.g0set : ictx->cell.g1set) != 1) {
			used = screen_write_collect_add_ascii(sctx, &ictx->cell.cell,
			    buf + off, len - off);
			if (used != 0) {
				off += used;
				since = off;
				input_set_ascii_last(ictx, buf[off - 1]);
				continue;
			}
		}
		if (buf[off] == '\033' && ictx->state == &input_state_ground) {
			used = input_try_csi(ictx, buf + off, len - off);
			if (used != 0) {
				off += used;
				since = off;
				continue;
			}
		}
		ictx->ch = buf[off++];

		/* Find the transition directly from the current state and byte. */
		itr = ictx->state->lookup[ictx->ch];

		if (itr->handler != input_print)
			screen_write_collect_end(sctx);

		if (log_get_level() == 0 &&
		    (used = input_collect_span(ictx, itr, buf + off - 1,
		    len - off + 1)) != 0) {
			off += used - 1;
			if (ictx->state == &input_state_ground)
				since = off;
			continue;
		}

		/*
		 * Execute the handler, if any. Don't switch state if it
		 * returns non-zero.
		 */
		if (itr->handler != NULL && itr->handler(ictx) != 0) {
			if (ictx->state != &input_state_ground && off - 1 > since) {
				evbuffer_add(ictx->since_ground, buf + since,
				    off - 1 - since);
				ictx->since_ground_pending = 1;
			}
			since = off;
			if (ictx->actor_yield)
				break;
			continue;
		}

		/* And switch state, if necessary. */
		if (itr->state != NULL)
			input_set_state(ictx, itr);

		/* Only the unfinished sequence is needed after this parse. */
		if (ictx->state == &input_state_ground)
			since = off;
		if (ictx->actor_yield)
			break;
	}
	if (off > since) {
		evbuffer_add(ictx->since_ground, buf + since, off - since);
		ictx->since_ground_pending = 1;
	}
	return (off);
}

/* Publish input activity once for each application of pane bytes. */
static void
input_pane_activity(struct window_pane *wp)
{
	wp->output_generation++;
	window_update_activity(wp->window);
	if (~wp->flags & PANE_ACTIVITY) {
		wp->flags |= PANE_ACTIVITY;
		events_fire_pane("pane-activity", wp);
	}
	wp->flags |= PANE_CHANGED;

	if (!TAILQ_EMPTY(&wp->modes))
		wp->flags |= PANE_UNSEENCHANGES;
}

/* Parse given input for a pane on Main (empty panes, replay, fuzzer). */
void
input_parse_buffer(struct window_pane *wp, const u_char *buf, size_t len)
{
	struct input_ctx	*ictx = wp->ictx;
	struct screen_write_ctx	*sctx = &ictx->ctx;

	if (len == 0)
		return;

	input_pane_activity(wp);
	/* NULL wp if there is a mode set as don't want to update the tty. */
	if (TAILQ_EMPTY(&wp->modes))
		screen_write_start_pane(sctx, wp, &wp->base);
	else
		screen_write_start(sctx, &wp->base);
	sctx->flags |= SCREEN_WRITE_INPUT;

	log_debug("%s: %%%u %s, %zu bytes: %.*s", __func__, wp->id,
	    ictx->state->name, len, (int)len, (const char *)buf);
	input_parse(ictx, buf, len);
	screen_write_stop(sctx);
}

/* Parse given input for screen. */
void
input_parse_screen(struct input_ctx *ictx, struct screen *s,
		   screen_write_init_ctx_cb cb, void *arg, const u_char *buf,
		   size_t len)
{
	struct screen_write_ctx *sctx = &ictx->ctx;

	if (len == 0)
		return;

	screen_write_start_callback(sctx, s, cb, arg);
	sctx->flags |= SCREEN_WRITE_INPUT;
	input_parse(ictx, buf, len);
	screen_write_stop(sctx);
}

/* =========================================================================
 * PaneActor v2 persistent parser entry points (zero per-job cloning).
 * ========================================================================= */

int
input_actor_did_yield(const struct input_ctx *ictx)
{
	return (ictx != NULL && ictx->actor_yield != 0);
}

uint64_t
input_actor_ground_deadline(const struct input_ctx *ictx)
{
	return (ictx != NULL && ictx->ground_timer_armed ?
	    ictx->ground_timer_deadline : 0);
}

void
input_actor_prepare_handover(struct input_ctx *ictx, struct pane_actor *actor)
{
	if (ictx == NULL)
		return;
	if (ictx->ground_timer_armed)
		event_del(&ictx->ground_timer);
	ictx->actor = actor;
	ictx->actor_yield = 0;
}

void
input_actor_restore_main(struct input_ctx *ictx)
{
	if (ictx == NULL)
		return;
	ictx->actor = NULL;
	ictx->actor_yield = 0;
	if (ictx->ground_timer_armed) {
		uint64_t now = get_timer();
		uint64_t rem = ictx->ground_timer_deadline > now ?
		    ictx->ground_timer_deadline - now : 1;
		struct timeval tv;

		if (rem > 5000)
			rem = 5000;
		tv.tv_sec = (time_t)(rem / 1000);
		tv.tv_usec = (suseconds_t)((rem % 1000) * 1000);
		event_add(&ictx->ground_timer, &tv);
	}
}

void
input_actor_reset(struct input_ctx *ictx, struct screen *s,
    int extended_keys_always)
{
	struct screen_write_ctx *sctx;

	if (ictx == NULL)
		return;
	input_reset_cell(ictx);
	if (s != NULL) {
		sctx = &ictx->ctx;
		screen_write_start_headless(sctx, s);
		sctx->flags |= SCREEN_WRITE_INPUT;
		screen_write_reset_ex(sctx, extended_keys_always);
		screen_write_stop(sctx);
	}
	input_clear(ictx);
	ictx->state = &input_state_ground;
	ictx->flags = 0;
}

void
input_actor_check_ground_timeout(struct input_ctx *ictx, uint64_t now_ms)
{
	if (ictx == NULL || !ictx->ground_timer_armed ||
	    now_ms < ictx->ground_timer_deadline)
		return;
	ictx->ground_timer_armed = 0;
	ictx->ground_timer_deadline = 0;
	/* Match Main's input_reset(ictx, 0) parser-state reset exactly. */
	input_reset_cell(ictx);
	input_clear(ictx);
	ictx->state = &input_state_ground;
	ictx->flags = 0;
}

size_t
input_actor_parse(struct input_ctx *ictx, struct pane_actor *actor,
    struct screen *s, const u_char *buf, size_t len)
{
	size_t used;

	pane_actor_get_config(actor, &ictx->actor_cfg);
	ictx->actor = actor;
	ictx->actor_yield = 0;
	screen_write_start_headless(&ictx->ctx, s);
	ictx->ctx.flags |= SCREEN_WRITE_INPUT;
	if (ictx->actor_cfg.scroll_on_clear)
		ictx->ctx.flags |= SCREEN_WRITE_SCROLL_ON_CLEAR;
	used = input_parse(ictx, buf, len);
	screen_write_stop(&ictx->ctx);
	return (used);
}

/* Split the parameter list (if any). */
static int
input_split(struct input_ctx *ictx)
{
	const char *errstr;
	char *ptr, *out, *cp;
	struct input_param *ip;
	u_int i;
	int n, digit;

	for (i = 0; i < ictx->param_list_len; i++) {
		if (ictx->param_list[i].type == INPUT_STRING)
			free(ictx->param_list[i].str);
	}
	ictx->param_list_len = 0;

	if (ictx->param_len == 0)
		return (0);
	ip = &ictx->param_list[0];

	ptr = ictx->param_buf;
	while ((out = strsep(&ptr, ";")) != NULL) {
		if (*out == '\0')
			ip->type = INPUT_MISSING;
		else {
			/* Avoid general-purpose conversion for decimal parameters. */
			n = 0;
			for (cp = out; *cp >= '0' && *cp <= '9'; cp++) {
				digit = *cp - '0';
				if (n > INT_MAX / 10 ||
				    (n == INT_MAX / 10 && digit > INT_MAX % 10))
					break;
				n = n * 10 + digit;
			}
			if (*cp == '\0') {
				ip->type = INPUT_NUMBER;
				ip->num = n;
			} else if (strchr(out, ':') != NULL) {
				ip->type = INPUT_STRING;
				ip->str = xstrdup(out);
			} else {
				ip->type = INPUT_NUMBER;
				ip->num = strtonum(out, 0, INT_MAX, &errstr);
				if (errstr != NULL)
					return (-1);
			}
		}
		ip = &ictx->param_list[++ictx->param_list_len];
		if (ictx->param_list_len == nitems(ictx->param_list))
			return (-1);
	}

	if (log_get_level() == 0)
		return (0);

	for (i = 0; i < ictx->param_list_len; i++) {
		ip = &ictx->param_list[i];
		if (ip->type == INPUT_MISSING)
			log_debug("parameter %u: missing", i);
		else if (ip->type == INPUT_STRING)
			log_debug("parameter %u: string %s", i, ip->str);
		else if (ip->type == INPUT_NUMBER)
			log_debug("parameter %u: number %d", i, ip->num);
	}

	return (0);
}

/* Get an argument or return default value. */
static int
input_get(struct input_ctx *ictx, u_int validx, int minval, int defval)
{
	struct input_param	*ip;
	int			 retval;

	if (validx >= ictx->param_list_len)
	    return (defval);
	ip = &ictx->param_list[validx];
	if (ip->type == INPUT_MISSING)
		return (defval);
	if (ip->type == INPUT_STRING)
		return (-1);
	retval = ip->num;
	if (retval < minval)
		return (minval);
	return (retval);
}

/* Get the pane's bufferevent to send replies to. */
static struct bufferevent *
input_get_event(struct input_ctx *ictx)
{
	if (ictx->wp == NULL)
		return (NULL);
	return (ictx->wp->event);
}

/* Send reply. */
static void
input_send_reply(struct input_ctx *ictx, const char *reply)
{
	struct bufferevent	*bev = input_get_event(ictx);

	if (bev != NULL) {
		log_debug("%s: %s", __func__, reply);
		bufferevent_write(bev, reply, strlen(reply));
	}
}

/* Reply to terminal query. */
void printflike(3, 4)
input_reply(struct input_ctx *ictx, int add, const char *fmt, ...)
{
	struct input_request	*ir;
	va_list			 ap;
	char			*reply;

	va_start(ap, fmt);
	xvasprintf(&reply, fmt, ap);
	va_end(ap);

	if (pane_worker_thread && ictx->actor != NULL) {
		input_emit_se(ictx, SE_PTY_REPLY, add ? 1U : 0U, 0,
		    pane_worker_time, reply, strlen(reply));
		free(reply);
		return;
	}

	if (add && !TAILQ_EMPTY(&ictx->requests)) {
		ir = input_make_request(ictx, INPUT_REQUEST_QUEUE);
		ir->data = reply;
	} else {
		input_send_reply(ictx, reply);
		free(reply);
	}
}

/* Clear saved state. */
static void
input_clear(struct input_ctx *ictx)
{
	if (ictx->ground_timer_armed) {
		if (ictx->actor == NULL)
			event_del(&ictx->ground_timer);
		ictx->ground_timer_armed = 0;
		ictx->ground_timer_deadline = 0;
	}

	*ictx->interm_buf = '\0';
	ictx->interm_len = 0;

	*ictx->param_buf = '\0';
	ictx->param_len = 0;

	*ictx->input_buf = '\0';
	ictx->input_len = 0;

	ictx->input_end = INPUT_END_ST;

	ictx->flags &= ~INPUT_DISCARD;
}

/* Reset for ground state. */
static void
input_ground(struct input_ctx *ictx)
{
	if (ictx->ground_timer_armed) {
		if (ictx->actor == NULL)
			event_del(&ictx->ground_timer);
		ictx->ground_timer_armed = 0;
		ictx->ground_timer_deadline = 0;
	}
	if (ictx->since_ground_pending) {
		evbuffer_drain(ictx->since_ground,
		    EVBUFFER_LENGTH(ictx->since_ground));
		ictx->since_ground_pending = 0;
	}

	if (ictx->input_space > INPUT_BUF_START) {
		ictx->input_space = INPUT_BUF_START;
		ictx->input_buf = xrealloc(ictx->input_buf, INPUT_BUF_START);
	}
	ictx->input_len = 0;
	ictx->input_buf[0] = '\0';
}

/* Output this character to the screen. */
static int
input_print(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	int			 set;

	input_stop_utf8(ictx); /* can't be valid UTF-8 */

	set = ictx->cell.set == 0 ? ictx->cell.g0set : ictx->cell.g1set;
	if (set == 1)
		ictx->cell.cell.attr |= GRID_ATTR_CHARSET;
	else
		ictx->cell.cell.attr &= ~GRID_ATTR_CHARSET;
	utf8_set(&ictx->cell.cell.data, ictx->ch);
	screen_write_collect_add(sctx, &ictx->cell.cell);

	utf8_copy(&ictx->last, &ictx->cell.cell.data);
	ictx->flags |= INPUT_LAST;

	ictx->cell.cell.attr &= ~GRID_ATTR_CHARSET;

	return (0);
}

/* Collect intermediate string. */
static int
input_intermediate(struct input_ctx *ictx)
{
	if (ictx->interm_len == (sizeof ictx->interm_buf) - 1)
		ictx->flags |= INPUT_DISCARD;
	else {
		ictx->interm_buf[ictx->interm_len++] = ictx->ch;
		ictx->interm_buf[ictx->interm_len] = '\0';
	}

	return (0);
}

/* Collect parameter string. */
static int
input_parameter(struct input_ctx *ictx)
{
	if (ictx->param_len == (sizeof ictx->param_buf) - 1)
		ictx->flags |= INPUT_DISCARD;
	else {
		ictx->param_buf[ictx->param_len++] = ictx->ch;
		ictx->param_buf[ictx->param_len] = '\0';
	}

	return (0);
}

/* Collect input string. */
static int
input_input(struct input_ctx *ictx)
{
	size_t available;

	available = ictx->input_space;
	while (ictx->input_len + 1 >= available) {
		available *= 2;
		if (available >
		    __atomic_load_n(&input_buffer_size, __ATOMIC_RELAXED)) {
			ictx->flags |= INPUT_DISCARD;
			return (0);
		}
		ictx->input_buf = xrealloc(ictx->input_buf, available);
		ictx->input_space = available;
	}
	ictx->input_buf[ictx->input_len++] = ictx->ch;
	ictx->input_buf[ictx->input_len] = '\0';

	return (0);
}

/* Execute C0 control sequence. */
static int
input_c0_dispatch(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct window_pane	*wp = ictx->wp;
	struct screen		*s = sctx->s;
	struct grid_cell	 gc, first_gc;
	u_int			 cx, line;
	u_int			 width;
	int			 has_content = 0;

	input_stop_utf8(ictx); /* can't be valid UTF-8 */

	log_debug("%s: '%c'", __func__, ictx->ch);

	switch (ictx->ch) {
	case '\000':	/* NUL */
		break;
	case '\007':	/* BEL */
		if (ictx->actor != NULL) {
			input_emit_se(ictx, SE_BELL, 0, 0, pane_worker_time,
			    NULL, 0);
		} else if (wp != NULL) {
			events_fire_pane("pane-bell", wp);
			alerts_queue(wp->window, WINDOW_BELL);
		}
		break;
	case '\010':	/* BS */
		screen_write_backspace(sctx);
		break;
	case '\011':	/* HT */
		/* Don't tab beyond the end of the line. */
		cx = s->cx;
		if (cx >= screen_size_x(s) - 1)
			break;

		/* Find the next tab point, or use the last column if none. */
		line = s->cy + s->grid->hsize;
		grid_get_cell(s->grid, cx, line, &first_gc);
		do {
			if (!has_content) {
				grid_get_cell(s->grid, cx, line, &gc);
				if (gc.data.size != 1 ||
				    *gc.data.data != ' ' ||
				    !grid_cells_look_equal(&gc, &first_gc))
					has_content = 1;
			}
			cx++;
			if (bit_test(s->tabs, cx))
				break;
		} while (cx < screen_size_x(s) - 1);

		width = cx - s->cx;
		if (has_content || width > sizeof gc.data.data)
			s->cx = cx;
		else {
			grid_get_cell(s->grid, s->cx, line, &gc);
			grid_set_tab(&gc, width);
			screen_write_collect_add(sctx, &gc);
		}
		break;
	case '\012':	/* LF */
	case '\013':	/* VT */
	case '\014':	/* FF */
		screen_write_linefeed(sctx, 0, ictx->cell.cell.bg);
		if (s->mode & MODE_CRLF)
			screen_write_carriagereturn(sctx);
		break;
	case '\015':	/* CR */
		screen_write_carriagereturn(sctx);
		break;
	case '\016':	/* SO */
		ictx->cell.set = 1;
		break;
	case '\017':	/* SI */
		ictx->cell.set = 0;
		break;
	default:
		log_debug("%s: unknown '%c'", __func__, ictx->ch);
		break;
	}

	ictx->flags &= ~INPUT_LAST;
	return (0);
}

/* Shared ESC c (RIS) reset body used on Main and barrier replay. */
static void
input_apply_ris(struct input_ctx *ictx, struct window_pane *wp,
    struct screen_write_ctx *sctx)
{
	if (wp != NULL && wp->program_state != NULL) {
		window_pane_clear_program_status(wp, 1);
		server_status_window(wp->window);
		server_redraw_window_borders(wp->window);
	}
	colour_palette_clear(ictx->palette);
	input_reset_cell(ictx);
	screen_write_reset(sctx);
	screen_write_fullredraw(sctx);
}

/* Execute escape sequence. */
static int
input_esc_dispatch(struct input_ctx *ictx)
{
	struct screen_write_ctx		*sctx = &ictx->ctx;
	struct screen			*s = sctx->s;
	const struct input_table_entry	*entry;

	if (ictx->flags & INPUT_DISCARD)
		return (0);
	log_debug("%s: '%c', %s", __func__, ictx->ch, ictx->interm_buf);

	entry = bsearch(ictx, input_esc_table, nitems(input_esc_table),
	    sizeof input_esc_table[0], input_table_compare);
	if (entry == NULL) {
		log_debug("%s: unknown '%c'", __func__, ictx->ch);
		return (0);
	}

	switch (entry->type) {
	case INPUT_ESC_RIS:
		if (ictx->actor != NULL) {
			input_reset_cell(ictx);
			screen_write_reset_ex(sctx,
			    ictx->actor_cfg.extended_keys == 2);
			grid_dirty_mark_full(sctx->s->grid);
			pane_actor_mark_full_redraw(ictx->actor);
			input_emit_se(ictx, SE_RIS, 0, 0, pane_worker_time,
			    NULL, 0);
			break;
		}
		input_apply_ris(ictx, ictx->wp, sctx);
		break;
	case INPUT_ESC_IND:
		screen_write_linefeed(sctx, 0, ictx->cell.cell.bg);
		break;
	case INPUT_ESC_NEL:
		screen_write_carriagereturn(sctx);
		screen_write_linefeed(sctx, 0, ictx->cell.cell.bg);
		break;
	case INPUT_ESC_HTS:
		if (s->cx < screen_size_x(s))
			bit_set(s->tabs, s->cx);
		break;
	case INPUT_ESC_RI:
		screen_write_reverseindex(sctx, ictx->cell.cell.bg);
		break;
	case INPUT_ESC_DECKPAM:
		screen_write_mode_set(sctx, MODE_KKEYPAD);
		break;
	case INPUT_ESC_DECKPNM:
		screen_write_mode_clear(sctx, MODE_KKEYPAD);
		break;
	case INPUT_ESC_DECSC:
		input_save_state(ictx);
		break;
	case INPUT_ESC_DECRC:
		input_restore_state(ictx);
		break;
	case INPUT_ESC_DECALN:
		screen_write_alignmenttest(sctx);
		break;
	case INPUT_ESC_SCSG0_ON:
		ictx->cell.g0set = 1;
		break;
	case INPUT_ESC_SCSG0_OFF:
		ictx->cell.g0set = 0;
		break;
	case INPUT_ESC_SCSG1_ON:
		ictx->cell.g1set = 1;
		break;
	case INPUT_ESC_SCSG1_OFF:
		ictx->cell.g1set = 0;
		break;
	case INPUT_ESC_ST:
		/* ST terminates OSC but the state transition already did it. */
		break;
	}

	ictx->flags &= ~INPUT_LAST;
	return (0);
}

/* Execute control sequence. */
static int
input_csi_dispatch(struct input_ctx *ictx)
{
	struct screen_write_ctx		*sctx = &ictx->ctx;
	struct screen			*s = sctx->s;
	const struct input_table_entry	*entry;
	struct options			*oo;
	const char			*clip;
	int				 i, n, m, ek, set, p;
	u_int				 cx, sx = screen_size_x(s);
	u_int				 bg = ictx->cell.cell.bg;
	int64_t				 v;

	if (ictx->flags & INPUT_DISCARD)
		return (0);

	log_debug("%s: '%c' \"%s\" \"%s\"", __func__, ictx->ch,
	    ictx->interm_buf, ictx->param_buf);

	if (input_split(ictx) != 0)
		return (0);

	entry = bsearch(ictx, input_csi_table, nitems(input_csi_table),
	    sizeof input_csi_table[0], input_table_compare);
	if (entry == NULL) {
		log_debug("%s: unknown '%c'", __func__, ictx->ch);
		return (0);
	}

	switch (entry->type) {
	case INPUT_CSI_CBT:
		/* Find the previous tab point, n times. */
		cx = s->cx;
		if (cx > screen_size_x(s) - 1)
			cx = screen_size_x(s) - 1;
		n = input_get(ictx, 0, 1, 1);
		if (n == -1)
			break;
		while (cx > 0 && n-- > 0) {
			do
				cx--;
			while (cx > 0 && !bit_test(s->tabs, cx));
		}
		s->cx = cx;
		break;
	case INPUT_CSI_CHT:
		/* Find the next tab point, n times. */
		cx = s->cx;
		if (cx > sx - 1)
			cx = sx - 1;
		n = input_get(ictx, 0, 1, 1);
		if (n == -1)
			break;
		while (cx < sx - 1 && n-- > 0) {
			do
				cx++;
			while (cx < sx - 1 && !bit_test(s->tabs, cx));
		}
		s->cx = cx;
		break;
	case INPUT_CSI_CUB:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursorleft(sctx, n);
		break;
	case INPUT_CSI_CUD:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursordown(sctx, n);
		break;
	case INPUT_CSI_CUF:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursorright(sctx, n);
		break;
	case INPUT_CSI_CUP:
		input_csi_dispatch_cup(ictx);
		break;
	case INPUT_CSI_MODSET:
		n = input_get(ictx, 0, 0, 0);
		if (n != 4)
			break;
		m = input_get(ictx, 1, 0, 0);

		ek = ictx->actor != NULL ? ictx->actor_cfg.extended_keys :
		    options_get_number(global_options, "extended-keys");
		if (ek == 0)
			break;
		screen_write_mode_clear(sctx, EXTENDED_KEY_MODES);
		if (m == 2)
			screen_write_mode_set(sctx, MODE_KEYS_EXTENDED_2);
		else if (m == 1 || ek == 2)
			screen_write_mode_set(sctx, MODE_KEYS_EXTENDED);
		break;
	case INPUT_CSI_MODOFF:
		n = input_get(ictx, 0, 0, 0);
		if (n != 4)
			break;

		screen_write_mode_clear(sctx, MODE_KEYS_EXTENDED|
		    MODE_KEYS_EXTENDED_2);
		ek = ictx->actor != NULL ? ictx->actor_cfg.extended_keys :
		    options_get_number(global_options, "extended-keys");
		if (ek == 2)
			screen_write_mode_set(sctx, MODE_KEYS_EXTENDED);
		break;
	case INPUT_CSI_WINOPS:
		input_csi_dispatch_winops(ictx);
		break;
	case INPUT_CSI_CUU:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursorup(sctx, n);
		break;
	case INPUT_CSI_CNL:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1) {
			screen_write_carriagereturn(sctx);
			screen_write_cursordown(sctx, n);
		}
		break;
	case INPUT_CSI_CPL:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1) {
			screen_write_carriagereturn(sctx);
			screen_write_cursorup(sctx, n);
		}
		break;
	case INPUT_CSI_DA:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 0:
			v = ictx->actor != NULL ?
			    ictx->actor_cfg.set_clipboard :
			    options_get_number(global_options, "set-clipboard");
			if (v == 2)
				clip = ";52";
			else
				clip = "";
#ifdef ENABLE_IMAGES
			input_reply(ictx, 1, "\033[?1;2;4%sc", clip);
#else
			input_reply(ictx, 1, "\033[?1;2%sc", clip);
#endif
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_DA_TWO:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 0:
			input_reply(ictx, 1, "\033[>84;0;0c");
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_ECH:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_clearcharacter(sctx, n, bg);
		break;
	case INPUT_CSI_DCH:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_deletecharacter(sctx, n, bg);
		break;
	case INPUT_CSI_DECSTBM:
		n = input_get(ictx, 0, 1, 1);
		m = input_get(ictx, 1, 1, screen_size_y(s));
		if (n != -1 && m != -1)
			screen_write_scrollregion(sctx, n - 1, m - 1);
		break;
	case INPUT_CSI_DL:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_deleteline(sctx, n, bg);
		break;
	case INPUT_CSI_DSR_PRIVATE:
		switch (input_get(ictx, 0, 0, 0)) {
		case 996:
			if (ictx->actor != NULL) {
				input_emit_se(ictx, SE_DSR_THEME, 0, 0, 0,
				    NULL, 0);
				break;
			}
			input_report_current_theme(ictx);
			break;
		}
		break;
	case INPUT_CSI_QUERY:
		m = input_get(ictx, 0, 0, 0);
		switch (m) {
		case 4:		/* IRM */
			n = (s->mode & MODE_INSERT) ? 1 : 2;
			break;
		default:
			n = 0;
			break;
		}
		if (m > 0)
			input_reply(ictx, 1, "\033[%d;%d$y", m, n);
		break;
	case INPUT_CSI_QUERY_PRIVATE:
		m = input_get(ictx, 0, 0, 0);
		switch (m) {
		case 1:		/* DECCKM */
			n = (s->mode & MODE_KCURSOR) ? 1 : 2;
			break;
		case 3:		/* DECCOLM: always reset */
			n = 4;
			break;
		case 6:		/* DECOM */
			n = (s->mode & MODE_ORIGIN) ? 1 : 2;
			break;
		case 7:		/* DECAWM */
			n = (s->mode & MODE_WRAP) ? 1 : 2;
			break;
		case 12: /* cursor blink: 1 = blink, 2 = steady */
			if (s->cstyle != SCREEN_CURSOR_DEFAULT ||
			    s->mode & MODE_CURSOR_BLINKING_SET)
				n = (s->mode & MODE_CURSOR_BLINKING) ? 1 : 2;
			else {
				if (ictx->actor != NULL)
					p = ictx->actor_cfg.cursor_style;
				else {
					if (ictx->wp != NULL)
						oo = ictx->wp->options;
					else
						oo = global_w_options;
					p = options_get_number(oo,
					    "cursor-style");
				}

				/* blink for 1,3,5; steady for 0,2,4,6 */
				n = (p == 1 || p == 3 || p == 5) ? 1 : 2;
			}
			break;
		case 25:	/* DECTCEM */
			n = (s->mode & MODE_CURSOR) ? 1 : 2;
			break;
		case 47:
		case 1047:
		case 1049:	/* alternate screen */
			n = SCREEN_IS_ALTERNATE(s) ? 1 : 2;
			break;
		case 1000:	/* mouse: normal tracking */
			n = (s->mode & MODE_MOUSE_STANDARD) ? 1 : 2;
			break;
		case 1002:	/* mouse: button-event tracking */
			n = (s->mode & MODE_MOUSE_BUTTON) ? 1 : 2;
			break;
		case 1003:	/* mouse: any-event tracking */
			n = (s->mode & MODE_MOUSE_ALL) ? 1 : 2;
			break;
		case 1004:	/* focus reporting */
			n = (s->mode & MODE_FOCUSON) ? 1 : 2;
			break;
		case 1005:	/* mouse: UTF-8 */
			n = (s->mode & MODE_MOUSE_UTF8) ? 1 : 2;
			break;
		case 1006:	/* mouse: SGR */
			n = (s->mode & MODE_MOUSE_SGR) ? 1 : 2;
			break;
		case 2004:	/* bracketed paste */
			n = (s->mode & MODE_BRACKETPASTE) ? 1 : 2;
			break;
		case 2026:	/* synchronized output */
			n = (s->mode & MODE_SYNC) ? 1 : 2;
			break;
		case 2031:	/* theme update notifications */
			n = (s->mode & MODE_THEME_UPDATES) ? 1 : 2;
			break;
		default:
			n = 0;
			break;
		}
		if (m > 0)
			input_reply(ictx, 1, "\033[?%d;%d$y", m, n);
		break;
	case INPUT_CSI_DSR:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 5:
			input_reply(ictx, 1, "\033[0n");
			break;
		case 6:
			input_reply(ictx, 1, "\033[%u;%uR", s->cy + 1,
			    s->cx + 1);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_ED:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 0:
			screen_write_clearendofscreen(sctx, bg);
			break;
		case 1:
			screen_write_clearstartofscreen(sctx, bg);
			break;
		case 2:
			screen_write_clearscreen(sctx, bg);
			break;
		case 3:
			if (input_get(ictx, 1, 0, 0) == 0) {
				/*
				 * Linux console extension to clear history
				 * (for example before locking the screen).
				 */
				screen_write_clearhistory(sctx);
			}
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_EL:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 0:
			screen_write_clearendofline(sctx, bg);
			break;
		case 1:
			screen_write_clearstartofline(sctx, bg);
			break;
		case 2:
			screen_write_clearline(sctx, bg);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_HPA:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursormove(sctx, n - 1, -1, 1);
		break;
	case INPUT_CSI_ICH:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_insertcharacter(sctx, n, bg);
		break;
	case INPUT_CSI_IL:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_insertline(sctx, n, bg);
		break;
	case INPUT_CSI_REP:
		n = input_get(ictx, 0, 1, 1);
		if (n == -1)
			break;

		m = screen_size_x(s) - s->cx;
		if (s->mode & MODE_WRAP)
			m += screen_size_x(s);
		if (n > m)
			n = m;

		if (~ictx->flags & INPUT_LAST)
			break;

		set = ictx->cell.set == 0 ? ictx->cell.g0set : ictx->cell.g1set;
		if (set == 1)
			ictx->cell.cell.attr |= GRID_ATTR_CHARSET;
		else
			ictx->cell.cell.attr &= ~GRID_ATTR_CHARSET;
		utf8_copy(&ictx->cell.cell.data, &ictx->last);
		for (i = 0; i < n; i++)
			screen_write_collect_add(sctx, &ictx->cell.cell);
		break;
	case INPUT_CSI_RCP:
		input_restore_state(ictx);
		break;
	case INPUT_CSI_RM:
		input_csi_dispatch_rm(ictx);
		break;
	case INPUT_CSI_RM_PRIVATE:
		input_csi_dispatch_rm_private(ictx);
		break;
	case INPUT_CSI_SCP:
		input_save_state(ictx);
		break;
	case INPUT_CSI_SGR:
		input_csi_dispatch_sgr(ictx);
		break;
	case INPUT_CSI_SM:
		input_csi_dispatch_sm(ictx);
		break;
	case INPUT_CSI_SM_PRIVATE:
		input_csi_dispatch_sm_private(ictx);
		break;
	case INPUT_CSI_SM_GRAPHICS:
		input_csi_dispatch_sm_graphics(ictx);
		break;
	case INPUT_CSI_SU:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_scrollup(sctx, n, bg);
		break;
	case INPUT_CSI_SD:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_scrolldown(sctx, n, bg);
		break;
	case INPUT_CSI_TBC:
		switch (input_get(ictx, 0, 0, 0)) {
		case -1:
			break;
		case 0:
			if (s->cx < screen_size_x(s))
				bit_clear(s->tabs, s->cx);
			break;
		case 3:
			bit_nclear(s->tabs, 0, screen_size_x(s) - 1);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		break;
	case INPUT_CSI_VPA:
		n = input_get(ictx, 0, 1, 1);
		if (n != -1)
			screen_write_cursormove(sctx, -1, n - 1, 1);
		break;
	case INPUT_CSI_DECSCUSR:
		n = input_get(ictx, 0, 0, 0);
		if (n == -1)
			break;
		screen_set_cursor_style(n, &s->cstyle, &s->mode);
		if (n == 0) {
			/* Go back to default blinking state. */
			screen_write_mode_clear(sctx, MODE_CURSOR_BLINKING_SET);
		}
		break;
	case INPUT_CSI_XDA:
		n = input_get(ictx, 0, 0, 0);
		if (n == 0) {
			input_reply(ictx, 1, "\033P>|tmux %s\033\\",
			    getversion());
		}
		break;

	}

	ictx->flags &= ~INPUT_LAST;
	return (0);
}

/* Handle CUP through the same implementation for scalar and bulk parsing. */
static void
input_csi_dispatch_cup_args(struct input_ctx *ictx, int n, int m)
{
	if (n != -1 && m != -1)
		screen_write_collect_cursormove(&ictx->ctx, m - 1, n - 1, 1);
}

static void
input_csi_dispatch_cup(struct input_ctx *ictx)
{
	input_csi_dispatch_cup_args(ictx, input_get(ictx, 0, 1, 1),
	    input_get(ictx, 1, 1, 1));
}

/* Handle CSI RM. */
static void
input_csi_dispatch_rm(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	u_int			 i;

	for (i = 0; i < ictx->param_list_len; i++) {
		switch (input_get(ictx, i, 0, -1)) {
		case -1:
			break;
		case 4:		/* IRM */
			screen_write_mode_clear(sctx, MODE_INSERT);
			break;
		case 34:
			screen_write_mode_set(sctx, MODE_CURSOR_VERY_VISIBLE);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
	}
}

/* Worker-local alternate screen transitions (no Main handoff). */
static void
input_actor_alternate_on(struct input_ctx *ictx, struct grid_cell *gc,
    int cursor)
{
	int		wait_layout;
	uint32_t	flags;

	if (!ictx->actor_cfg.alternate_screen)
		return;
	screen_write_collect_end(&ictx->ctx);
	if (!screen_alternate_on(ictx->ctx.s, gc, cursor))
		return;
	grid_dirty_mark_full(ictx->ctx.s->grid);
	wait_layout = (ictx->actor_cfg.pane_scrollbars_reserve != 0);
	flags = SE_ALT_ENTER | (wait_layout ? SE_ALT_WAIT : 0);
	pane_actor_note_alt_transition(ictx->actor, 1, wait_layout);
	input_emit_se(ictx, SE_ALT_LAYOUT, flags, 0, pane_worker_time, NULL, 0);
	if (wait_layout)
		ictx->actor_yield = 1;
}

static void
input_actor_alternate_off(struct input_ctx *ictx, struct grid_cell *gc,
    int cursor)
{
	struct screen	*s = ictx->ctx.s;
	u_int		 target_sx, target_sy;
	int		 wait_layout, defer_reflow = 0;
	uint32_t	 flags;

	if (!ictx->actor_cfg.alternate_screen)
		return;
	screen_write_collect_end(&ictx->ctx);
	wait_layout = (ictx->actor_cfg.pane_scrollbars_reserve != 0);
	target_sx = screen_size_x(s);
	target_sy = screen_size_y(s);
	if (pane_worker_is_vis && !wait_layout && SCREEN_IS_ALTERNATE(s) &&
	    s->saved_grid != NULL && s->saved_grid->sx != target_sx &&
	    s->grid != NULL && s->grid->hsize >= 4096)
		defer_reflow = 1;
	if (!screen_alternate_off_ex(s, gc, cursor, !defer_reflow))
		return;
	grid_dirty_mark_full(s->grid);
	if (defer_reflow &&
	    pane_actor_defer_alt_reflow(ictx->actor, target_sx, target_sy)) {
		pane_actor_note_alt_transition(ictx->actor, 0, 0);
		input_emit_se(ictx, SE_ALT_LAYOUT, 0, 0, pane_worker_time,
		    NULL, 0);
		ictx->actor_yield = 1;
		return;
	}
	if (defer_reflow)
		screen_resize(s, target_sx, target_sy, 1);
	flags = (wait_layout ? SE_ALT_WAIT : 0);
	pane_actor_note_alt_transition(ictx->actor, 0, wait_layout);
	input_emit_se(ictx, SE_ALT_LAYOUT, flags, 0, pane_worker_time, NULL, 0);
	if (wait_layout)
		ictx->actor_yield = 1;
}

/* Handle CSI private RM. */
static void
input_csi_dispatch_rm_private(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct grid_cell	*gc = &ictx->cell.cell;
	u_int			 i;

	for (i = 0; i < ictx->param_list_len; i++) {
		switch (input_get(ictx, i, 0, -1)) {
		case -1:
			break;
		case 1:		/* DECCKM */
			screen_write_mode_clear(sctx, MODE_KCURSOR);
			break;
		case 3:		/* DECCOLM */
			screen_write_cursormove(sctx, 0, 0, 1);
			screen_write_clearscreen(sctx, gc->bg);
			break;
		case 6:		/* DECOM */
			screen_write_mode_clear(sctx, MODE_ORIGIN);
			screen_write_cursormove(sctx, 0, 0, 1);
			break;
		case 7:		/* DECAWM */
			screen_write_mode_clear(sctx, MODE_WRAP);
			break;
		case 12:
			screen_write_mode_clear(sctx, MODE_CURSOR_BLINKING);
			screen_write_mode_set(sctx, MODE_CURSOR_BLINKING_SET);
			break;
		case 25:	/* TCEM */
			screen_write_mode_clear(sctx, MODE_CURSOR);
			break;
		case 1000:
		case 1001:
		case 1002:
		case 1003:
			screen_write_mode_clear(sctx, ALL_MOUSE_MODES);
			break;
		case 1004:
			screen_write_mode_clear(sctx, MODE_FOCUSON);
			break;
		case 1005:
			screen_write_mode_clear(sctx, MODE_MOUSE_UTF8);
			break;
		case 1006:
			screen_write_mode_clear(sctx, MODE_MOUSE_SGR);
			break;
		case 47:
		case 1047:
			if (ictx->actor != NULL)
				input_actor_alternate_off(ictx, gc, 0);
			else
				screen_write_alternateoff(sctx, gc, 0);
			break;
		case 1049:
			if (ictx->actor != NULL)
				input_actor_alternate_off(ictx, gc, 1);
			else
				screen_write_alternateoff(sctx, gc, 1);
			break;
		case 2004:
			screen_write_mode_clear(sctx, MODE_BRACKETPASTE);
			break;
		case 2026:
			if (ictx->actor != NULL) {
				if (sctx->s->mode & MODE_SYNC) {
					screen_write_mode_clear(sctx,
					    MODE_SYNC);
					pane_actor_note_sync_mode(ictx->actor,
					    0);
				}
			} else
				screen_write_end_sync(sctx);
			break;
		case 2031:
			screen_write_mode_clear(sctx, MODE_THEME_UPDATES);
			if (ictx->actor != NULL)
				input_emit_se(ictx, SE_THEME_MODE, 0, 0,
				    pane_worker_time, NULL, 0);
			else if (ictx->wp != NULL)
				ictx->wp->flags &= ~PANE_THEMECHANGED;
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
	}
}

/* Handle CSI SM. */
static void
input_csi_dispatch_sm(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	u_int			 i;

	for (i = 0; i < ictx->param_list_len; i++) {
		switch (input_get(ictx, i, 0, -1)) {
		case -1:
			break;
		case 4:		/* IRM */
			screen_write_mode_set(sctx, MODE_INSERT);
			break;
		case 34:
			screen_write_mode_clear(sctx, MODE_CURSOR_VERY_VISIBLE);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
	}
}

/* Handle CSI private SM. */
static void
input_csi_dispatch_sm_private(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct window_pane	*wp = ictx->wp;
	struct grid_cell	*gc = &ictx->cell.cell;
	u_int			 i;

	for (i = 0; i < ictx->param_list_len; i++) {
		switch (input_get(ictx, i, 0, -1)) {
		case -1:
			break;
		case 1:		/* DECCKM */
			screen_write_mode_set(sctx, MODE_KCURSOR);
			break;
		case 3:		/* DECCOLM */
			screen_write_cursormove(sctx, 0, 0, 1);
			screen_write_clearscreen(sctx, ictx->cell.cell.bg);
			break;
		case 6:		/* DECOM */
			screen_write_mode_set(sctx, MODE_ORIGIN);
			screen_write_cursormove(sctx, 0, 0, 1);
			break;
		case 7:		/* DECAWM */
			screen_write_mode_set(sctx, MODE_WRAP);
			break;
		case 12:
			screen_write_mode_set(sctx, MODE_CURSOR_BLINKING);
			screen_write_mode_set(sctx, MODE_CURSOR_BLINKING_SET);
			break;
		case 25:	/* TCEM */
			screen_write_mode_set(sctx, MODE_CURSOR);
			break;
		case 1000:
			screen_write_mode_clear(sctx, ALL_MOUSE_MODES);
			screen_write_mode_set(sctx, MODE_MOUSE_STANDARD);
			break;
		case 1002:
			screen_write_mode_clear(sctx, ALL_MOUSE_MODES);
			screen_write_mode_set(sctx, MODE_MOUSE_BUTTON);
			break;
		case 1003:
			screen_write_mode_clear(sctx, ALL_MOUSE_MODES);
			screen_write_mode_set(sctx, MODE_MOUSE_ALL);
			break;
		case 1004:
			screen_write_mode_set(sctx, MODE_FOCUSON);
			break;
		case 1005:
			screen_write_mode_set(sctx, MODE_MOUSE_UTF8);
			break;
		case 1006:
			screen_write_mode_set(sctx, MODE_MOUSE_SGR);
			break;
		case 47:
		case 1047:
			if (ictx->actor != NULL)
				input_actor_alternate_on(ictx, gc, 0);
			else
				screen_write_alternateon(sctx, gc, 0);
			break;
		case 1049:
			if (ictx->actor != NULL)
				input_actor_alternate_on(ictx, gc, 1);
			else
				screen_write_alternateon(sctx, gc, 1);
			break;
		case 2004:
			screen_write_mode_set(sctx, MODE_BRACKETPASTE);
			break;
		case 2031:
			screen_write_mode_set(sctx, MODE_THEME_UPDATES);
			if (ictx->actor != NULL) {
				input_emit_se(ictx, SE_THEME_MODE, 1, 0,
				    pane_worker_time, NULL, 0);
			} else if (wp != NULL) {
				wp->last_theme = window_pane_get_theme(wp);
				wp->flags &= ~PANE_THEMECHANGED;
			}
			break;
		case 2026:
			if (ictx->actor != NULL) {
				screen_write_mode_set(sctx, MODE_SYNC);
				pane_actor_note_sync_mode(ictx->actor, 1);
			} else
				screen_write_start_sync(wp);
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
	}
}

/* Handle CSI graphics SM. */
static void
input_csi_dispatch_sm_graphics(__unused struct input_ctx *ictx)
{
#ifdef ENABLE_IMAGES
	int	n, m, o;

	if (ictx->param_list_len > 3)
		return;
	n = input_get(ictx, 0, 0, 0);
	m = input_get(ictx, 1, 0, 0);
	o = input_get(ictx, 2, 0, 0);

	if (n == 1 && (m == 1 || m == 2 || m == 4)) {
		input_reply(ictx, 1, "\033[?%d;0;%uS", n,
		    SIXEL_COLOUR_REGISTERS);
	} else
		input_reply(ictx, 1, "\033[?%d;3;%dS", n, o);
#endif
}

/* Handle CSI window operations. */
static void
input_csi_dispatch_winops(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct screen		*s = sctx->s;
	struct window_pane	*wp = ictx->wp;
	struct window		*w = NULL;
	u_int			 x = screen_size_x(s), y = screen_size_y(s);
	u_int			 xpixel = 0, ypixel = 0;
	int			 has_pixel = 0;
	int			 n, m;

	if (ictx->actor != NULL) {
		xpixel = ictx->actor_cfg.xpixel;
		ypixel = ictx->actor_cfg.ypixel;
		has_pixel = 1;
	} else if (wp != NULL && wp->window != NULL) {
		w = wp->window;
		xpixel = w->xpixel;
		ypixel = w->ypixel;
		has_pixel = 1;
	}

	m = 0;
	while ((n = input_get(ictx, m, 0, -1)) != -1) {
		switch (n) {
		case 1:
		case 2:
		case 5:
		case 6:
		case 7:
		case 11:
		case 13:
		case 20:
		case 21:
		case 24:
			break;
		case 3:
		case 4:
		case 8:
			m++;
			if (input_get(ictx, m, 0, -1) == -1)
				return;
			/* FALLTHROUGH */
		case 9:
		case 10:
			m++;
			if (input_get(ictx, m, 0, -1) == -1)
				return;
			break;
		case 14:
			if (!has_pixel)
				break;
			input_reply(ictx, 1, "\033[4;%u;%ut", y * ypixel,
			    x * xpixel);
			break;
		case 15:
			if (!has_pixel)
				break;
			input_reply(ictx, 1, "\033[5;%u;%ut", y * ypixel,
			    x * xpixel);
			break;
		case 16:
			if (!has_pixel)
				break;
			input_reply(ictx, 1, "\033[6;%u;%ut", ypixel, xpixel);
			break;
		case 18:
			input_reply(ictx, 1, "\033[8;%u;%ut", y, x);
			break;
		case 19:
			input_reply(ictx, 1, "\033[9;%u;%ut", y, x);
			break;
		case 22:
			m++;
			switch (input_get(ictx, m, 0, -1)) {
			case -1:
				return;
			case 0:
			case 2:
				if (ictx->actor != NULL)
					input_emit_se(ictx, SE_TITLE_PUSH, 0, 0,
					    pane_worker_time, NULL, 0);
				else
					screen_push_title(sctx->s);
				break;
			}
			break;
		case 23:
			m++;
			switch (input_get(ictx, m, 0, -1)) {
			case -1:
				return;
			case 0:
			case 2:
				if (ictx->actor != NULL) {
					input_emit_se(ictx, SE_TITLE_POP, 0, 0,
					    pane_worker_time, NULL, 0);
					break;
				}
				screen_pop_title(sctx->s);
				if (wp == NULL)
					break;
				input_fire_pane_title_changed(wp, sctx->s->title);
				server_redraw_window_borders(w);
				server_status_window(w);
				break;
			}
			break;
		default:
			log_debug("%s: unknown '%c'", __func__, ictx->ch);
			break;
		}
		m++;
	}
}

/* Helper for 256 colour SGR. */
static int
input_csi_dispatch_sgr_256_do(struct input_ctx *ictx, int fgbg, int c)
{
	struct grid_cell	*gc = &ictx->cell.cell;

	if (c == -1 || c > 255) {
		if (fgbg == 38)
			gc->fg = 8;
		else if (fgbg == 48)
			gc->bg = 8;
	} else {
		if (fgbg == 38)
			gc->fg = c | COLOUR_FLAG_256;
		else if (fgbg == 48)
			gc->bg = c | COLOUR_FLAG_256;
		else if (fgbg == 58)
			gc->us = c | COLOUR_FLAG_256;
	}
	return (1);
}

/* Handle CSI SGR for 256 colours. */
static void
input_csi_dispatch_sgr_256(struct input_ctx *ictx, int fgbg, u_int *i)
{
	int	c;

	c = input_get(ictx, (*i) + 1, 0, -1);
	if (input_csi_dispatch_sgr_256_do(ictx, fgbg, c))
		(*i)++;
}

/* Helper for RGB colour SGR. */
static int
input_csi_dispatch_sgr_rgb_do(struct input_ctx *ictx, int fgbg, int r, int g,
    int b)
{
	struct grid_cell	*gc = &ictx->cell.cell;

	if (r == -1 || r > 255)
		return (0);
	if (g == -1 || g > 255)
		return (0);
	if (b == -1 || b > 255)
		return (0);

	if (fgbg == 38)
		gc->fg = colour_join_rgb(r, g, b);
	else if (fgbg == 48)
		gc->bg = colour_join_rgb(r, g, b);
	else if (fgbg == 58)
		gc->us = colour_join_rgb(r, g, b);
	return (1);
}

/* Handle CSI SGR for RGB colours. */
static void
input_csi_dispatch_sgr_rgb(struct input_ctx *ictx, int fgbg, u_int *i)
{
	int	r, g, b;

	r = input_get(ictx, (*i) + 1, 0, -1);
	g = input_get(ictx, (*i) + 2, 0, -1);
	b = input_get(ictx, (*i) + 3, 0, -1);
	if (input_csi_dispatch_sgr_rgb_do(ictx, fgbg, r, g, b))
		(*i) += 3;
}

/* Handle CSI SGR with a ISO parameter. */
static void
input_csi_dispatch_sgr_colon(struct input_ctx *ictx, u_int i)
{
	struct grid_cell	*gc = &ictx->cell.cell;
	char			*s = ictx->param_list[i].str, *copy, *ptr, *out;
	int			 p[8];
	u_int			 n;
	const char		*errstr;

	for (n = 0; n < nitems(p); n++)
		p[n] = -1;
	n = 0;

	ptr = copy = xstrdup(s);
	while ((out = strsep(&ptr, ":")) != NULL) {
		if (*out != '\0') {
			p[n++] = strtonum(out, 0, INT_MAX, &errstr);
			if (errstr != NULL || n == nitems(p)) {
				free(copy);
				return;
			}
		} else {
			n++;
			if (n == nitems(p)) {
				free(copy);
				return;
			}
		}
		log_debug("%s: %u = %d", __func__, n - 1, p[n - 1]);
	}
	free(copy);

	if (n == 0)
		return;
	if (p[0] == 4) {
		if (n != 2)
			return;
		switch (p[1]) {
		case 0:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			break;
		case 1:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			gc->attr |= GRID_ATTR_UNDERSCORE;
			break;
		case 2:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			gc->attr |= GRID_ATTR_UNDERSCORE_2;
			break;
		case 3:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			gc->attr |= GRID_ATTR_UNDERSCORE_3;
			break;
		case 4:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			gc->attr |= GRID_ATTR_UNDERSCORE_4;
			break;
		case 5:
			gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
			gc->attr |= GRID_ATTR_UNDERSCORE_5;
			break;
		}
		return;
	}
	if (n < 2 || (p[0] != 38 && p[0] != 48 && p[0] != 58))
		return;
	switch (p[1]) {
	case 2:
		if (n < 3)
			break;
		if (n == 5)
			i = 2;
		else
			i = 3;
		if (n < i + 3)
			break;
		input_csi_dispatch_sgr_rgb_do(ictx, p[0], p[i], p[i + 1],
		    p[i + 2]);
		break;
	case 5:
		if (n < 3)
			break;
		input_csi_dispatch_sgr_256_do(ictx, p[0], p[2]);
		break;
	}
}

/* Apply an ordinary SGR value identically for either parser. */
static void
input_csi_dispatch_sgr_basic(struct grid_cell *gc, int n)
{
	u_int link;

	switch (n) {
	case 0:
		link = gc->link;
		memcpy(gc, &grid_default_cell, sizeof *gc);
		gc->link = link;
		break;
	case 1:
		gc->attr |= GRID_ATTR_BRIGHT;
		break;
	case 2:
		gc->attr |= GRID_ATTR_DIM;
		break;
	case 3:
		gc->attr |= GRID_ATTR_ITALICS;
		break;
	case 4:
		gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
		gc->attr |= GRID_ATTR_UNDERSCORE;
		break;
	case 5:
	case 6:
		gc->attr |= GRID_ATTR_BLINK;
		break;
	case 7:
		gc->attr |= GRID_ATTR_REVERSE;
		break;
	case 8:
		gc->attr |= GRID_ATTR_HIDDEN;
		break;
	case 9:
		gc->attr |= GRID_ATTR_STRIKETHROUGH;
		break;
	case 21:
		gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
		gc->attr |= GRID_ATTR_UNDERSCORE_2;
		break;
	case 22:
		gc->attr &= ~(GRID_ATTR_BRIGHT|GRID_ATTR_DIM);
		break;
	case 23:
		gc->attr &= ~GRID_ATTR_ITALICS;
		break;
	case 24:
		gc->attr &= ~GRID_ATTR_ALL_UNDERSCORE;
		break;
	case 25:
		gc->attr &= ~GRID_ATTR_BLINK;
		break;
	case 27:
		gc->attr &= ~GRID_ATTR_REVERSE;
		break;
	case 28:
		gc->attr &= ~GRID_ATTR_HIDDEN;
		break;
	case 29:
		gc->attr &= ~GRID_ATTR_STRIKETHROUGH;
		break;
	case 30:
	case 31:
	case 32:
	case 33:
	case 34:
	case 35:
	case 36:
	case 37:
		gc->fg = n - 30;
		break;
	case 39:
		gc->fg = 8;
		break;
	case 40:
	case 41:
	case 42:
	case 43:
	case 44:
	case 45:
	case 46:
	case 47:
		gc->bg = n - 40;
		break;
	case 49:
		gc->bg = 8;
		break;
	case 53:
		gc->attr |= GRID_ATTR_OVERLINE;
		break;
	case 55:
		gc->attr &= ~GRID_ATTR_OVERLINE;
		break;
	case 59:
		gc->us = 8;
		break;
	case 90:
	case 91:
	case 92:
	case 93:
	case 94:
	case 95:
	case 96:
	case 97:
		gc->fg = n;
		break;
	case 100:
	case 101:
	case 102:
	case 103:
	case 104:
	case 105:
	case 106:
	case 107:
		gc->bg = n - 10;
		break;
	}
}

/* Numeric complete SGR parameters, without split-parameter allocations/copies. */
static void
input_csi_dispatch_sgr_numbers(struct input_ctx *ictx, const int *values,
    u_int count)
{
	struct grid_cell *gc = &ictx->cell.cell;
	u_int i;
	int n, mode, r, g, b, c;

	if (count == 0) {
		memcpy(gc, &grid_default_cell, sizeof *gc);
		return;
	}
	for (i = 0; i < count; i++) {
		n = values[i] == -1 ? 0 : values[i];
		if (n != 38 && n != 48 && n != 58) {
			input_csi_dispatch_sgr_basic(gc, n);
			continue;
		}
		i++;
		mode = i < count ? values[i] : -1;
		if (mode == 2) {
			r = i + 1 < count ? values[i + 1] : -1;
			g = i + 2 < count ? values[i + 2] : -1;
			b = i + 3 < count ? values[i + 3] : -1;
			if (input_csi_dispatch_sgr_rgb_do(ictx, n, r, g, b))
				i += 3;
		} else if (mode == 5) {
			c = i + 1 < count ? values[i + 1] : -1;
			if (input_csi_dispatch_sgr_256_do(ictx, n, c))
				i++;
		}
	}
}

/* Handle CSI SGR. */
static void
input_csi_dispatch_sgr(struct input_ctx *ictx)
{
	struct grid_cell	*gc = &ictx->cell.cell;
	u_int			 i;
	int			 n;

	if (ictx->param_list_len == 0) {
		memcpy(gc, &grid_default_cell, sizeof *gc);
		return;
	}

	for (i = 0; i < ictx->param_list_len; i++) {
		if (ictx->param_list[i].type == INPUT_STRING) {
			input_csi_dispatch_sgr_colon(ictx, i);
			continue;
		}
		n = input_get(ictx, i, 0, 0);
		if (n == -1)
			continue;

		if (n == 38 || n == 48 || n == 58) {
			i++;
			switch (input_get(ictx, i, 0, -1)) {
			case 2:
				input_csi_dispatch_sgr_rgb(ictx, n, &i);
				break;
			case 5:
				input_csi_dispatch_sgr_256(ictx, n, &i);
				break;
			}
			continue;
		}

		input_csi_dispatch_sgr_basic(gc, n);
	}
}

/* End of input with BEL. */
static int
input_end_bel(struct input_ctx *ictx)
{
	log_debug("%s", __func__);

	ictx->input_end = INPUT_END_BEL;

	return (0);
}

/* DCS string started. */
static void
input_enter_dcs(struct input_ctx *ictx)
{
	log_debug("%s", __func__);

	input_clear(ictx);
	input_start_ground_timer(ictx);
	ictx->flags &= ~INPUT_LAST;
}

/* Handle DECRQSS query. */
static int
input_handle_decrqss(struct input_ctx *ictx)
{
	struct window_pane	*wp = ictx->wp;
	struct options		*oo;
	struct screen_write_ctx	*sctx = &ictx->ctx;
	u_char			*buf = ictx->input_buf;
	size_t			 len = ictx->input_len;
	struct screen		*s = sctx->s;
	int			 ps, opt_ps, blinking;

	if (len < 3 || buf[1] != ' ' || buf[2] != 'q')
		goto not_recognized;

	/*
	 * Cursor style query: DCS $ q SP q
	 * Reply: DCS 1 $ r SP q <Ps> SP q ST
	 */
	if (s->cstyle == SCREEN_CURSOR_BLOCK ||
	    s->cstyle == SCREEN_CURSOR_UNDERLINE ||
	    s->cstyle == SCREEN_CURSOR_BAR) {
		blinking = (s->mode & MODE_CURSOR_BLINKING) != 0;
		switch (s->cstyle) {
		case SCREEN_CURSOR_BLOCK:
			ps = blinking ? 1 : 2;
			break;
		case SCREEN_CURSOR_UNDERLINE:
			ps = blinking ? 3 : 4;
			break;
		case SCREEN_CURSOR_BAR:
			ps = blinking ? 5 : 6;
			break;
		default:
			ps = 0;
			break;
		}
	} else {
		/*
		 * No explicit runtime style: fall back to the configured
		 * cursor-style option (integer Ps 0..6). Pane options inherit.
		 */
		if (ictx->actor != NULL)
			opt_ps = ictx->actor_cfg.cursor_style;
		else {
			if (wp != NULL)
				oo = wp->options;
			else
				oo = global_w_options;
			opt_ps = options_get_number(oo, "cursor-style");
		}

		/* Sanity clamp: valid Ps are 0..6 per DECSCUSR. */
		if (opt_ps < 0 || opt_ps > 6)
			opt_ps = 0;
		ps = opt_ps;
	}

	log_debug("%s: DECRQSS cursor -> Ps=%d (cstyle=%d mode=%#x)", __func__,
	    ps, s->cstyle, s->mode);

	input_reply(ictx, 1, "\033P1$r q%d q\033\\", ps);
	return (0);

not_recognized:
	/* Unrecognized DECRQSS: send DCS 0 $ r Pt ST. */
	input_reply(ictx, 1, "\033P0$r\033\\");
	return (0);
}

/* DCS terminator (ST) received. */
static int
input_dcs_dispatch(struct input_ctx *ictx)
{
	struct window_pane	*wp = ictx->wp;
	struct options		*oo;
	struct screen_write_ctx	*sctx = &ictx->ctx;
	u_char			*buf = ictx->input_buf;
	size_t			 len = ictx->input_len;
	const char		 prefix[] = "tmux;";
	const u_int		 prefixlen = (sizeof prefix) - 1;
	long long		 allow_passthrough = 0;
#ifdef ENABLE_IMAGES
	struct window		*w;
	struct sixel_image	*si;
	int			 p2;
#endif

	if (ictx->flags & INPUT_DISCARD) {
		log_debug("%s: %zu bytes (discard)", __func__, len);
		return (0);
	}

	if (ictx->actor != NULL) {
#ifdef ENABLE_IMAGES
		if (buf[0] == 'q' && ictx->interm_len == 0) {
			if (input_split(ictx) != 0)
				return (0);
			p2 = input_get(ictx, 1, 0, 0);
			if (p2 == -1)
				p2 = 0;
			si = sixel_parse(buf, len, p2, ictx->actor_cfg.xpixel,
			    ictx->actor_cfg.ypixel);
			if (si != NULL)
				sixel_write(sctx, si, ictx->cell.cell.bg);
			return (0);
		}
#endif
		if (ictx->interm_len == 1 && ictx->interm_buf[0] == '$' &&
		    len >= 1 && buf[0] == 'q')
			return (input_handle_decrqss(ictx));
		if (ictx->actor_cfg.allow_passthrough && len >= prefixlen &&
		    strncmp(buf, prefix, prefixlen) == 0) {
			input_emit_se(ictx, SE_DCS_PASSTHROUGH,
			    ictx->actor_cfg.allow_passthrough == 2 ? 1U : 0U,
			    0, pane_worker_time, buf + prefixlen,
			    len - prefixlen);
		}
		return (0);
	}

	if (wp == NULL)
		oo = global_w_options;
	else
		oo = wp->options;

#ifdef ENABLE_IMAGES
	if (wp != NULL && buf[0] == 'q' && ictx->interm_len == 0) {
		w = wp->window;
		if (input_split(ictx) != 0)
			return (0);
		p2 = input_get(ictx, 1, 0, 0);
		if (p2 == -1)
			p2 = 0;
		si = sixel_parse(buf, len, p2, w->xpixel, w->ypixel);
		if (si != NULL)
			sixel_write(sctx, si, ictx->cell.cell.bg);
	}
#endif

	/* DCS sequences with intermediate byte '$' (includes DECRQSS). */
	if (ictx->interm_len == 1 && ictx->interm_buf[0] == '$') {
		/* DECRQSS is DCS $ q Pt ST. */
		if (len >= 1 && buf[0] == 'q')
			return (input_handle_decrqss(ictx));

		/*
		 * Not DECRQSS. DCS '$' is currently only used by DECRQSS, but
		 * leave other '$' DCS (if any appear in future) to existing
		 * handlers.
		 */
	}

	allow_passthrough = options_get_number(oo, "allow-passthrough");
	if (!allow_passthrough)
		return (0);
	log_debug("%s: \"%s\"", __func__, buf);

	if (len >= prefixlen && strncmp(buf, prefix, prefixlen) == 0) {
		screen_write_rawstring(sctx, buf + prefixlen, len - prefixlen,
		    allow_passthrough == 2);
	}

	return (0);
}

/* OSC string started. */
static void
input_enter_osc(struct input_ctx *ictx)
{
	log_debug("%s", __func__);

	input_clear(ictx);
	input_start_ground_timer(ictx);
	ictx->flags &= ~INPUT_LAST;
}

/* OSC terminator (ST) received. */
static void
input_exit_osc(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct window_pane	*wp = ictx->wp;
	u_char			*p = ictx->input_buf;
	u_int			 option, digit;

	if (ictx->flags & INPUT_DISCARD)
		return;
	if (ictx->input_len < 1 || *p < '0' || *p > '9')
		return;

	log_debug("%s: \"%s\" (end %s)", __func__, p,
	    ictx->input_end == INPUT_END_ST ? "ST" : "BEL");

	option = 0;
	while (*p >= '0' && *p <= '9') {
		digit = *p++ - '0';
		if (option > (UINT_MAX - digit) / 10)
			return;
		option = option * 10 + digit;
	}
	if (*p != ';' && *p != '\0')
		return;
	if (*p == ';')
		p++;

	switch (option) {
	case 0:
	case 2:
		if (ictx->actor != NULL) {
			if (ictx->actor_cfg.allow_set_title)
				input_emit_se(ictx, SE_TITLE_SET, 0, 0,
				    pane_worker_time, p, strlen(p));
		} else if (wp != NULL &&
		    options_get_number(wp->options, "allow-set-title") &&
		    screen_set_title(sctx->s, p, 1)) {
			input_fire_pane_title_changed(wp, p);
			server_redraw_window_borders(wp->window);
			server_status_window(wp->window);
		}
		break;
	case 52:
		if (ictx->actor != NULL) {
			if (ictx->actor_cfg.set_clipboard == 2)
				input_emit_se(ictx, SE_OSC52_CLIPBOARD,
				    (uint32_t)ictx->input_end, 0,
				    pane_worker_time, p, strlen(p));
			break;
		}
		input_osc_52(ictx, p);
		break;
	case 4:
	case 10:
	case 11:
	case 104:
	case 110:
	case 111:
		if (ictx->actor != NULL) {
			input_emit_se(ictx, SE_OSC_PALETTE,
			    (uint32_t)ictx->input_end, (int)option,
			    pane_worker_time, p, strlen(p));
			break;
		}
		if (option == 4)
			input_osc_4(ictx, p);
		else if (option == 10)
			input_osc_10(ictx, p);
		else if (option == 11)
			input_osc_11(ictx, p);
		else if (option == 104)
			input_osc_104(ictx, p);
		else if (option == 110)
			input_osc_110(ictx, p);
		else
			input_osc_111(ictx, p);
		break;
	case 7:
		input_osc_7(ictx, p);
		break;
	case 8:
		input_osc_8(ictx, p);
		break;
	case 9:
		input_osc_9(ictx, p);
		break;
	case 12:
		input_osc_12(ictx, p);
		break;
	case 66:
		input_osc_66(ictx, p);
		break;
	case 112:
		input_osc_112(ictx, p);
		break;
	case 133:
		input_osc_133(ictx, p);
		break;
	case 7501:
		input_osc_7501(ictx, p);
		break;
	default:
		log_debug("%s: unknown '%u'", __func__, option);
		break;
	}
}

/* Store sized text in the pane grid so CPR sees its occupied columns. */
static void
input_osc_66(struct input_ctx *ictx, const char *p)
{
	struct sized_text_meta meta;
	const char *text;

	if (text_sizing_parse(p, &meta, &text))
		screen_write_osc66(&ictx->ctx, &ictx->cell.cell, &meta, text);
}

/* Get program status message. */
static char *
input_program_message(const char *value)
{
	char	 encoded[2737];
	u_char	 decoded[2049];
	size_t	 len = strlen(value);
	int	 size;

	if (len > 2732)
		return (NULL);
	memcpy(encoded, value, len);
	if (strchr(value, '=') == NULL) {
		while (len % 4 != 0)
			encoded[len++] = '=';
	}
	encoded[len] = '\0';

	size = b64_pton(encoded, decoded, sizeof decoded);
	if (size == -1 || size > 2048 || memchr(decoded, '\0', size) != NULL)
		return (NULL);
	decoded[size] = '\0';
	return (clean_name(decoded, 1));
}

/* Parse program status. */
static void
input_program_status(struct window_pane *wp, const char *p)
{
	char	*copy, *next, *key, *value, *end, *state = NULL, *name = NULL;
	char	*message = NULL;
	int	 changed = 0;

	copy = next = xstrdup(p);
	while ((value = strsep(&next, ":")) != NULL) {
		key = strsep(&value, "=");
		while (isspace((u_char)*key))
			key++;
		end = key + strlen(key);
		while (end > key && isspace((u_char)end[-1]))
			*--end = '\0';
		if (strcmp(key, "id") == 0)
			goto out;
		if (value == NULL)
			continue;

		while (isspace((u_char)*value))
			value++;
		end = value + strlen(value);
		while (end > value && isspace((u_char)end[-1]))
			*--end = '\0';

		if (strcmp(key, "state") == 0) {
			free(state);
			state = xstrdup(value);
		} else if (strcmp(key, "app") == 0) {
			if (strlen(value) > 32)
				goto out;
			free(name);
			name = clean_name(value, 1);
		} else if (strcmp(key, "msg") == 0) {
			free(message);
			message = input_program_message(value);
			if (message == NULL)
				goto out;
		}
	}

	if (state == NULL)
		goto out;
	if (strcmp(state, "idle") != 0 &&
	    strcmp(state, "working") != 0 &&
	    strcmp(state, "done") != 0 &&
	    strcmp(state, "blocked") != 0 &&
	    strcmp(state, "error") != 0 &&
	    strcmp(state, "clear") != 0)
		goto out;

	if (strcmp(state, "clear") == 0) {
		free(state);
		state = NULL;
		free(name);
		name = NULL;
		free(message);
		message = NULL;
	}

	if (state != NULL && wp->program_state == NULL)
		changed = 1;
	else if (state == NULL && wp->program_state != NULL)
		changed = 1;
	else if (state != NULL && strcmp(state, wp->program_state) != 0)
		changed = 1;
	if (name != NULL && wp->program_name == NULL)
		changed = 1;
	else if (name == NULL && wp->program_name != NULL)
		changed = 1;
	else if (name != NULL && strcmp(name, wp->program_name) != 0)
		changed = 1;
	if (message != NULL && wp->program_message == NULL)
		changed = 1;
	else if (message == NULL && wp->program_message != NULL)
		changed = 1;
	else if (message != NULL && strcmp(message, wp->program_message) != 0)
		changed = 1;
	if (changed) {
		window_pane_set_program_status(wp, state, name, message);
		state = name = message = NULL;

		server_status_window(wp->window);
		server_redraw_window_borders(wp->window);
	}

out:
	free(state);
	free(name);
	free(message);
	free(copy);
}

/* Handle the OSC 7501 sequence for root program status. */
static void
input_osc_7501(struct input_ctx *ictx, const char *p)
{
	if (strcmp(p, "?") == 0)
		input_reply(ictx, 1, "\033]7501;?\033\\");
	else if (ictx->actor != NULL)
		input_emit_se(ictx, SE_PROGRAM_STATUS, 0, 0, pane_worker_time,
		    p, strlen(p));
	else if (ictx->wp != NULL)
		input_program_status(ictx->wp, p);
}

/* APC string started. */
static void
input_enter_apc(struct input_ctx *ictx)
{
	log_debug("%s", __func__);

	input_clear(ictx);
	input_start_ground_timer(ictx);
	ictx->flags &= ~INPUT_LAST;
}

/* APC terminator (ST) received. */
static void
input_exit_apc(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct window_pane	*wp = ictx->wp;
	u_char			*buf = ictx->input_buf;
	size_t			 len = ictx->input_len;

	if (ictx->flags & INPUT_DISCARD)
		return;
	log_debug("%s: \"%s\" (size %zu)", __func__, buf, len);

#ifdef ENABLE_IMAGES
	if (len > 1 && buf[0] == 'G') {
		if (ictx->actor != NULL) {
			kitty_parse_input(ictx, sctx, ictx->cell.cell.bg,
			    &ictx->kitty_state, ictx->actor_cfg.xpixel,
			    ictx->actor_cfg.ypixel, buf, len);
			return;
		}
		if (wp != NULL) {
			kitty_parse_input(ictx, sctx, ictx->cell.cell.bg,
			    &ictx->kitty_state, wp->window->xpixel,
			    wp->window->ypixel, buf, len);
			return;
		}
	}
#endif

	if (ictx->actor != NULL) {
		if (ictx->actor_cfg.allow_set_title)
			input_emit_se(ictx, SE_TITLE_SET, 0, 0,
			    pane_worker_time, buf, len);
		return;
	}
	if (wp != NULL &&
	    options_get_number(wp->options, "allow-set-title") &&
	    screen_set_title(sctx->s, buf, 1)) {
		input_fire_pane_title_changed(wp, buf);
		server_redraw_window_borders(wp->window);
		server_status_window(wp->window);
	}
}

/* Rename string started. */
static void
input_enter_rename(struct input_ctx *ictx)
{
	log_debug("%s", __func__);

	input_clear(ictx);
	input_start_ground_timer(ictx);
	ictx->flags &= ~INPUT_LAST;
}

/* Rename terminator (ST) received. */
static void
input_exit_rename(struct input_ctx *ictx)
{
	struct window_pane	*wp = ictx->wp;
	struct window		*w;
	struct options_entry	*o;

	if (ictx->flags & INPUT_DISCARD)
		return;
	if (ictx->actor != NULL) {
		if (ictx->actor_cfg.allow_rename)
			input_emit_se(ictx, SE_WINDOW_RENAME, 0, 0,
			    pane_worker_time, ictx->input_buf, ictx->input_len);
		return;
	}
	if (wp == NULL)
		return;
	if (!options_get_number(ictx->wp->options, "allow-rename"))
		return;
	log_debug("%s: \"%s\"", __func__, ictx->input_buf);

	if (!utf8_isvalid(ictx->input_buf))
		return;
	w = wp->window;

	if (ictx->input_len == 0) {
		o = options_get_only(w->options, "automatic-rename");
		if (o != NULL)
			options_remove_or_default(o, NULL, NULL);
		if (!options_get_number(w->options, "automatic-rename"))
			window_set_name(w, "", 1);
	} else {
		options_set_number(w->options, "automatic-rename", 0);
		window_set_name(w, ictx->input_buf, 1);
	}
	server_redraw_window_borders(w);
	server_status_window(w);
}

/* Open UTF-8 character. */
static int
input_top_bit_set(struct input_ctx *ictx)
{
	struct screen_write_ctx	*sctx = &ictx->ctx;
	struct utf8_data	*ud = &ictx->utf8data;

	ictx->flags &= ~INPUT_LAST;

	if (!ictx->utf8started) {
		ictx->utf8started = 1;
		if (utf8_open(ud, ictx->ch) != UTF8_MORE)
			input_stop_utf8(ictx);
		return (0);
	}

	switch (utf8_append(ud, ictx->ch)) {
	case UTF8_MORE:
		return (0);
	case UTF8_ERROR:
		input_stop_utf8(ictx);
		return (0);
	case UTF8_DONE:
		break;
	}
	ictx->utf8started = 0;

	log_debug("%s %hhu '%*s' (width %hhu)", __func__, ud->size,
	    (int)ud->size, ud->data, ud->width);

	utf8_copy(&ictx->cell.cell.data, ud);
	screen_write_collect_add(sctx, &ictx->cell.cell);

	utf8_copy(&ictx->last, &ictx->cell.cell.data);
	ictx->flags |= INPUT_LAST;

	return (0);
}

/* Reply to a colour request. */
static void
input_osc_colour_reply(struct input_ctx *ictx, int add, u_int n, int idx, int c,
    enum input_end_type end_type)
{
	u_char		 r, g, b;
	const char	*end;

	if (c != -1)
		c = colour_force_rgb(c);
	if (c == -1)
	    return;
	colour_split_rgb(c, &r, &g, &b);

	if (end_type == INPUT_END_BEL)
		end = "\007";
	else
		end = "\033\\";

	if (n == 4) {
		input_reply(ictx, add,
		    "\033]%u;%d;rgb:%02hhx%02hhx/%02hhx%02hhx/%02hhx%02hhx%s",
		    n, idx, r, r, g, g, b, b, end);
	} else {
		input_reply(ictx, add,
		    "\033]%u;rgb:%02hhx%02hhx/%02hhx%02hhx/%02hhx%02hhx%s",
		    n, r, r, g, g, b, b, end);
	}
}

/* Trigger a full pane redraw on Main without touching worker-owned ictx->ctx. */
static void
input_pane_fullredraw(struct window_pane *wp)
{
	int	x0, y0, x1, y1;

	if (wp == NULL || !TAILQ_EMPTY(&wp->modes))
		return;
	if (wp->base.grid != NULL)
		grid_dirty_mark_full(wp->base.grid);
	wp->flags |= PANE_REDRAW;
	if (wp->window != NULL) {
		x0 = wp->xoff;
		y0 = wp->yoff;
		x1 = x0 + (int)wp->sx;
		y1 = y0 + (int)wp->sy;
		if (x0 < 0)
			x0 = 0;
		if (y0 < 0)
			y0 = 0;
		if (x1 > x0 && y1 > y0)
			redraw_damage_window(wp->window, x0, y0, x1 - x0,
			    y1 - y0);
	}
}

/* Handle the OSC 4 sequence for setting (multiple) palette entries. */
static void
input_osc_4_ex(struct input_ctx *ictx, const char *p,
    enum input_end_type end_type, int from_se)
{
	char			*copy, *s, *next = NULL;
	long			 idx;
	int			 c, bad = 0, redraw = 0;
	struct colour_palette	*palette = ictx->palette;

	copy = s = xstrdup(p);
	while (s != NULL && *s != '\0') {
		idx = strtol(s, &next, 10);
		if (*next++ != ';') {
			bad = 1;
			break;
		}
		if (idx < 0 || idx >= 256) {
			bad = 1;
			break;
		}

		s = strsep(&next, ";");
		if (strcmp(s, "?") == 0) {
			c = colour_palette_get(palette, idx|COLOUR_FLAG_256);
			if (c != -1) {
				input_osc_colour_reply(ictx, 1, 4, idx, c,
				    end_type);
				s = next;
				continue;
			}
			input_add_request_end(ictx, INPUT_REQUEST_PALETTE, idx,
			    end_type);
			s = next;
			continue;
		}
		if ((c = colour_parseX11(s)) == -1) {
			s = next;
			continue;
		}
		if (colour_palette_set(palette, idx, c))
			redraw = 1;
		s = next;
	}
	if (bad)
		log_debug("bad OSC 4: %s", p);
	if (redraw) {
		if (from_se)
			input_pane_fullredraw(ictx->wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
	free(copy);
}

static void
input_osc_4(struct input_ctx *ictx, const char *p)
{
	input_osc_4_ex(ictx, p, ictx->input_end, 0);
}

/* Handle the OSC 8 sequence for embedding hyperlinks. */
static void
input_osc_8(struct input_ctx *ictx, const char *p)
{
	struct hyperlinks	*hl = ictx->ctx.s->hyperlinks;
	struct grid_cell	*gc = &ictx->cell.cell;
	const char		*start, *end, *uri;
	char			*id = NULL;

	for (start = p; (end = strpbrk(start, ":;")) != NULL; start = end + 1) {
		if (end - start >= 4 && strncmp(start, "id=", 3) == 0) {
			if (id != NULL)
				goto bad;
			id = xstrndup(start + 3, end - start - 3);
		}

		/* The first ; is the end of parameters and start of the URI. */
		if (*end == ';')
			break;
	}
	if (end == NULL || *end != ';')
		goto bad;
	uri = end + 1;
	if (*uri == '\0') {
		gc->link = 0;
		free(id);
		return;
	}
	gc->link = hyperlinks_put(hl, uri, id);
	if (id == NULL)
		log_debug("hyperlink (anonymous) %s = %u", uri, gc->link);
	else
		log_debug("hyperlink (id=%s) %s = %u", id, uri, gc->link);
	free(id);
	return;

bad:
	log_debug("bad OSC 8 %s", p);
	free(id);
}

/* Helper to handle setting the progress bar and redrawing. */
static void
input_set_progress_bar(struct input_ctx *ictx, enum progress_bar_state state,
    int p)
{
	if (ictx->actor != NULL) {
		input_emit_se(ictx, SE_PROGRESS_SET,
		    p < 0 ? 0xFFFFFFFFU : (uint32_t)p, (int)state,
		    pane_worker_time, NULL, 0);
		return;
	}
	screen_set_progress_bar(ictx->ctx.s, state, p);
	if (ictx->wp != NULL) {
		server_redraw_window_borders(ictx->wp->window);
		server_status_window(ictx->wp->window);
	}
}

/* Handle the OSC 7 sequence for the working directory. */
static void
input_osc_7(struct input_ctx *ictx, const char *p)
{
	struct window_pane	*wp = ictx->wp;

	if (ictx->actor != NULL) {
		input_emit_se(ictx, SE_PATH_SET, 0, 0, pane_worker_time, p,
		    strlen(p));
		return;
	}
	if (wp != NULL && screen_set_path(ictx->ctx.s, p, 1)) {
		server_redraw_window_borders(wp->window);
		server_status_window(wp->window);
	}
}

/*
 * Handle the OSC 9;9 sequence for the working directory. This is a path, which
 * may be in double quotes, so make it a file:// URI as from OSC 7.
 */
/* Build a file:// URI from an OSC 9;9 path (pure, no ictx mutation). */
static char *
input_osc_9_9_build_uri(const char *p)
{
	char	 host[HOST_NAME_MAX + 1], *uri, *out;
	size_t	 len, size, i;
	u_char	 ch;

	if (gethostname(host, sizeof host) != 0)
		return (NULL);
	host[sizeof host - 1] = '\0';

	len = strlen(p);
	if (len >= 2 && p[0] == '"' && p[len - 1] == '"') {
		p++;
		len -= 2;
	}
	if (len == 0 || *p != '/')
		return (NULL);

	size = (sizeof "file://") + strlen(host) + len * 3;
	uri = xmalloc(size);
	out = uri + xsnprintf(uri, size, "file://%s", host);

	for (i = 0; i < len; i++) {
		ch = p[i];
		if ((ch < 0x80 && isalnum(ch)) || strchr("-._~/", ch) != NULL)
			*out++ = ch;
		else
			out += xsnprintf(out, 4, "%%%02X", ch);
	}
	*out = '\0';
	return (uri);
}

static void
input_osc_9_9(struct input_ctx *ictx, const char *p)
{
	char *uri;

	if (ictx->actor != NULL) {
		input_emit_se(ictx, SE_PATH_SET, 1, 0, pane_worker_time, p,
		    strlen(p));
		return;
	}
	uri = input_osc_9_9_build_uri(p);
	if (uri != NULL) {
		input_osc_7(ictx, uri);
		free(uri);
	}
}

/* Handle the OSC 9;4 sequence for progress bars and pass on OSC 9;9. */
static void
input_osc_9(struct input_ctx *ictx, const char *p)
{
	const char		*pb = p;
	enum progress_bar_state	 state;
	int			 progress = 0;

	if (pb[0] == '9' && pb[1] == ';') {
		input_osc_9_9(ictx, pb + 2);
		return;
	}
	if (*pb++ != '4')
		return;
	if (*pb == '\0' || (*pb == ';' && pb[1] == '\0'))
		return;

	if (*pb++ != ';')
		return;
	if (*pb < '0' || *pb > '4')
		goto bad;
	state = *pb++ - '0';

	if (*pb == '\0' || (*pb == ';' && pb[1] == '\0')) {
		input_set_progress_bar(ictx, state, -1);
		return;
	}

	if (*pb++ != ';')
		goto bad;
	while (*pb >= '0' && *pb <= '9') {
		if (progress > 100)
			goto bad;
		progress = progress * 10 + *pb++ - '0';
	}
	if (*pb != '\0' || progress < 0 || progress > 100)
		goto bad;
	input_set_progress_bar(ictx, state, progress);
	return;

bad:
	log_debug("bad OSC 9;4 %s", p);
}

/* Handle the OSC 10 sequence for setting and querying foreground colour. */
static void
input_osc_10_ex(struct input_ctx *ictx, const char *p,
    enum input_end_type end_type, int from_se)
{
	struct window_pane	*wp = ictx->wp;
	struct grid_cell	 defaults;
	int			 c;

	if (strcmp(p, "?") == 0) {
		if (wp == NULL)
			return;
		tty_default_colours(&defaults, wp, NULL);
		if (COLOUR_DEFAULT(defaults.fg))
			c = window_pane_get_fg(wp);
		else
			c = defaults.fg;
		input_osc_colour_reply(ictx, 1, 10, 0, c, end_type);
		return;
	}

	if ((c = colour_parseX11(p)) == -1) {
		log_debug("bad OSC 10: %s", p);
		return;
	}
	if (ictx->palette != NULL) {
		ictx->palette->fg = c;
		if (wp != NULL)
			wp->flags |= PANE_STYLECHANGED;
		if (from_se)
			input_pane_fullredraw(wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
}

static void
input_osc_10(struct input_ctx *ictx, const char *p)
{
	input_osc_10_ex(ictx, p, ictx->input_end, 0);
}

/* Handle the OSC 110 sequence for resetting foreground colour. */
static void
input_osc_110_ex(struct input_ctx *ictx, const char *p, int from_se)
{
	struct window_pane	*wp = ictx->wp;

	if (*p != '\0')
		return;
	if (ictx->palette != NULL) {
		ictx->palette->fg = 8;
		if (wp != NULL)
			wp->flags |= PANE_STYLECHANGED;
		if (from_se)
			input_pane_fullredraw(wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
}

static void
input_osc_110(struct input_ctx *ictx, const char *p)
{
	input_osc_110_ex(ictx, p, 0);
}

/* Handle the OSC 11 sequence for setting and querying background colour. */
static void
input_osc_11_ex(struct input_ctx *ictx, const char *p,
    enum input_end_type end_type, int from_se)
{
	struct window_pane	*wp = ictx->wp;
	int			 c;

	if (strcmp(p, "?") == 0) {
		if (wp == NULL)
			return;
		c = window_pane_get_bg(wp);
		input_osc_colour_reply(ictx, 1, 11, 0, c, end_type);
		return;
	}

	if ((c = colour_parseX11(p)) == -1) {
		log_debug("bad OSC 11: %s", p);
		return;
	}
	if (ictx->palette != NULL) {
		ictx->palette->bg = c;
		if (wp != NULL)
			wp->flags |= (PANE_STYLECHANGED|PANE_THEMECHANGED);
		if (from_se)
			input_pane_fullredraw(wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
}

static void
input_osc_11(struct input_ctx *ictx, const char *p)
{
	input_osc_11_ex(ictx, p, ictx->input_end, 0);
}

/* Handle the OSC 111 sequence for resetting background colour. */
static void
input_osc_111_ex(struct input_ctx *ictx, const char *p, int from_se)
{
	struct window_pane	*wp = ictx->wp;

	if (*p != '\0')
		return;
	if (ictx->palette != NULL) {
		ictx->palette->bg = 8;
		if (wp != NULL)
			wp->flags |= (PANE_STYLECHANGED|PANE_THEMECHANGED);
		if (from_se)
			input_pane_fullredraw(wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
}

static void
input_osc_111(struct input_ctx *ictx, const char *p)
{
	input_osc_111_ex(ictx, p, 0);
}

/* Handle the OSC 12 sequence for setting and querying cursor colour. */
static void
input_osc_12(struct input_ctx *ictx, const char *p)
{
	struct window_pane	*wp = ictx->wp;
	int			 c;

	if (strcmp(p, "?") == 0) {
		if (ictx->actor != NULL || wp != NULL) {
			c = ictx->ctx.s->ccolour;
			if (c == -1)
				c = ictx->ctx.s->default_ccolour;
			input_osc_colour_reply(ictx, 1, 12, 0, c,
			    ictx->input_end);
		}
		return;
	}

	if ((c = colour_parseX11(p)) == -1) {
		log_debug("bad OSC 12: %s", p);
		return;
	}
	screen_set_cursor_colour(ictx->ctx.s, c);
}

/* Handle the OSC 112 sequence for resetting cursor colour. */
static void
input_osc_112(struct input_ctx *ictx, const char *p)
{
	if (*p == '\0') /* no arguments allowed */
		screen_set_cursor_colour(ictx->ctx.s, -1);
}

/* Parse the OSC 133 D exit status. */
static int
input_osc_133_exit_status(const char *p)
{
	const char	*end, *errstr;
	char		*copy;
	long long	 status;

	if (p[1] != ';' || p[2] == '\0' || strchr(p + 2, '=') == p + 2)
		return (-1);
	end = strchr(p + 2, ';');
	if (end == p + 2)
		return (-1);
	if (end == NULL)
		copy = xstrdup(p + 2);
	else
		copy = xstrndup(p + 2, end - (p + 2));
	if (strchr(copy, '=') != NULL) {
		free(copy);
		return (-1);
	}
	status = strtonum(copy, 0, 255, &errstr);
	free(copy);
	if (errstr != NULL)
		return (255);
	return (status);
}

/* Parse and clean the URL-encoded command line from OSC 133 C. */
static char *
input_osc_133_command_line(const char *p)
{
	const char	*end;
	char		 line[16385], h[3] = { 0 };
	size_t		 size = 0;
	u_char		 ch;

	if (p[1] != ';')
		return (NULL);
	p += 2;
	for (;;) {
		end = strchr(p, ';');
		if (end == NULL)
			end = p + strlen(p);
		if (end - p >= 12 && strncmp(p, "cmdline_url=", 12) == 0)
			break;
		if (*end == '\0')
			return (NULL);
		p = end + 1;
	}
	p += 12;
	while (p < end) {
		if (size == sizeof line - 1)
			return (NULL);
		ch = *p++;
		if (ch == '%') {
			if (end - p < 2 ||
			    !isxdigit((u_char)p[0]) ||
			    !isxdigit((u_char)p[1]))
				return (NULL);
			h[0] = p[0];
			h[1] = p[1];

			ch = strtoul(h, NULL, 16);
			if (ch == '\0')
				return (NULL);
			p += 2;
		}
		line[size++] = ch;
	}
	line[size] = '\0';
	return (clean_name(line, 1));
}

/* Fire an OSC 133 command event. */
static void
input_fire_command_event(struct window_pane *wp, const char *name)
{
	struct event_payload	*ep;
	struct cmd_find_state	 fs;
	time_t			 tstart = wp->cmd_start_time, end;
	time_t			 tend = wp->cmd_end_time;

	ep = event_payload_create();
	cmd_find_from_pane(&fs, wp, 0);
	event_payload_set_target(ep, &fs);
	if (fs.s != NULL)
		event_payload_set_session(ep, "session", fs.s);
	if (fs.wl != NULL)
		event_payload_set_int(ep, "window_index", fs.wl->idx);
	event_payload_set_window(ep, "window", wp->window);
	event_payload_set_pane(ep, "pane", wp);

	if (wp->cmd_line != NULL)
		event_payload_set_string(ep, "command_line", "%s", wp->cmd_line);
	if (wp->cmd_status != -1)
		event_payload_set_int(ep, "command_status", wp->cmd_status);
	if (tstart != 0)
		event_payload_set_time(ep, "command_start_time", tstart);
	if (tend != 0)
		event_payload_set_time(ep, "command_end_time", tend);

	if (tstart != 0) {
		if (wp->flags & PANE_CMDRUNNING)
			end = time(NULL);
		else
			end = tend;
		if (end < tstart)
			end = tstart;
		end -= tstart;
		event_payload_set_uint(ep, "command_duration", end);
	}

	events_fire(name, ep);
}

/* Record the first primary or secondary prompt marker on a line. */
static void
input_osc_133_mark_prompt(struct grid_line *gl, u_int col, const char *p)
{
	const char	*cp;

	if (gl == NULL)
		return;
	if (gl->flags & (GRID_LINE_START_PROMPT|GRID_LINE_SECOND_PROMPT))
		return;

	while ((cp = strstr(p, ";k=")) != NULL) {
		p = cp + 3;
		if (*p != 's' && *p != 'c')
			continue;
		if (p[1] == '\0' || p[1] == ';') {
			gl->flags |= GRID_LINE_SECOND_PROMPT;
			break;
		}
	}
	if (cp == NULL)
		gl->flags |= GRID_LINE_START_PROMPT;
	gl->osc133_data.prompt_col = col;
}

/* Handle the OSC 133 sequence. */
static void
input_osc_133(struct input_ctx *ictx, const char *p)
{
	struct window_pane	*wp = ictx->wp;
	struct screen		*s = ictx->ctx.s;
	struct grid		*gd = s->grid;
	u_int			 line = s->cy + gd->hsize;
	struct grid_line	*gl = NULL;
	int			 status;

	if (line < gd->hsize + gd->sy)
		gl = grid_edit_line_record(gd, line);

	switch (*p) {
	case 'A':
	case 'N':
		input_osc_133_mark_prompt(gl, s->cx, p);
		if (ictx->actor != NULL) {
			input_emit_se(ictx, SE_OSC133_PROMPT,
			    *p == 'A' ? 3U : 1U, 0, pane_worker_time, NULL, 0);
		} else if (wp != NULL) {
			if (*p == 'A' && wp->program_state != NULL) {
				window_pane_clear_program_status(wp, 0);
				server_status_window(wp->window);
				server_redraw_window_borders(wp->window);
			}
			wp->last_prompt_time = time(NULL);
			events_fire_pane("pane-shell-prompt", wp);
		}
		break;
	case 'P':
		input_osc_133_mark_prompt(gl, s->cx, p);
		break;
	case 'B':
	case 'I':
		if (gl != NULL && (~gl->flags & GRID_LINE_START_COMMAND)) {
			gl->flags |= GRID_LINE_START_COMMAND;
			gl->osc133_data.cmd_col = s->cx;
		}
		break;
	case 'C':
		if (gl != NULL && (~gl->flags & GRID_LINE_START_OUTPUT)) {
			gl->flags |= GRID_LINE_START_OUTPUT;
			gl->osc133_data.out_start_col = s->cx;
		}
		if (ictx->actor != NULL) {
			input_emit_se(ictx, SE_OSC133_CMD_START, 0, 0,
			    pane_worker_time, p, strlen(p));
		} else if (wp != NULL) {
			free(wp->cmd_line);
			wp->cmd_line = input_osc_133_command_line(p);
			wp->cmd_start_time = time(NULL);
			wp->cmd_end_time = 0;
			wp->flags |= PANE_CMDRUNNING;
			wp->cmd_status = -1;
			input_fire_command_event(wp, "pane-command-started");
		}
		break;
	case 'D':
		status = input_osc_133_exit_status(p);
		if (ictx->actor != NULL) {
			input_emit_se(ictx, SE_OSC133_CMD_END, 0, status,
			    pane_worker_time, NULL, 0);
		} else if (wp != NULL) {
			wp->cmd_end_time = time(NULL);
			wp->flags &= ~PANE_CMDRUNNING;
			wp->cmd_status = (status != -1 ? status : 0);
			input_fire_command_event(wp, "pane-command-finished");
		}
		if (gl != NULL) {
			gl->flags |= GRID_LINE_END_OUTPUT;
			if (status != -1)
				gl->flags |= GRID_LINE_END_OUTPUT_STATUS;
			else
				gl->flags &= ~GRID_LINE_END_OUTPUT_STATUS;
			gl->osc133_data.out_end_col = s->cx;
			gl->osc133_data.exit_status = (status != -1 ? status : 0);
		}
		break;
	}
}

/* Handle OSC 52 reply. */
static void
input_osc_52_reply(struct input_ctx *ictx, char clip,
    enum input_end_type end_type)
{
	struct bufferevent	*ev = input_get_event(ictx);
	struct paste_buffer	*pb;
	int			 state;
	const char		*buf;
	size_t			 len;

	state = options_get_number(global_options, "get-clipboard");
	if (state == 0)
		return;
	if (state == 1) {
		if ((pb = paste_get_top(NULL)) == NULL)
			return;
		buf = paste_buffer_data(pb, &len);
		if (end_type == INPUT_END_BEL)
			input_reply_clipboard(ev, buf, len, "\007", clip);
		else
			input_reply_clipboard(ev, buf, len, "\033\\", clip);
		return;
	}
	input_add_request_end(ictx, INPUT_REQUEST_CLIPBOARD, end_type,
	    end_type);
}

/*
 * Parse and decode OSC 52 clipboard data. Returns 0 on failure or if handled
 * as a query. On success, returns 1 and sets *out, *outlen, and *flags (caller
 * must free *out).
 */
static int
input_osc_52_parse(struct input_ctx *ictx, const char *p, u_char **out,
    int *outlen, char *clip, enum input_end_type end_type)
{
	const char	*end;
	size_t		 len;
	const char	*allow = "cpqs01234567";
	u_int		 i, j = 0;

	if (options_get_number(global_options, "set-clipboard") != 2)
		return (0);

	if ((end = strchr(p, ';')) == NULL)
		return (0);
	end++;
	if (*end == '\0')
		return (0);
	log_debug("%s: %s", __func__, end);

	for (i = 0; p + i != end; i++) {
		if (strchr(allow, p[i]) != NULL && strchr(clip, p[i]) == NULL)
			clip[j++] = p[i];
	}
	log_debug("%s: %.*s %s", __func__, (int)(end - p - 1), p, clip);

	if (strcmp(end, "?") == 0) {
		input_osc_52_reply(ictx, *clip, end_type);
		return (0);
	}

	len = ((strlen(end) + 3) / 4) * 3;
	if (len == 0)
		return (0);

	*out = xmalloc(len);
	if ((*outlen = b64_pton(end, *out, len)) == -1) {
		free(*out);
		*out = NULL;
		return (0);
	}

	return (1);
}

/* Handle the OSC 52 sequence for setting the clipboard. */
static void
input_osc_52_end(struct input_ctx *ictx, const char *p,
    enum input_end_type end_type)
{
	struct window_pane	*wp = ictx->wp;
	struct screen_write_ctx	 ctx;
	u_char			*out;
	int			 outlen;
	char			 clip[sizeof "cpqs01234567"] = "";

	if (!input_osc_52_parse(ictx, p, &out, &outlen, clip, end_type))
		return;

	if (wp == NULL) {
		free(out);
		return;
	} else {
		screen_write_start_pane(&ctx, wp, NULL);
		screen_write_setselection(&ctx, clip, out, outlen);
		screen_write_stop(&ctx);
		events_fire_pane("pane-set-clipboard", wp);
		paste_add(NULL, out, outlen);
	}
}

static void
input_osc_52(struct input_ctx *ictx, const char *p)
{
	input_osc_52_end(ictx, p, ictx->input_end);
}

/* Handle the OSC 104 sequence for unsetting (multiple) palette entries. */
static void
input_osc_104_ex(struct input_ctx *ictx, const char *p, int from_se)
{
	char	*copy, *s;
	long	 idx;
	int	 bad = 0, redraw = 0;

	if (*p == '\0') {
		colour_palette_clear(ictx->palette);
		if (from_se)
			input_pane_fullredraw(ictx->wp);
		else
			screen_write_fullredraw(&ictx->ctx);
		return;
	}

	copy = s = xstrdup(p);
	while (*s != '\0') {
		idx = strtol(s, &s, 10);
		if (*s != '\0' && *s != ';') {
			bad = 1;
			break;
		}
		if (idx < 0 || idx >= 256) {
			bad = 1;
			break;
		}
		if (colour_palette_set(ictx->palette, idx, -1))
			redraw = 1;
		if (*s == ';')
			s++;
	}
	if (bad)
		log_debug("bad OSC 104: %s", p);
	if (redraw) {
		if (from_se)
			input_pane_fullredraw(ictx->wp);
		else
			screen_write_fullredraw(&ictx->ctx);
	}
	free(copy);
}

static void
input_osc_104(struct input_ctx *ictx, const char *p)
{
	input_osc_104_ex(ictx, p, 0);
}

/* Send a clipboard reply. */
void
input_reply_clipboard(struct bufferevent *bev, const char *buf, size_t len,
    const char *end, char clip)
{
	char	*out = NULL;
	int	 outlen = 0;

	if (bev == NULL)
		return;

	if (buf != NULL && len != 0) {
		if (len >= ((size_t)INT_MAX * 3 / 4) - 1)
			return;
		outlen = 4 * ((len + 2) / 3) + 1;
		out = xmalloc(outlen);
		if ((outlen = b64_ntop(buf, len, out, outlen)) == -1) {
			free(out);
			return;
		}
	}

	bufferevent_write(bev, "\033]52;", 5);
	if (clip != 0)
		bufferevent_write(bev, &clip, 1);
	bufferevent_write(bev, ";", 1);
	if (outlen != 0)
		bufferevent_write(bev, out, outlen);
	bufferevent_write(bev, end, strlen(end));
	free(out);
}

/* Set input buffer size. */
void
input_set_buffer_size(size_t buffer_size)
{
	log_debug("%s: %lu -> %lu", __func__,
	    __atomic_load_n(&input_buffer_size, __ATOMIC_RELAXED), buffer_size);
	__atomic_store_n(&input_buffer_size, buffer_size, __ATOMIC_RELAXED);
}

/* Apply an ordered asynchronous side effect from PaneActor on Main. */
void
input_actor_apply_se(struct window_pane *wp, const struct pane_side_effect *se)
{
	const char		*s = se->payload != NULL ?
				     (const char *)se->payload :
				     (const char *)se->inline_buf;
	struct input_ctx	*ictx = wp != NULL ? wp->ictx : NULL;
	struct window		*w = wp != NULL ? wp->window : NULL;
	struct options_entry	*o;

	if (wp == NULL)
		return;

	switch (se->type) {
	case SE_BELL:
		events_fire_pane("pane-bell", wp);
		if (w != NULL)
			alerts_queue(w, WINDOW_BELL);
		break;
	case SE_TITLE_SET:
		if (options_get_number(wp->options, "allow-set-title") &&
		    screen_set_title(&wp->base, s, 1)) {
			input_fire_pane_title_changed(wp, s);
			if (w != NULL) {
				server_redraw_window_borders(w);
				server_status_window(w);
			}
		}
		break;
	case SE_TITLE_PUSH:
		screen_push_title(&wp->base);
		break;
	case SE_TITLE_POP:
		screen_pop_title(&wp->base);
		input_fire_pane_title_changed(wp, wp->base.title);
		if (w != NULL) {
			server_redraw_window_borders(w);
			server_status_window(w);
		}
		break;
	case SE_PATH_SET:
		if (se->flags == 1) {
			char *uri = input_osc_9_9_build_uri(s);
			if (uri != NULL) {
				if (screen_set_path(&wp->base, uri, 1) &&
				    w != NULL) {
					server_redraw_window_borders(w);
					server_status_window(w);
				}
				free(uri);
			}
		} else if (screen_set_path(&wp->base, s, 1) && w != NULL) {
			server_redraw_window_borders(w);
			server_status_window(w);
		}
		break;
	case SE_PROGRESS_SET:
		screen_set_progress_bar(&wp->base,
		    (enum progress_bar_state)se->status,
		    se->flags == 0xFFFFFFFFU ? -1 : (int)se->flags);
		if (w != NULL) {
			server_redraw_window_borders(w);
			server_status_window(w);
		}
		break;
	case SE_PROGRAM_STATUS:
		input_program_status(wp, s);
		break;
	case SE_OSC133_PROMPT:
		if ((se->flags & 2) && wp->program_state != NULL) {
			window_pane_clear_program_status(wp, 0);
			if (w != NULL) {
				server_status_window(w);
				server_redraw_window_borders(w);
			}
		}
		wp->last_prompt_time = se->ts != 0 ? se->ts : time(NULL);
		events_fire_pane("pane-shell-prompt", wp);
		break;
	case SE_OSC133_CMD_START:
		free(wp->cmd_line);
		wp->cmd_line = input_osc_133_command_line(s);
		wp->cmd_start_time = se->ts != 0 ? se->ts : time(NULL);
		wp->cmd_end_time = 0;
		wp->flags |= PANE_CMDRUNNING;
		wp->cmd_status = -1;
		input_fire_command_event(wp, "pane-command-started");
		break;
	case SE_OSC133_CMD_END:
		wp->cmd_end_time = se->ts != 0 ? se->ts : time(NULL);
		wp->flags &= ~PANE_CMDRUNNING;
		wp->cmd_status = (se->status != -1 ? se->status : 0);
		input_fire_command_event(wp, "pane-command-finished");
		break;
	case SE_WINDOW_RENAME:
		if (w == NULL || !options_get_number(wp->options, "allow-rename"))
			break;
		if (!utf8_isvalid(s))
			break;
		if (se->len == 0) {
			o = options_get_only(w->options, "automatic-rename");
			if (o != NULL)
				options_remove_or_default(o, NULL, NULL);
			if (!options_get_number(w->options, "automatic-rename"))
				window_set_name(w, "", 1);
		} else {
			options_set_number(w->options, "automatic-rename", 0);
			window_set_name(w, s, 1);
		}
		server_redraw_window_borders(w);
		server_status_window(w);
		break;
	case SE_THEME_MODE:
		if (se->flags != 0)
			wp->last_theme = window_pane_get_theme(wp);
		wp->flags &= ~PANE_THEMECHANGED;
		break;
	case SE_DSR_THEME:
		wp->last_theme = window_pane_get_theme(wp);
		wp->flags &= ~PANE_THEMECHANGED;
		if (wp->event != NULL) {
			if (wp->last_theme == THEME_DARK) {
				log_debug("%s: %%%u dark theme", __func__,
				    wp->id);
				bufferevent_write(wp->event, "\033[?997;1n", 9);
			} else if (wp->last_theme == THEME_LIGHT) {
				log_debug("%s: %%%u light theme", __func__,
				    wp->id);
				bufferevent_write(wp->event, "\033[?997;2n", 9);
			} else {
				log_debug("%s: %%%u unknown theme", __func__,
				    wp->id);
			}
		}
		break;
	case SE_PTY_REPLY:
		if (ictx != NULL && se->len != 0) {
			/* Main exclusively owns ictx->requests and wp->event. */
			if (se->flags != 0 && !TAILQ_EMPTY(&ictx->requests)) {
				struct input_request *ir;

				ir = input_make_request(ictx,
				    INPUT_REQUEST_QUEUE);
				ir->data = xstrndup(s, se->len);
			} else if (wp->event != NULL) {
				bufferevent_write(wp->event, s, se->len);
			}
		}
		break;
	case SE_RIS:
		if (wp->program_state != NULL) {
			window_pane_clear_program_status(wp, 1);
			if (w != NULL) {
				server_status_window(w);
				server_redraw_window_borders(w);
			}
		}
		colour_palette_clear(&wp->palette);
		wp->flags |= PANE_STYLECHANGED | PANE_THEMECHANGED;
		input_pane_fullredraw(wp);
		break;
	case SE_DCS_PASSTHROUGH: {
		long long ap = options_get_number(wp->options,
		    "allow-passthrough");
		if (ap != 0) {
			struct screen_write_ctx sctx;

			if (TAILQ_EMPTY(&wp->modes))
				screen_write_start_pane(&sctx, wp, &wp->base);
			else
				screen_write_start(&sctx, &wp->base);
			screen_write_rawstring(&sctx,
			    (u_char *)(uintptr_t)s, (u_int)se->len, ap == 2);
			screen_write_stop(&sctx);
		}
		break;
	}
	case SE_OSC52_CLIPBOARD:
		if (ictx != NULL)
			input_osc_52_end(ictx, s,
			    (enum input_end_type)se->flags);
		break;
	case SE_OSC_PALETTE: {
		enum input_end_type end_type = (enum input_end_type)se->flags;

		if (ictx == NULL)
			break;
		switch (se->status) {
		case 4:
			input_osc_4_ex(ictx, s, end_type, 1);
			break;
		case 10:
			input_osc_10_ex(ictx, s, end_type, 1);
			break;
		case 11:
			input_osc_11_ex(ictx, s, end_type, 1);
			break;
		case 104:
			input_osc_104_ex(ictx, s, 1);
			break;
		case 110:
			input_osc_110_ex(ictx, s, 1);
			break;
		case 111:
			input_osc_111_ex(ictx, s, 1);
			break;
		}
		break;
	}
	case SE_ALT_LAYOUT:
	case SE_PIPE_DATA:
	case SE_EOF:
		break;
	}
}

/* Request timer. Remove any requests that are too old. */
static void
input_request_timer_callback(__unused int fd, __unused short events, void *arg)
{
	struct input_ctx	*ictx = arg;
	struct input_request	*ir, *ir1;
	uint64_t		 t = get_timer();

	TAILQ_FOREACH_SAFE(ir, &ictx->requests, entry, ir1) {
		if (ir->t >= t - INPUT_REQUEST_TIMEOUT)
			continue;
		if (ir->type == INPUT_REQUEST_QUEUE)
			input_send_reply(ir->ictx, ir->data);
		input_free_request(ir);
	}
	if (ictx->request_count != 0)
		input_start_request_timer(ictx);
}

/* Start the request timer. */
static void
input_start_request_timer(struct input_ctx *ictx)
{
	struct timeval	tv = { .tv_sec = 0, .tv_usec = 100000 };

	event_add(&ictx->request_timer, &tv);
}

/* Create a request. */
static struct input_request *
input_make_request(struct input_ctx *ictx, enum input_request_type type)
{
	struct input_request	*ir;

	ir = xcalloc (1, sizeof *ir);
	ir->type = type;
	ir->ictx = ictx;
	ir->t = get_timer();

	if (++ictx->request_count == 1)
		input_start_request_timer(ictx);
	TAILQ_INSERT_TAIL(&ictx->requests, ir, entry);

	return (ir);
}

/* Free a request. */
static void
input_free_request(struct input_request *ir)
{
	struct input_ctx	*ictx = ir->ictx;

	if (ir->c != NULL)
		TAILQ_REMOVE(&ir->c->input_requests, ir, centry);

	ictx->request_count--;
	TAILQ_REMOVE(&ictx->requests, ir, entry);

	free(ir->data);
	free(ir);
}

/* Add a request. */
static int
input_add_request_end(struct input_ctx *ictx, enum input_request_type type,
    int idx, enum input_end_type end_type)
{
	struct window_pane	*wp = ictx->wp;
	struct window		*w;
	struct client		*c = NULL, *loop;
	struct input_request	*ir;
	char			 s[64];

	if (wp == NULL)
		return (-1);
	w = wp->window;

	TAILQ_FOREACH(loop, &clients, entry) {
		if (loop->flags & CLIENT_UNATTACHEDFLAGS)
			continue;
		if (loop->session == NULL || !session_has(loop->session, w))
			continue;
		if (~loop->tty.flags & TTY_STARTED)
			continue;
		if (c == NULL)
			c = loop;
		else if (timercmp(&loop->activity_time, &c->activity_time, >))
			c = loop;
	}
	if (c == NULL)
		return (-1);

	ir = input_make_request(ictx, type);
	ir->c = c;
	ir->idx = idx;
	ir->end = end_type;
	TAILQ_INSERT_TAIL(&c->input_requests, ir, centry);

	switch (type) {
	case INPUT_REQUEST_PALETTE:
		xsnprintf(s, sizeof s, "\033]4;%d;?\033\\", idx);
		tty_puts(&c->tty, s);
		break;
	case INPUT_REQUEST_CLIPBOARD:
		tty_putcode_ss(&c->tty, TTYC_MS, "", "?");
		break;
	case INPUT_REQUEST_QUEUE:
		break;
	}

	return (0);
}

/* Handle a palette reply. */
static void
input_request_palette_reply(struct input_request *ir, void *data)
{
	struct input_request_palette_data	*pd = data;

	input_osc_colour_reply(ir->ictx, 0, 4, pd->idx, pd->c, ir->end);
}

/* Handle a clipboard reply. */
static void
input_request_clipboard_reply(struct input_request *ir, void *data)
{
	struct input_ctx			*ictx = ir->ictx;
	struct bufferevent			*ev = input_get_event(ictx);
	struct input_request_clipboard_data	*cd = data;
	int					 state;
	char					*copy;

	state = options_get_number(global_options, "get-clipboard");
	if (state == 0 || state == 1)
		return;
	if (state == 3 && cd->len != 0) {
		copy = xmalloc(cd->len);
		memcpy(copy, cd->buf, cd->len);
		paste_add(NULL, copy, cd->len);
	}

	if (ir->idx == INPUT_END_BEL)
		input_reply_clipboard(ev, cd->buf, cd->len, "\007", cd->clip);
	else
		input_reply_clipboard(ev, cd->buf, cd->len, "\033\\", cd->clip);
}

/* Handle a reply to a request. */
void
input_request_reply(struct client *c, enum input_request_type type, void *data)
{
	struct input_request			*ir, *ir1, *found = NULL;
	struct input_request_palette_data	*pd = data;
	int					 complete = 0;

	TAILQ_FOREACH_SAFE(ir, &c->input_requests, centry, ir1) {
		if (ir->type != type) {
			input_free_request(ir);
			continue;
		}
		if (type == INPUT_REQUEST_PALETTE) {
			if (pd->idx != ir->idx) {
				input_free_request(ir);
				continue;
			}
			found = ir;
			break;
		}
		if (type == INPUT_REQUEST_CLIPBOARD) {
			found = ir;
			break;
		}
	}
	if (found == NULL)
		return;

	TAILQ_FOREACH_SAFE(ir, &found->ictx->requests, entry, ir1) {
		if (complete && ir->type != INPUT_REQUEST_QUEUE)
			break;
		if (ir->type == INPUT_REQUEST_QUEUE)
			input_send_reply(ir->ictx, ir->data);
		else if (ir == found) {
			if (ir->type == INPUT_REQUEST_PALETTE)
				input_request_palette_reply(ir, data);
			else if (ir->type == INPUT_REQUEST_CLIPBOARD)
				input_request_clipboard_reply(ir, data);
			complete = 1;
		}
		input_free_request(ir);
	}
}

/* Cancel pending requests for client. */
void
input_cancel_requests(struct client *c)
{
	struct input_request	*ir, *ir1;

	TAILQ_FOREACH_SAFE(ir, &c->input_requests, centry, ir1)
		input_free_request(ir);
}

/* Report current theme. */
static void
input_report_current_theme(struct input_ctx *ictx)
{
	struct window_pane	*wp = ictx->wp;

	if (wp != NULL) {
		wp->last_theme = window_pane_get_theme(wp);
		wp->flags &= ~PANE_THEMECHANGED;

		switch (wp->last_theme) {
		case THEME_DARK:
			log_debug("%s: %%%u dark theme", __func__, wp->id);
			input_reply(ictx, 0, "\033[?997;1n");
			break;
		case THEME_LIGHT:
			log_debug("%s: %%%u light theme", __func__, wp->id);
			input_reply(ictx, 0, "\033[?997;2n");
			break;
		case THEME_UNKNOWN:
			log_debug("%s: %%%u unknown theme", __func__, wp->id);
			break;
		}
	}
}

/*
 * Firewall 2: Stable logical state IDs and exact checkpoint encode/decode
 * for struct input_ctx (preserves pen, saved state, and mid-sequence buffers).
 */
static struct input_state *const input_ckpt_states[] = {
	&input_state_ground,
	&input_state_esc_enter,
	&input_state_esc_intermediate,
	&input_state_csi_enter,
	&input_state_csi_parameter,
	&input_state_csi_intermediate,
	&input_state_csi_ignore,
	&input_state_dcs_enter,
	&input_state_dcs_parameter,
	&input_state_dcs_intermediate,
	&input_state_dcs_handler,
	&input_state_dcs_escape,
	&input_state_dcs_ignore,
	&input_state_osc_string,
	&input_state_apc_string,
	&input_state_rename_string,
	&input_state_consume_st
};

static uint8_t
input_state_to_id(const struct input_state *st)
{
	size_t	i;

	for (i = 0; i < nitems(input_ckpt_states); i++) {
		if (st == input_ckpt_states[i])
			return ((uint8_t)i);
	}
	return (0);
}

struct inpt_buf {
	u_char	*data;
	size_t	 len;
	size_t	 cap;
};

static void
inpt_buf_put(struct inpt_buf *b, const void *src, size_t n)
{
	if (n == 0)
		return;
	if (b->len + n > b->cap) {
		size_t	ncap = b->cap == 0 ? 256 : b->cap;

		while (ncap < b->len + n)
			ncap *= 2;
		b->data = xrealloc(b->data, ncap);
		b->cap = ncap;
	}
	memcpy(b->data + b->len, src, n);
	b->len += n;
}

static void
inpt_put_u8(struct inpt_buf *b, uint8_t v)
{
	inpt_buf_put(b, &v, 1);
}

static void
inpt_put_u16(struct inpt_buf *b, uint16_t v)
{
	u_char	t[2];

	t[0] = (u_char)(v & 0xff);
	t[1] = (u_char)((v >> 8) & 0xff);
	inpt_buf_put(b, t, 2);
}

static void
inpt_put_u32(struct inpt_buf *b, uint32_t v)
{
	u_char	t[4];

	t[0] = (u_char)(v & 0xff);
	t[1] = (u_char)((v >> 8) & 0xff);
	t[2] = (u_char)((v >> 16) & 0xff);
	t[3] = (u_char)((v >> 24) & 0xff);
	inpt_buf_put(b, t, 4);
}

static void
inpt_put_str(struct inpt_buf *b, const char *s)
{
	uint32_t	n;

	if (s == NULL)
		s = "";
	n = (uint32_t)strlen(s);
	inpt_put_u32(b, n);
	inpt_buf_put(b, s, n);
}

static void
inpt_put_utf8(struct inpt_buf *b, const struct utf8_data *ud)
{
	uint8_t	sz = ud->size > UTF8_SIZE ? UTF8_SIZE : ud->size;
	uint8_t	hv = ud->have > UTF8_SIZE ? UTF8_SIZE : ud->have;
	uint8_t	store = sz > hv ? sz : hv;

	inpt_put_u8(b, hv);
	inpt_put_u8(b, sz);
	inpt_put_u8(b, ud->width);
	inpt_put_u8(b, store);
	inpt_buf_put(b, ud->data, store);
}

static void
inpt_put_icell(struct inpt_buf *b, const struct input_cell *ic,
    struct hyperlinks *hl)
{
	const char	*id = NULL, *uri = NULL;
	int		 has_link = 0;

	inpt_put_utf8(b, &ic->cell.data);
	inpt_put_u16(b, ic->cell.attr);
	inpt_put_u8(b, ic->cell.flags);
	inpt_put_u32(b, (uint32_t)ic->cell.fg);
	inpt_put_u32(b, (uint32_t)ic->cell.bg);
	inpt_put_u32(b, (uint32_t)ic->cell.us);
	if (ic->cell.link != 0 && hl != NULL &&
	    hyperlinks_get_entry(hl, ic->cell.link, &id, &uri))
		has_link = 1;
	inpt_put_u8(b, has_link ? 1 : 0);
	if (has_link) {
		inpt_put_str(b, id);
		inpt_put_str(b, uri);
	}
	inpt_put_u32(b, (uint32_t)ic->set);
	inpt_put_u32(b, (uint32_t)ic->g0set);
	inpt_put_u32(b, (uint32_t)ic->g1set);
}

void
input_export_queued_replies(struct input_ctx *ictx, u_char **buf, size_t *len)
{
	struct input_request	*ir;
	size_t			 rlen;

	if (ictx == NULL)
		return;
	TAILQ_FOREACH(ir, &ictx->requests, entry) {
		if (ir->type != INPUT_REQUEST_QUEUE || ir->data == NULL)
			continue;
		rlen = strlen(ir->data);
		if (rlen == 0)
			continue;
		*buf = xrealloc(*buf, *len + rlen);
		memcpy(*buf + *len, ir->data, rlen);
		*len += rlen;
	}
}

int
input_checkpoint_encode(struct input_ctx *ictx, u_char **out, size_t *outlen)
{
	struct inpt_buf		 b;
	struct hyperlinks	*hl = NULL;
	size_t			 sg_len, ilen, plen, inlen;

	*out = NULL;
	*outlen = 0;
	if (ictx == NULL)
		return (0);
	if (ictx->wp != NULL)
		hl = ictx->wp->base.hyperlinks;

	ilen = ictx->interm_len;
	if (ilen >= sizeof ictx->interm_buf)
		return (-1);
	plen = ictx->param_len;
	if (plen >= sizeof ictx->param_buf)
		return (-1);
	if (ictx->state == &input_state_ground)
		inlen = 0;
	else {
		inlen = ictx->input_len;
		if (inlen >= ictx->input_space)
			return (-1);
	}

	memset(&b, 0, sizeof b);
	inpt_put_u8(&b, 1); /* blob schema version */
	inpt_put_u8(&b, input_state_to_id(ictx->state));
	inpt_put_u32(&b, (uint32_t)ictx->flags);
	inpt_put_u32(&b, (uint32_t)ictx->ch);

	inpt_put_icell(&b, &ictx->cell, hl);
	inpt_put_icell(&b, &ictx->old_cell, hl);
	inpt_put_u32(&b, ictx->old_cx);
	inpt_put_u32(&b, ictx->old_cy);
	inpt_put_u32(&b, (uint32_t)ictx->old_mode);

	inpt_put_u8(&b, (uint8_t)ilen);
	inpt_buf_put(&b, ictx->interm_buf, ilen);

	inpt_put_u8(&b, (uint8_t)plen);
	inpt_buf_put(&b, ictx->param_buf, plen);

	inpt_put_u32(&b, (uint32_t)inlen);
	inpt_buf_put(&b, ictx->input_buf, inlen);
	inpt_put_u8(&b, (uint8_t)ictx->input_end);

	inpt_put_utf8(&b, &ictx->utf8data);
	inpt_put_u8(&b, ictx->utf8started ? 1 : 0);
	inpt_put_utf8(&b, &ictx->last);

	sg_len = ictx->since_ground != NULL ?
	    EVBUFFER_LENGTH(ictx->since_ground) : 0;
	inpt_put_u32(&b, (uint32_t)sg_len);
	if (sg_len != 0)
		inpt_buf_put(&b, EVBUFFER_DATA(ictx->since_ground), sg_len);
	inpt_put_u8(&b, ictx->since_ground_pending ? 1 : 0);
	inpt_put_u8(&b, 0); /* V1 wire slot (formerly worker_prompt_seen) */
	inpt_put_u32(&b, (uint32_t)(ictx->input_space > CKPT_MAX_BLOB ?
	    CKPT_MAX_BLOB : ictx->input_space));
	{
		uint32_t	rem_ms = 0;

		if (ictx->ground_timer_armed) {
			uint64_t	now = get_timer();

			if (ictx->ground_timer_deadline > now) {
				uint64_t	d = ictx->ground_timer_deadline -
						    now;

				rem_ms = d > 5000 ? 5000 : (uint32_t)d;
			} else
				rem_ms = 1;
		}
		inpt_put_u32(&b, rem_ms);
	}

	*out = b.data;
	*outlen = b.len;
	return (0);
}

void
input_checkpoint_links(const struct input_ctx *ictx, u_int *cell_link,
    u_int *old_cell_link)
{
	if (cell_link != NULL)
		*cell_link = ictx != NULL ? ictx->cell.cell.link : 0;
	if (old_cell_link != NULL)
		*old_cell_link = ictx != NULL ? ictx->old_cell.cell.link : 0;
}

struct inpt_rd {
	const u_char	*p;
	size_t		 left;
};

static int
inpt_get_bytes(struct inpt_rd *r, void *dst, size_t n)
{
	if (n > r->left)
		return (-1);
	if (n != 0) {
		memcpy(dst, r->p, n);
		r->p += n;
		r->left -= n;
	}
	return (0);
}

static int
inpt_get_u8(struct inpt_rd *r, uint8_t *v)
{
	return (inpt_get_bytes(r, v, 1));
}

static int
inpt_get_u16(struct inpt_rd *r, uint16_t *v)
{
	u_char	t[2];

	if (inpt_get_bytes(r, t, 2) != 0)
		return (-1);
	*v = (uint16_t)t[0] | ((uint16_t)t[1] << 8);
	return (0);
}

static int
inpt_get_u32(struct inpt_rd *r, uint32_t *v)
{
	u_char	t[4];

	if (inpt_get_bytes(r, t, 4) != 0)
		return (-1);
	*v = (uint32_t)t[0] | ((uint32_t)t[1] << 8) |
	    ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24);
	return (0);
}

static int
inpt_get_str(struct inpt_rd *r, char **out)
{
	uint32_t	 n;
	char		*s;

	*out = NULL;
	if (inpt_get_u32(r, &n) != 0 || n > 65536 || n > r->left)
		return (-1);
	s = xmalloc(n + 1);
	if (inpt_get_bytes(r, s, n) != 0) {
		free(s);
		return (-1);
	}
	s[n] = '\0';
	*out = s;
	return (0);
}

static int
inpt_get_utf8(struct inpt_rd *r, struct utf8_data *ud)
{
	uint8_t	hv, sz, w, store;

	memset(ud, 0, sizeof *ud);
	if (inpt_get_u8(r, &hv) != 0 || inpt_get_u8(r, &sz) != 0 ||
	    inpt_get_u8(r, &w) != 0 || inpt_get_u8(r, &store) != 0)
		return (-1);
	if (hv > UTF8_SIZE || sz > UTF8_SIZE || store > UTF8_SIZE ||
	    hv > store || sz > store)
		return (-1);
	if (inpt_get_bytes(r, ud->data, store) != 0)
		return (-1);
	ud->have = hv;
	ud->size = sz;
	ud->width = w;
	return (0);
}

static int
inpt_get_icell(struct inpt_rd *r, struct input_cell *ic, struct hyperlinks *hl)
{
	uint16_t	attr;
	uint8_t		flags, has_link;
	uint32_t	fg, bg, us, set, g0, g1;
	char		*id = NULL, *uri = NULL;

	memset(ic, 0, sizeof *ic);
	if (inpt_get_utf8(r, &ic->cell.data) != 0 ||
	    inpt_get_u16(r, &attr) != 0 ||
	    inpt_get_u8(r, &flags) != 0 ||
	    inpt_get_u32(r, &fg) != 0 ||
	    inpt_get_u32(r, &bg) != 0 ||
	    inpt_get_u32(r, &us) != 0 ||
	    inpt_get_u8(r, &has_link) != 0)
		return (-1);
	ic->cell.attr = attr;
	ic->cell.flags = flags;
	ic->cell.fg = (int)fg;
	ic->cell.bg = (int)bg;
	ic->cell.us = (int)us;
	if (has_link == 1) {
		if (inpt_get_str(r, &id) != 0 || inpt_get_str(r, &uri) != 0) {
			free(id);
			free(uri);
			return (-1);
		}
		if (hl != NULL)
			ic->cell.link = hyperlinks_put(hl, uri, id);
		free(id);
		free(uri);
	} else if (has_link != 0)
		return (-1);
	if (inpt_get_u32(r, &set) != 0 ||
	    inpt_get_u32(r, &g0) != 0 ||
	    inpt_get_u32(r, &g1) != 0)
		return (-1);
	ic->set = (int)set;
	ic->g0set = (int)g0;
	ic->g1set = (int)g1;
	return (0);
}

static int
inpt_visit_icell_link(struct inpt_rd *r,
    void (*cb)(const char *, const char *, void *), void *arg)
{
	struct utf8_data	 ud;
	uint16_t		 attr;
	uint8_t			 flags, has_link;
	uint32_t		 fg, bg, us, set, g0, g1;
	char			*id = NULL, *uri = NULL;

	if (inpt_get_utf8(r, &ud) != 0 ||
	    inpt_get_u16(r, &attr) != 0 ||
	    inpt_get_u8(r, &flags) != 0 ||
	    inpt_get_u32(r, &fg) != 0 ||
	    inpt_get_u32(r, &bg) != 0 ||
	    inpt_get_u32(r, &us) != 0 ||
	    inpt_get_u8(r, &has_link) != 0)
		return (-1);
	if (has_link == 1) {
		if (inpt_get_str(r, &id) != 0 || inpt_get_str(r, &uri) != 0) {
			free(id);
			free(uri);
			return (-1);
		}
		if (cb != NULL)
			cb(id, uri, arg);
		free(id);
		free(uri);
	} else if (has_link != 0)
		return (-1);
	if (inpt_get_u32(r, &set) != 0 ||
	    inpt_get_u32(r, &g0) != 0 ||
	    inpt_get_u32(r, &g1) != 0)
		return (-1);
	return (0);
}

void
input_checkpoint_visit_blob_links(const u_char *buf, size_t len,
    void (*cb)(const char *, const char *, void *), void *arg)
{
	struct inpt_rd	 r;
	uint8_t		 ver, sid;
	uint32_t	 flags, ch;

	if (buf == NULL || len == 0 || cb == NULL)
		return;
	r.p = buf;
	r.left = len;
	if (inpt_get_u8(&r, &ver) != 0 || ver != 1 ||
	    inpt_get_u8(&r, &sid) != 0 ||
	    inpt_get_u32(&r, &flags) != 0 ||
	    inpt_get_u32(&r, &ch) != 0)
		return;
	if (inpt_visit_icell_link(&r, cb, arg) != 0)
		return;
	(void)inpt_visit_icell_link(&r, cb, arg);
}

static int
input_state_uses_ground_timer(const struct input_state *s)
{
	return (s == &input_state_dcs_enter ||
	    s == &input_state_dcs_parameter ||
	    s == &input_state_dcs_intermediate ||
	    s == &input_state_dcs_handler ||
	    s == &input_state_dcs_escape ||
	    s == &input_state_dcs_ignore ||
	    s == &input_state_osc_string ||
	    s == &input_state_apc_string ||
	    s == &input_state_rename_string ||
	    s == &input_state_consume_st);
}

int
input_checkpoint_decode(struct input_ctx *ictx, const u_char *buf, size_t len,
    size_t *out_alloc, char **cause)
{
	struct inpt_rd		 r;
	struct hyperlinks	*hl = NULL;
	uint8_t			 ver, sid, ilen, plen, iend, u8st, sgp, wps;
	uint32_t		 flags, ch, ocx, ocy, omode, inlen, sglen;
	uint32_t		 inspace, timer_rem_ms;
	const u_char		*inbuf_ptr = NULL;
	const u_char		*sgbuf_ptr = NULL;
	struct input_cell	 cell, old_cell;
	u_char			 ibuf[4], pbuf[64];
	struct utf8_data	 u8d, last;

	if (out_alloc != NULL)
		*out_alloc = 0;
	if (len == 0)
		return (0);
	if (ictx != NULL && ictx->wp != NULL)
		hl = ictx->wp->base.hyperlinks;

	r.p = buf;
	r.left = len;

	if (inpt_get_u8(&r, &ver) != 0 || ver != 1) {
		xasprintf(cause, "unsupported INPT blob version");
		return (-1);
	}
	if (inpt_get_u8(&r, &sid) != 0 || sid >= nitems(input_ckpt_states)) {
		xasprintf(cause, "invalid INPT state id %u", sid);
		return (-1);
	}
	if (inpt_get_u32(&r, &flags) != 0 ||
	    inpt_get_u32(&r, &ch) != 0 ||
	    inpt_get_icell(&r, &cell, hl) != 0 ||
	    inpt_get_icell(&r, &old_cell, hl) != 0 ||
	    inpt_get_u32(&r, &ocx) != 0 ||
	    inpt_get_u32(&r, &ocy) != 0 ||
	    inpt_get_u32(&r, &omode) != 0) {
		xasprintf(cause, "truncated INPT header/cell");
		return (-1);
	}
	if (inpt_get_u8(&r, &ilen) != 0 || ilen >= sizeof ibuf ||
	    inpt_get_bytes(&r, ibuf, ilen) != 0) {
		xasprintf(cause, "invalid INPT interm_buf");
		return (-1);
	}
	if (inpt_get_u8(&r, &plen) != 0 || plen >= sizeof pbuf ||
	    inpt_get_bytes(&r, pbuf, plen) != 0) {
		xasprintf(cause, "invalid INPT param_buf");
		return (-1);
	}
	if (inpt_get_u32(&r, &inlen) != 0 || inlen > r.left ||
	    inlen >= CKPT_MAX_BLOB) {
		xasprintf(cause, "invalid INPT input_buf len");
		return (-1);
	}
	inbuf_ptr = r.p;
	r.p += inlen;
	r.left -= inlen;

	if (inpt_get_u8(&r, &iend) != 0 ||
	    (iend != INPUT_END_ST && iend != INPUT_END_BEL) ||
	    inpt_get_utf8(&r, &u8d) != 0 ||
	    inpt_get_u8(&r, &u8st) != 0 ||
	    inpt_get_utf8(&r, &last) != 0 ||
	    inpt_get_u32(&r, &sglen) != 0 || sglen > r.left) {
		xasprintf(cause, "truncated INPT utf8/since_ground");
		return (-1);
	}
	if (u8st > 1 || (u8st != 0 &&
	    (u8d.size < 2 || u8d.size > UTF8_SIZE || u8d.have == 0 ||
	    u8d.have >= u8d.size))) {
		xasprintf(cause, "inconsistent INPT utf8 started/have/size");
		return (-1);
	}
	sgbuf_ptr = r.p;
	r.p += sglen;
	r.left -= sglen;

	if (inpt_get_u8(&r, &sgp) != 0 || inpt_get_u8(&r, &wps) != 0 ||
	    inpt_get_u32(&r, &inspace) != 0 ||
	    inpt_get_u32(&r, &timer_rem_ms) != 0 ||
	    r.left != 0) {
		xasprintf(cause, "trailing/missing bytes in INPT blob");
		return (-1);
	}
	if (inspace < INPUT_BUF_START || inspace <= inlen ||
	    inspace > CKPT_MAX_BLOB || timer_rem_ms > 5000) {
		xasprintf(cause, "invalid INPT input_space (%u) or timer (%u)",
		    inspace, timer_rem_ms);
		return (-1);
	}
	if (input_state_uses_ground_timer(input_ckpt_states[sid])) {
		if (timer_rem_ms == 0) {
			xasprintf(cause,
			    "INPT string state %u missing ground timer", sid);
			return (-1);
		}
	} else if (timer_rem_ms != 0) {
		xasprintf(cause,
		    "INPT non-string state %u has unexpected ground timer %u",
		    sid, timer_rem_ms);
		return (-1);
	}
	if (out_alloc != NULL)
		*out_alloc = (size_t)inspace;

	if (ictx != NULL) {
		if ((size_t)inspace > ictx->input_space) {
			ictx->input_space = (size_t)inspace;
			ictx->input_buf = xrealloc(ictx->input_buf,
			    ictx->input_space);
		}
		if (inlen != 0)
			memcpy(ictx->input_buf, inbuf_ptr, inlen);
		ictx->input_buf[inlen] = '\0';
		ictx->input_len = inlen;

		evbuffer_drain(ictx->since_ground,
		    EVBUFFER_LENGTH(ictx->since_ground));
		if (sglen != 0)
			evbuffer_add(ictx->since_ground, sgbuf_ptr, sglen);

		ictx->state = input_ckpt_states[sid];
		ictx->flags = (int)flags;
		ictx->ch = (int)ch;
		ictx->cell = cell;
		ictx->old_cell = old_cell;
		ictx->old_cx = ocx;
		ictx->old_cy = ocy;
		ictx->old_mode = (int)omode;
		memcpy(ictx->interm_buf, ibuf, ilen);
		ictx->interm_buf[ilen] = '\0';
		ictx->interm_len = ilen;
		memcpy(ictx->param_buf, pbuf, plen);
		ictx->param_buf[plen] = '\0';
		ictx->param_len = plen;
		ictx->input_end = (enum input_end_type)iend;
		ictx->utf8data = u8d;
		ictx->utf8started = u8st ? 1 : 0;
		ictx->last = last;
		ictx->since_ground_pending = sgp ? 1 : 0;
		(void)wps; /* V1 wire slot preserved for bidirectional live upgrade */
		if (timer_rem_ms != 0 &&
		    !(ictx->ctx.flags & SCREEN_WRITE_HEADLESS)) {
			struct timeval	tv;

			tv.tv_sec = (time_t)(timer_rem_ms / 1000);
			tv.tv_usec = (suseconds_t)((timer_rem_ms % 1000) * 1000);
			event_add(&ictx->ground_timer, &tv);
			ictx->ground_timer_armed = 1;
			ictx->ground_timer_deadline = get_timer() +
			    timer_rem_ms;
		}
	}
	return (0);
}

#ifdef ENABLE_IMAGES
void **
input_kitty_state_ptr(struct input_ctx *ictx)
{
	if (ictx == NULL)
		return (NULL);
	return (&ictx->kitty_state);
}

void
input_prune_evicted_images(struct input_ctx *ictx)
{
	if (ictx != NULL && ictx->kitty_state != NULL)
		kitty_prune_evicted(ictx->kitty_state);
}

int
input_has_kitty_images(const struct input_ctx *ictx)
{
	return (ictx != NULL && kitty_has_images(ictx->kitty_state));
}
#endif
