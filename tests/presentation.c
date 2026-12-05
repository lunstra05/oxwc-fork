#undef NDEBUG
#include <assert.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <wayland-client.h>
#include "internal.h"
#include "presentation-time-client-protocol.h"

typedef struct {
	struct wl_compositor *compositor;
	struct wp_presentation *presentation;
	struct wl_output *output;
	int clock_id;
} client_globals;

typedef struct {
	struct wl_output *output;
	uint64_t sec, sequence;
	uint32_t nsec, flags;
	bool presented, discarded;
} feedback_result;

static void clock_id(void *data, struct wp_presentation *presentation, uint32_t id) {
	((client_globals *)data)->clock_id = id;
}

static const struct wp_presentation_listener presentation_listener = { .clock_id = clock_id };

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version) {
	client_globals *globals = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0)
		globals->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
	if (strcmp(interface, wl_output_interface.name) == 0)
		globals->output = wl_registry_bind(registry, name, &wl_output_interface, 1);
	if (strcmp(interface, wp_presentation_interface.name) == 0) {
		assert(version == 1);
		globals->presentation = wl_registry_bind(registry, name, &wp_presentation_interface, 1);
		wp_presentation_add_listener(globals->presentation, &presentation_listener, globals);
	}
}

static const struct wl_registry_listener registry_listener = { .global = global };

static void sync_output(void *data, struct wp_presentation_feedback *feedback, struct wl_output *output) {
	((feedback_result *)data)->output = output;
}

static void presented(void *data, struct wp_presentation_feedback *feedback,
                      uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh,
                      uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
	feedback_result *result = data;
	result->presented = true;
	result->sec = ((uint64_t)sec_hi << 32) | sec_lo;
	result->sequence = ((uint64_t)seq_hi << 32) | seq_lo;
	result->nsec = nsec;
	result->flags = flags;
	wp_presentation_feedback_destroy(feedback);
}

static void discarded(void *data, struct wp_presentation_feedback *feedback) {
	((feedback_result *)data)->discarded = true;
	wp_presentation_feedback_destroy(feedback);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
	.sync_output = sync_output,
	.presented = presented,
	.discarded = discarded,
};

static void request_feedback(client_globals *globals, struct wl_surface *surface, feedback_result *result) {
	struct wp_presentation_feedback *feedback = wp_presentation_feedback(globals->presentation, surface);
	assert(wp_presentation_feedback_add_listener(feedback, &feedback_listener, result) == 0);
}

static void synced(void *data, struct wl_callback *callback, uint32_t serial) {
	*(bool *)data = true;
	wl_callback_destroy(callback);
}

static const struct wl_callback_listener sync_listener = { .done = synced };

static void exchange(owl_display *server, struct wl_display *client) {
	bool done = false;
	struct wl_callback *callback = wl_display_sync(client);
	assert(wl_callback_add_listener(callback, &sync_listener, &done) == 0);
	assert(wl_display_flush(client) >= 0);
	assert(wl_event_loop_dispatch(server->event_loop, 0) == 0);
	wl_display_flush_clients(server->wayland_display);
	while (!done) assert(wl_display_dispatch(client) >= 0);
}

int main(void) {
	int sockets[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
	owl_display server = { .headless = true, .drm_fd = -1, .wayland_display = wl_display_create() };
	assert(server.wayland_display);
	server.event_loop = wl_display_get_event_loop(server.wayland_display);
	wl_list_init(&server.windows);
	owl_surface_init(&server);
	owl_output_init(&server);
	owl_presentation_init(&server);
	owl_pointer_constraints_init(&server);
	owl_idle_init(&server);
	assert(wl_client_create(server.wayland_display, sockets[0]));
	struct wl_display *client = wl_display_connect_to_fd(sockets[1]);
	assert(client);

	client_globals globals = { .clock_id = -1 };
	struct wl_registry *registry = wl_display_get_registry(client);
	wl_registry_add_listener(registry, &registry_listener, &globals);
	exchange(&server, client);
	assert(globals.compositor && globals.presentation && globals.output);
	struct wl_surface *client_surface = wl_compositor_create_surface(globals.compositor);
	exchange(&server, client);
	assert(globals.clock_id == CLOCK_MONOTONIC);
	owl_output *output = server.outputs[0];
	owl_output other = { .display = &server };
	wl_list_init(&other.presentation_feedback);
	owl_surface *surface = wl_container_of(server.surfaces.next, surface, link);
	surface->output = output;
	surface->has_content = true;
	surface->texture_id = 1;
	server.headless = false; // The test controls frame submission and flip completion.

	feedback_result replaced = {0}, shown = {0}, also_shown = {0}, dropped = {0};
	request_feedback(&globals, client_surface, &replaced);
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(output->frame_requested && !replaced.discarded && !replaced.presented);

	// The renderer must leave a commit pending while it holds the previous frame.
	owl_window window = {
		.display = &server, .surface = surface, .output = output,
		.width = 100, .height = 100, .geometry_width = 100, .geometry_height = 100,
		.mapped = true, .configure_sent = true, .pending_serial = 2,
	};
	wl_list_insert(&server.windows, &window.link);
	other.x = output->width;
	other.width = other.height = 800;
	other.scale = 1.5f;
	server.outputs[server.output_count++] = &other;
	owl_window_set_output(&window, NULL);
	owl_window_move(&window, other.x + 10, 10);
	assert(server.surface_outputs_dirty);
	owl_update_surface_outputs(&server);
	assert(surface->output == &other && surface->sent_scale == 1.5f);
	owl_window_move(&window, window.x, window.y);
	assert(!server.surface_outputs_dirty);
	owl_window_set_output(&window, output);
	owl_window_move(&window, 0, 0);
	owl_update_surface_outputs(&server);
	assert(surface->output == output && surface->sent_scale == output->scale);
	server.outputs[--server.output_count] = NULL;
	owl_window_wait_for_configure(&window);
	assert(window.resize_output == output && output->layout_waiting == 1);
	output->current_bo = (struct gbm_bo *)output;
	owl_render_frame(&server, output);
	exchange(&server, client);
	assert(!replaced.discarded && !replaced.presented);
	assert(wl_list_empty(&output->presentation_feedback));
	output->current_bo = NULL;
	window.configure_ack_pending = true;
	window.acked_serial = 1;
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(output->layout_waiting == 1);
	window.configure_ack_pending = true;
	window.acked_serial = 2;
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(!window.resize_output && !output->layout_waiting && output->frame_requested);
	owl_window_wait_for_configure(&window);
	assert(!output->layout_waiting);
	wl_list_remove(&window.link);

	request_feedback(&globals, client_surface, &shown);
	request_feedback(&globals, client_surface, &also_shown);
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(replaced.discarded && !shown.presented);
	owl_presentation_surface_drawn(&other, surface);
	owl_presentation_discard_unsampled(&other);
	assert(wl_list_empty(&other.presentation_feedback));
	owl_presentation_surface_drawn(output, surface);

	request_feedback(&globals, client_surface, &dropped);
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(!shown.presented && !shown.discarded);
	owl_presentation_page_flip(output, UINT32_MAX, 25, 123);
	exchange(&server, client);
	assert(shown.presented && also_shown.presented && shown.output == globals.output);
	assert(shown.sec == 25 && shown.nsec == 123000 && shown.sequence == UINT32_MAX);
	assert(shown.flags & WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION);
	assert(also_shown.sequence == shown.sequence);

	owl_presentation_surface_drawn(output, surface);
	owl_presentation_discard_frame(output);
	owl_presentation_page_flip(output, 0, 25, 124);
	exchange(&server, client);
	assert(dropped.discarded && !dropped.presented);

	feedback_result detached = {0}, unsampled = {0};
	// A hidden client's callback survives unrelated output frames and resumes
	// on reveal even when headless mode has no output frame to deliver it.
	bool frame_done = false;
	surface->window = &window;
	server.headless = true;
	owl_window_set_hidden(&window, true);
	assert(wl_callback_add_listener(wl_surface_frame(client_surface), &sync_listener, &frame_done) == 0);
	wl_surface_commit(client_surface);
	exchange(&server, client);
	assert(!server.frame_callback_pending && !wl_list_empty(&server.callback_surfaces));
	owl_surface_send_frame_done(&server, 123);
	exchange(&server, client);
	assert(!frame_done);
	owl_window_set_hidden(&window, false);
	assert(server.frame_callback_pending);
	while (server.frame_callback_pending) assert(wl_event_loop_dispatch(server.event_loop, -1) == 0);
	exchange(&server, client);
	assert(frame_done && wl_list_empty(&server.callback_surfaces));
	surface->window = NULL;
	server.headless = false;

	request_feedback(&globals, client_surface, &unsampled);
	wl_surface_commit(client_surface);
	exchange(&server, client);
	owl_presentation_discard_unsampled(output);
	request_feedback(&globals, client_surface, &detached);
	wl_surface_destroy(client_surface);
	exchange(&server, client);
	assert(unsampled.discarded && detached.discarded);
	assert(output->presentation_sequence == (UINT64_C(1) << 32));

	wp_presentation_destroy(globals.presentation);
	wl_output_destroy(globals.output);
	wl_compositor_destroy(globals.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(client);
	wl_display_destroy_clients(server.wayland_display);
	owl_idle_cleanup(&server);
	owl_pointer_constraints_cleanup(&server);
	owl_presentation_cleanup(&server);
	owl_output_cleanup(&server);
	owl_surface_cleanup(&server);
	wl_display_destroy(server.wayland_display);
}
