#ifndef OWL_H
#define OWL_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

struct wl_resource;
struct wl_global;
struct wl_display;
struct wl_event_loop;
struct gbm_surface;
struct gbm_bo;
struct gbm_device;
struct libinput;
struct udev;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;
struct wl_event_source;

typedef enum {
	OWL_LAYER_BACKGROUND = 0,
	OWL_LAYER_BOTTOM = 1,
	OWL_LAYER_TOP = 2,
	OWL_LAYER_OVERLAY = 3,
} owl_layer;

typedef enum {
	OWL_ANCHOR_TOP = 1,
	OWL_ANCHOR_BOTTOM = 2,
	OWL_ANCHOR_LEFT = 4,
	OWL_ANCHOR_RIGHT = 8,
	OWL_ANCHOR_TOP_EDGE = OWL_ANCHOR_TOP | OWL_ANCHOR_LEFT | OWL_ANCHOR_RIGHT,
	OWL_ANCHOR_BOTTOM_EDGE = OWL_ANCHOR_BOTTOM | OWL_ANCHOR_LEFT | OWL_ANCHOR_RIGHT,
	OWL_ANCHOR_LEFT_EDGE = OWL_ANCHOR_LEFT | OWL_ANCHOR_TOP | OWL_ANCHOR_BOTTOM,
	OWL_ANCHOR_RIGHT_EDGE = OWL_ANCHOR_RIGHT | OWL_ANCHOR_TOP | OWL_ANCHOR_BOTTOM,
} owl_anchor;

typedef enum {
	OWL_KEYBOARD_INTERACTIVITY_NONE = 0,
	OWL_KEYBOARD_INTERACTIVITY_EXCLUSIVE = 1,
	OWL_KEYBOARD_INTERACTIVITY_ON_DEMAND = 2,
} owl_keyboard_interactivity;

typedef enum {
	OWL_MOD_SHIFT = 1,
	OWL_MOD_CTRL = 2,
	OWL_MOD_ALT = 4,
	OWL_MOD_SUPER = 8,
} owl_modifier;

typedef enum {
	OWL_EDGE_TOP = 1,
	OWL_EDGE_BOTTOM = 2,
	OWL_EDGE_LEFT = 4,
	OWL_EDGE_RIGHT = 8,
} owl_edge;

typedef enum {
	OWL_WINDOW_EVENT_CREATE,
	OWL_WINDOW_EVENT_DESTROY,
	OWL_WINDOW_EVENT_MAP,
	OWL_WINDOW_EVENT_UNMAP,
	OWL_WINDOW_EVENT_FOCUS,
	OWL_WINDOW_EVENT_UNFOCUS,
	OWL_WINDOW_EVENT_FULLSCREEN,
	OWL_WINDOW_EVENT_TITLE_CHANGE,
	OWL_WINDOW_EVENT_REQUEST_MOVE,
	OWL_WINDOW_EVENT_REQUEST_RESIZE,
	OWL_WINDOW_EVENT_ACTIVATE_REQUEST,
	OWL_WINDOW_EVENT_APP_ID_CHANGE,
	OWL_WINDOW_EVENT_URGENCY_CHANGE,
} owl_window_event;

typedef enum {
	OWL_INPUT_EVENT_KEY_PRESS,
	OWL_INPUT_EVENT_KEY_RELEASE,
	OWL_INPUT_EVENT_BUTTON_PRESS,
	OWL_INPUT_EVENT_BUTTON_RELEASE,
	OWL_INPUT_EVENT_POINTER_MOTION,
} owl_input_event;

typedef enum {
	OWL_OUTPUT_EVENT_CONNECT,
	OWL_OUTPUT_EVENT_DISCONNECT,
	OWL_OUTPUT_EVENT_MODE_CHANGE,
	OWL_OUTPUT_EVENT_CHANGED,
} owl_output_event;

typedef enum {
	OWL_LAYER_SURFACE_EVENT_CREATE,
	OWL_LAYER_SURFACE_EVENT_DESTROY,
	OWL_LAYER_SURFACE_EVENT_MAP,
	OWL_LAYER_SURFACE_EVENT_UNMAP,
	OWL_LAYER_SURFACE_EVENT_LAYOUT_CHANGE,
} owl_layer_surface_event;

typedef enum {
	OWL_WORKSPACE_STATE_ACTIVE = 1,
	OWL_WORKSPACE_STATE_URGENT = 2,
	OWL_WORKSPACE_STATE_HIDDEN = 4,
} owl_workspace_state;

typedef enum {
	OWL_WORKSPACE_EVENT_ACTIVATE,
	OWL_WORKSPACE_EVENT_DEACTIVATE,
	OWL_WORKSPACE_EVENT_REMOVE,
} owl_workspace_event;

typedef enum {
	OWL_GESTURE_SWIPE_BEGIN,
	OWL_GESTURE_SWIPE_UPDATE,
	OWL_GESTURE_SWIPE_END,
} owl_gesture_event;

typedef enum {
	OWL_RENDER_TARGET_OUTPUT,
	OWL_RENDER_TARGET_SCREENCAST,
	OWL_RENDER_TARGET_SCREENSHOT,
} owl_render_target;

typedef enum {
	OWL_BLOCK_OUT_NONE,
	OWL_BLOCK_OUT_SCREENCAST,
	OWL_BLOCK_OUT_SCREEN_CAPTURE,
} owl_block_out_from;

typedef struct owl_gesture {
	int fingers;
	double dx;
	double dy;
	uint64_t time_ms;
	bool cancelled;
} owl_gesture;

typedef struct owl_surface owl_surface;
typedef struct owl_shm_pool owl_shm_pool;
typedef struct owl_shm_buffer owl_shm_buffer;
typedef struct owl_display owl_display;

typedef struct owl_input {
	uint32_t keycode;
	uint32_t keysym;
	uint32_t keysym_base;
	uint32_t modifiers;
	uint32_t button;
	int pointer_x;
	int pointer_y;
} owl_input;

typedef struct {
	float x, y, width, height;
} owl_box;

typedef struct owl_output {
	int x;
	int y;
	int width;
	int height;
	owl_box tiled_area;
	int pixel_width;
	int pixel_height;
	float scale;
	char *name;

	owl_display *display;
	uint32_t drm_connector_id;
	uint32_t drm_crtc_id;
	char drm_mode[68];
	struct gbm_surface *gbm_surface;
	void *egl_surface;
	uint32_t framebuffer_id;
	struct gbm_bo *current_bo;
	struct owl_drm_cursor *drm_cursor;
	struct gbm_bo *next_bo;
	bool page_flip_pending;
	uintptr_t page_flip_token;
	struct wl_list presentation_feedback;
	uint64_t presentation_sequence;
	bool presentation_sequence_valid;
	bool frame_requested;
	struct wl_event_source *layout_frame_timer;
	unsigned int layout_waiting;
	bool powered_off;
	struct wl_global *wl_output_global;
	struct owl_blur_buffers *blur_buffers;
	struct owl_close_animation *close_animations;
	uint64_t background_revision;
} owl_output;

typedef struct owl_window {
	int x;
	int y;
	int width;
	int height;
	char *title;
	char *app_id;
	bool fullscreen;
	bool focused;
	bool urgent;
	bool mapped;
	bool tiled;
	bool hidden;
	bool xwayland;
	bool override_redirect;
	bool blur_background;
	owl_block_out_from block_out_from;
	uint32_t resize_edges;
	bool resize_preview;
	bool resizing;
	void *user_data;
	owl_output *output;

	owl_display *display;
	owl_surface *surface;
	struct wl_resource *xdg_surface_resource;
	struct wl_resource *xdg_toplevel_resource;
	struct owl_popup *popup;
	uint32_t x11_id;
	int geometry_x;
	int geometry_y;
	int geometry_width;
	int geometry_height;
	struct {
		int x, y, width, height;
		bool set;
	} pending_geometry;
	uint32_t pending_serial;
	bool pending_configure;
	bool configure_sent;
	int configured_width, configured_height;
	unsigned int configured_states;
	owl_output *resize_output;
	uint32_t resize_serial, acked_serial, committed_serial;
	bool configure_ack_pending, configure_committed;
	bool waiting_for_first_frame;
	struct {
		owl_box from, painted;
		int neighbor_dx, neighbor_dy;
		float from_radius, painted_radius, painted_opacity;
		uint32_t start_ms;
		int border_width, duration_ms;
		bool active, opening, entering, workarea, started, painted_valid;
	} animation;
	struct wl_list link;
} owl_window;

typedef struct owl_layer_state {
	owl_layer layer;
	uint32_t anchor;
	int32_t exclusive_zone;
	int32_t margin_top, margin_right, margin_bottom, margin_left;
	owl_keyboard_interactivity keyboard_interactivity;
	int32_t width, height;
} owl_layer_state;

typedef struct owl_layer_surface {
	owl_layer layer;
	uint32_t anchor;
	int32_t exclusive_zone;
	int32_t margin_top;
	int32_t margin_right;
	int32_t margin_bottom;
	int32_t margin_left;
	owl_keyboard_interactivity keyboard_interactivity;
	int32_t width;
	int32_t height;
	char *namespace;
	bool mapped;
	int corner_radius, shadow_radius;
	float shadow_opacity;
	bool blur_background;

	owl_display *display;
	owl_surface *surface;
	struct wl_resource *layer_surface_resource;
	owl_output *output;
	int32_t configured_width;
	int32_t configured_height;
	uint32_t pending_serial;
	bool initial_configure_sent;
	owl_layer initial_layer;
	owl_layer_state pending;
} owl_layer_surface;

typedef struct owl_workspace {
	char *name;
	uint32_t state;
	int32_t coordinate;
	uint32_t clients;

	owl_display *display;
	char *id;
	struct wl_list resources;
	struct wl_list link;
} owl_workspace;

typedef void (*owl_window_callback)(owl_display *display, owl_window *window, void *data);
typedef bool (*owl_input_callback)(owl_display *display, owl_input *input, void *data);
typedef void (*owl_output_callback)(owl_display *display, owl_output *output, void *data);
typedef void (*owl_layer_surface_callback)(owl_display *display, owl_layer_surface *surface, void *data);
typedef void (*owl_workspace_callback)(owl_display *display, owl_workspace *workspace, void *data);
typedef void (*owl_gesture_callback)(owl_display *display, owl_gesture *gesture, void *data);
typedef void (*owl_render_callback)(owl_display *display, owl_window *window, void *data);
typedef void (*owl_lock_callback)(owl_display *display, void *data);

owl_display *owl_display_create(void);
void owl_display_destroy(owl_display *display);
void owl_display_run(owl_display *display);
void owl_display_terminate(owl_display *display);
const char *owl_display_get_socket(owl_display *display);
void owl_display_get_pointer(owl_display *display, int *x, int *y);
void owl_display_warp_pointer(owl_display *display, int x, int y);
owl_window **owl_display_get_windows(owl_display *display, int *count);
owl_output **owl_display_get_outputs(owl_display *display, int *count);
owl_output *owl_output_at(owl_display *display, int x, int y);
owl_layer_surface **owl_display_get_layer_surfaces(owl_display *display, int *count);
struct wl_event_loop *owl_display_get_event_loop(owl_display *display);
void owl_display_request_frame(owl_display *display);

void owl_window_focus(owl_window *window);
void owl_window_scroll(owl_window *window, int x);
void owl_window_move(owl_window *window, int x, int y);
void owl_window_resize(owl_window *window, int width, int height);
void owl_window_resize_interactive(owl_window *window, int x, int y, int width, int height);
void owl_window_set_resizing(owl_window *window, bool resizing);
void owl_window_wait_for_resize(owl_window *window);
void owl_window_wait_for_configure(owl_window *window);
void owl_window_end_resize_wait(owl_window *window);
bool owl_window_get_rendered_size(owl_window *window, int *width, int *height);
owl_box owl_window_get_visible_box(owl_window *window);
bool owl_window_contains(owl_window *window, double x, double y);
void owl_window_animate_layout(owl_window *window);
void owl_window_animate_workarea(owl_window *window);
void owl_window_animate_neighbor(owl_window *window, const owl_window *entry);
void owl_window_stop_animation(owl_window *window);
void owl_window_close(owl_window *window);
void owl_window_set_fullscreen(owl_window *window, bool fullscreen);
void owl_window_set_output(owl_window *window, owl_output *output);
void owl_window_set_hidden(owl_window *window, bool hidden);
void owl_window_set_tiled(owl_window *window, bool tiled);
void owl_window_raise(owl_window *window);
bool owl_display_popup_at(owl_display *display, int x, int y);

typedef struct owl_output_mode {
	int width;
	int height;
	int refresh;
	bool preferred;
} owl_output_mode;

owl_output_mode *owl_output_get_modes(owl_output *output, int *count);
void owl_output_free_modes(owl_output_mode *modes);
bool owl_output_set_mode(
        owl_output *output,
        int width,
        int height,
        int refresh
    );
void owl_output_set_position(owl_output *output, int x, int y);
void owl_output_set_scale(owl_output *output, float scale);
void owl_output_set_power(owl_output *output, bool on);
bool owl_output_is_powered_off(owl_output *output);
int owl_output_get_refresh_mhz(const owl_output *output);

owl_workspace *owl_workspace_create(owl_display *display, const char *name);
void owl_workspace_destroy(owl_workspace *workspace);
void owl_workspace_set_state(owl_workspace *workspace, uint32_t state);
void owl_workspace_set_clients(owl_workspace *workspace, uint32_t clients);
void owl_workspace_set_coordinates(owl_workspace *workspace, int32_t x);
void owl_workspace_commit(owl_display *display);

void owl_set_window_callback(
        owl_display *display,
        owl_window_event type,
        owl_window_callback callback,
        void *data
    );
void owl_set_input_callback(
        owl_display *display,
        owl_input_event type,
        owl_input_callback callback,
        void *data
    );
void owl_set_output_callback(
        owl_display *display,
        owl_output_event type,
        owl_output_callback callback,
        void *data
    );
void owl_set_layer_surface_callback(
        owl_display *display,
        owl_layer_surface_event type,
        owl_layer_surface_callback callback,
        void *data
    );
void owl_set_workspace_callback(
        owl_display *display,
        owl_workspace_event type,
        owl_workspace_callback callback,
        void *data
    );
void owl_set_gesture_callback(
        owl_display *display,
        owl_gesture_event type,
        owl_gesture_callback callback,
        void *data
    );

void owl_render_rect(
        int x,
        int y,
        int w,
        int h,
        float r,
        float g,
        float b,
        float a
    );
// Called once before drawing an output. Return true to request another frame.
typedef bool (*owl_output_frame_callback)(owl_output *output, void *data);
void owl_set_output_frame_callback(owl_display *display, owl_output_frame_callback callback, void *data);
void owl_set_render_callback(owl_display *display, owl_render_callback callback, void *data);
void owl_set_lock_callback(owl_display *display, owl_lock_callback callback, void *data);
void owl_set_background_blur(owl_display *display, float strength, int passes);
void owl_set_animation_duration(owl_display *display, int duration_ms);
void owl_set_corner_radius(owl_display *display, int radius);
void owl_set_shadow(owl_display *display, int radius, float opacity);
void owl_set_inactive_dim(owl_display *display, float dim);
void owl_render_window_border(owl_window *window, int width, const float color[4]);
void owl_output_request_frame(owl_output *output);

void owl_set_keyboard_repeat(owl_display *display, int32_t rate, int32_t delay);
void owl_set_keyboard_layout(
        owl_display *display,
        const char *layout,
        const char *variant,
        const char *options
    );
void owl_set_touchpad_config(
        owl_display *display,
        bool tap,
        bool natural_scroll,
        const char *accel_profile
    );
void owl_set_scroll_factor(owl_display *display, float mouse, float touchpad);

void owl_set_cursor_theme(owl_display *display, const char *theme, int size);

bool owl_display_is_locked(owl_display *display);
int owl_get_lock_surface_count(owl_display *display);
owl_surface *owl_get_lock_surface(owl_display *display, int index);

void owl_window_set_block_out_from(owl_window *window, owl_block_out_from mode);

const char *owl_display_get_x11_display(owl_display *display);
void owl_display_set_xwayland_unscaled(owl_display *display, bool unscaled);

#endif
