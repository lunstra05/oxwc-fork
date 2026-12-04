#include "internal.h"
#include <stdlib.h>
#include <time.h>
#include <xf86drm.h>
#include "presentation-time-protocol.h"

typedef struct {
	struct wl_resource *resource;
	struct wl_list link;
} presentation_feedback;

static void feedback_destroy(struct wl_resource *resource) {
	presentation_feedback *feedback = wl_resource_get_user_data(resource);
	wl_list_remove(&feedback->link);
	free(feedback);
}

static void discard_feedback(struct wl_list *feedback_list) {
	presentation_feedback *feedback, *next;
	wl_list_for_each_safe(feedback, next, feedback_list, link) {
		wp_presentation_feedback_send_discarded(feedback->resource);
		wl_resource_destroy(feedback->resource);
	}
}

static void discard_commit(owl_surface *surface) {
	discard_feedback(&surface->current.presentation_feedback);
	if (!wl_list_empty(&surface->presentation_link)) {
		wl_list_remove(&surface->presentation_link);
		wl_list_init(&surface->presentation_link);
	}
}

static void presentation_destroy(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void presentation_request_feedback(struct wl_client *client, struct wl_resource *resource,
                                          struct wl_resource *surface_resource, uint32_t id) {
	owl_surface *surface = owl_surface_from_resource(surface_resource);
	presentation_feedback *feedback = calloc(1, sizeof(*feedback));
	if (!feedback) {
		wl_client_post_no_memory(client);
		return;
	}
	feedback->resource = wl_resource_create(client, &wp_presentation_feedback_interface, 1, id);
	if (!feedback->resource) {
		free(feedback);
		wl_client_post_no_memory(client);
		return;
	}
	wl_list_init(&feedback->link);
	wl_resource_set_implementation(feedback->resource, NULL, feedback, feedback_destroy);
	if (surface) {
		wl_list_insert(surface->pending.presentation_feedback.prev, &feedback->link);
	} else {
		wp_presentation_feedback_send_discarded(feedback->resource);
		wl_resource_destroy(feedback->resource);
	}
}

static const struct wp_presentation_interface presentation_impl = {
	.destroy = presentation_destroy,
	.feedback = presentation_request_feedback,
};

static void presentation_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
	owl_display *display = data;
	struct wl_resource *resource = wl_resource_create(client, &wp_presentation_interface, 1, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &presentation_impl, display, NULL);
	wp_presentation_send_clock_id(resource, display->presentation_clock);
}

void owl_presentation_init(owl_display *display) {
	wl_list_init(&display->presentation_surfaces);
	uint64_t monotonic = 0;
	if (!display->headless) drmGetCap(display->drm_fd, DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic);
	display->presentation_clock = display->headless || monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
	display->presentation_global = wl_global_create(display->wayland_display,
	                                               &wp_presentation_interface, 1, display, presentation_bind);
}

void owl_presentation_cleanup(owl_display *display) {
	if (display->presentation_global) wl_global_destroy(display->presentation_global);
	display->presentation_global = NULL;
}

bool owl_presentation_commit(owl_surface *surface, bool drawable) {
	discard_commit(surface);
	struct wl_list *pending = &surface->pending.presentation_feedback;
	if (!drawable || surface->display->headless) {
		discard_feedback(pending);
		return false;
	}
	if (wl_list_empty(pending)) return false;
	wl_list_insert_list(&surface->current.presentation_feedback, pending);
	wl_list_init(pending);
	wl_list_insert(&surface->display->presentation_surfaces, &surface->presentation_link);
	return true;
}

void owl_presentation_surface_clear(owl_surface *surface) {
	discard_feedback(&surface->pending.presentation_feedback);
	discard_commit(surface);
}

static owl_output *presentation_output(owl_surface *surface) {
	owl_display *display = surface->display;
	if (surface == display->cursor_surface) {
		return owl_output_at(display, (int)display->pointer_x, (int)display->pointer_y);
	}
	return surface->output;
}

void owl_presentation_surface_drawn(owl_output *output, owl_surface *surface) {
	struct wl_list *feedback = &surface->current.presentation_feedback;
	if (wl_list_empty(feedback)) return;
	owl_output *preferred = presentation_output(surface);
	if (preferred && preferred != output) return;

	// The single in-flight frame owns this feedback even if a new commit arrives.
	wl_list_insert_list(output->presentation_feedback.prev, feedback);
	wl_list_init(feedback);
	wl_list_remove(&surface->presentation_link);
	wl_list_init(&surface->presentation_link);
}

void owl_presentation_discard_unsampled(owl_output *output) {
	owl_surface *surface, *next;
	wl_list_for_each_safe(surface, next, &output->display->presentation_surfaces, presentation_link) {
		owl_output *preferred = presentation_output(surface);
		if (!preferred || preferred == output) discard_commit(surface);
	}
}

void owl_presentation_discard_frame(owl_output *output) {
	discard_feedback(&output->presentation_feedback);
}

static void present_frame(owl_output *output, uint64_t sec, uint32_t nsec,
                          uint64_t sequence, uint32_t flags) {
	if (wl_list_empty(&output->presentation_feedback)) return;
	int refresh_mhz = owl_output_get_refresh_mhz(output);
	uint32_t refresh = refresh_mhz > 0 ? UINT64_C(1000000000000) / refresh_mhz : 0;

	presentation_feedback *feedback, *next;
	wl_list_for_each_safe(feedback, next, &output->presentation_feedback, link) {
		struct wl_client *client = wl_resource_get_client(feedback->resource);
		struct wl_resource *resource;
		wl_resource_for_each(resource, &output->display->output_resources) {
			if (wl_resource_get_client(resource) == client && wl_resource_get_user_data(resource) == output)
				wp_presentation_feedback_send_sync_output(feedback->resource, resource);
		}
		wp_presentation_feedback_send_presented(feedback->resource, sec >> 32, sec, nsec,
		                                        refresh, sequence >> 32, sequence, flags);
		wl_resource_destroy(feedback->resource);
	}
}

void owl_presentation_page_flip(owl_output *output, uint32_t sequence, uint32_t sec, uint32_t usec) {
	// Extend the kernel's 32-bit MSC across wraps.
	uint32_t delta = sequence - (uint32_t)output->presentation_sequence;
	if (output->presentation_sequence_valid && delta < (UINT32_C(1) << 31)) {
		output->presentation_sequence += delta;
	} else {
		output->presentation_sequence = sequence;
	}
	output->presentation_sequence_valid = true;
	present_frame(output, sec, usec * 1000, output->presentation_sequence,
	              WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION);
}

void owl_presentation_modeset(owl_output *output) {
	if (wl_list_empty(&output->presentation_feedback)) return;
	// The initial modeset is synchronous and has no flip event.
	struct timespec now;
	if (clock_gettime(output->display->presentation_clock, &now) < 0) {
		owl_presentation_discard_frame(output);
		return;
	}

	uint64_t sequence = 0;
	uint64_t sequence_ns;
	if (drmCrtcGetSequence(output->display->drm_fd, output->drm_crtc_id, &sequence, &sequence_ns) == 0) {
		output->presentation_sequence = sequence;
		output->presentation_sequence_valid = true;
	}
	present_frame(output, now.tv_sec, now.tv_nsec, sequence, 0);
}
