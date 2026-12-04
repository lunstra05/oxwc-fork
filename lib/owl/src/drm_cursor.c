// KMS cursors use premultiplied ARGB, the same pixel layout as the Xcursor images.
#include "internal.h"
#include <gbm.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct owl_drm_cursor {
	struct gbm_bo *bo;
	uint32_t width, height, shape, generation;
	int hotspot_x, hotspot_y, x, y;
	float scale;
	bool active, uploaded, failed;
};

static void hide_plane(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor || !cursor->active) return;
	drmModeSetCursor(output->display->drm_fd, output->drm_crtc_id, 0, 0, 0);
	cursor->active = false;
}

void owl_drm_cursor_reset(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor) return;
	hide_plane(output);
	if (cursor->bo) gbm_bo_destroy(cursor->bo);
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
	cursor->bo = gbm_bo_create(display->gbm_device, width, height, GBM_FORMAT_ARGB8888,
	                           GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);
	return cursor->bo != NULL;
}

static bool upload_shape(owl_output *output, struct owl_drm_cursor *cursor) {
	owl_display *display = output->display;
	int width, height, hx, hy;
	const uint8_t *pixels = owl_cursor_shape_image(display->cursor_shape, &width, &height, &hx, &hy);
	float scale = output->scale;
	if (scale <= 0 || width <= 0 || height <= 0 ||
	    width * scale > cursor->width || height * scale > cursor->height) return false;
	int w = lroundf(width * scale), h = lroundf(height * scale);
	if (!w || !h) return false;
	uint32_t stride = gbm_bo_get_stride(cursor->bo);
	if (stride < cursor->width * 4) return false;
	uint8_t *image = calloc(cursor->height, stride);
	if (!image) return false;
	for (int y = 0; y < h; y++) {
		const uint8_t *row = pixels + (size_t)(y * height / h) * width * 4;
		uint8_t *dest = image + (size_t)y * stride;
		for (int x = 0; x < w; x++) memcpy(dest + x * 4, row + (x * width / w) * 4, 4);
	}
	bool ok = gbm_bo_write(cursor->bo, image, (size_t)stride * cursor->height) == 0;
	free(image);
	cursor->hotspot_x = lroundf(hx * scale);
	cursor->hotspot_y = lroundf(hy * scale);
	return ok;
}

bool owl_drm_cursor_move(owl_output *output) {
	struct owl_drm_cursor *cursor = output->drm_cursor;
	if (!cursor || !cursor->active) return false;
	owl_display *display = output->display;
	if (display->cursor_surface || display->cursor_hidden ||
	    cursor->shape != display->cursor_shape || cursor->generation != display->cursor_generation ||
	    cursor->scale != output->scale) return false;
	int x = lround((display->pointer_x - output->x) * output->scale) - cursor->hotspot_x;
	int y = lround((display->pointer_y - output->y) * output->scale) - cursor->hotspot_y;
	// Park the plane just outside its CRTC while the pointer is on a different output.
	if (x <= -(int)cursor->width || y <= -(int)cursor->height ||
	    x >= output->pixel_width || y >= output->pixel_height) {
		x = -(int)cursor->width;
		y = 0;
	}
	if (x == cursor->x && y == cursor->y) return true;
	if (drmModeMoveCursor(display->drm_fd, output->drm_crtc_id, x, y)) {
		hide_plane(output);
		cursor->failed = true;
		return false;
	}
	cursor->x = x;
	cursor->y = y;
	return true;
}

bool owl_drm_cursor_prepare(owl_output *output, bool capture) {
	owl_display *display = output->display;
	if (capture || display->cursor_hidden || display->cursor_surface || !output->current_bo ||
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
	if (!cursor->scale || cursor->shape != display->cursor_shape ||
	    cursor->generation != display->cursor_generation || cursor->scale != output->scale) {
		hide_plane(output);
		cursor->shape = display->cursor_shape;
		cursor->generation = display->cursor_generation;
		cursor->scale = output->scale;
		cursor->uploaded = upload_shape(output, cursor);
	}
	if (!cursor->uploaded) return false;
	if (!cursor->active) {
		uint32_t handle = gbm_bo_get_handle(cursor->bo).u32;
		if (drmModeSetCursor(display->drm_fd, output->drm_crtc_id, handle,
		                     cursor->width, cursor->height)) {
			cursor->failed = true;
			return false;
		}
		cursor->active = true;
		cursor->x = INT32_MIN;
	}
	return owl_drm_cursor_move(output);
}
