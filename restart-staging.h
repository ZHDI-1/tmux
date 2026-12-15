/* $OpenBSD$ */

/*
 * Private staging object graph and cross-module codec declarations for
 * live upgrade (Firewalls 2, 3, and 5).
 */

#ifndef TMUX_RESTART_STAGING_H
#define TMUX_RESTART_STAGING_H

#include <sys/types.h>
#include <sys/time.h>
#include <termios.h>
#include <stdint.h>

#include "tmux.h"
#include "pane-runtime.h"
#include "restart-exec.h"
#include "restart-format.h"

#define RESTART_BACKEND_LOCAL_PTY	1
#define RESTART_BACKEND_REMOTE_DOMAIN	2 /* Reserved for P1-6 */

#define RESTART_GRID_SLOT_PRIMARY	0
#define RESTART_GRID_SLOT_ALT		1

#define RESTART_START_FORCE		0x1

/* Context passed to section encoders while server is quiesced. */
struct restart_encode_ctx {
	const struct pane_runtime_ops	*runtime;
	const struct restart_fd_entry	*fds;
	size_t				 fd_count;
};

/* Serialized option item (name-addressed, decoupled from options_table[]). */
struct stg_opt_array_item {
	char	*key;
	char	*value;
};

struct stg_option {
	char				*name;
	uint8_t				 is_array;
	char				*value; /* when !is_array */
	struct stg_opt_array_item	*items; /* when is_array */
	size_t				 item_count;
};

struct stg_options {
	struct stg_option	*entries;
	size_t			 count;
};

struct stg_env_entry {
	char	*name;
	char	*value; /* NULL means unset/negative entry */
	int	 flags;
};

struct stg_environ {
	struct stg_env_entry	*entries;
	size_t			 count;
};

struct stg_acl_entry {
	uint64_t	 id;
	int		 flags;
};

struct stg_key_binding {
	uint64_t	 key;
	int		 repeat;
	char		*note;
	char		*cmd_str;
};

struct stg_key_table {
	char			*name;
	struct stg_key_binding	*bindings;
	size_t			 count;
};

struct stg_paste_buf {
	char		*name;
	u_char		*data;
	size_t		 size;
	int		 automatic;
	u_int		 order;
	time_t		 created;
};

struct stg_wait_channel {
	char	*name;
	int	 locked;
	int	 woken;
};

#define RESTART_HOOK_SCOPE_GLOBAL	0
#define RESTART_HOOK_SCOPE_GLOBAL_S	1
#define RESTART_HOOK_SCOPE_GLOBAL_W	2
#define RESTART_HOOK_SCOPE_SESSION	3
#define RESTART_HOOK_SCOPE_WINDOW	4
#define RESTART_HOOK_SCOPE_PANE		5

struct stg_hook_monitor {
	uint8_t	 scope;
	u_int	 owner_id;
	uint8_t	 has_target_session;
	u_int	 target_session_id;
	char	*name;
	int	 type;
	int	 id;
	char	*format;
	int	 flags;
};

struct stg_winlink {
	int		 idx;
	u_int		 window_id;
	int		 flags;
};

struct stg_session {
	u_int			 id;
	char			*name;
	char			*cwd;
	struct timeval		 creation_time;
	struct timeval		 last_attached_time;
	struct timeval		 activity_time;
	struct timeval		 last_activity_time;
	int			 flags;
	int			 has_tio;
	struct termios		 tio;
	struct stg_options	 options;
	struct stg_environ	 env;
	char			*group_name;
	u_int			 group_order;
	int			 curw_idx;
	int			*lastw_idxs;
	size_t			 lastw_count;
	struct stg_winlink	*winlinks;
	size_t			 winlink_count;
};

struct stg_layout_node {
	uint8_t			 type;
	int			 flags;
	struct layout_geometry	 g;
	struct layout_geometry	 fg;
	uint8_t			 has_pane;
	u_int			 pane_id;
	struct stg_layout_node	*children;
	size_t			 child_count;
};

struct stg_window {
	u_int			 id;
	char			*name;
	struct timeval		 name_time;
	struct timeval		 activity_time;
	struct timeval		 creation_time;
	u_int			 sx, sy;
	u_int			 manual_sx, manual_sy;
	u_int			 xpixel, ypixel;
	int			 lastlayout;
	char			*old_layout;
	int			 flags;
	struct stg_options	 options;
	uint8_t			 has_active;
	u_int			 active_pane_id;
	uint8_t			 has_modal;
	u_int			 modal_pane_id;
	uint8_t			 has_modal_last;
	u_int			 modal_last_id;
	uint8_t			 has_was_zoomed;
	u_int			 was_zoomed_id;
	u_int			*pane_order;
	size_t			 pane_order_count;
	u_int			*last_panes;
	size_t			 last_panes_count;
	u_int			*z_index;
	size_t			 z_index_count;
	struct stg_layout_node	*layout_root;
	struct stg_layout_node	*saved_layout_root;
};

/* Logical terminal state (Firewall 3: decoupled from layout pane slot). */
struct stg_term {
	u_int			 term_id;
	uint8_t			 backend_kind;
	uint8_t			 is_live; /* has inherited PTY fd */
	pid_t			 pid;
	char			 tty[TTY_NAME_MAX];
	int			 argc;
	char			**argv;
	char			*shell;
	char			*cwd;
	int			 status;
	struct timeval		 dead_time;
	uint64_t		 output_generation;
	time_t			 last_output_time;
	time_t			 last_prompt_time;
	time_t			 cmd_start_time;
	time_t			 cmd_end_time;
	int			 cmd_status;
	char			*cmd_line;
	int			 last_theme;

	/* Palette overrides (fg, bg, 256-entry optional palette). */
	int			 pal_fg;
	int			 pal_bg;
	uint8_t			 has_palette;
	int			 pal_entries[256];

	/* Screen metadata (grid payloads arrive in GRID chunks). */
	char			*title;
	char			*path;
	char			**titles;
	size_t			 title_count;
	u_int			 cx, cy;
	int			 cstyle, default_cstyle;
	int			 ccolour, default_ccolour;
	u_int			 rupper, rlower;
	int			 mode, default_mode;
	u_int			 saved_cx, saved_cy;
	struct grid_cell	 saved_cell;
	char			*saved_cell_link_id;
	char			*saved_cell_link_uri;
	int			 saved_flags;
	u_char			*tabs;
	size_t			 tabs_bytes;
	int			 pb_state;
	int			 pb_progress;
	uint8_t			 has_alt_screen;
	uint8_t			 has_primary_grid;
	uint8_t			 has_alt_grid;
	uint8_t			 has_inpt;
	uint8_t			 has_pdio;
	u_int			 primary_sx, primary_sy;
	u_int			 alt_sx, alt_sy;

	/* Decoded live grid objects & hyperlinks (NULL during validate_only). */
	struct grid		*primary_grid;
	struct grid		*alt_grid;
	struct hyperlinks	*hyperlinks;

	/* Decoded input parser state payload (opaque blob applied by input.c). */
	u_char			*input_blob;
	size_t			 input_blob_len;

	/* Architecture-independent pending I/O from PDIO chunk. */
	struct pane_pending_io	 pending_io;

	/* Pre-claimed PTY FD and restored pane pointer during publish. */
	int			 claimed_fd;
	struct window_pane	*restored_wp;
};

/* Layout pane slot referencing a logical term_id. */
struct stg_pane {
	u_int			 pane_id;
	u_int			 window_id;
	u_int			 term_id;
	u_int			 active_point;
	u_int			 sx, sy;
	int			 xoff, yoff;
	int			 flags;
	struct stg_options	 options;
	int			 border_gc_set;
	struct grid_cell	 border_gc;
	int			 active_border_gc_set;
	struct grid_cell	 active_border_gc;
	char			*searchstr;
	int			 searchregex;
};

/* Ancillary OSC 7501 pane program status entry. */
struct stg_program_status {
	u_int			 pane_id;
	char			*state;
	char			*name;
	char			*message;
};

/* Ancillary OSC 66 sized text block entry. */
struct stg_osc66_block {
	u_int			 term_id;
	uint8_t			 grid_slot;
	u_int			 rel_y;
	u_int			 x;
	u_int			 bx;
	struct sized_text_meta	 meta;
	struct grid_cell	 style;
	char			*style_link_id;
	char			*style_link_uri;
	char			*text;
	size_t			 text_len;
};

/* Ancillary decoded image & grid placement entries (ENABLE_IMAGES). */
struct stg_image_data {
	u_int			 id;
	int			 type;
	u_int			 parent_id;
	u_int			 order_id;
	u_int			 src_x, src_y, src_w, src_h;
	u_int			 canvas_width, canvas_height;
	u_int			 canvas_xoff, canvas_yoff;
	uint64_t		 scaled_width_bits;
	uint64_t		 scaled_height_bits;
	u_int			 sx, sy;
	size_t			 stride;
	size_t			 pixel_offset; /* for child images */
	u_char			*pixels;       /* for root images */
	size_t			 size;
};

struct stg_image_span {
	u_int			 rel_y;
	u_int			 x;
	u_int			 sx;
	u_int			 source_x;
	u_int			 source_y;
};

struct stg_image_placement {
	u_int			 term_id;
	uint8_t			 grid_slot;
	u_int			 image_id;
	u_int			 x;
	u_int			 recover_from;
	int			 scroll;
	struct stg_image_span	*spans;
	size_t			 span_count;
};

struct stg_kitty_placement {
	u_int			 kitty_id;
	u_int			 image_id;
};

struct stg_kitty_map {
	u_int				 term_id;
	u_int				 kitty_id;
	u_int				 image_id;
	struct stg_kitty_placement	*placements;
	size_t				 placement_count;
};

/* Small O(1) open-addressed u_int -> size_t index map shared by decode/validate/publish. */
struct u32_idx_slot {
	u_int	 key;
	size_t	 val;
	u_char	 used;
};

struct u32_idx_map {
	struct u32_idx_slot	*slots;
	size_t			 cap;
	size_t			 count;
};

struct restart_staging {
	/* FDMN */
	int				 has_fdmn;
	struct restart_fd_entry		*fds;
	size_t				 fd_count;

	/* GLOB */
	int				 has_glob;
	u_int				 next_session_id;
	u_int				 next_window_id;
	u_int				 next_window_pane_id;
	u_int				 next_active_point;
	uint64_t			 instance_id;
	struct timeval			 start_time;
	int				 has_marked;
	u_int				 marked_session_id;
	int				 marked_winlink_idx;
	u_int				 marked_pane_id;
	struct stg_options		 global_options;
	struct stg_options		 global_s_options;
	struct stg_options		 global_w_options;
	struct stg_environ		 global_environ;
	struct stg_acl_entry		*acl_entries;
	size_t				 acl_count;

	/* KEYS */
	int				 has_keys;
	struct stg_key_table		*key_tables;
	size_t				 key_table_count;

	/* WAIT */
	int				 has_wait;
	struct stg_wait_channel		*wait_channels;
	size_t				 wait_channel_count;

	/* HOOK */
	int				 has_hook;
	char				**custom_hooks;
	size_t				 custom_hook_count;
	struct stg_hook_monitor		*hook_monitors;
	size_t				 hook_monitor_count;

	/* PAST */
	int				 has_past;
	u_int				 paste_next_index;
	u_int				 paste_next_order;
	struct stg_paste_buf		*paste_bufs;
	size_t				 paste_count;

	/* SESS / WIND / LAYT / TERM / PANE / GRID / PDIO / INPT */
	int				 has_sess;
	int				 has_wind;
	int				 has_layt;
	int				 has_term;
	int				 has_pane;
	int				 has_grid;
	int				 has_pdio;
	int				 has_inpt;
	struct stg_session		*sessions;
	size_t				 session_count;
	struct stg_window		*windows;
	size_t				 window_count;
	struct stg_term			*terms;
	size_t				 term_count;
	struct stg_pane			*panes;
	size_t				 pane_count;

	/* Reusable O(1) staging ID indexes populated during decode. */
	struct u32_idx_map		 win_idx;
	struct u32_idx_map		 term_idx;
	struct u32_idx_map		 pane_idx;

	/* Ancillary: OSC 66, Images & OSC 7501 Program Status */
	int				 has_os66;
	int				 has_imgd;
	int				 has_imgp;
	int				 has_kity;
	int				 has_prgs;
	struct stg_osc66_block		*osc66_blocks;
	size_t				 osc66_count;
	struct stg_image_data		*images;
	size_t				 image_count;
	struct stg_image_placement	*img_placements;
	size_t				 img_placement_count;
	struct stg_kitty_map		*kitty_maps;
	size_t				 kitty_map_count;
	struct stg_program_status	*prgs;
	size_t				 prgs_count;

	/* Cumulative hyperlink replay demand checked during preflight validation. */
	uint64_t			 replay_link_demand;
};

/* Staging lifecycle & O(1) lookup helpers. */
void			 u32_idx_init(struct u32_idx_map *, size_t);
void			 u32_idx_free(struct u32_idx_map *);
int			 u32_idx_insert(struct u32_idx_map *, u_int, size_t);
int			 u32_idx_find(const struct u32_idx_map *, u_int,
			     size_t *);
struct restart_staging	*restart_staging_create(void);
void			 restart_staging_free(struct restart_staging *);
struct stg_term		*restart_staging_find_term(struct restart_staging *,
			     u_int);
struct stg_window	*restart_staging_find_window(struct restart_staging *,
			     u_int);
struct stg_pane		*restart_staging_find_pane(struct restart_staging *,
			     u_int);
void			 restart_staging_account_link(struct restart_staging *,
			     struct stg_term *, const char *, const char *);
int			 restart_staging_validate(struct restart_staging *,
			     struct restart_activation *, int, char **);
int			 restart_staging_publish(struct restart_staging *,
			     struct restart_activation *, char **);

/* Grid cell wire helpers shared across core/grid/osc66 codecs. */
int	 restart_put_grid_cell(struct ckpt_writer *, const struct grid_cell *,
	     struct hyperlinks *, char **);
int	 restart_get_grid_cell(struct ckpt_reader *, struct grid_cell *,
	     char **, char **, char **);

/* Section registration hooks implemented by codec modules. */
void	 restart_codec_core_register(void);
void	 restart_codec_grid_register(void);
void	 restart_codec_input_register(void);
void	 restart_codec_osc66_register(void);
void	 restart_codec_images_register(void);
void	 restart_codec_prgs_register(void);
void	 restart_apply_osc66(struct restart_staging *);
void	 restart_apply_images(struct restart_staging *);
void	 restart_apply_program_status(struct restart_staging *);

/* Coordinator API (server-restart.c). */
int	 server_restart_restore(struct restart_activation *, char **);
int	 server_restart_start(struct client *, const char *, int, char **);
int	 server_restart_is_committed(void);
int	 server_restart_in_transaction(void);
void	 server_restart_mark_sigchld_pending(void);
int	 server_restart_exec_finish(char **);
void	 server_restart_resume_after_exec_fail(void);
int	 server_restart_in_grace_period(void);
void	 server_restart_note_client_attached(void);
uint32_t server_restart_generation(void);
uint64_t server_restart_instance_id(void);
void	 server_restart_set_instance_id(uint64_t);
const char *server_restart_target_path(void);

/* Small module boundary helpers (Firewall 2). */
void	 window_set_next_ids(u_int, u_int);
void	 window_get_next_ids(u_int *, u_int *);
u_int	 window_get_next_active_point(void);
void	 window_set_next_active_point(u_int);
struct window *window_create_restored(u_int, u_int, u_int, u_int, u_int);
struct window_pane *window_pane_create_restored(struct window *, u_int, u_int,
	     u_int, u_int);
void	 window_pane_close_pipe(struct window_pane *);
void	 screen_titles_copy_out(const struct screen *, char ***, size_t *);
void	 screen_titles_restore(struct screen *, char *const *, size_t);
void	 paste_get_counters(u_int *, u_int *);
void	 paste_restore_state(u_int, u_int);
void	 paste_restore_buffer(const char *, u_char *, size_t, int, u_int,
	     time_t);
void	 server_acl_clear(void);
void	 server_acl_foreach(void (*)(uint64_t, int, void *), void *);
void	 server_acl_restore_entry(uint64_t, int);
void	 key_bindings_clear_all(void);
void	 key_bindings_clear_active(void);
void	 hooks_foreach_custom_event(void (*)(const char *, void *), void *);
int	 hooks_monitor_get_full(struct options_entry *, enum monitor_type *,
	     int *, const char **, int *, int *, u_int *);
int	 cmd_run_shell_has_pending(void);
u_int	 cmd_run_shell_describe_pending(char *, size_t);
void	 cmd_run_shell_cancel_pending(void);
int	 cmdq_has_trailing_commands(struct cmdq_item *);
void	 server_restart_request_abort_exit(void);
int	 server_restart_abort_exit_requested(void);
int	 server_get_fd(void);
void	 proc_set_peer_read(struct tmuxpeer *, int);
void	 server_child_sweep(void);
void	 session_group_restore_add(struct session_group *, struct session *);
int	 cmd_wait_for_has_waiters(void);
void	 cmd_wait_for_foreach_state(void (*)(const char *, int, int, void *),
	     void *);
void	 cmd_wait_for_restore_state(const char *, int, int);
/* Firewall 2 compact row-view and run-builder types for GRID codec. */
struct grid_row_cell {
	utf8_char	 uc;
	u_short		 attr;
	u_char		 flags;
	u_char		 is_ascii;
	int		 fg;
	int		 bg;
	int		 us;
	u_int		 link;
};

struct grid_builder_style {
	u_short		 attr;
	u_char		 flags;
	u_char		 extended;
	int		 fg;
	int		 bg;
	int		 us;
	u_int		 link;
	u_char		 compact_flags;
	u_char		 compact_attr;
	u_char		 compact_fg;
	u_char		 compact_bg;
};

struct grid_line_builder {
	struct grid_line	 gl;
	u_int			 col;
	struct grid_extd_entry	*ext_buf;
	u_int			 ext_used;
	u_int			 ext_cap;
};

u_int	 grid_read_row_cells(const struct grid *, u_int, struct grid_row_cell *,
	     u_int, u_int *, u_short *, u_int *, struct osc133_data *);
void	 grid_builder_init(struct grid_line_builder *);
void	 grid_builder_free(struct grid_line_builder *);
void	 grid_builder_prepare_style(struct grid_builder_style *);
void	 grid_builder_begin(struct grid_line_builder *, u_int, u_int, u_short,
	     u_int, const struct osc133_data *);
void	 grid_builder_ascii_run(struct grid_line_builder *,
	     const struct grid_builder_style *, const u_char *, u_int);
void	 grid_builder_rle_blank(struct grid_line_builder *,
	     const struct grid_builder_style *, u_int);
void	 grid_builder_padding(struct grid_line_builder *,
	     const struct grid_builder_style *, u_int);
void	 grid_builder_utf8(struct grid_line_builder *,
	     const struct grid_builder_style *, utf8_char, u_char, u_char);
void	 grid_builder_tab(struct grid_line_builder *,
	     const struct grid_builder_style *, u_char);
void	 grid_builder_commit(struct grid_line_builder *, struct grid *, int,
	     u_int);
void	 grid_builder_abort(struct grid_line_builder *);
int	 hyperlinks_get_entry(struct hyperlinks *, u_int, const char **,
	     const char **);
int	 input_checkpoint_encode(struct input_ctx *, u_char **, size_t *);
int	 input_checkpoint_decode(struct input_ctx *, const u_char *, size_t,
	     size_t *, char **);
void	 input_checkpoint_links(const struct input_ctx *, u_int *, u_int *);
void	 input_checkpoint_visit_blob_links(const u_char *, size_t,
	     void (*)(const char *, const char *, void *), void *);
void	 style_visit_links(const char *, void (*)(const char *, void *),
	     void *);
void	 input_export_queued_replies(struct input_ctx *, u_char **, size_t *);
size_t	 text_sizing_checkpoint_count(const struct grid *);
void	 text_sizing_checkpoint_visit_links(const struct grid *,
	     void (*)(u_int, void *), void *);
int	 text_sizing_checkpoint_encode_grid(struct ckpt_writer *, u_int,
	     uint8_t, const struct grid *, struct hyperlinks *, char **);
void	 text_sizing_checkpoint_restore_block(struct grid *, u_int, u_int,
	     u_int, const struct sized_text_meta *, const struct grid_cell *,
	     const char *, size_t);
#ifdef ENABLE_IMAGES
int	 image_checkpoint_validate_geom(const struct stg_image_data *, size_t,
	     char **);
int	 image_checkpoint_encode_all(struct ckpt_writer *, char **);
struct image *image_checkpoint_restore_one(const struct stg_image_data *,
	     struct image *);
size_t	 image_grid_checkpoint_count(const struct grid *);
int	 image_grid_checkpoint_encode_grid(struct ckpt_writer *, u_int,
	     uint8_t, const struct grid *, char **);
void	 image_grid_checkpoint_restore_placement(struct grid *, struct image *,
	     u_int, u_int, int, const struct stg_image_span *, size_t);
void	**input_kitty_state_ptr(struct input_ctx *);
size_t	 kitty_checkpoint_count(void *);
int	 kitty_checkpoint_encode(struct ckpt_writer *, u_int, void *, char **);
void	 kitty_checkpoint_restore(void **, u_int, struct image *,
	     const u_int *, struct image *const *, size_t);
#endif

#endif /* TMUX_RESTART_STAGING_H */
