// KMS cursors use premultiplied ARGB, the same pixel layout as the Xcursor images.
#include "internal.h"
#include <gbm.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct cursor_image {
	struct gbm_bo *bo;
	uint32_t shape, generation;
	uint64_t surface_revision;
	int client_hotspot_x, client_hotspot_y;
	int hotspot_x, hotspot_y;
	float scale;
	bool uploaded, client_image;
};

struct owl_drm_cursor {
	struct cursor_image images[2];
	unsigned current;
	uint32_t width, height;
	int x, y;
	bool active, failed, move_pending;
};

static void hide_plane(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor || !cursor->active) return;
	drmModeSetCursor(output->display->drm_fd, output->drm_crtc_id, 0, 0, 0);
	cursor->active = false;
	cursor->move_pending = false;
}

void owl_drm_cursor_reset(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor) return;
	hide_plane(output);
	for (unsigned i = 0; i < 2; i++)
		if (cursor->images[i].bo) gbm_bo_destroy(cursor->images[i].bo);
	free(cursor);
	output->drm_cursor = NULL;
}

static bool allocate_plane(owl_output *output, struct owl_drm_cursor *cursor) {
	owl_display *display = output->display;
	uint64_t width = 64, height = 64;
	uint64_t cap;
	if (!drmGetCap(display->drm_fd, DRM_CAP_CURSOR_WIDTH, &cap)) width = cap;
	if (!drmGetCap(display->drm_fd, DRM_CAP_CURSOR_HEIGHT, &cap)) height = cap;
	if (!width || !height || width > 1024 || height > 1024) return false;
	cursor->width = width;
	cursor->height = height;
	return true;
}

static bool image_matches(owl_output *output, struct cursor_image *image) {
	owl_display *display = output->display;
	owl_surface *surface = display->cursor_surface;
	if (image->scale != output->scale || image->client_image != (surface != NULL))
		return false;
	if (!surface)
		return image->shape == display->cursor_shape &&
		       image->generation == display->cursor_generation;
	return surface->has_content && surface->texture_id && surface->shm_texture_valid &&
	       image->surface_revision == surface->visual_revision &&
	       image->client_hotspot_x == display->cursor_hotspot_x &&
	       image->client_hotspot_y == display->cursor_hotspot_y;
}

// Cursor themes can store a small glyph inside a large transparent canvas.
static void cursor_bounds(const uint8_t *pixels, int width, int height, int w, int h,
                          int hx, int hy, int bounds[4]) {
	bounds[0] = bounds[2] = hx;
	bounds[1] = bounds[3] = hy;
	for (int y = 0; y < height; y++) {
		for (int x = 0; x < width; x++) {
			if (!pixels[((size_t)y * width + x) * 4 + 3]) continue;
			int left = (x * w + width - 1) / width;
			int top = (y * h + height - 1) / height;
			int right = ((x + 1) * w + width - 1) / width;
			int bottom = ((y + 1) * h + height - 1) / height;
			if (left < bounds[0]) bounds[0] = left;
			if (top < bounds[1]) bounds[1] = top;
			if (right > bounds[2]) bounds[2] = right;
			if (bottom > bounds[3]) bounds[3] = bottom;
		}
	}
}

static bool upload_image(owl_output *output, struct owl_drm_cursor *cursor, struct cursor_image *slot) {
	owl_display *display = output->display;
	owl_surface *surface = display->cursor_surface;
	int width, height, hx, hy, logical_width, logical_height;
	const uint8_t *pixels = NULL;
	if (surface) {
		if (!surface->has_content || !surface->texture_id || !surface->shm_texture_valid ||
		    surface->current.viewport.has_src) return false;
		width = surface->texture_width;
		height = surface->texture_height;
		// Bound readback even if a client supplies a large buffer with a small destination.
		if (width <= 0 || height <= 0 || width > OWL_CURSOR_IMAGE_LIMIT || height > OWL_CURSOR_IMAGE_LIMIT) return false;
		owl_surface_get_size(surface, &logical_width, &logical_height);
		hx = display->cursor_hotspot_x;
		hy = display->cursor_hotspot_y;
		if (hx < 0 || hy < 0 || hx >= logical_width || hy >= logical_height) return false;
	} else {
		pixels = owl_cursor_shape_image(display->cursor_shape, &width, &height, &hx, &hy);
		logical_width = width;
		logical_height = height;
	}

	float scale = output->scale;
	if (scale <= 0 || logical_width <= 0 || logical_height <= 0 ||
	    logical_width * scale > cursor->width || logical_height * scale > cursor->height)
		return false;
	int w = lroundf(logical_width * scale), h = lroundf(logical_height * scale);
	if (!w || !h) return false;
	if (!slot->bo) {
		slot->bo = gbm_bo_create(display->gbm_device, cursor->width, cursor->height,
		                         GBM_FORMAT_ARGB8888, GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);
		if (!slot->bo) return false;
	}
	uint32_t stride = gbm_bo_get_stride(slot->bo);
	if (stride < cursor->width * 4) return false;
	uint8_t *image = calloc(cursor->height, stride);
	if (!image) return false;
	if (surface) {
		if (!surface->cursor_pixels) {
			uint8_t *copy = malloc((size_t)width * height * 4);
			if (!copy || !owl_render_read_cursor(surface, copy)) {
				free(copy);
				free(image);
				return false;
			}
			surface->cursor_pixels = copy;
		}
		pixels = surface->cursor_pixels;
	}
	// Keep the pointer hotspot at the same plane coordinate across shape
	// swaps. KMS sets the image and moves the plane in separate operations.
	int hotspot_x = lroundf(hx * scale);
	int hotspot_y = lroundf(hy * scale);
	int offset_x = (int)cursor->width / 2 - hotspot_x;
	int offset_y = (int)cursor->height / 2 - hotspot_y;
	int bounds[4] = {0, 0, w, h};
	if (offset_x < 0 || offset_x + w > (int)cursor->width ||
	    offset_y < 0 || offset_y + h > (int)cursor->height)
		cursor_bounds(pixels, width, height, w, h, hotspot_x, hotspot_y, bounds);
	if (offset_x + bounds[0] < 0 || offset_x + bounds[2] > (int)cursor->width) offset_x = 0;
	if (offset_y + bounds[1] < 0 || offset_y + bounds[3] > (int)cursor->height) offset_y = 0;
	for (int y = bounds[1]; y < bounds[3]; y++) {
		const uint8_t *row = pixels + (size_t)(y * height / h) * width * 4;
		uint8_t *dest = image + (size_t)(y + offset_y) * stride;
		for (int x = bounds[0]; x < bounds[2]; x++)
			memcpy(dest + (x + offset_x) * 4, row + (x * width / w) * 4, 4);
	}
	bool ok = gbm_bo_write(slot->bo, image, (size_t)stride * cursor->height) == 0;
	free(image);
	slot->hotspot_x = hotspot_x + offset_x;
	slot->hotspot_y = hotspot_y + offset_y;
	return ok;
}

bool owl_drm_cursor_move(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor || !cursor->active) return false;
	owl_display *display = output->display;
	if (display->cursor_hidden) return false;
	// Keep the visible image following the pointer until the replacement is ready.
	struct cursor_image *image = &cursor->images[cursor->current];
	bool current = image_matches(output, image) ||
	               (display->cursor_surface && !display->cursor_surface->has_content);
	// Avoid issuing legacy cursor ioctls against an in-flight primary-plane flip.
	if (output->page_flip_pending) {
		cursor->move_pending = true;
		return current;
	}
	cursor->move_pending = false;
	int x = lround((display->pointer_x - output->x) * output->scale) - image->hotspot_x;
	int y = lround((display->pointer_y - output->y) * output->scale) - image->hotspot_y;
	// Park the plane just outside its CRTC while the pointer is on a different output.
	if (x <= -(int)cursor->width || y <= -(int)cursor->height ||
	    x >= output->pixel_width || y >= output->pixel_height) {
		x = -(int)cursor->width;
		y = 0;
	}
	if (x == cursor->x && y == cursor->y) return current;
	if (drmModeMoveCursor(display->drm_fd, output->drm_crtc_id, x, y)) {
		hide_plane(output);
		cursor->failed = true;
		return false;
	}
	cursor->x = x;
	cursor->y = y;
	return current;
}

void owl_drm_cursor_page_flip(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (cursor && cursor->move_pending && !owl_drm_cursor_move(output))
		owl_output_request_frame(output);
}

bool owl_drm_cursor_prepare(owl_output *output, bool capture) {
	owl_display *display = output->display;
	if (capture || display->cursor_hidden || !output->current_bo ||
	    !display->gbm_device || !owl_session_is_active(display)) {
		hide_plane(output);
		return false;
	}
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor) {
		cursor = calloc(1, sizeof(*cursor));
		if (!cursor) return false;
		output->drm_cursor = cursor;
		cursor->failed = !allocate_plane(output, cursor);
	}
	if (cursor->failed) return false;
	if (cursor->active && display->cursor_surface && !display->cursor_surface->has_content) {
		// set_cursor can arrive before the first buffer for the replacement.
		owl_drm_cursor_move(output);
		return cursor->active;
	}
	unsigned next = cursor->current;
	struct cursor_image *image = &cursor->images[next];
	if (!image_matches(output, image)) {
		next ^= 1;
		image = &cursor->images[next];
		if (!image_matches(output, image)) {
			owl_surface *surface = display->cursor_surface;
			image->shape = display->cursor_shape;
			image->generation = display->cursor_generation;
			image->scale = output->scale;
			image->client_image = surface != NULL;
			image->surface_revision = surface ? surface->visual_revision : 0;
			image->client_hotspot_x = display->cursor_hotspot_x;
			image->client_hotspot_y = display->cursor_hotspot_y;
			image->uploaded = upload_image(output, cursor, image);
		}
	}
	if (!image->uploaded) {
		hide_plane(output);
		return false;
	}
	if (!cursor->active || next != cursor->current) {
		uint32_t handle = gbm_bo_get_handle(image->bo).u32;
		if (drmModeSetCursor(display->drm_fd, output->drm_crtc_id, handle,
		                     cursor->width, cursor->height)) {
			hide_plane(output);
			cursor->failed = true;
			return false;
		}
		if (!cursor->active) cursor->x = INT32_MIN;
		cursor->active = true;
		cursor->current = next;
	}
	return owl_drm_cursor_move(output);
}

// Only an already visible plane may change independently of the scene.
// Software cursors need a repaint to erase their previous image.
bool owl_drm_cursor_refresh_active(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	owl_surface *surface = output->display->cursor_surface;
	if (!cursor || !cursor->active || output->powered_off || output->page_flip_pending ||
	    (surface && (!surface->cursor_pixels ||
	                 !wl_list_empty(&surface->current.presentation_feedback)))) return false;
	return owl_drm_cursor_prepare(output, false);
}
