#include "internal.h"
#include <assert.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

// Exercise the KMS state transitions without requiring a seat or a physical CRTC.
static int uploads, moves, frees, position_x, position_y;
static bool enabled, reject_move;
static uint32_t backing;

bool owl_session_is_active(owl_display *display) { return true; }

const uint8_t *owl_cursor_shape_image(uint32_t shape, int *w, int *h, int *x, int *y) {
	static const uint32_t pixels[] = {0xffaabbcc, 0xff223344};
	*w = 2;
	*h = 1;
	*x = 1;
	*y = 0;
	return (const uint8_t *)pixels;
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
	*value = 64;
	return 0;
}

struct gbm_bo *gbm_bo_create(struct gbm_device *dev, uint32_t w, uint32_t h,
                             uint32_t format, uint32_t flags) {
	assert(w == 64 && h == 64 && format == GBM_FORMAT_ARGB8888);
	assert(flags == (GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE));
	return (struct gbm_bo *)&backing;
}

uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return 272; }
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo) { return (union gbm_bo_handle){.u32 = 1}; }
void gbm_bo_destroy(struct gbm_bo *bo) { frees++; }

int gbm_bo_write(struct gbm_bo *bo, const void *data, size_t size) {
	const uint32_t *pixels = data;
	assert(size == 272 * 64 && pixels[0] == 0xffaabbcc && pixels[3] == 0xff223344);
	assert(pixels[4] == 0 && pixels[272 / 4] == pixels[0]);
	uploads++;
	return 0;
}

int drmModeSetCursor(int fd, uint32_t crtc, uint32_t handle, uint32_t w, uint32_t h) {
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
	assert(uploads == 1 && position_x == 18 && position_y == 40);
	display.pointer_x++;
	assert(owl_drm_cursor_move(&output) && moves == 2 && uploads == 1);
	assert(owl_drm_cursor_move(&output) && moves == 2);
	assert(!owl_drm_cursor_prepare(&output, true) && !enabled);
	assert(owl_drm_cursor_prepare(&output, false) && enabled && uploads == 1);
	display.cursor_generation++;
	assert(owl_drm_cursor_prepare(&output, false) && uploads == 2);
	display.cursor_surface = (owl_surface *)&backing;
	assert(!owl_drm_cursor_prepare(&output, false) && !enabled);
	display.cursor_surface = NULL;
	assert(owl_drm_cursor_prepare(&output, false));
	reject_move = true;
	display.pointer_x++;
	assert(!owl_drm_cursor_move(&output) && !enabled);
	assert(!owl_drm_cursor_prepare(&output, false));
	owl_drm_cursor_reset(&output);
	assert(!output.drm_cursor && frees == 1);
}
