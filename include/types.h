#ifndef OXWC_TYPES_H
#define OXWC_TYPES_H

#include <owl/owl.h>
#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>
#include "config.h"

#define OXWC_GESTURE_HISTORY_SIZE 32
#define OXWC_GESTURE_HISTORY_MS 75

typedef struct {
	double dx;
	uint64_t timestamp_ms;
} oxwc_gesture_event;

typedef enum {
	OXWC_CURSOR_PASSTHROUGH,
	OXWC_CURSOR_MOVE,
	OXWC_CURSOR_RESIZE,
} oxwc_cursor_mode;

typedef struct {
	int x, y, w, h;
} rect;

typedef struct oxwc_toplevel oxwc_toplevel;
typedef struct oxwc_server oxwc_server;
typedef struct oxwc_ipc_client oxwc_ipc_client;

typedef enum {
	OXWC_WIDTH_PROPORTION,
	OXWC_WIDTH_FIXED,
} oxwc_width_type;

typedef struct {
	oxwc_width_type type;
	float value;
} oxwc_width;

#define OXWC_PRESET_COUNT 3
static const float oxwc_width_presets[OXWC_PRESET_COUNT] = { 1.0f/3.0f, 0.5f, 2.0f/3.0f };

#define OXWC_FOCUS_STACK_SIZE 64

typedef struct {
	oxwc_toplevel *toplevel;
} oxwc_focus_entry;

typedef struct {
	bool active;
	double from;
	double to;
	double initial_velocity, velocity;
	uint64_t start_time_ms;
	int duration_ms;
} oxwc_scroll_anim;

#define OXWC_MAX_OUTPUTS 8

typedef struct {
	oxwc_layout layout;
	float mfact;
	int nmaster;
	double scroll_offset;
	uint64_t scroll_focus_id;
} oxwc_tag_state;

typedef struct {
	owl_output *output;
	unsigned int tagset;
	unsigned int prev_tagset;
	char last_output_event[512];
	oxwc_tag_state tag_states[OXWC_MAX_TAGS];
	double scroll_offset;
	rect scroll_area;
	int scroll_width;
	double scroll_min, scroll_max;
	unsigned int scroll_tagset;
	uint64_t scroll_focus_id;
	oxwc_toplevel *focused;
	oxwc_scroll_anim scroll_anim;
	bool gesture_active;
	double gesture_start_offset, gesture_cancel_offset;
	oxwc_toplevel *gesture_start_focused;
	double gesture_offset;
	double gesture_travel, gesture_min_travel, gesture_max_travel;
	double gesture_dx, gesture_dy;
	uint64_t gesture_begin_ms;
	bool gesture_horizontal;
	oxwc_gesture_event gesture_history[OXWC_GESTURE_HISTORY_SIZE];
	int gesture_history_len;
} oxwc_output_state;

struct oxwc_toplevel {
	oxwc_server *server;
	owl_window *window;
	uint64_t ipc_id;
	owl_output *output;
	unsigned int tags;
	bool is_fullscreen;
	bool is_floating;
	int float_x;
	int float_y;
	int float_w;
	int float_h;
	oxwc_width width;
	int preset_index;
	int scroll_x, scroll_width;
	int scroll_row, scroll_rows;
	owl_output *scroll_output;
	uint64_t scroll_column_id;
	oxwc_toplevel *next;
	oxwc_toplevel *prev;
};

#define OXWC_MAX_IPC_CLIENTS 32

struct oxwc_ipc_client {
	oxwc_server *server;
	int fd;
	struct wl_event_source *source;
	bool subscribed;
	struct ipc_watch *watch;
	bool closing;
	bool failed;
	char buf[1024];
	size_t buf_len;
	char *out;
	size_t out_size, out_offset, out_capacity;
};

struct oxwc_server {
	bool shutting_down;
	owl_display *display;

	oxwc_config config;
	lua_State *lua;
	char *config_path;
	char *config_dir;
	char *config_basename;
	int inotify_fd;
	int inotify_wd;
	struct wl_event_source *config_event_source;
	struct wl_event_source *config_reload_timer;

	oxwc_toplevel *toplevels;
	int toplevel_count;

	bool gaps_enabled;

	oxwc_output_state output_states[OXWC_MAX_OUTPUTS];
	int output_count;
	owl_output *active_output;

	owl_output *gesture_output;
	owl_output *scroll_warp_output;
	uint64_t scroll_next_column_id;

	owl_workspace *workspaces[OXWC_MAX_TAGS];

	oxwc_cursor_mode cursor_mode;
	oxwc_toplevel *grabbed;
	struct wl_event_source *resize_idle;
	oxwc_toplevel *hovered;
	bool warping;
	double grab_x, grab_y;
	int grab_width, grab_height;
	int grab_pos_x, grab_pos_y;
	uint32_t resize_edges;

	oxwc_focus_entry focus_stack[OXWC_FOCUS_STACK_SIZE];
	int focus_stack_len;

	oxwc_keypress chord_buf[OXWC_MAX_CHORD];
	int chord_len;
	struct wl_event_source *chord_timer;

	int ipc_fd;
	char *ipc_path;
	struct wl_event_source *ipc_source;
	oxwc_ipc_client *ipc_clients[OXWC_MAX_IPC_CLIENTS];
	int ipc_client_count;
	int ipc_subscriber_count;
	int ipc_watch_count;
	struct wl_event_source *ipc_state_timer;
	bool ipc_state_pending;
	bool ipc_metadata_pending;
	uint64_t ipc_next_window_id;
	uint64_t ipc_config_generation;
};

#endif
