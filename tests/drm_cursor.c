#include "internal.h"
#include <assert.h>
#include <gbm.h>
#include <string.h>
#include <stdlib.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

// Exercise the KMS state transitions without requiring a seat or a physical CRTC.
static int uploads, reads, moves, frees, position_x, position_y;
static bool enabled, reject_move;
static uint32_t backing, buffers[2], allocated, visible_handle;
static int hides;

bool owl_session_is_active(owl_display *display) { return true; }
void owl_output_request_frame(owl_output *output) { output->frame_requested = true; }

const uint8_t *owl_cursor_shape_image(uint32_t shape, int *w, int *h, int *x, int *y) {
	static const uint32_t pixels[] = {0xffaabbcc, 0xff223344};
	static const uint32_t padded[32 * 32] = {0xffaabbcc, 0xff223344};
	if (shape == 4) {
		*w = *h = 32;
		*x = *y = 0;
		return (const uint8_t *)padded;
	}
	*w = 2;
	*h = 1;
	*x = 1;
	*y = 0;
	return (const uint8_t *)pixels;
}

void owl_surface_get_size(owl_surface *surface, int *width, int *height) {
	*width = surface->texture_width / surface->current.buffer_scale;
	*height = surface->texture_height / surface->current.buffer_scale;
}

bool owl_render_read_cursor(owl_surface *surface, uint8_t *pixels) {
	static const uint32_t image[] = {0xffaabbcc, 0xffaabbcc, 0xff223344, 0xff223344,
	                                 0xffaabbcc, 0xffaabbcc, 0xff223344, 0xff223344};
	memcpy(pixels, image, sizeof(image));
	reads++;
	return true;
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
	*value = 64;
	return 0;
}

struct gbm_bo *gbm_bo_create(struct gbm_device *dev, uint32_t w, uint32_t h,
                             uint32_t format, uint32_t flags) {
	assert(w == 64 && h == 64 && format == GBM_FORMAT_ARGB8888);
	assert(flags == (GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE));
	assert(allocated < 2);
	return (struct gbm_bo *)&buffers[allocated++];
}

uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return 272; }
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo) { return (union gbm_bo_handle){.u32 = (uint32_t *)bo == &buffers[0] ? 1 : 2}; }
void gbm_bo_destroy(struct gbm_bo *bo) { frees++; }

int gbm_bo_write(struct gbm_bo *bo, const void *data, size_t size) {
	assert(!enabled || visible_handle != gbm_bo_get_handle(bo).u32);
	const uint32_t *pixels = data;
	assert(size == 272 * 64 && pixels[0] == 0);
	const uint32_t *row = pixels + 32 * (272 / 4);
	int left = row[30] ? 30 : 32;
	assert(row[left] == 0xffaabbcc && row[left + 3] == 0xff223344);
	assert(row[left + 4] == 0 && row[272 / 4 + left] == row[left]);
	uploads++;
	return 0;
}

int drmModeSetCursor(int fd, uint32_t crtc, uint32_t handle, uint32_t w, uint32_t h) {
	if (!handle) hides++;
	visible_handle = handle;
	enabled = handle != 0;
	return 0;
}

int drmModeMoveCursor(int fd, uint32_t crtc, int x, int y) {
	moves++;
	position_x = x;
	position_y = y;
	return reject_move ? -1 : 0;
}

int main(void) {
	owl_display display = {.gbm_device = (struct gbm_device *)&backing, .pointer_x = 110, .pointer_y = 20};
	owl_output output = {.display = &display, .x = 100, .scale = 2, .pixel_width = 200,
	                     .pixel_height = 200, .current_bo = (struct gbm_bo *)&backing};
	assert(owl_drm_cursor_prepare(&output, false) && enabled);
	assert(uploads == 1 && position_x == -12 && position_y == 8);
	display.pointer_x++;
	assert(owl_drm_cursor_move(&output) && moves == 2 && uploads == 1);
	assert(owl_drm_cursor_move(&output) && moves == 2);
	assert(!owl_drm_cursor_prepare(&output, true) && !enabled);
	assert(owl_drm_cursor_prepare(&output, false) && enabled && uploads == 1);
	display.cursor_generation++;
	assert(owl_drm_cursor_prepare(&output, false) && uploads == 2);
	owl_surface surface = {.display = &display, .texture_id = 1, .has_content = true,
	                       .shm_texture_valid = true, .texture_width = 4, .texture_height = 2,
	                       .visual_revision = 1, .current.buffer_scale = 2};
	wl_list_init(&surface.current.presentation_feedback);
	owl_surface pending = {0};
	display.cursor_surface = &pending;
	int before_pending_hides = hides;
	assert(owl_drm_cursor_prepare(&output, false) && enabled && hides == before_pending_hides);
	assert(owl_drm_cursor_move(&output));
	display.cursor_surface = &surface;
	display.cursor_hotspot_x = 1;
	assert(!owl_drm_cursor_move(&output));
	assert(owl_drm_cursor_prepare(&output, false) && enabled);
	assert(uploads == 3 && reads == 1 && position_x == -10 && position_y == 8);
	display.pointer_x++;
	assert(owl_drm_cursor_move(&output) && position_x == -8 && reads == 1);
	assert(!owl_drm_cursor_prepare(&output, true) && !enabled);
	assert(owl_drm_cursor_prepare(&output, false) && reads == 1);
	surface.visual_revision++;
	display.pointer_y += 2;
	assert(!owl_drm_cursor_move(&output) && enabled && position_y == 12 && reads == 1);
	assert(owl_drm_cursor_refresh_active(&output) && reads == 1);
	// A fresh buffer invalidates the cached pixels before the next upload.
	free(surface.cursor_pixels);
	surface.cursor_pixels = NULL;
	assert(!owl_drm_cursor_refresh_active(&output));
	surface.visual_revision++;
	assert(owl_drm_cursor_prepare(&output, false) && reads == 2);
	surface.current.viewport.has_src = true;
	surface.visual_revision++;
	assert(!owl_drm_cursor_prepare(&output, false) && !enabled && reads == 2);
	display.cursor_surface = NULL;
	assert(owl_drm_cursor_prepare(&output, false));
	// Repeatedly cross a link boundary while the page scrolls under the pointer.
	int before_hides = hides;
	display.cursor_shape = 4;
	assert(owl_drm_cursor_refresh_active(&output));
	int warmed_uploads = uploads, warmed_moves = moves;
	for (int i = 0; i < 12; i++) {
		display.cursor_shape = i % 2 ? 4 : 0;
		assert(owl_drm_cursor_refresh_active(&output));
		assert(enabled && hides == before_hides && uploads == warmed_uploads && moves == warmed_moves);
	}
	// Motion during selection redraws is coalesced until the flip completes.
	output.page_flip_pending = true;
	for (int i = 0; i < 8; i++) {
		display.pointer_x++;
		assert(owl_drm_cursor_move(&output));
	}
	assert(moves == warmed_moves && enabled && !output.frame_requested);
	display.cursor_shape = 0;
	assert(!owl_drm_cursor_refresh_active(&output));
	assert(visible_handle != 0 && uploads == warmed_uploads);
	display.cursor_shape = 4;
	output.page_flip_pending = false;
	owl_drm_cursor_page_flip(&output);
	assert(moves == warmed_moves + 1 && position_x == 8 && !output.frame_requested);
	reject_move = true;
	display.pointer_x++;
	assert(!owl_drm_cursor_move(&output) && !enabled);
	assert(!owl_drm_cursor_prepare(&output, false));
	free(surface.cursor_pixels);
	owl_drm_cursor_reset(&output);
	assert(!output.drm_cursor && frees == 2);
}
