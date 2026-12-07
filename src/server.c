#include "oxwc.h"
#include "config.h"
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>

#define OXWC_CHORD_TIMEOUT_MS 2000
#define OXWC_MIN_FLOAT_SIZE 50

/**
 * signalfd needs SIGTERM/SIGINT/SIGCHLD blocked and the blocked mask survives
 * fork+exec. call between fork and exec or spawned apps never get those signals
 */
static void reset_child_signals(void) {
	sigset_t mask;
	sigemptyset(&mask);
	sigprocmask(SIG_SETMASK, &mask, NULL);
	signal(SIGPIPE, SIG_DFL);
}

void arrange_output(oxwc_server *server, owl_output *output, bool adjust_scroll);
static void move_toplevel_to_output(oxwc_server *server, oxwc_toplevel *t, owl_output *out, bool follow);
static void set_floating(oxwc_server *server, oxwc_toplevel *t, bool floating);
static void update_workspace_states(oxwc_server *server);
static void update_workspace_clients(oxwc_server *server);
static void broadcast_layout(oxwc_server *server);
static void warp_to_focused(oxwc_server *server);

static uint64_t get_time_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static oxwc_output_state *get_output_state(oxwc_server *server, owl_output *output) {
	for (int i = 0; i < server->output_count; i++) {
		if (server->output_states[i].output == output) {
			return &server->output_states[i];
		}
	}
	return NULL;
}

static oxwc_output_state *get_active_state(oxwc_server *server) {
	return get_output_state(server, server->active_output);
}

static oxwc_toplevel *get_focused(oxwc_server *server) {
	oxwc_output_state *state = get_active_state(server);
	return state ? state->focused : NULL;
}

static int tag_count(oxwc_server *server) {
	int n = server->config.tag_count;
	if (n < 1) n = 1;
	if (n > OXWC_MAX_TAGS) n = OXWC_MAX_TAGS;
	return n;
}

static unsigned int all_tags_mask(oxwc_server *server) {
	return (1u << tag_count(server)) - 1;
}

/**
 * every output has its own tagset (like dwm). the lowest selected tag owns
 * the layout settings
 */
static int tag_index_on(oxwc_server *server, oxwc_output_state *state) {
	if (!state) return 0;
	for (int i = 0; i < tag_count(server); i++) {
		if (state->tagset & (1u << i)) return i;
	}
	return 0;
}

static oxwc_tag_state *tag_state_on(oxwc_server *server, oxwc_output_state *state) {
	static oxwc_tag_state none;
	if (!state) return &none;
	return &state->tag_states[tag_index_on(server, state)];
}

static int current_tag_index(oxwc_server *server) {
	return tag_index_on(server, get_active_state(server));
}

static oxwc_tag_state *current_tag_state(oxwc_server *server) {
	return tag_state_on(server, get_active_state(server));
}

oxwc_layout server_current_layout(oxwc_server *server) {
	return current_tag_state(server)->layout;
}

oxwc_layout server_output_layout(oxwc_server *server, oxwc_output_state *state) {
	return tag_state_on(server, state)->layout;
}

static void init_output_tags(oxwc_server *server, oxwc_output_state *state) {
	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		oxwc_tag_state *ts = &state->tag_states[i];
		ts->layout = server->config.tag_layout_set[i]
			? server->config.tag_layouts[i] : server->config.default_layout;
		ts->mfact = server->config.master_factor;
		ts->nmaster = server->config.num_master;
	}
	if (!state->tagset) {
		state->tagset = 1;
		state->prev_tagset = 1;
	}
}

static void gaps_for(
        oxwc_server *server,
        int tiled_count,
        int *inner,
        int *outer
    ) {
	*inner = server->config.gap_inner;
	*outer = server->config.gap_outer;
	if (!server->gaps_enabled || (server->config.smart_gaps && tiled_count <= 1)) {
		*inner = 0;
		*outer = 0;
	}
	if (*inner < 0) *inner = 0;
	if (*outer < 0) *outer = 0;
}

oxwc_server *g_server = NULL;

static bool is_visible(oxwc_toplevel *toplevel) {
	oxwc_output_state *state = get_output_state(toplevel->server, toplevel->output);
	return state && (toplevel->tags & state->tagset);
}

static bool is_tiled(oxwc_toplevel *toplevel) {
	return is_visible(toplevel) && !toplevel->is_fullscreen && !toplevel->is_floating;
}

static bool is_tiled_on(oxwc_toplevel *toplevel, owl_output *output) {
	return is_tiled(toplevel) && toplevel->output == output;
}

static bool is_focusable_on(oxwc_toplevel *toplevel, owl_output *output) {
	return is_visible(toplevel) && toplevel->output == output && !toplevel->is_fullscreen;
}

static oxwc_toplevel *visible_fullscreen_on(oxwc_server *server, owl_output *output) {
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->output == output && t->is_fullscreen && is_visible(t)) return t;
	}
	return NULL;
}

static int exclusive_extent(int zone, int margin, int available) {
	int64_t extent = (int64_t)zone + margin;
	if (extent <= 0) return 0;
	return extent > available ? available : (int)extent;
}

/**
 * Output area after layer surfaces reserve space. The layout applies gaps separately.
 */
rect server_get_usable_area(oxwc_server *server, owl_output *output) {
	if (!output) {
		return (rect){0, 0, 0, 0};
	}

	rect area = {output->x, output->y, output->width, output->height};

	int layer_count = 0;
	owl_layer_surface **layers = owl_display_get_layer_surfaces(server->display, &layer_count);

	for (int i = 0; i < layer_count; i++) {
		owl_layer_surface *layer_surface = layers[i];
		if (!layer_surface->mapped) continue;
		if (layer_surface->output != output) continue;

		int exclusive_zone = layer_surface->exclusive_zone;
		if (exclusive_zone <= 0) continue;

		switch (layer_surface->anchor) {
		case OWL_ANCHOR_TOP:
		case OWL_ANCHOR_TOP_EDGE: {
			int extent = exclusive_extent(exclusive_zone, layer_surface->margin_top, area.h);
			area.y += extent;
			area.h -= extent;
			break;
		}
		case OWL_ANCHOR_BOTTOM:
		case OWL_ANCHOR_BOTTOM_EDGE:
			area.h -= exclusive_extent(exclusive_zone, layer_surface->margin_bottom, area.h);
			break;
		case OWL_ANCHOR_LEFT:
		case OWL_ANCHOR_LEFT_EDGE: {
			int extent = exclusive_extent(exclusive_zone, layer_surface->margin_left, area.w);
			area.x += extent;
			area.w -= extent;
			break;
		}
		case OWL_ANCHOR_RIGHT:
		case OWL_ANCHOR_RIGHT_EDGE:
			area.w -= exclusive_extent(exclusive_zone, layer_surface->margin_right, area.w);
			break;
		}
	}

	return area;
}

static int count_tiled_on(oxwc_server *server, owl_output *output) {
	int n = 0;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (is_tiled_on(t, output)) n++;
	}
	return n;
}

typedef enum { LAYOUT_IMMEDIATE, LAYOUT_WAIT, LAYOUT_ANIMATE_GEOMETRY } layout_update;

static void place_for_layout(owl_window *window, int x, int y, int width, int height,
                             layout_update update) {
	bool resized = width != window->width || height != window->height;
	bool moved = x != window->x || y != window->y;
	owl_window_move(window, x, y);
	owl_window_resize(window, width, height);
	if (update == LAYOUT_IMMEDIATE) return;
	if (resized) owl_window_wait_for_resize(window);
	// Sliding a resized buffer inside its new tile exposes a strip of wallpaper
	// in every moving row. Present those rows together at their final positions.
	if (update == LAYOUT_ANIMATE_GEOMETRY && (moved || resized)) {
		owl_window_animate_workarea(window);
	} else if (window->tiled && resized) {
		if (window->animation.active) owl_window_stop_animation(window);
	} else if (moved || resized) {
		owl_window_animate_layout(window);
	}
}

static void anim_stop(oxwc_output_state *state) {
	state->scroll_anim.active = false;
}

static bool same_scroll_column(const oxwc_toplevel *a, const oxwc_toplevel *b) {
	return a == b || (a->scroll_column_id && a->scroll_column_id == b->scroll_column_id &&
	                  a->output == b->output && a->tags == b->tags);
}

static oxwc_toplevel *scroll_column_first(oxwc_toplevel *t) {
	if (!t->scroll_column_id) return t;
	oxwc_toplevel *first = t;
	for (oxwc_toplevel *row = t->prev; row; row = row->prev) {
		if (same_scroll_column(t, row) && is_tiled_on(row, t->output)) first = row;
	}
	return first;
}

static oxwc_toplevel *scroll_column_last(oxwc_toplevel *t) {
	if (!t->scroll_column_id) return t;
	oxwc_toplevel *last = t;
	for (oxwc_toplevel *row = t->next; row; row = row->next) {
		if (same_scroll_column(t, row) && is_tiled_on(row, t->output)) last = row;
	}
	return last;
}

static oxwc_toplevel *scroll_nearest_row(oxwc_toplevel *column, oxwc_toplevel *from) {
	if (!column->scroll_column_id || same_scroll_column(column, from)) return column;
	double center = from->window->y + from->window->height / 2.0;
	double best_distance = INFINITY;
	oxwc_toplevel *best = column;
	for (oxwc_toplevel *row = scroll_column_first(column); row; row = row->next) {
		if (!same_scroll_column(column, row) || !is_tiled_on(row, column->output)) continue;
		double distance = fabs(row->window->y + row->window->height / 2.0 - center);
		if (distance < best_distance) {
			best_distance = distance;
			best = row;
		}
	}
	return best;
}

static double scroll_clamp(const oxwc_output_state *state, double offset) {
	return fmin(state->scroll_max, fmax(state->scroll_min, offset));
}

static double scroll_center(const oxwc_output_state *state, const oxwc_toplevel *column) {
	return column->scroll_x + (column->scroll_width - state->scroll_area.w) / 2.0;
}

static oxwc_toplevel *scroll_column_by_id(oxwc_server *server, owl_output *output, uint64_t id) {
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next)
		if (t->ipc_id == id && is_tiled_on(t, output)) return t;
	return NULL;
}

static double scroll_target(oxwc_server *server, oxwc_output_state *state,
                            const oxwc_toplevel *column, const oxwc_toplevel *previous,
                            double offset) {
	int left = column->scroll_x, right = left + column->scroll_width;
	int view_width = state->scroll_area.w;
	bool center = server->config.scroll_center == OXWC_SCROLL_CENTER_ALWAYS;
	if (server->config.scroll_center == OXWC_SCROLL_CENTER_ON_OVERFLOW && previous) {
		int group_left = left < previous->scroll_x ? left : previous->scroll_x;
		int previous_right = previous->scroll_x + previous->scroll_width;
		int group_right = right > previous_right ? right : previous_right;
		center = group_right - group_left > view_width;
	}

	if (center) offset = scroll_center(state, column);
	else if (left < offset) offset = left;
	else if (right > offset + view_width) offset = right - view_width;
	return scroll_clamp(state, offset);
}

// Scrolling translates the strip without re-running layout or resizing clients.
static bool scroll_place(oxwc_server *server, oxwc_output_state *state, double offset) {
	offset = scroll_clamp(state, offset);
	if (state->scroll_offset == offset) return false;
	int previous = (int)lround(state->scroll_offset);
	int next = (int)lround(offset);
	state->scroll_offset = offset;
	if (previous == next) return false;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next)
		if (is_tiled_on(t, state->output))
			owl_window_scroll(t->window, state->scroll_area.x + t->scroll_x - next);
	ipc_geometry_changed(server);
	return true;
}

static void scroll_to(oxwc_server *server, oxwc_output_state *state, double target, double velocity,
                      bool gesture) {
	target = scroll_clamp(state, target);
	int duration = server->config.animation_duration_ms;
	if (state->scroll_anim.active && state->scroll_anim.to == target && duration > 0) return;
	anim_stop(state);
	if (lround(target) == lround(state->scroll_offset)) {
		state->scroll_offset = target;
		return;
	}
	if (duration <= 0 || owl_output_get_refresh_mhz(state->output) <= 0 ||
	    owl_output_is_powered_off(state->output)) {
		scroll_place(server, state, target);
	} else {
		// A cubic with zero final velocity is monotonic when its starting
		// velocity points toward the target and is at most three times the mean.
		double distance = target - state->scroll_offset;
		if (gesture) {
			// Short corrections should settle sooner than a full-column swipe.
			double travel = fmin(1.0, 2 * fabs(distance) / state->scroll_area.w);
			duration = (int)ceil(duration * (0.55 + 0.45 * travel));
		}
		double max_speed = 3 * fabs(distance) / duration;
		double initial_velocity = velocity * distance > 0
			? copysign(fmin(fabs(velocity), max_speed), distance) : 0;
		state->scroll_anim = (oxwc_scroll_anim){
			.active = true, .from = state->scroll_offset, .to = target,
			.initial_velocity = initial_velocity, .velocity = initial_velocity,
			.duration_ms = duration, .start_time_ms = gesture ? get_time_ms() : 0,
		};
	}
	owl_output_request_frame(state->output);
}

static bool on_output_frame(owl_output *output, void *data) {
	oxwc_server *server = data;
	oxwc_output_state *state = get_output_state(server, output);
	if (!state) return false;
	if (state->gesture_active && state->gesture_horizontal) {
		scroll_place(server, state, state->gesture_offset);
		return false;
	}
	oxwc_scroll_anim *anim = &state->scroll_anim;
	if (anim->active) {
		uint64_t now = get_time_ms();
		if (!anim->start_time_ms) anim->start_time_ms = now;
		int duration = server->config.animation_duration_ms > 0 ? anim->duration_ms : 0;
		double t = duration > 0 ? fmin(1, (now - anim->start_time_ms) / (double)duration) : 1;
		double remaining = 1 - t;
		double distance = anim->to - anim->from;
		double offset = anim->from + distance * t * t * (3 - 2 * t) +
		                anim->initial_velocity * duration * t * remaining * remaining;
		anim->velocity = duration > 0 ? 6 * distance * t * remaining / duration +
		                 anim->initial_velocity * remaining * (1 - 3 * t) : 0;
		scroll_place(server, state, offset);
		anim->active = lround(offset) != lround(anim->to);
		if (!anim->active) state->scroll_offset = anim->to;
	}
	if (!anim->active && server->scroll_warp_output == output) {
		server->scroll_warp_output = NULL;
		if (server->config.warp_cursor && output == server->active_output) warp_to_focused(server);
	}
	return anim->active;
}

static void arrange_scroll(
        oxwc_server *server,
        owl_output *output,
        oxwc_output_state *state,
        rect area,
        int n,
        bool adjust_scroll,
        layout_update update
    ) {
	int gap_inner, gap_outer;
	gaps_for(server, n, &gap_inner, &gap_outer);
	gap_outer = fmin(gap_outer, (fmin(area.w, area.h) - 1) / 2);
	rect view = {area.x + gap_outer, area.y + gap_outer, area.w - 2 * gap_outer, area.h - 2 * gap_outer};
	int row_gap = gap_inner;
	gap_inner = fmin(gap_inner, view.w - 1);

	bool same_strip = state->scroll_tagset == state->tagset && state->scroll_width > 0;
	oxwc_toplevel *previous = same_strip
		? scroll_column_by_id(server, output, state->scroll_focus_id) : NULL;
	oxwc_toplevel *focused = state->focused && is_tiled_on(state->focused, output) ? state->focused : previous;
	oxwc_toplevel *anchor = previous ? previous : focused;
	bool has_anchor = same_strip && anchor && anchor->scroll_output == output &&
	                  anchor->scroll_width > 0 && anchor->window->tiled;
	double offset = state->scroll_offset;
	int pos = 0;
	oxwc_toplevel *first = NULL, *last = NULL;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!is_tiled_on(t, output)) continue;
		oxwc_toplevel *column = scroll_column_first(t);
		int old_x = t->scroll_x;
		if (column == t) {
			double width = t->width.type == OXWC_WIDTH_FIXED ? t->width.value
				: (area.w - gap_inner) * t->width.value - gap_inner;
			t->scroll_x = pos;
			t->scroll_width = (int)fmax(1, fmin(view.w, width));
			t->scroll_rows = 0;
			pos += t->scroll_width + gap_inner;
			if (!first) first = t;
			last = t;
		} else {
			t->scroll_x = column->scroll_x;
			t->scroll_width = column->scroll_width;
		}
		t->scroll_row = column->scroll_rows++;
		t->scroll_output = output;
		if (has_anchor && t == anchor)
			offset += (double)view.x + t->scroll_x - state->scroll_area.x - old_x;
	}

	state->scroll_tagset = state->tagset;
	state->scroll_area = view;
	state->scroll_width = pos - gap_inner;
	state->scroll_min = 0;
	state->scroll_max = fmax(0, state->scroll_width - view.w);
	// Only explicit always-centering allows blank space beyond the strip.
	if (server->config.scroll_center == OXWC_SCROLL_CENTER_ALWAYS) {
		state->scroll_min = fmin(0, scroll_center(state, first));
		state->scroll_max = fmax(state->scroll_max, scroll_center(state, last));
	}
	if (!focused) focused = first;
	state->scroll_focus_id = focused->ipc_id;

	double target = scroll_clamp(state, offset);
	if (adjust_scroll && !state->gesture_active)
		target = scroll_target(server, state, focused, previous, target);
	bool animate = same_strip && adjust_scroll && !state->gesture_active &&
		(state->scroll_anim.active || (previous && !same_scroll_column(previous, focused)));
	if (state->gesture_active && state->gesture_horizontal) {
		double shift = offset - state->scroll_offset;
		state->gesture_offset = scroll_clamp(state, state->gesture_offset + shift);
		state->gesture_start_offset = scroll_clamp(state, state->gesture_start_offset + shift);
		state->gesture_cancel_offset = scroll_clamp(state, state->gesture_cancel_offset + shift);
	}
	anim_stop(state);
	state->scroll_offset = animate ? scroll_clamp(state, offset) : target;
	int viewport = (int)lround(state->scroll_offset);
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!is_tiled_on(t, output)) continue;
		owl_window_set_tiled(t->window, true);
		int rows = scroll_column_first(t)->scroll_rows;
		int gap = rows > 1 ? (int)fmin(row_gap, fmax(0, (view.h - rows) / (rows - 1))) : 0;
		int available = view.h - (rows - 1) * gap;
		if (available < rows) available = rows;
		int top = t->scroll_row * available / rows;
		int bottom = (t->scroll_row + 1) * available / rows;
		place_for_layout(t->window, view.x + t->scroll_x - viewport,
		                 view.y + top + t->scroll_row * gap, t->scroll_width, bottom - top, update);
	}
	if (animate) scroll_to(server, state, target, 0, false);
}

/**
 * dwm style master/stack layout for one output
 */
static void arrange_tile(
        oxwc_server *server,
        owl_output *output,
        oxwc_output_state *state,
        rect area,
        int n,
        layout_update update
    ) {
	int gap_inner, gap_outer;
	gaps_for(server, n, &gap_inner, &gap_outer);
	oxwc_tag_state *ts = tag_state_on(server, state);
	state->scroll_offset = 0;

	int master_count = ts->nmaster;
	if (master_count < 0) master_count = 0;
	if (master_count > n) master_count = n;
	float mfact = ts->mfact;
	if (mfact < 0.05f) mfact = 0.05f;
	if (mfact > 0.95f) mfact = 0.95f;

	int left = area.x + gap_outer;
	int top = area.y + gap_outer;
	int width = area.w - 2 * gap_outer;
	int height = area.h - 2 * gap_outer;
	if (width <= 0 || height <= 0) return;

	int master_x = left;
	int master_width = width;
	int stack_x = left;
	int stack_width = width;
	if (master_count > 0 && n > master_count) {
		int split = (int)(width * mfact);
		master_width = split - gap_inner / 2;
		stack_x = left + split + (gap_inner - gap_inner / 2);
		stack_width = left + width - stack_x;
	} else if (master_count == 0) {
		master_width = 0;
	}

	int stack_count = n - master_count;
	int i = 0;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!is_tiled_on(t, output)) continue;

		bool in_master = i < master_count;
		int count = in_master ? master_count : stack_count;
		int row = in_master ? i : i - master_count;
		int win_x = in_master ? master_x : stack_x;
		int win_width = in_master ? master_width : stack_width;
		int win_height = (height - (count - 1) * gap_inner) / count;
		int win_y = top + row * (win_height + gap_inner);
		if (row == count - 1) win_height = top + height - win_y;
		if (win_width < 1) win_width = 1;
		if (win_height < 1) win_height = 1;

		owl_window_set_tiled(t->window, true);
		place_for_layout(t->window, win_x, win_y, win_width, win_height, update);
		i++;
	}
}

static void arrange_output_layout(
        oxwc_server *server, owl_output *output, bool adjust_scroll, layout_update update
    ) {
	if (!output) return;
	oxwc_output_state *state = get_output_state(server, output);
	if (!state) return;

	rect area = server_get_usable_area(server, output);
	output->tiled_area = (owl_box){area.x, area.y, area.w, area.h};
	if (area.w <= 0 || area.h <= 0) {
		anim_stop(state);
		state->scroll_width = 0;
		state->gesture_active = false;
		return;
	}
	owl_output_request_frame(output);
	ipc_geometry_changed(server);

	oxwc_toplevel *t;

	for (t = server->toplevels; t; t = t->next) {
		if (t->output != output) continue;
		owl_window_set_output(t->window, (t->is_floating && !t->is_fullscreen) ? NULL : output);
		owl_window_set_hidden(t->window, !is_visible(t));
		if (t->window->hidden) {
			owl_window_stop_animation(t->window);
			owl_window_end_resize_wait(t->window);
		}
	}

	oxwc_toplevel *fullscreen = visible_fullscreen_on(server, output);
	if (fullscreen) {
		anim_stop(state);
		state->scroll_width = 0;
		state->gesture_active = false;
		owl_window_set_tiled(fullscreen->window, false);
		place_for_layout(fullscreen->window, output->x, output->y,
		                 output->width, output->height, update);
		owl_window_raise(fullscreen->window);
		return;
	}

	for (t = server->toplevels; t; t = t->next) {
		if (t->output == output && is_visible(t) && t->is_floating) {
			owl_window_set_tiled(t->window, false);
			bool resized = t->window->width != t->float_w || t->window->height != t->float_h;
			bool moved = t->window->x != t->float_x || t->window->y != t->float_y;
			if (resized || (update == LAYOUT_ANIMATE_GEOMETRY && moved)) {
				place_for_layout(t->window, t->float_x, t->float_y, t->float_w, t->float_h, update);
			} else {
				owl_window_move(t->window, t->float_x, t->float_y);
			}
			if (t != state->focused) {
				owl_window_raise(t->window);
			}
		}
	}
	if (state->focused && state->focused->is_floating) {
		owl_window_raise(state->focused->window);
	}

	int n = count_tiled_on(server, output);
	if (n == 0 || tag_state_on(server, state)->layout == OXWC_LAYOUT_TILING) {
		anim_stop(state);
		state->scroll_width = 0;
		state->gesture_active = false;
		if (n == 0) return;
		arrange_tile(server, output, state, area, n, update);
	} else {
		arrange_scroll(server, output, state, area, n, adjust_scroll, update);
	}
}

void arrange_output(oxwc_server *server, owl_output *output, bool adjust_scroll) {
	arrange_output_layout(server, output, adjust_scroll, LAYOUT_IMMEDIATE);
}

/**
 * one line per output for IPC subscribers: selected tags, occupied tags, layout
 * symbol and focused title. only sent when something changed unless forced
 */
void server_format_output(oxwc_server *server, oxwc_output_state *state, char *line, size_t size) {
	unsigned int occupied = 0;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->output == state->output) occupied |= t->tags;
	}

	oxwc_layout layout = server_output_layout(server, state);
	const char *symbol = server->config.layout_symbols[layout]
		? server->config.layout_symbols[layout] : "";
	const char *title = "";
	if (state->focused && is_visible(state->focused) && state->focused->window->title) {
		title = state->focused->window->title;
	}

	snprintf(line, size, "output\t%s\t%u\t%u\t%d\t%s\t%.300s",
	         state->output->name, state->tagset, occupied, state->output == server->active_output,
	         symbol, title);
}

static void server_broadcast_outputs(oxwc_server *server) {
	ipc_state_changed(server);
	if (!server->ipc_subscriber_count) return;
	for (int i = 0; i < server->output_count; i++) {
		oxwc_output_state *state = &server->output_states[i];
		if (!state->output || !state->output->name) continue;
		char line[512];
		server_format_output(server, state, line, sizeof(line));
		if (strcmp(line, state->last_output_event) == 0) continue;
		snprintf(state->last_output_event, sizeof(state->last_output_event), "%s", line);
		ipc_broadcast(server, "%s", line);
	}
}

static void arrange_layout(oxwc_server *server, bool wait_for_resize) {
	for (int i = 0; i < server->output_count; i++) {
		arrange_output_layout(server, server->output_states[i].output, true, wait_for_resize ? LAYOUT_WAIT : LAYOUT_IMMEDIATE);
	}
	server_broadcast_outputs(server);
}

static layout_update geometry_update_on(oxwc_server *server, owl_output *output) {
	oxwc_output_state *state = get_output_state(server, output);
	if (!state || tag_state_on(server, state)->layout != OXWC_LAYOUT_SCROLLING) return LAYOUT_WAIT;
	state->gesture_active = false;
	return LAYOUT_ANIMATE_GEOMETRY;
}

static void arrange_geometry_change(oxwc_server *server, owl_output *output) {
	arrange_output_layout(server, output, true, geometry_update_on(server, output));
	server_broadcast_outputs(server);
}

void arrange(oxwc_server *server) {
	arrange_layout(server, false);
}

static void set_child_env(oxwc_server *server) {
	setenv("WAYLAND_DISPLAY", owl_display_get_socket(server->display), 1);
	setenv("XDG_SESSION_TYPE", "wayland", 1);
	setenv("XDG_CURRENT_DESKTOP", "oxwc", 1);
	setenv("TERM", "xterm-256color", 1);
	setenv("COLORTERM", "truecolor", 1);
	if (server->ipc_path) setenv("OXWC_SOCKET", server->ipc_path, 1);
	const char *x11 = owl_display_get_x11_display(server->display);
	if (x11) setenv("DISPLAY", x11, 1);
}

static void spawn_cmd(oxwc_server *server, const char *cmd) {
	if (!cmd) return;
	if (fork() == 0) {
		setsid();
		reset_child_signals();
		set_child_env(server);
		execl("/bin/sh", "/bin/sh", "-c", cmd, NULL);
		_exit(1);
	}
}

static void spawn_terminal(oxwc_server *server) {
	const char *term = server->config.terminal ? server->config.terminal : "foot";
	spawn_cmd(server, term);
}

void server_notify(oxwc_server *server, const char *title, const char *body) {
	fprintf(stderr, "oxwc: %s: %s\n", title, body ? body : "");
	if (!server || !server->display) return;
	if (fork() == 0) {
		setsid();
		reset_child_signals();
		set_child_env(server);
		execlp("notify-send", "notify-send", "-u", "critical", "-a", "oxwc",
		       title, body ? body : "", (char *)NULL);
		_exit(1);
	}
}

static void killclient(oxwc_server *server) {
	oxwc_toplevel *focused = get_focused(server);
	if (focused) {
		owl_window_close(focused->window);
	}
}

static void update_workspace_states(oxwc_server *server) {
	oxwc_output_state *active = get_active_state(server);
	unsigned int tagset = active ? active->tagset : 0;
	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		if (server->workspaces[i]) {
			uint32_t state = (tagset & (1u << i)) ? OWL_WORKSPACE_STATE_ACTIVE : 0;
			owl_workspace_set_state(server->workspaces[i], state);
		}
	}
	owl_workspace_commit(server->display);
}

static void update_workspace_clients(oxwc_server *server) {
	uint32_t clients[OXWC_MAX_TAGS] = {0};

	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->output != server->active_output) continue;
		for (int i = 0; i < OXWC_MAX_TAGS; i++) {
			if (t->tags & (1u << i)) {
				clients[i]++;
			}
		}
	}

	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		if (server->workspaces[i]) {
			owl_workspace_set_clients(server->workspaces[i], clients[i]);
		}
	}
	owl_workspace_commit(server->display);
}

static void set_active_output(oxwc_server *server, owl_output *output) {
	if (server->active_output == output) return;
	server->active_output = output;
	update_workspace_states(server);
	update_workspace_clients(server);
	broadcast_layout(server);
	server_broadcast_outputs(server);
}

static void focus_first_visible(oxwc_server *server) {
	oxwc_output_state *state = get_active_state(server);
	oxwc_toplevel *fullscreen = visible_fullscreen_on(server, server->active_output);
	if (fullscreen) {
		toplevel_focus(fullscreen);
		return;
	}
	if (state && state->focused && is_focusable_on(state->focused, server->active_output)) {
		owl_window_focus(state->focused->window);
		return;
	}
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (is_focusable_on(t, server->active_output)) {
			toplevel_focus(t);
			return;
		}
	}
	if (state) state->focused = NULL;
}

static bool set_output_tagset(oxwc_server *server, oxwc_output_state *state, unsigned int tagset) {
	if (!state) return false;
	tagset &= all_tags_mask(server);
	if (!tagset || tagset == state->tagset) return false;
	oxwc_tag_state *old_tag = tag_state_on(server, state);
	if (old_tag->layout == OXWC_LAYOUT_SCROLLING) {
		old_tag->scroll_offset = state->scroll_offset;
		old_tag->scroll_focus_id = state->focused ? state->focused->ipc_id : 0;
	}
	anim_stop(state);
	state->gesture_active = false;
	state->scroll_tagset = 0;  // Workspace switches apply their viewport immediately.
	state->prev_tagset = state->tagset;
	state->tagset = tagset;
	const oxwc_tag_state *new_tag = tag_state_on(server, state);
	if (new_tag->layout == OXWC_LAYOUT_SCROLLING) {
		state->scroll_offset = new_tag->scroll_offset;
		for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
			if (t->ipc_id != new_tag->scroll_focus_id || !is_focusable_on(t, state->output)) continue;
			state->focused = t;
			break;
		}
	}
	update_workspace_states(server);
	if (state->output == server->active_output) focus_first_visible(server);
	arrange_layout(server, true);
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->output != state->output || !is_visible(t)) continue;
		owl_window_stop_animation(t->window);
		// An activation-only configure can redraw client decorations at the same size.
		if (t->window->focused && !(t->tags & state->prev_tagset))
			owl_window_wait_for_configure(t->window);
	}
	broadcast_layout(server);
	return true;
}

static void warp_after_workspace_switch(oxwc_server *server) {
	if (server->config.warp_cursor && server->cursor_mode == OXWC_CURSOR_PASSTHROUGH &&
	    get_focused(server)) warp_to_focused(server);
}

static void set_tagset(oxwc_server *server, unsigned int tagset) {
	if (set_output_tagset(server, get_active_state(server), tagset)) {
		warp_after_workspace_switch(server);
	}
}

static void view_tag(oxwc_server *server, int tag_idx) {
	if (tag_idx < 0 || tag_idx >= tag_count(server)) return;
	oxwc_output_state *state = get_active_state(server);
	if (!state) return;
	unsigned int tag = 1u << tag_idx;
	if (tag == state->tagset) {
		if (server->config.tag_back_and_forth && state->prev_tagset) {
			set_tagset(server, state->prev_tagset);
		}
		return;
	}
	set_tagset(server, tag);
}

static bool tag_has_clients(oxwc_server *server, int idx) {
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->output == server->active_output && (t->tags & (1u << idx))) return true;
	}
	return false;
}

static void view_relative_tag(oxwc_server *server, int dir, bool nonempty) {
	int n = tag_count(server);
	int cur = current_tag_index(server);
	for (int step = 1; step <= n; step++) {
		int idx = (cur + dir * step % n + n) % n;
		if (idx == cur) break;
		if (nonempty && !tag_has_clients(server, idx)) continue;
		set_tagset(server, 1u << idx);
		return;
	}
}

static void retag_toplevel(oxwc_server *server, oxwc_toplevel *toplevel, unsigned int tags) {
	if (toplevel->tags == tags) return;
	toplevel->scroll_column_id = 0;
	toplevel->tags = tags;
	oxwc_output_state *state = get_output_state(server, toplevel->output);
	if (state && state->focused == toplevel && !is_visible(toplevel)) {
		state->focused = NULL;
		if (state->output == server->active_output) focus_first_visible(server);
	}
}

static void move_to_tag(oxwc_server *server, int tag_idx) {
	if (tag_idx < 0 || tag_idx >= tag_count(server)) return;
	oxwc_toplevel *focused = get_focused(server);
	if (!focused) return;
	retag_toplevel(server, focused, 1u << tag_idx);
	arrange_layout(server, true);
	update_workspace_clients(server);
}

static void toggle_view_tag(oxwc_server *server, int tag_idx) {
	if (tag_idx < 0 || tag_idx >= tag_count(server)) return;
	oxwc_output_state *state = get_active_state(server);
	if (!state) return;
	unsigned int newtagset = state->tagset ^ (1u << tag_idx);
	if (newtagset) {
		set_tagset(server, newtagset);
	}
}

static void toggle_tag(oxwc_server *server, int tag_idx) {
	if (tag_idx < 0 || tag_idx >= tag_count(server)) return;
	oxwc_toplevel *focused = get_focused(server);
	if (!focused) return;
	unsigned int newtags = focused->tags ^ (1u << tag_idx);
	if (newtags) {
		retag_toplevel(server, focused, newtags);
		arrange_layout(server, true);
		update_workspace_clients(server);
	}
}

static void focus_adjacent(oxwc_server *server, oxwc_toplevel *previous, oxwc_toplevel *target) {
	toplevel_focus(target);
	oxwc_output_state *state = get_output_state(server, target->output);
	if (state) state->gesture_active = false;
	if (!state || !state->scroll_width ||
	    !is_tiled_on(previous, target->output) || !is_tiled_on(target, target->output)) {
		arrange(server);
		return;
	}
	state->scroll_focus_id = target->ipc_id;
	if (!same_scroll_column(previous, target) || !state->scroll_anim.active) {
		double velocity = state->scroll_anim.active ? state->scroll_anim.velocity : 0;
		scroll_to(server, state, scroll_target(server, state, target, previous, state->scroll_offset),
		          velocity, false);
	}
}

static void focus_horizontal(oxwc_server *server, int direction) {
	oxwc_toplevel *focused = get_focused(server);
	if (!focused) {
		focus_first_visible(server);
		return;
	}
	oxwc_output_state *state = get_output_state(server, focused->output);
	bool scrolling = state && state->scroll_width > 0;
	oxwc_toplevel *origin = scrolling && is_tiled(focused) ? scroll_column_first(focused) : focused;
	oxwc_toplevel *first = NULL, *last = NULL, *target = NULL;
	bool passed_origin = false;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!is_focusable_on(t, focused->output)) {
			if (t == origin) {
				passed_origin = true;
				if (direction < 0) target = last;
			}
			continue;
		}
		if (scrolling && is_tiled(t) && t->scroll_row > 0) continue;
		if (!first) first = t;
		if (t == origin) {
			passed_origin = true;
			if (direction < 0) target = last;
		} else if (direction > 0 && passed_origin) {
			target = t;
			break;
		}
		last = t;
	}
	if (!target) target = direction > 0 ? first : last;
	if (!target || (scrolling ? same_scroll_column(focused, target) : focused == target)) return;
	if (scrolling && is_tiled(target)) target = scroll_nearest_row(target, focused);
	focus_adjacent(server, focused, target);
}

static oxwc_toplevel *scroll_row_neighbor(oxwc_toplevel *t, int direction) {
	if (!t->scroll_column_id) return NULL;
	for (oxwc_toplevel *row = direction < 0 ? t->prev : t->next; row;
	     row = direction < 0 ? row->prev : row->next) {
		if (same_scroll_column(t, row) && is_tiled_on(row, t->output)) return row;
	}
	return NULL;
}

static bool focus_scroll_row(oxwc_server *server, int direction) {
	oxwc_toplevel *t = get_focused(server);
	oxwc_output_state *state = get_active_state(server);
	if (!t || !state || !state->scroll_width || !is_tiled_on(t, state->output) || !direction)
		return false;

	oxwc_toplevel *row = scroll_row_neighbor(t, direction);
	if (!row) return false;
	focus_adjacent(server, t, row);
	return true;
}

static void list_unlink(oxwc_server *server, oxwc_toplevel *t) {
	if (t->prev) t->prev->next = t->next;
	else server->toplevels = t->next;
	if (t->next) t->next->prev = t->prev;
	t->next = NULL;
	t->prev = NULL;
}

static void list_insert_after(oxwc_toplevel *t, oxwc_toplevel *target) {
	t->prev = target;
	t->next = target->next;
	if (target->next) target->next->prev = t;
	target->next = t;
}

static void list_insert_before(oxwc_server *server, oxwc_toplevel *t, oxwc_toplevel *target) {
	t->next = target;
	t->prev = target->prev;
	if (target->prev) target->prev->next = t;
	else server->toplevels = t;
	target->prev = t;
}

static oxwc_toplevel *neighboring_column(oxwc_server *server, oxwc_toplevel *focused,
                                        int direction, bool wrap) {
	oxwc_toplevel *previous = NULL, *first = NULL;
	for (oxwc_toplevel *column = server->toplevels; column; column = column->next) {
		if (!is_tiled_on(column, focused->output) || column->scroll_row != 0) continue;
		if (!first) first = column;
		if (direction > 0 && column->scroll_x > focused->scroll_x) return column;
		if (direction < 0 && column->scroll_x == focused->scroll_x && previous) return previous;
		previous = column;
	}
	return wrap ? (direction > 0 ? first : previous) : NULL;
}

static bool scroll_join_or_split(oxwc_server *server, int direction) {
	oxwc_toplevel *t = get_focused(server);
	oxwc_output_state *state = get_active_state(server);
	if (!t || !state || !state->scroll_width || !is_tiled_on(t, state->output) || !direction)
		return false;
	oxwc_toplevel *first = scroll_column_first(t);
	oxwc_toplevel *last = scroll_column_last(t);
	if (first != last) {
		// Anchor the remaining stack while the focused row becomes its own column.
		state->scroll_focus_id = (first == t ? last : first)->ipc_id;
		t->scroll_column_id = 0;
		if (direction < 0 && first != t) {
			list_unlink(server, t);
			list_insert_before(server, t, first);
		} else if (direction > 0 && last != t) {
			list_unlink(server, t);
			list_insert_after(t, last);
		}
	} else {
		oxwc_toplevel *neighbor = neighboring_column(server, t, direction, false);
		if (!neighbor || neighbor->tags != t->tags || neighbor->scroll_rows >= state->scroll_area.h)
			return false;
		last = scroll_column_last(neighbor);
		if (!neighbor->scroll_column_id) neighbor->scroll_column_id = ++server->scroll_next_column_id;
		t->scroll_column_id = neighbor->scroll_column_id;
		t->width = neighbor->width;
		t->preset_index = neighbor->preset_index;
		state->scroll_focus_id = neighbor->ipc_id;
		list_unlink(server, t);
		list_insert_after(t, last);
	}
	arrange_geometry_change(server, state->output);
	return true;
}

static void move_scroll_column(oxwc_server *server, oxwc_toplevel *focused, int direction) {
	oxwc_toplevel *target = neighboring_column(server, focused, direction, true);
	if (!target || same_scroll_column(focused, target)) return;
	bool before = target->scroll_x < focused->scroll_x;
	oxwc_toplevel *first = scroll_column_first(focused);
	oxwc_toplevel *last = scroll_column_last(focused);
	oxwc_toplevel *insert = before ? target : scroll_column_last(target);
	oxwc_toplevel *detached = NULL;
	oxwc_toplevel **tail = &detached;
	for (oxwc_toplevel *row = first; row;) {
		oxwc_toplevel *next = row == last ? NULL : row->next;
		if (same_scroll_column(focused, row) && is_tiled_on(row, focused->output)) {
			list_unlink(server, row);
			*tail = row;
			tail = &row->next;
		}
		row = next;
	}
	while (detached) {
		oxwc_toplevel *row = detached;
		detached = row->next;
		if (before) list_insert_before(server, row, insert);
		else {
			list_insert_after(row, insert);
			insert = row;
		}
	}
	arrange_geometry_change(server, focused->output);
}

/**
 * moves the focused tiled window one slot along the stack, wraps at both ends
 */
static void move_in_stack(oxwc_server *server, int dir) {
	oxwc_toplevel *t = get_focused(server);
	if (!t || !is_tiled(t)) return;

	oxwc_output_state *state = get_active_state(server);
	if (state && state->scroll_width) {
		move_scroll_column(server, t, dir);
		return;
	}

	oxwc_toplevel *target = NULL;
	if (dir > 0) {
		for (oxwc_toplevel *o = t->next; o; o = o->next) {
			if (is_tiled_on(o, t->output)) { target = o; break; }
		}
		if (target) {
			list_unlink(server, t);
			list_insert_after(t, target);
		} else {
			for (oxwc_toplevel *o = server->toplevels; o; o = o->next) {
				if (o != t && is_tiled_on(o, t->output)) { target = o; break; }
			}
			if (!target) return;
			list_unlink(server, t);
			list_insert_before(server, t, target);
		}
	} else {
		for (oxwc_toplevel *o = t->prev; o; o = o->prev) {
			if (is_tiled_on(o, t->output)) { target = o; break; }
		}
		if (target) {
			list_unlink(server, t);
			list_insert_before(server, t, target);
		} else {
			for (oxwc_toplevel *o = server->toplevels; o; o = o->next) {
				if (o != t && is_tiled_on(o, t->output)) target = o;
			}
			if (!target) return;
			list_unlink(server, t);
			list_insert_after(t, target);
		}
	}
	arrange_layout(server, true);
}

static owl_output *output_relative(oxwc_server *server, owl_output *from, int dir) {
	if (server->output_count < 2) return NULL;
	int idx = 0;
	for (int i = 0; i < server->output_count; i++) {
		if (server->output_states[i].output == from) { idx = i; break; }
	}
	int next = (idx + dir + server->output_count) % server->output_count;
	return server->output_states[next].output;
}

static void move_toplevel_to_output(oxwc_server *server, oxwc_toplevel *t, owl_output *out, bool follow) {
	if (!t || !out || t->output == out) return;

	oxwc_output_state *old_state = get_output_state(server, t->output);
	oxwc_output_state *new_state = get_output_state(server, out);
	owl_output *old = t->output;

	if (old_state && old_state->focused == t) {
		old_state->focused = NULL;
		for (oxwc_toplevel *o = server->toplevels; o; o = o->next) {
			if (o != t && is_focusable_on(o, old)) { old_state->focused = o; break; }
		}
	}

	if (t->is_floating && old) {
		t->float_x += out->x - old->x;
		t->float_y += out->y - old->y;
		if (t->float_x + t->float_w > out->x + out->width) t->float_x = out->x + out->width - t->float_w;
		if (t->float_y + t->float_h > out->y + out->height) t->float_y = out->y + out->height - t->float_h;
		if (t->float_x < out->x) t->float_x = out->x;
		if (t->float_y < out->y) t->float_y = out->y;
	}

	t->scroll_column_id = 0;
	t->output = out;
	if (!follow) return;
	if (new_state) {
		t->tags = new_state->tagset;
		new_state->focused = t;
	}
	set_active_output(server, out);
	update_workspace_clients(server);
	owl_window_focus(t->window);
}

static void focus_monitor(oxwc_server *server, int dir) {
	owl_output *out = output_relative(server, server->active_output, dir);
	if (!out) return;

	set_active_output(server, out);
	focus_first_visible(server);
	arrange(server);
}

static void move_to_monitor(oxwc_server *server, int dir) {
	oxwc_toplevel *t = get_focused(server);
	if (!t) return;
	owl_output *out = output_relative(server, t->output, dir);
	if (!out) return;
	move_toplevel_to_output(server, t, out, true);
	arrange_layout(server, true);
}

static void toggle_fullscreen(oxwc_server *server) {
	oxwc_toplevel *t = get_focused(server);
	if (!t) return;
	owl_window_set_fullscreen(t->window, !t->window->fullscreen);
}

static void sync_scroll_column_width(oxwc_server *server, const oxwc_toplevel *t) {
	if (!t->scroll_column_id) return;
	for (oxwc_toplevel *row = server->toplevels; row; row = row->next) {
		if (row == t || !same_scroll_column(t, row)) continue;
		row->width = t->width;
		row->preset_index = t->preset_index;
	}
}

static void toggle_width(oxwc_server *server, int dir) {
	oxwc_toplevel *t = get_focused(server);
	if (!t || t->is_floating) return;

	t->preset_index += dir;
	if (t->preset_index >= OXWC_PRESET_COUNT) t->preset_index = 0;
	if (t->preset_index < 0) t->preset_index = OXWC_PRESET_COUNT - 1;

	t->width.type = OXWC_WIDTH_PROPORTION;
	t->width.value = oxwc_width_presets[t->preset_index];
	sync_scroll_column_width(server, t);
	arrange_geometry_change(server, t->output);
}

static void maximize(oxwc_server *server) {
	oxwc_toplevel *t = get_focused(server);
	if (!t || t->is_floating) return;

	if (t->width.type == OXWC_WIDTH_PROPORTION && t->width.value >= 0.99f) {
		t->preset_index = 1;
		t->width.value = oxwc_width_presets[1];
	} else {
		t->preset_index = -1;
		t->width.type = OXWC_WIDTH_PROPORTION;
		t->width.value = 1.0f;
	}
	sync_scroll_column_width(server, t);
	arrange_geometry_change(server, t->output);
}

static void broadcast_layout(oxwc_server *server) {
	oxwc_layout l = server_current_layout(server);
	const char *sym = server->config.layout_symbols[l] ? server->config.layout_symbols[l] : "";
	ipc_broadcast(server, "layout %s %s", config_layout_name(l), sym);
}

static void set_layout(oxwc_server *server, oxwc_layout layout) {
	if (layout < 0 || layout >= OXWC_LAYOUT_COUNT) return;
	oxwc_output_state *active = get_active_state(server);
	if (!active) return;
	for (int i = 0; i < tag_count(server); i++) {
		if (active->tagset & (1u << i)) active->tag_states[i].layout = layout;
	}
	active->scroll_tagset = 0;
	active->gesture_active = false;
	anim_stop(active);
	arrange_layout(server, true);
	broadcast_layout(server);
}

static void cycle_layout(oxwc_server *server) {
	set_layout(server, (server_current_layout(server) + 1) % OXWC_LAYOUT_COUNT);
}

/**
 * grows/shrinks the master area. in scrolling it resizes the focused column
 * instead (like oxwm)
 */
static void adjust_master_factor(oxwc_server *server, int percent) {
	oxwc_tag_state *ts = current_tag_state(server);
	if (ts->layout == OXWC_LAYOUT_SCROLLING) {
		oxwc_toplevel *t = get_focused(server);
		if (!t || t->is_floating) return;
		float v = t->width.type == OXWC_WIDTH_PROPORTION ? t->width.value : 0.5f;
		v += percent / 100.0f;
		if (v < 0.1f) v = 0.1f;
		if (v > 1.0f) v = 1.0f;
		t->width.type = OXWC_WIDTH_PROPORTION;
		t->width.value = v;
		t->preset_index = -1;
		sync_scroll_column_width(server, t);
		arrange_geometry_change(server, t->output);
		return;
	}
	ts->mfact += percent / 100.0f;
	if (ts->mfact < 0.05f) ts->mfact = 0.05f;
	if (ts->mfact > 0.95f) ts->mfact = 0.95f;
	arrange_layout(server, true);
}

static void inc_num_master(oxwc_server *server, int delta) {
	oxwc_tag_state *ts = current_tag_state(server);
	ts->nmaster += delta;
	if (ts->nmaster < 0) ts->nmaster = 0;
	if (ts->nmaster > 16) ts->nmaster = 16;
	arrange_layout(server, true);
}

static void toggle_gaps(oxwc_server *server) {
	server->gaps_enabled = !server->gaps_enabled;
	for (int i = 0; i < server->output_count; i++) {
		owl_output *output = server->output_states[i].output;
		arrange_output_layout(server, output, true, geometry_update_on(server, output));
	}
	server_broadcast_outputs(server);
}

static void place_floating(oxwc_server *server, oxwc_toplevel *t, rect area) {
	int w = t->float_w;
	int h = t->float_h;
	int x = area.x + (area.w - w) / 2;
	int y = area.y + (area.h - h) / 2;
	switch (server->config.floating_position) {
	case OXWC_FLOAT_TOP_LEFT: x = area.x; y = area.y; break;
	case OXWC_FLOAT_TOP_RIGHT: x = area.x + area.w - w; y = area.y; break;
	case OXWC_FLOAT_BOTTOM_LEFT: x = area.x; y = area.y + area.h - h; break;
	case OXWC_FLOAT_BOTTOM_RIGHT: x = area.x + area.w - w; y = area.y + area.h - h; break;
	case OXWC_FLOAT_TOP_CENTER: y = area.y; break;
	case OXWC_FLOAT_BOTTOM_CENTER: y = area.y + area.h - h; break;
	case OXWC_FLOAT_CENTER_LEFT: x = area.x; break;
	case OXWC_FLOAT_CENTER_RIGHT: x = area.x + area.w - w; break;
	case OXWC_FLOAT_CENTER: break;
	}
	t->float_x = x;
	t->float_y = y;
}

/**
 * a window that starts floating keeps its size (clamped to the usable area)
 * and is placed per floating_position
 */
static void set_floating(oxwc_server *server, oxwc_toplevel *t, bool floating) {
	if (!t || t->is_floating == floating) return;
	t->scroll_column_id = 0;
	t->is_floating = floating;
	if (!floating) return;

	rect area = server_get_usable_area(server, t->output);
	int w = t->window->width > 0 ? t->window->width : area.w / 2;
	int h = t->window->height > 0 ? t->window->height : area.h / 2;
	if (area.w > 0 && w > area.w) w = area.w;
	if (area.h > 0 && h > area.h) h = area.h;
	t->float_w = w;
	t->float_h = h;
	place_floating(server, t, area);
}

static void float_in_place(oxwc_server *server, oxwc_toplevel *t) {
	if (t->is_floating) return;
	set_floating(server, t, true);
	t->float_x = t->window->x;
	t->float_y = t->window->y;
	t->float_w = t->window->width;
	t->float_h = t->window->height;
	arrange(server);
}

static void togglefloating(oxwc_server *server) {
	oxwc_toplevel *t = get_focused(server);
	if (!t || t->is_fullscreen) return;
	set_floating(server, t, !t->is_floating);
	arrange_geometry_change(server, t->output);
}

static oxwc_window_rule *find_window_rule(oxwc_server *server, owl_window *window) {
	for (int i = 0; i < server->config.window_rule_count; i++) {
		oxwc_window_rule *rule = &server->config.window_rules[i];
		if (rule->app_id && (!window->app_id || strcmp(window->app_id, rule->app_id) != 0))
			continue;
		if (rule->title && (!window->title || strcmp(window->title, rule->title) != 0))
			continue;
		if (!rule->app_id && !rule->title)
			continue;
		return rule;
	}
	return NULL;
}

static void animate_entry_neighbor(oxwc_toplevel *entry, bool previous) {
	oxwc_toplevel *neighbor = previous ? entry->prev : entry->next;
	while (neighbor && !is_tiled_on(neighbor, entry->output))
		neighbor = previous ? neighbor->prev : neighbor->next;
	if (neighbor) owl_window_animate_neighbor(neighbor->window, entry->window);
}

static void on_window_create(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = toplevel_create(server, window);
	if (!toplevel) return;

	window->user_data = toplevel;

	oxwc_window_rule *rule = find_window_rule(server, window);
	if (rule) {
		window->blur_background = rule->blur;
		if (rule->tag >= 1 && rule->tag <= tag_count(server)) toplevel->tags = 1u << (rule->tag - 1);
		if (rule->floating) set_floating(server, toplevel, true);
		if (rule->block_screen_capture) {
			owl_window_set_block_out_from(window, OWL_BLOCK_OUT_SCREEN_CAPTURE);
		}
		if (rule->width > 0.0f) {
			if (rule->width <= 1.0f) {
				toplevel->width.type = OXWC_WIDTH_PROPORTION;
				toplevel->width.value = rule->width;
			} else {
				toplevel->width.type = OXWC_WIDTH_FIXED;
				toplevel->width.value = rule->width;
			}
			toplevel->preset_index = -1;
		}
		if (rule->focus && !is_visible(toplevel)) {
			set_output_tagset(server, get_output_state(server, toplevel->output), toplevel->tags);
		}
	}

	if (is_visible(toplevel)) {
		oxwc_output_state *state = get_output_state(server, toplevel->output);
		if (state && !toplevel->is_floating) anim_stop(state);
		toplevel_focus(toplevel);
	}
	arrange_layout(server, true);
	if (server->config.animation_duration_ms > 0 && is_tiled(toplevel) &&
	    !(rule && rule->fullscreen) && !visible_fullscreen_on(server, toplevel->output)) {
		animate_entry_neighbor(toplevel, true);
		animate_entry_neighbor(toplevel, false);
	}
	update_workspace_clients(server);

	if (rule && rule->fullscreen) {
		owl_window_set_fullscreen(window, true);
	}
}

static void on_window_fullscreen(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;
	if (!toplevel) return;

	toplevel->is_fullscreen = window->fullscreen;
	if (toplevel->is_fullscreen && is_visible(toplevel)) {
		toplevel_focus(toplevel);
	}
	layout_update update = geometry_update_on(server, toplevel->output);
	arrange_output_layout(server, toplevel->output, true, update);
	if (update == LAYOUT_ANIMATE_GEOMETRY) {
		owl_window_wait_for_configure(window);
		// A fullscreen transition can change rounding without changing size.
		owl_window_animate_workarea(window);
	} else {
		owl_window_animate_layout(window);
	}
	server_broadcast_outputs(server);
}

static void on_window_destroy(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;
	if (toplevel) {
		owl_output *output = toplevel->output;
		bool affects_layout = is_visible(toplevel) &&
		                      (!toplevel->is_floating || toplevel->is_fullscreen);
		oxwc_output_state *state = get_output_state(server, output);
		if (state && affects_layout) anim_stop(state);

		bool stack_reflows = affects_layout && toplevel->scroll_column_id &&
			(scroll_row_neighbor(toplevel, 1) || scroll_row_neighbor(toplevel, -1));
		layout_update update = !affects_layout ? LAYOUT_IMMEDIATE :
			stack_reflows ? geometry_update_on(server, output) : LAYOUT_WAIT;
		toplevel_destroy(toplevel);
		arrange_output_layout(server, output, true, update);
		server_broadcast_outputs(server);
		update_workspace_clients(server);
	}
}

static void on_window_request_move(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;
	if (!toplevel || toplevel->is_fullscreen) return;

	float_in_place(server, toplevel);
	begin_interactive(toplevel, OXWC_CURSOR_MOVE, 0);
}

static void on_window_request_resize(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;
	if (!toplevel || toplevel->is_fullscreen) return;

	float_in_place(server, toplevel);
	begin_interactive(toplevel, OXWC_CURSOR_RESIZE, window->resize_edges);
}

static void on_window_title_change(owl_display *display, owl_window *window, void *data) {
	server_broadcast_outputs(data);
}

static void on_window_metadata_change(owl_display *display, owl_window *window, void *data) {
	if (window->user_data) ipc_state_changed(data);
}

static void on_window_activate_request(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;
	if (!toplevel) return;

	if (!is_visible(toplevel)) {
		set_output_tagset(server, get_output_state(server, toplevel->output), toplevel->tags);
	}
	toplevel_focus(toplevel);
	arrange(server);
}

static bool on_key_press(owl_display *display, owl_input *input, void *data) {
	oxwc_server *server = data;
	return handle_keybinding(server, input->keysym, input->keysym_base, input->modifiers);
}

/**
 * drives drags and focus follows mouse. focus only changes when the pointer
 * crosses into another window, never during a scroll animation or a warp
 */
static bool on_pointer_motion(owl_display *display, owl_input *input, void *data) {
	oxwc_server *server = data;
	if (!server->warping) server->scroll_warp_output = NULL;
	int x = input->pointer_x;
	int y = input->pointer_y;

	if (server->cursor_mode == OXWC_CURSOR_MOVE) {
		process_cursor_move(server, x, y);
		return true;
	} else if (server->cursor_mode == OXWC_CURSOR_RESIZE) {
		process_cursor_resize(server, x, y);
		return true;
	}

	oxwc_toplevel *toplevel = toplevel_at(server, x, y);
	if (toplevel) {
		oxwc_output_state *state = get_output_state(server, toplevel->output);
		if (state && (state->scroll_anim.active || state->gesture_active)) return false;
	}
	owl_output *out = owl_output_at(display, x, y);
	bool entered_empty_output = !toplevel && out && out != server->active_output;
	if (toplevel == server->hovered && !entered_empty_output) return false;
	server->hovered = toplevel;
	if (server->warping || !server->config.focus_follows_mouse) return false;

	if (!toplevel) {
		if (entered_empty_output) {
			set_active_output(server, out);
			focus_first_visible(server);
			arrange(server);
		}
		return false;
	}
	if (get_focused(server) == toplevel && server->active_output == toplevel->output) return false;
	set_active_output(server, toplevel->output);
	toplevel_focus(toplevel);
	arrange(server);
	return false;
}

static bool on_button_press(owl_display *display, owl_input *input, void *data) {
	oxwc_server *server = data;
	server->scroll_warp_output = NULL;
	int x = input->pointer_x;
	int y = input->pointer_y;

	if (owl_display_popup_at(display, x, y)) return false;

	oxwc_toplevel *toplevel = toplevel_at(server, x, y);
	if (!toplevel) {
		owl_output *out = owl_output_at(display, x, y);
		if (out && out != server->active_output) {
			set_active_output(server, out);
		}
		return false;
	}

	oxwc_output_state *state = get_output_state(server, toplevel->output);
	if (!state || state->focused != toplevel || server->active_output != toplevel->output) {
		set_active_output(server, toplevel->output);
		toplevel_focus(toplevel);
		arrange(server);
	}

	uint32_t relevant_mods = OWL_MOD_SHIFT | OWL_MOD_CTRL | OWL_MOD_ALT | OWL_MOD_SUPER;
	uint32_t mods = input->modifiers & relevant_mods;
	if (!server->config.modkey || mods != server->config.modkey || toplevel->is_fullscreen) {
		return false;
	}

	if (input->button != BTN_LEFT && input->button != BTN_RIGHT) return false;

	float_in_place(server, toplevel);

	if (input->button == BTN_LEFT) {
		begin_interactive(toplevel, OXWC_CURSOR_MOVE, 0);
	} else {
		begin_interactive(toplevel, OXWC_CURSOR_RESIZE, OWL_EDGE_BOTTOM | OWL_EDGE_RIGHT);
	}
	return true;
}

static bool on_button_release(owl_display *display, owl_input *input, void *data) {
	oxwc_server *server = data;
	if (server->cursor_mode == OXWC_CURSOR_PASSTHROUGH) return false;
	reset_cursor_mode(server);
	return true;
}

static void on_workspace_activate(owl_display *display, owl_workspace *workspace, void *data) {
	oxwc_server *server = data;
	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		if (server->workspaces[i] == workspace) {
			view_tag(server, i);
			return;
		}
	}
}

static void on_workspace_deactivate(owl_display *display, owl_workspace *workspace, void *data) {
}

static void apply_layer_rule(owl_display *display, owl_layer_surface *surface, void *data) {
	oxwc_server *server = data;
	oxwc_config *config = &server->config;
	surface->corner_radius = 0;
	surface->shadow_radius = 0;
	surface->shadow_opacity = 0;
	surface->blur_background = false;
	for (int i = config->layer_rule_count - 1; surface->namespace && i >= 0; i--) {
		const oxwc_layer_rule *rule = &config->layer_rules[i];
		if (strcmp(rule->namespace, surface->namespace) != 0) continue;
		surface->corner_radius = rule->radius;
		surface->blur_background = rule->blur;
		if (rule->shadow) {
			surface->shadow_radius = config->shadow_configured ? config->shadow_radius : 16;
			surface->shadow_opacity = config->shadow_configured ? config->shadow_opacity : 0.24f;
		}
		break;
	}
}

static void on_layer_surface_layout_change(owl_display *display, owl_layer_surface *surface, void *data) {
	oxwc_server *server = data;
	arrange_output_layout(server, surface->output, true, LAYOUT_ANIMATE_GEOMETRY);
	server_broadcast_outputs(server);
}

static void on_layer_surface_unmap(owl_display *display, owl_layer_surface *surface, void *data) {
	oxwc_server *server = data;
	on_layer_surface_layout_change(display, surface, data);

	oxwc_toplevel *focused = get_focused(server);
	if (focused) {
		owl_window_focus(focused->window);
	}
}

static void on_render_window(owl_display *display, owl_window *window, void *data) {
	oxwc_server *server = data;
	oxwc_toplevel *toplevel = window->user_data;

	if (!toplevel || toplevel->is_fullscreen) return;

	oxwc_output_state *state = get_output_state(server, toplevel->output);
	bool is_focused = state && toplevel == state->focused;
	const float *color = is_focused ? server->config.border_focused : server->config.border_unfocused;

	owl_render_window_border(window, server->config.border_width, color);
}

static void on_gesture_begin(owl_display *display, owl_gesture *gesture, void *data) {
	oxwc_server *server = data;
	oxwc_output_state *state = get_active_state(server);
	if (gesture->fingers != 3 || !state || !state->scroll_width ||
	    owl_display_is_locked(display)) return;

	if (server->gesture_output) return;
	oxwc_toplevel *column = scroll_column_by_id(server, state->output, state->scroll_focus_id);
	if (!column || state->scroll_width <= column->scroll_width) return;
	server->gesture_output = state->output;
	state->gesture_active = true;
	state->gesture_horizontal = false;
	state->gesture_dx = state->gesture_dy = 0;
	state->gesture_travel = state->gesture_min_travel = state->gesture_max_travel = 0;
	state->gesture_begin_ms = gesture->time_ms;
}

static void on_gesture_update(owl_display *display, owl_gesture *gesture, void *data) {
	oxwc_server *server = data;
	oxwc_output_state *state = get_output_state(server, server->gesture_output);
	if (gesture->fingers != 3 || !state || !state->gesture_active || owl_display_is_locked(display)) return;

	double delta = gesture->dx * 2.0;
	if (!state->gesture_horizontal) {
		state->gesture_dx += gesture->dx;
		state->gesture_dy += gesture->dy;
		double horizontal = fabs(state->gesture_dx);
		double vertical = fabs(state->gesture_dy);
		if (horizontal < 1 || horizontal < vertical) return;
		// A cancelled swipe resumes the destination it interrupted.
		state->gesture_cancel_offset = state->scroll_anim.active ? state->scroll_anim.to : state->scroll_offset;
		anim_stop(state);
		server->scroll_warp_output = NULL;
		state->gesture_horizontal = true;
		state->gesture_start_offset = state->gesture_offset = state->scroll_offset;
		state->gesture_start_focused = scroll_column_by_id(server, state->output, state->scroll_focus_id);
		state->gesture_history_len = 1;
		state->gesture_history[0] = (oxwc_gesture_event){.timestamp_ms = state->gesture_begin_ms};
		delta = state->gesture_dx * 2.0;
	}
	state->gesture_travel += delta;
	state->gesture_min_travel = fmin(state->gesture_min_travel, state->gesture_travel);
	state->gesture_max_travel = fmax(state->gesture_max_travel, state->gesture_travel);
	double previous = state->gesture_offset;
	state->gesture_offset = scroll_clamp(state, previous + delta);
	if (state->gesture_history_len == OXWC_GESTURE_HISTORY_SIZE) {
		memmove(state->gesture_history, state->gesture_history + 1,
		        (OXWC_GESTURE_HISTORY_SIZE - 1) * sizeof(*state->gesture_history));
		state->gesture_history_len--;
	}
	state->gesture_history[state->gesture_history_len++] = (oxwc_gesture_event){
		.dx = state->gesture_offset - previous, .timestamp_ms = gesture->time_ms,
	};
	if (owl_output_get_refresh_mhz(state->output) <= 0)
		scroll_place(server, state, state->gesture_offset);
	else if (lround(state->gesture_offset) != lround(state->scroll_offset))
		owl_output_request_frame(state->output);
}

static double calculate_gesture_velocity(const oxwc_output_state *state, uint64_t now) {
	double distance = 0;
	uint64_t first = now;
	for (int i = state->gesture_history_len - 1; i > 0; i--) {
		const oxwc_gesture_event *event = &state->gesture_history[i];
		uint64_t previous = state->gesture_history[i - 1].timestamp_ms;
		if (previous > now || now - previous > OXWC_GESTURE_HISTORY_MS) break;
		// A reversal starts a new run of motion. Ignore the earlier direction.
		if (distance * event->dx < 0) break;
		distance += event->dx;
		first = previous;
	}
	return now > first ? distance / (double)(now - first) : 0;
}

static void on_gesture_end(owl_display *display, owl_gesture *gesture, void *data) {
	oxwc_server *server = data;
	if (gesture->fingers != 3) return;
	oxwc_output_state *state = get_output_state(server, server->gesture_output);
	server->gesture_output = NULL;
	if (!state || !state->gesture_active) return;
	state->gesture_active = false;
	if (!state->gesture_horizontal || owl_display_is_locked(display)) return;

	double start = state->gesture_start_offset;
	oxwc_toplevel *previous = state->gesture_start_focused;
	state->gesture_start_focused = NULL;
	if (previous && !is_tiled_on(previous, state->output)) previous = NULL;
	if (gesture->cancelled) {
		double target = state->gesture_cancel_offset;
		if (previous) target = scroll_target(server, state, previous, NULL, target);
		scroll_to(server, state, target, 0, true);
		return;
	}

	// Project at most one viewport beyond the point where the fingers lifted.
	double viewport = state->scroll_area.w;
	double velocity = calculate_gesture_velocity(state, gesture->time_ms);
	double momentum = velocity * 120;
	double projected = scroll_clamp(state, state->gesture_offset + fmin(viewport, fmax(-viewport, momentum)));
	double reference = previous ? scroll_center(state, previous) : start;
	double desired_center = reference + projected - start;
	double best_distance = INFINITY, best_focus_distance = INFINITY, best_target = start;
	oxwc_toplevel *best = NULL;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!is_tiled_on(t, state->output) || t->scroll_row != 0) continue;
		double target = scroll_target(server, state, t, previous, start);
		double distance = fabs(target - projected);
		double focus_distance = fabs(scroll_center(state, t) - desired_center);
		if (distance < best_distance || (distance == best_distance && focus_distance < best_focus_distance)) {
			best_distance = distance;
			best_focus_distance = focus_distance;
			best_target = target;
			best = t;
		}
	}
	if (!best) return;
	// A deliberate short swipe should advance even when the nearest snap
	// is the starting column or both columns share the same scroll offset.
	double travel = state->gesture_travel;
	double backtrack = travel < 0 ? travel - state->gesture_min_travel : state->gesture_max_travel - travel;
	bool intentional = fabs(travel) >= 8 && backtrack < fmax(8, fabs(travel) / 3);
	if (previous && same_scroll_column(best, previous) && intentional) {
		oxwc_toplevel *neighbor = neighboring_column(server, previous, travel < 0 ? -1 : 1, false);
		if (neighbor) {
			best = neighbor;
			best_target = scroll_target(server, state, best, previous, start);
		}
	}

	if (previous)
		best = same_scroll_column(best, previous) ? previous : scroll_nearest_row(best, previous);

	if (state->output == server->active_output) {
		toplevel_focus(best);
	} else if (state->focused != best) {
		state->focused = best;
		owl_output_request_frame(state->output);
	}
	state->scroll_focus_id = best->ipc_id;
	// The last input batch may have arrived after the last painted frame.
	if (scroll_place(server, state, state->gesture_offset)) owl_output_request_frame(state->output);
	scroll_to(server, state, best_target, velocity, true);
}

static oxwc_output_config *find_output_config(oxwc_server *server, const char *name) {
	for (int i = 0; i < server->config.output_config_count; i++) {
		if (strcasecmp(server->config.output_configs[i].name, name) == 0) {
			return &server->config.output_configs[i];
		}
	}
	return NULL;
}

static void apply_output_config(oxwc_server *server, owl_output *output) {
	oxwc_output_config *cfg = find_output_config(server, output->name);
	if (!cfg) return;

	if (cfg->off) {
		fprintf(stderr, "oxwc: output %s disabled by config\n", output->name);
		return;
	}

	if (cfg->mode_set) {
		if (owl_output_set_mode(output, cfg->width, cfg->height, cfg->refresh)) {
			fprintf(stderr, "oxwc: output %s mode set to %dx%d\n",
				output->name, cfg->width, cfg->height);
		} else {
			fprintf(stderr, "oxwc: output %s mode %dx%d not found\n",
				output->name, cfg->width, cfg->height);
		}
	}

	owl_output_set_scale(output, cfg->scale);

	if (cfg->position_set) {
		owl_output_set_position(output, cfg->x, cfg->y);
	}
}

static void on_output_connect(owl_display *display, owl_output *output, void *data) {
	oxwc_server *server = data;

	apply_output_config(server, output);

	if (server->output_count < OXWC_MAX_OUTPUTS) {
		for (int i = 0; i < server->output_count; i++) {
			if (server->output_states[i].output == output) return;
		}
		memset(&server->output_states[server->output_count], 0, sizeof(oxwc_output_state));
		server->output_states[server->output_count].output = output;
		init_output_tags(server, &server->output_states[server->output_count]);
		server->output_count++;

		if (!server->active_output) {
			for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
				if (!t->output) t->output = output;
			}
			set_active_output(server, output);
			if (!owl_display_is_locked(display)) focus_first_visible(server);
		}

		arrange_output(server, output, true);
		ipc_state_changed(server);
	}
}

static void on_output_disconnect(owl_display *display, owl_output *output, void *data) {
	oxwc_server *server = data;
	if (server->shutting_down) return;
	if (server->gesture_output == output) server->gesture_output = NULL;
	if (server->scroll_warp_output == output) server->scroll_warp_output = NULL;
	bool was_active = server->active_output == output;
	oxwc_toplevel *was_focused = was_active ? get_focused(server) : NULL;

	for (int i = 0; i < server->output_count; i++) {
		if (server->output_states[i].output == output) {
			memmove(&server->output_states[i], &server->output_states[i + 1],
			        (server->output_count - i - 1) * sizeof(oxwc_output_state));
			server->output_count--;
			break;
		}
	}

	if (was_active) {
		server->active_output = server->output_count > 0
			? server->output_states[0].output : NULL;
	}

	oxwc_output_state *fallback = get_active_state(server);
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (t->scroll_output == output) t->scroll_output = NULL;
		if (t->output == output) {
			t->output = server->active_output;
			if (fallback) t->tags = fallback->tagset;
			else owl_window_set_hidden(t->window, true);
		}
	}
	if (was_active && fallback && !owl_display_is_locked(display)) {
		if (was_focused) fallback->focused = was_focused;
		focus_first_visible(server);
	}
	update_workspace_states(server);
	update_workspace_clients(server);

	arrange_layout(server, true);
}

static void on_output_change(owl_display *display, owl_output *output, void *data) {
	ipc_state_changed(data);
}

static void on_lock_change(owl_display *display, void *data) {
	oxwc_server *server = data;
	if (owl_display_is_locked(display)) {
		oxwc_output_state *state = get_output_state(server, server->gesture_output);
		server->scroll_warp_output = NULL;
		server->gesture_output = NULL;
		if (state && state->gesture_active) {
			state->gesture_active = false;
			if (state->gesture_horizontal)
				scroll_place(server, state, state->gesture_cancel_offset);
			state->gesture_start_focused = NULL;
		}
	}
	ipc_state_changed(server);
}

static void init_tag_states(oxwc_server *server) {
	for (int i = 0; i < server->output_count; i++) {
		init_output_tags(server, &server->output_states[i]);
	}
	server->gaps_enabled = server->config.gaps_enabled;
}

/**
 * recreates the ext-workspace list when tags change on reload
 * windows on removed tags go to the first tag
 */
static void sync_workspaces(oxwc_server *server) {
	int n = tag_count(server);
	bool changed = false;
	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		owl_workspace *ws = server->workspaces[i];
		const char *want = i < n ? server->config.tag_names[i] : NULL;
		if ((ws == NULL) != (want == NULL)) { changed = true; break; }
		if (ws && want && (!ws->name || strcmp(ws->name, want) != 0)) { changed = true; break; }
	}
	if (!changed) return;

	for (int i = 0; i < OXWC_MAX_TAGS; i++) {
		if (server->workspaces[i]) {
			owl_workspace_destroy(server->workspaces[i]);
			server->workspaces[i] = NULL;
		}
	}
	for (int i = 0; i < n; i++) {
		server->workspaces[i] = owl_workspace_create(server->display, server->config.tag_names[i]);
	}

	unsigned int mask = all_tags_mask(server);
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		if (!(t->tags & mask)) {
			t->scroll_column_id = 0;
			t->tags = 1;
		}
	}
	for (int i = 0; i < server->output_count; i++) {
		oxwc_output_state *state = &server->output_states[i];
		if (!(state->tagset & mask)) state->tagset = 1;
		state->prev_tagset &= mask;
	}

	update_workspace_states(server);
	update_workspace_clients(server);
}

static void apply_display_config(oxwc_server *server) {
	owl_set_animation_duration(server->display, server->config.animation_duration_ms);
	owl_set_background_blur(server->display, server->config.blur_strength, server->config.blur_passes);
	owl_set_corner_radius(server->display, server->config.corner_radius);
	owl_set_shadow(server->display, server->config.shadow_radius, server->config.shadow_opacity);
	owl_set_inactive_dim(server->display, server->config.inactive_dim);
	owl_set_keyboard_repeat(server->display, server->config.repeat_rate, server->config.repeat_delay);
	owl_set_keyboard_layout(server->display, server->config.xkb_layout,
	                        server->config.xkb_variant, server->config.xkb_options);
	owl_set_touchpad_config(server->display, server->config.tap_to_click,
	                        server->config.natural_scroll, server->config.accel_profile);
	owl_set_scroll_factor(server->display, server->config.scroll_factor,
	                      server->config.touchpad_scroll_factor);
	if (server->config.cursor_theme) setenv("XCURSOR_THEME", server->config.cursor_theme, 1);
	if (server->config.cursor_size > 0) {
		char size[16];
		snprintf(size, sizeof(size), "%d", server->config.cursor_size);
		setenv("XCURSOR_SIZE", size, 1);
	}
	owl_set_cursor_theme(server->display, server->config.cursor_theme, server->config.cursor_size);
	owl_display_set_xwayland_unscaled(server->display, server->config.xwayland_unscaled);
}

void server_apply_config(oxwc_server *server) {
	server->ipc_config_generation++;
	apply_display_config(server);
	int layer_count;
	owl_layer_surface **layers = owl_display_get_layer_surfaces(server->display, &layer_count);
	for (int i = 0; i < layer_count; i++) apply_layer_rule(server->display, layers[i], server);

	for (int i = 0; i < server->output_count; i++) {
		apply_output_config(server, server->output_states[i].output);
	}

	init_tag_states(server);
	sync_workspaces(server);
	arrange_layout(server, true);
	broadcast_layout(server);
	ipc_broadcast(server, "config reloaded");
}

bool server_init(oxwc_server *server, const char *config_path) {
	memset(server, 0, sizeof(oxwc_server));
	server->ipc_fd = -1;

	server->display = owl_display_create();
	if (!server->display) {
		fprintf(stderr, "oxwc: failed to create owl display\n");
		return false;
	}

	config_init(server, config_path);
	server->ipc_config_generation = 1;
	server->gaps_enabled = server->config.gaps_enabled;
	ipc_init(server);

	apply_display_config(server);

	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_CREATE, on_window_create, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_DESTROY, on_window_destroy, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_FULLSCREEN, on_window_fullscreen, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_TITLE_CHANGE, on_window_title_change, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_APP_ID_CHANGE, on_window_metadata_change, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_URGENCY_CHANGE, on_window_metadata_change, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_REQUEST_MOVE, on_window_request_move, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_REQUEST_RESIZE, on_window_request_resize, server);
	owl_set_window_callback(server->display, OWL_WINDOW_EVENT_ACTIVATE_REQUEST, on_window_activate_request, server);

	owl_set_input_callback(server->display, OWL_INPUT_EVENT_KEY_PRESS, on_key_press, server);
	owl_set_input_callback(server->display, OWL_INPUT_EVENT_POINTER_MOTION, on_pointer_motion, server);
	owl_set_input_callback(server->display, OWL_INPUT_EVENT_BUTTON_PRESS, on_button_press, server);
	owl_set_input_callback(server->display, OWL_INPUT_EVENT_BUTTON_RELEASE, on_button_release, server);

	owl_set_workspace_callback(server->display, OWL_WORKSPACE_EVENT_ACTIVATE, on_workspace_activate, server);
	owl_set_workspace_callback(server->display, OWL_WORKSPACE_EVENT_DEACTIVATE, on_workspace_deactivate, server);

	owl_set_layer_surface_callback(server->display, OWL_LAYER_SURFACE_EVENT_CREATE, apply_layer_rule, server);
	owl_set_layer_surface_callback(server->display, OWL_LAYER_SURFACE_EVENT_MAP,
	                               on_layer_surface_layout_change, server);
	owl_set_layer_surface_callback(server->display, OWL_LAYER_SURFACE_EVENT_UNMAP, on_layer_surface_unmap, server);
	owl_set_layer_surface_callback(server->display, OWL_LAYER_SURFACE_EVENT_LAYOUT_CHANGE,
	                               on_layer_surface_layout_change, server);

	owl_set_output_callback(server->display, OWL_OUTPUT_EVENT_CONNECT, on_output_connect, server);
	owl_set_output_callback(server->display, OWL_OUTPUT_EVENT_DISCONNECT, on_output_disconnect, server);
	owl_set_output_callback(server->display, OWL_OUTPUT_EVENT_CHANGED, on_output_change, server);

	owl_set_gesture_callback(server->display, OWL_GESTURE_SWIPE_BEGIN, on_gesture_begin, server);
	owl_set_gesture_callback(server->display, OWL_GESTURE_SWIPE_UPDATE, on_gesture_update, server);
	owl_set_gesture_callback(server->display, OWL_GESTURE_SWIPE_END, on_gesture_end, server);

	owl_set_output_frame_callback(server->display, on_output_frame, server);
	owl_set_render_callback(server->display, on_render_window, server);
	owl_set_lock_callback(server->display, on_lock_change, server);

	server->cursor_mode = OXWC_CURSOR_PASSTHROUGH;

	int output_count = 0;
	owl_output **outputs = owl_display_get_outputs(server->display, &output_count);
	server->output_count = output_count < OXWC_MAX_OUTPUTS ? output_count : OXWC_MAX_OUTPUTS;
	for (int i = 0; i < server->output_count; i++) {
		memset(&server->output_states[i], 0, sizeof(oxwc_output_state));
		server->output_states[i].output = outputs[i];
		init_output_tags(server, &server->output_states[i]);
		apply_output_config(server, outputs[i]);
	}
	server->active_output = server->output_count > 0 ? outputs[0] : NULL;

	sync_workspaces(server);

	g_server = server;

	return true;
}

/**
 * lets autostart find commands such as oxwc-msg next to the compositor
 */
static void prepend_exe_dir_to_path(void) {
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0) return;
	exe[n] = '\0';
	char *slash = strrchr(exe, '/');
	if (!slash) return;
	*slash = '\0';

	const char *old = getenv("PATH");
	char path[PATH_MAX * 4];
	snprintf(path, sizeof(path), "%s:%s", exe, old ? old : "/usr/bin:/bin");
	setenv("PATH", path, 1);
}

void server_run(oxwc_server *server, const char *startup_cmd) {
	prepend_exe_dir_to_path();
	if (!startup_cmd) {
		startup_cmd = server->config.startup_cmd;
	}
	spawn_cmd(server, startup_cmd);
	for (int i = 0; i < server->config.autostart_count; i++) {
		spawn_cmd(server, server->config.autostart[i]);
	}

	fprintf(stderr, "oxwc: running on %s\n", owl_display_get_socket(server->display));
	owl_display_run(server->display);
}

void server_cleanup(oxwc_server *server) {
	server->shutting_down = true;
	if (server->resize_idle) {
		wl_event_source_remove(server->resize_idle);
		server->resize_idle = NULL;
	}
	ipc_cleanup(server);
	config_cleanup(server);
	owl_display_destroy(server->display);
}

static void focus_stack_remove(oxwc_server *server, oxwc_toplevel *toplevel) {
	for (int i = 0; i < server->focus_stack_len; i++) {
		if (server->focus_stack[i].toplevel == toplevel) {
			memmove(&server->focus_stack[i], &server->focus_stack[i + 1],
			        (server->focus_stack_len - i - 1) * sizeof(oxwc_focus_entry));
			server->focus_stack_len--;
			return;
		}
	}
}

static void focus_stack_push(oxwc_server *server, oxwc_toplevel *toplevel) {
	focus_stack_remove(server, toplevel);

	if (server->focus_stack_len >= OXWC_FOCUS_STACK_SIZE) {
		memmove(&server->focus_stack[0], &server->focus_stack[1],
		        (OXWC_FOCUS_STACK_SIZE - 1) * sizeof(oxwc_focus_entry));
		server->focus_stack_len = OXWC_FOCUS_STACK_SIZE - 1;
	}

	server->focus_stack[server->focus_stack_len++] = (oxwc_focus_entry){
		.toplevel = toplevel,
	};
}

static oxwc_focus_entry *focus_stack_get_previous(oxwc_server *server, owl_output *output) {
	for (int i = server->focus_stack_len - 1; i >= 0; i--) {
		oxwc_focus_entry *entry = &server->focus_stack[i];
		if (entry->toplevel && is_focusable_on(entry->toplevel, output)) {
			return entry;
		}
	}
	return NULL;
}

oxwc_toplevel *toplevel_create(oxwc_server *server, owl_window *window) {
	oxwc_toplevel *toplevel = calloc(1, sizeof(oxwc_toplevel));
	if (!toplevel) {
		return NULL;
	}

	toplevel->server = server;
	toplevel->window = window;
	toplevel->ipc_id = ++server->ipc_next_window_id;
	oxwc_output_state *active = get_active_state(server);
	toplevel->tags = active ? active->tagset : 1;
	toplevel->is_fullscreen = false;
	toplevel->preset_index = 1;
	toplevel->width.type = OXWC_WIDTH_PROPORTION;
	toplevel->width.value = oxwc_width_presets[1];
	toplevel->output = server->active_output;

	oxwc_output_state *state = get_output_state(server, toplevel->output);
	oxwc_toplevel *focused = state ? state->focused : NULL;

	if (focused && state->scroll_width && is_tiled_on(focused, toplevel->output))
		focused = scroll_column_last(focused);
	if (focused) {
		toplevel->prev = focused;
		toplevel->next = focused->next;
		if (focused->next) {
			focused->next->prev = toplevel;
		}
		focused->next = toplevel;
	} else {
		toplevel->next = server->toplevels;
		if (server->toplevels) {
			server->toplevels->prev = toplevel;
		}
		server->toplevels = toplevel;
	}
	server->toplevel_count++;

	return toplevel;
}

void toplevel_destroy(oxwc_toplevel *toplevel) {
	if (!toplevel) {
		return;
	}

	oxwc_server *server = toplevel->server;
	oxwc_output_state *state = get_output_state(server, toplevel->output);

	focus_stack_remove(server, toplevel);

	if (state && state->focused == toplevel) {
		state->focused = state->scroll_width ? scroll_row_neighbor(toplevel, 1) : NULL;
		if (!state->focused && state->scroll_width) state->focused = scroll_row_neighbor(toplevel, -1);
		if (!state->focused) {
			oxwc_focus_entry *entry = focus_stack_get_previous(server, toplevel->output);
			if (entry) state->focused = entry->toplevel;
		}
		if (!state->focused) {
			for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
				if (t == toplevel || !is_focusable_on(t, state->output)) continue;
				state->focused = t;
				break;
			}
		}
		if (state->focused && server->active_output == state->output)
			owl_window_focus(state->focused->window);
	}
	for (int i = 0; i < server->output_count; i++) {
		if (server->output_states[i].gesture_start_focused == toplevel) {
			server->output_states[i].gesture_start_focused = NULL;
		}
	}
	if (server->grabbed == toplevel) {
		if (server->resize_idle) {
			wl_event_source_remove(server->resize_idle);
			server->resize_idle = NULL;
		}
		server->grabbed = NULL;
		server->cursor_mode = OXWC_CURSOR_PASSTHROUGH;
	}
	if (server->hovered == toplevel) server->hovered = NULL;

	list_unlink(server, toplevel);

	server->toplevel_count--;
	free(toplevel);
}

void toplevel_focus(oxwc_toplevel *toplevel) {
	if (!toplevel) {
		return;
	}

	oxwc_server *server = toplevel->server;
	oxwc_output_state *state = get_output_state(server, toplevel->output);

	if (state && state->focused == toplevel && toplevel->window->focused) {
		return;
	}

	if (state) {
		state->focused = toplevel;
	}
	focus_stack_push(server, toplevel);
	owl_window_focus(toplevel->window);
	owl_output_request_frame(toplevel->output);
	server_broadcast_outputs(server);
}

static bool toplevel_contains(oxwc_toplevel *toplevel, int x, int y) {
	return owl_window_contains(toplevel->window, x, y);
}

/**
 * checks fullscreen first, then floating, then tiled
 */
oxwc_toplevel *toplevel_at(oxwc_server *server, int x, int y) {
	owl_output *output = owl_output_at(server->display, x, y);
	oxwc_toplevel *toplevel;
	for (toplevel = server->toplevels; toplevel; toplevel = toplevel->next) {
		if (toplevel->output != output) continue;
		if (is_visible(toplevel) && toplevel->is_fullscreen && toplevel_contains(toplevel, x, y))
			return toplevel;
	}
	for (toplevel = server->toplevels; toplevel; toplevel = toplevel->next) {
		if (is_visible(toplevel) && toplevel->is_floating && toplevel_contains(toplevel, x, y))
			return toplevel;
	}
	for (toplevel = server->toplevels; toplevel; toplevel = toplevel->next) {
		if (toplevel->output != output) continue;
		if (is_tiled(toplevel) && toplevel_contains(toplevel, x, y))
			return toplevel;
	}
	return NULL;
}

// Wait until the destination is visible before moving the pointer into it.
static void warp_to_focused(oxwc_server *server) {
	oxwc_toplevel *t = get_focused(server);
	owl_output *output = t ? t->output : server->active_output;
	if (!output) return;
	oxwc_output_state *state = get_output_state(server, output);
	if (state && state->scroll_anim.active) {
		server->scroll_warp_output = output;
		return;
	}
	server->scroll_warp_output = NULL;

	int cx = output->x + output->width / 2;
	int cy = output->y + output->height / 2;
	if (t && t->window) {
		owl_window *w = t->window;
		cx = w->x + w->width / 2;
		cy = w->y + w->height / 2;
		if (cx < output->x) cx = output->x;
		if (cx >= output->x + output->width) cx = output->x + output->width - 1;
		if (cy < output->y) cy = output->y;
		if (cy >= output->y + output->height) cy = output->y + output->height - 1;
	}
	server->warping = true;
	owl_display_warp_pointer(server->display, cx, cy);
	server->warping = false;
}

static bool action_moves_focus(oxwc_action action) {
	switch (action) {
	case ACTION_FOCUS_NEXT:
	case ACTION_FOCUS_PREV:
	case ACTION_SCROLL_FOCUS_ROW:
	case ACTION_FOCUS_MONITOR:
	case ACTION_MOVE_NEXT:
	case ACTION_MOVE_PREV:
		return true;
	default:
		return false;
	}
}

static uint64_t ipc_positive_number(const char *text) {
	if (*text == '\0' || strspn(text, "0123456789") != strlen(text)) return 0;
	errno = 0;
	unsigned long long number = strtoull(text, NULL, 10);
	return errno ? 0 : number;
}

static oxwc_output_state *ipc_output_by_name(oxwc_server *server, const char *name) {
	for (int i = 0; i < server->output_count; i++) {
		oxwc_output_state *state = &server->output_states[i];
		if (state->output->name && strcmp(state->output->name, name) == 0) return state;
	}
	return NULL;
}

static bool parse_ipc_output_mode(const char *mode, int *width, int *height, int *refresh) {
	char *end;
	if (*mode < '0' || *mode > '9') return false;
	long w = strtol(mode, &end, 10);
	if (w < 1 || w > UINT16_MAX || *end != 'x') return false;

	const char *size = end + 1;
	if (*size < '0' || *size > '9') return false;
	long h = strtol(size, &end, 10);
	if (h < 1 || h > UINT16_MAX) return false;

	*refresh = 0;
	if (*end == '@') {
		const char *rate = end + 1;
		if (strspn(rate, "0123456789.") != strlen(rate)) return false;
		double mhz = strtod(rate, &end) * 1000;
		if (mhz < 1 || mhz > INT_MAX) return false;
		*refresh = (int)lround(mhz);
	}
	if (*end) return false;

	*width = (int)w;
	*height = (int)h;
	return true;
}

const char *server_ipc_control(oxwc_server *server, const char *action, char *const args[], int count) {
	enum {
		FOCUS_WINDOW, CLOSE_WINDOW, MOVE_WINDOW, SET_FULLSCREEN, SET_FLOATING,
		FOCUS_OUTPUT, ACTIVATE_WORKSPACE, TOGGLE_WORKSPACE, SET_LAYOUT, SET_POWER, SET_OUTPUT_MODE,
	};
	static const struct { const char *name; int arguments; int operation; } controls[] = {
		{"focus-window", 1, FOCUS_WINDOW},
		{"close-window", 1, CLOSE_WINDOW},
		{"move-window", 3, MOVE_WINDOW},
		{"set-window-fullscreen", 2, SET_FULLSCREEN},
		{"set-window-floating", 2, SET_FLOATING},
		{"focus-output", 1, FOCUS_OUTPUT},
		{"activate-workspace", 2, ACTIVATE_WORKSPACE},
		{"toggle-workspace", 2, TOGGLE_WORKSPACE},
		{"set-layout", 2, SET_LAYOUT},
		{"set-output-power", 2, SET_POWER},
		{"set-output-mode", 2, SET_OUTPUT_MODE},
	};
	int operation = -1;
	for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
		if (strcmp(action, controls[i].name) != 0) continue;
		if (count != controls[i].arguments) return "invalid argument count";
		operation = controls[i].operation;
		break;
	}
	if (operation < 0) return "unknown control";
	if (owl_display_is_locked(server->display)) return "session is locked";

	oxwc_toplevel *window = NULL;
	oxwc_output_state *state = NULL;
	if (operation <= SET_FLOATING) {
		uint64_t id = ipc_positive_number(args[0]);
		if (!id) return "invalid window ID";
		for (window = server->toplevels; window && window->ipc_id != id; window = window->next) {}
		if (!window) return "unknown window";
	}
	if (operation >= FOCUS_OUTPUT || operation == MOVE_WINDOW) {
		state = ipc_output_by_name(server, args[operation == MOVE_WINDOW ? 1 : 0]);
		if (!state) return "unknown output";
	}

	unsigned int tag = 0;
	if (operation == ACTIVATE_WORKSPACE || operation == TOGGLE_WORKSPACE || operation == MOVE_WINDOW) {
		uint64_t number = ipc_positive_number(args[operation == MOVE_WINDOW ? 2 : 1]);
		if (!number || number > (uint64_t)tag_count(server)) return "invalid workspace";
		tag = 1u << (number - 1);
	}
	bool enabled = false;
	if (operation == SET_FULLSCREEN || operation == SET_FLOATING || operation == SET_POWER) {
		enabled = strcmp(args[1], "on") == 0;
		if (!enabled && strcmp(args[1], "off") != 0) return "expected on or off";
	}

	switch (operation) {
	case FOCUS_WINDOW:
		if (!window->output) return "window has no output";
		set_active_output(server, window->output);
		on_window_activate_request(server->display, window->window, server);
		break;
	case CLOSE_WINDOW:
		owl_window_close(window->window);
		break;
	case MOVE_WINDOW: {
		bool moved_focused = window->output != state->output && get_focused(server) == window;
		move_toplevel_to_output(server, window, state->output, false);
		retag_toplevel(server, window, tag);
		update_workspace_clients(server);
		if (moved_focused) focus_first_visible(server);
		arrange_layout(server, true);
		break;
	}
	case SET_FULLSCREEN:
		if (window->is_fullscreen != enabled) owl_window_set_fullscreen(window->window, enabled);
		break;
	case SET_FLOATING:
		if (window->is_fullscreen) return "window is fullscreen";
		set_floating(server, window, enabled);
		arrange_geometry_change(server, window->output);
		break;
	case FOCUS_OUTPUT:
		set_active_output(server, state->output);
		focus_first_visible(server);
		arrange(server);
		break;
	case ACTIVATE_WORKSPACE:
	case TOGGLE_WORKSPACE: {
		if (operation == TOGGLE_WORKSPACE) tag ^= state->tagset;
		if (!tag) return "cannot deselect the last workspace";
		bool switched_output = state->output != server->active_output;
		set_active_output(server, state->output);
		bool switched_workspace = set_output_tagset(server, state, tag);
		if (!switched_workspace) {
			focus_first_visible(server);
			arrange(server);
		}
		if (switched_workspace || switched_output) warp_after_workspace_switch(server);
		break;
	}
	case SET_LAYOUT: {
		oxwc_layout layout = config_layout_from_name(args[1]);
		if (layout == OXWC_LAYOUT_ERROR) return "invalid layout";
		for (int i = 0; i < tag_count(server); i++) {
			if (state->tagset & (1u << i)) state->tag_states[i].layout = layout;
		}
		state->scroll_tagset = 0;
		state->gesture_active = false;
		anim_stop(state);
		arrange_output_layout(server, state->output, true, LAYOUT_WAIT);
		server_broadcast_outputs(server);
		broadcast_layout(server);
		break;
	}
	case SET_OUTPUT_MODE: {
		int width, height, refresh;
		if (!parse_ipc_output_mode(args[1], &width, &height, &refresh))
			return "expected WIDTHxHEIGHT[@HZ]";
		owl_output *output = state->output;
		if (owl_output_is_powered_off(output)) return "output is powered off";
		int old_width = output->width, old_height = output->height;
		if (!owl_output_set_mode(output, width, height, refresh))
			return "could not set output mode";
		if (output->width != old_width || output->height != old_height) {
			anim_stop(state);
			arrange_output_layout(server, output, true, LAYOUT_WAIT);
		}
		break;
	}
	case SET_POWER:
		owl_output_set_power(state->output, enabled);
		if (owl_output_is_powered_off(state->output) == enabled) return "output power unchanged";
		break;
	}
	return NULL;
}


bool server_dispatch(
        oxwc_server *server,
        oxwc_action action,
        int32_t int_arg,
        const char *str_arg
    ) {
	switch (action) {
	case ACTION_SPAWN:
		spawn_cmd(server, str_arg);
		break;
	case ACTION_SPAWN_TERMINAL:
		spawn_terminal(server);
		break;
	case ACTION_KILL:
		killclient(server);
		break;
	case ACTION_QUIT:
		owl_display_terminate(server->display);
		break;
	case ACTION_RELOAD_CONFIG:
		if (config_reload(server)) server_apply_config(server);
		break;
	case ACTION_FOCUS_NEXT:
		focus_horizontal(server, 1);
		break;
	case ACTION_FOCUS_PREV:
		focus_horizontal(server, -1);
		break;
	case ACTION_SCROLL_FOCUS_ROW:
		if (owl_display_is_locked(server->display)) return false;
		if (!focus_scroll_row(server, int_arg)) return false;
		break;
	case ACTION_SCROLL_JOIN_OR_SPLIT:
		if (owl_display_is_locked(server->display)) return false;
		return scroll_join_or_split(server, int_arg);
	case ACTION_TOGGLE_WIDTH:
		toggle_width(server, int_arg);
		break;
	case ACTION_MAXIMIZE:
		maximize(server);
		break;
	case ACTION_TOGGLE_FLOATING:
		togglefloating(server);
		break;
	case ACTION_VIEW_TAG:
		view_tag(server, int_arg);
		break;
	case ACTION_MOVE_TO_TAG:
		move_to_tag(server, int_arg);
		break;
	case ACTION_TOGGLE_VIEW_TAG:
		toggle_view_tag(server, int_arg);
		break;
	case ACTION_TOGGLE_TAG:
		toggle_tag(server, int_arg);
		break;
	case ACTION_MOVE_NEXT:
		move_in_stack(server, 1);
		break;
	case ACTION_MOVE_PREV:
		move_in_stack(server, -1);
		break;
	case ACTION_FOCUS_MONITOR:
		focus_monitor(server, int_arg >= 0 ? 1 : -1);
		break;
	case ACTION_MOVE_TO_MONITOR:
		move_to_monitor(server, int_arg >= 0 ? 1 : -1);
		break;
	case ACTION_TOGGLE_FULLSCREEN:
		toggle_fullscreen(server);
		break;
	case ACTION_SET_LAYOUT:
		if (str_arg) {
			oxwc_layout l = config_layout_from_name(str_arg);
			if (l == OXWC_LAYOUT_ERROR) return false;
			set_layout(server, l);
		} else {
			set_layout(server, (oxwc_layout)int_arg);
		}
		break;
	case ACTION_CYCLE_LAYOUT:
		cycle_layout(server);
		break;
	case ACTION_ADJUST_MASTER_FACTOR:
		adjust_master_factor(server, int_arg);
		break;
	case ACTION_INC_NUM_MASTER:
		inc_num_master(server, int_arg);
		break;
	case ACTION_TOGGLE_GAPS:
		toggle_gaps(server);
		break;
	case ACTION_VIEW_NEXT_TAG:
		view_relative_tag(server, 1, false);
		break;
	case ACTION_VIEW_PREV_TAG:
		view_relative_tag(server, -1, false);
		break;
	case ACTION_VIEW_NEXT_NONEMPTY:
		view_relative_tag(server, 1, true);
		break;
	case ACTION_VIEW_PREV_NONEMPTY:
		view_relative_tag(server, -1, true);
		break;
	case ACTION_OUTPUT_POWER:
		for (int i = 0; i < server->output_count; i++) {
			owl_output_set_power(server->output_states[i].output, int_arg != 0);
		}
		break;
	case ACTION_LUA:
	case ACTION_NONE:
	case ACTION_COUNT:
		return false;
	}

	if (server->config.warp_cursor && action_moves_focus(action)) warp_to_focused(server);
	if (server->config.warp_cursor_on_send && action == ACTION_MOVE_TO_MONITOR) warp_to_focused(server);
	return true;
}

static void run_keybind(oxwc_server *server, oxwc_keybind *kb) {
	if (kb->action == ACTION_LUA) {
		config_call_lua(server, kb->arg.ref);
	} else if (kb->action == ACTION_SPAWN) {
		server_dispatch(server, kb->action, 0, kb->arg.cmd);
	} else {
		server_dispatch(server, kb->action, kb->arg.i, NULL);
	}
}

static bool is_modifier_keysym(uint32_t keysym) {
	return keysym >= XKB_KEY_Shift_L && keysym <= XKB_KEY_Hyper_R;
}

static int on_chord_timeout(void *data) {
	oxwc_server *server = data;
	server->chord_len = 0;
	return 0;
}

static void chord_reset(oxwc_server *server) {
	server->chord_len = 0;
	if (server->chord_timer) wl_event_source_timer_update(server->chord_timer, 0);
}

/**
 * multi key bindings are chords: presses are buffered while some chord still
 * matches. buffer clears on timeout, a completed chord, or a miss
 */
bool handle_keybinding(
        oxwc_server *server,
        uint32_t keysym,
        uint32_t keysym_base,
        uint32_t modifiers
    ) {
	uint32_t relevant_mods = OWL_MOD_SHIFT | OWL_MOD_CTRL | OWL_MOD_ALT | OWL_MOD_SUPER;
	uint32_t mods = modifiers & relevant_mods;

	if (is_modifier_keysym(keysym)) return false;

	oxwc_keypress seq[OXWC_MAX_CHORD + 1];
	int seq_len = server->chord_len;
	memcpy(seq, server->chord_buf, seq_len * sizeof(oxwc_keypress));
	seq[seq_len].mods = mods;
	seq[seq_len].key = xkb_keysym_to_lower(keysym);
	seq[seq_len].alt = keysym_base;
	seq_len++;

	bool prefix_match = false;
	for (int i = 0; i < server->config.keybind_count; i++) {
		oxwc_keybind *kb = &server->config.keybinds[i];
		if (kb->key_count < seq_len) continue;
		bool match = true;
		for (int k = 0; k < seq_len; k++) {
			bool key_match = kb->keys[k].key == seq[k].key || kb->keys[k].key == seq[k].alt;
			if (!key_match || kb->keys[k].mods != seq[k].mods) {
				match = false;
				break;
			}
		}
		if (!match) continue;
		if (kb->key_count == seq_len) {
			chord_reset(server);
			run_keybind(server, kb);
			return true;
		}
		prefix_match = true;
	}

	if (prefix_match && seq_len <= OXWC_MAX_CHORD) {
		memcpy(server->chord_buf, seq, seq_len * sizeof(oxwc_keypress));
		server->chord_len = seq_len;
		if (!server->chord_timer) {
			struct wl_event_loop *loop = owl_display_get_event_loop(server->display);
			server->chord_timer = wl_event_loop_add_timer(loop, on_chord_timeout, server);
		}
		wl_event_source_timer_update(server->chord_timer, OXWC_CHORD_TIMEOUT_MS);
		return true;
	}

	if (server->chord_len > 0) {
		chord_reset(server);
		return true;
	}
	return false;
}

void begin_interactive(oxwc_toplevel *toplevel, oxwc_cursor_mode mode, uint32_t edges) {
	oxwc_server *server = toplevel->server;

	if (edges == 0 && mode == OXWC_CURSOR_RESIZE) {
		edges = OWL_EDGE_BOTTOM | OWL_EDGE_RIGHT;
	}

	server->grabbed = toplevel;
	server->cursor_mode = mode;
	server->resize_edges = edges;
	owl_window_stop_animation(toplevel->window);
	owl_window_end_resize_wait(toplevel->window);

	int px, py;
	owl_display_get_pointer(server->display, &px, &py);
	server->grab_x = px;
	server->grab_y = py;
	server->grab_pos_x = toplevel->float_x;
	server->grab_pos_y = toplevel->float_y;
	server->grab_width = toplevel->float_w;
	server->grab_height = toplevel->float_h;
	if (mode == OXWC_CURSOR_RESIZE) {
		if (!toplevel->window->resize_preview)
			owl_window_get_rendered_size(toplevel->window, &server->grab_width, &server->grab_height);
		owl_window_set_resizing(toplevel->window, true);
	}
}

static void apply_cursor_resize(void *data) {
	oxwc_server *server = data;
	server->resize_idle = NULL;
	oxwc_toplevel *toplevel = server->grabbed;
	owl_window_resize_interactive(toplevel->window, toplevel->float_x, toplevel->float_y,
	                              toplevel->float_w, toplevel->float_h);
	ipc_geometry_changed(server);
}

void reset_cursor_mode(oxwc_server *server) {
	oxwc_toplevel *toplevel = server->grabbed;
	if (server->resize_idle) {
		wl_event_source_remove(server->resize_idle);
		apply_cursor_resize(server);
	}
	server->cursor_mode = OXWC_CURSOR_PASSTHROUGH;
	server->grabbed = NULL;
	if (!toplevel) return;
	owl_window_set_resizing(toplevel->window, false);

	int px, py;
	owl_display_get_pointer(server->display, &px, &py);
	owl_output *out = owl_output_at(server->display, px, py);
	if (out && out != toplevel->output) {
		move_toplevel_to_output(server, toplevel, out, true);
		arrange_layout(server, true);
		return;
	}
	arrange(server);
}

void process_cursor_move(oxwc_server *server, int x, int y) {
	oxwc_toplevel *toplevel = server->grabbed;
	if (!toplevel) {
		return;
	}

	toplevel->float_x = server->grab_pos_x + (x - (int)server->grab_x);
	toplevel->float_y = server->grab_pos_y + (y - (int)server->grab_y);

	owl_window_move(toplevel->window, toplevel->float_x, toplevel->float_y);
	ipc_geometry_changed(server);
	owl_display_request_frame(server->display);
}

void process_cursor_resize(oxwc_server *server, int x, int y) {
	oxwc_toplevel *toplevel = server->grabbed;
	if (!toplevel) {
		return;
	}

	int dx = x - (int)server->grab_x;
	int dy = y - (int)server->grab_y;
	uint32_t edges = server->resize_edges;

	int new_x = server->grab_pos_x;
	int new_y = server->grab_pos_y;
	int new_w = server->grab_width;
	int new_h = server->grab_height;

	if (edges & OWL_EDGE_LEFT) {
		new_x += dx;
		new_w -= dx;
	} else if (edges & OWL_EDGE_RIGHT) {
		new_w += dx;
	}
	if (edges & OWL_EDGE_TOP) {
		new_y += dy;
		new_h -= dy;
	} else if (edges & OWL_EDGE_BOTTOM) {
		new_h += dy;
	}

	if (new_w < OXWC_MIN_FLOAT_SIZE) {
		if (edges & OWL_EDGE_LEFT) new_x -= OXWC_MIN_FLOAT_SIZE - new_w;
		new_w = OXWC_MIN_FLOAT_SIZE;
	}
	if (new_h < OXWC_MIN_FLOAT_SIZE) {
		if (edges & OWL_EDGE_TOP) new_y -= OXWC_MIN_FLOAT_SIZE - new_h;
		new_h = OXWC_MIN_FLOAT_SIZE;
	}

	if (new_x == toplevel->float_x && new_y == toplevel->float_y &&
	    new_w == toplevel->float_w && new_h == toplevel->float_h) return;

	toplevel->float_x = new_x;
	toplevel->float_y = new_y;
	toplevel->float_w = new_w;
	toplevel->float_h = new_h;

	if (!server->resize_idle) {
		server->resize_idle = wl_event_loop_add_idle(owl_display_get_event_loop(server->display),
		                                            apply_cursor_resize, server);
		if (!server->resize_idle) apply_cursor_resize(server);
	}
}
