#define _GNU_SOURCE
#include "internal.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <wayland-server-protocol.h>
#include "wlr-screencopy-unstable-v1-protocol.h"

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif

#ifndef GL_UNPACK_ROW_LENGTH_EXT
#define GL_UNPACK_ROW_LENGTH_EXT 0x0CF2
#endif

#ifndef EGL_EXT_image_dma_buf_import
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#define EGL_DMA_BUF_PLANE1_FD_EXT 0x3275
#define EGL_DMA_BUF_PLANE1_OFFSET_EXT 0x3276
#define EGL_DMA_BUF_PLANE1_PITCH_EXT 0x3277
#define EGL_DMA_BUF_PLANE2_FD_EXT 0x3278
#define EGL_DMA_BUF_PLANE2_OFFSET_EXT 0x3279
#define EGL_DMA_BUF_PLANE2_PITCH_EXT 0x327A
#define EGL_DMA_BUF_PLANE3_FD_EXT 0x3440
#define EGL_DMA_BUF_PLANE3_OFFSET_EXT 0x3441
#define EGL_DMA_BUF_PLANE3_PITCH_EXT 0x3442
#endif

#ifndef EGL_EXT_image_dma_buf_import_modifiers
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT 0x3445
#define EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT 0x3446
#define EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT 0x3447
#define EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT 0x3448
#define EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT 0x3449
#define EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT 0x344A
#endif

#ifndef GL_OES_EGL_image
#define GL_OES_EGL_image 1
typedef void *GLeglImageOES;
typedef void (*PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)(GLenum target, GLeglImageOES image);
#endif

typedef EGLImageKHR (*PFNEGLCREATEIMAGEKHRPROC)(EGLDisplay dpy, EGLContext ctx,
	EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list);
typedef EGLBoolean (*PFNEGLDESTROYIMAGEKHRPROC)(EGLDisplay dpy, EGLImageKHR image);
typedef EGLBoolean (*PFNEGLQUERYDMABUFFORMATSEXTPROC)(EGLDisplay dpy,
	EGLint max_formats, EGLint *formats, EGLint *num_formats);
typedef EGLBoolean (*PFNEGLQUERYDMABUFMODIFIERSEXTPROC)(EGLDisplay dpy,
	EGLint format, EGLint max_modifiers, EGLuint64KHR *modifiers,
	EGLBoolean *external_only, EGLint *num_modifiers);

static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES;
static PFNEGLQUERYDMABUFFORMATSEXTPROC eglQueryDmaBufFormatsEXT;
static PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT;

static bool dmabuf_import_supported = false;
static bool dmabuf_modifiers_supported = false;

#define CORNER_VARYING \
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n" \
    "varying highp vec2 clip_offset;\n" \
    "#else\n" \
    "varying mediump vec2 clip_offset;\n" \
    "#endif\n"

static const char *vertex_shader_source =
    "attribute vec2 position;\n"
    "attribute vec2 texcoord;\n"
    "varying vec2 v_texcoord;\n"
    CORNER_VARYING
    "uniform vec2 clip_center;\n"
    "uniform vec2 screen_size;\n"
    "uniform vec2 surface_pos;\n"
    "uniform vec2 surface_size;\n"
    "uniform vec4 src_rect;\n"
    "void main() {\n"
    "    vec2 pos = position * surface_size + surface_pos;\n"
    "    vec2 normalized = (pos / screen_size) * 2.0 - 1.0;\n"
    "    normalized.y = -normalized.y;\n"
    "    gl_Position = vec4(normalized, 0.0, 1.0);\n"
    "    v_texcoord = texcoord * src_rect.zw + src_rect.xy;\n"
    "    clip_offset = pos - clip_center;\n"
    "}\n";

static const char *fragment_shader_source =
    "precision mediump float;\n"
    "varying vec2 v_texcoord;\n"
    "uniform sampler2D texture0;\n"
    "uniform float opacity;\n"
    "uniform float brightness;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(texture0, v_texcoord) * vec4(vec3(brightness), 1.0) * opacity;\n"
    "}\n";

static const char *rounded_fragment_shader_source =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_texcoord;\n"
    CORNER_VARYING
    "uniform sampler2D texture0;\n"
    "uniform vec2 clip_half_size;\n"
    "uniform float radius;\n"
    "uniform float antialias;\n"
    "uniform float border_width;\n"
    "uniform float shadow_radius;\n"
    "uniform float brightness;\n"
    "uniform float opacity;\n"
    "uniform vec4 border_color;\n"
    "float edge_distance(vec2 offset) {\n"
    "    vec2 q = abs(offset) - clip_half_size + radius;\n"
    "    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;\n"
    "}\n"
    "void main() {\n"
    "    float distance = edge_distance(clip_offset);\n"
    "    float inside = 1.0 - smoothstep(-antialias, antialias, distance);\n"
    "    if (shadow_radius > 0.0) {\n"
    "        float shifted = edge_distance(clip_offset - vec2(0.0, shadow_radius * 0.25));\n"
    "        float fade = 1.0 - smoothstep(0.0, shadow_radius, shifted);\n"
    "        gl_FragColor = border_color * (fade * (1.0 - inside));\n"
    "    } else if (border_width > 0.0) {\n"
    "        float outside = 1.0 - smoothstep(-antialias, antialias, distance - border_width);\n"
    "        gl_FragColor = border_color * max(outside - inside, 0.0);\n"
    "    } else {\n"
    "        gl_FragColor = texture2D(texture0, v_texcoord) * vec4(vec3(brightness), 1.0) * (inside * opacity);\n"
    "    }\n"
    "}\n";

static const char *solid_vertex_shader_source =
    "attribute vec2 position;\n"
    "uniform vec2 screen_size;\n"
    "uniform vec2 rect_pos;\n"
    "uniform vec2 rect_size;\n"
    "void main() {\n"
    "    vec2 pos = position * rect_size + rect_pos;\n"
    "    vec2 normalized = (pos / screen_size) * 2.0 - 1.0;\n"
    "    normalized.y = -normalized.y;\n"
    "    gl_Position = vec4(normalized, 0.0, 1.0);\n"
    "}\n";

static const char *solid_fragment_shader_source =
    "precision mediump float;\n"
    "uniform vec4 color;\n"
    "void main() {\n"
    "    gl_FragColor = color;\n"
    "}\n";

static GLuint shader_program = 0;
static GLint attr_position = -1;
static GLint attr_texcoord = -1;
static GLint uniform_screen_size = -1;
static GLint uniform_surface_pos = -1;
static GLint uniform_surface_size = -1;
static GLint uniform_texture = -1;
static GLint uniform_opacity = -1;
static GLint uniform_brightness = -1;
static GLint uniform_src_rect = -1;

static GLuint solid_shader_program = 0;
static GLint solid_attr_position = -1;
static GLint solid_uniform_screen_size = -1;
static GLint solid_uniform_rect_pos = -1;
static GLint solid_uniform_rect_size = -1;
static GLint solid_uniform_color = -1;

struct rounded_rect {
    float x, y, width, height, radius;
};

static struct {
    bool initialized;
    GLuint program;
    GLint position, texcoord;
    GLint screen_size, surface_pos, surface_size, src_rect;
    GLint center, half_size, radius, antialias, border_width, shadow_radius, color;
    GLint brightness;
    GLint opacity;
} rounded_shader;

static struct {
    bool initialized;
    GLuint program;
    GLint position;
    GLint step;
} blur_shader;

struct owl_blur_buffers {
    GLuint framebuffer;
    GLuint textures[2];
    int width;
    int height;
    uint64_t background_revision;
    bool valid;
    int output_width;
    int output_height;
    float scale;
    float strength;
    int passes;
};

struct owl_close_animation {
    struct owl_close_animation *next;
    owl_box box;
    GLuint texture;
    size_t pixels;
    uint32_t start_ms;
    bool started;
};

static GLuint quad_vbo = 0;
static int current_screen_width = 0;
static int current_screen_height = 0;
static int render_origin_x = 0;
static int render_origin_y = 0;
static float render_scale = 1.0f;
static owl_output *frame_presentation_output;

/**
 * rounds a position to a whole pixel of the monitor being drawn, so scaled
 * monitors don't smear text across two pixels
 */
static float snap_to_pixel(float value) {
	return roundf(value * render_scale) / render_scale;
}

static float quad_vertices[] = {
    0.0f, 0.0f, 0.0f, 0.0f,
    1.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 1.0f,
    1.0f, 1.0f, 1.0f, 1.0f,
};

static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint status;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "owl: shader compile error: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

static bool init_rounded_shader(void) {
    if (rounded_shader.initialized) return rounded_shader.program != 0;
    rounded_shader.initialized = true;
    GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_shader_source);
    GLuint fragment = compile_shader(GL_FRAGMENT_SHADER, rounded_fragment_shader_source);
    if (vertex && fragment) {
        GLuint program = glCreateProgram();
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glLinkProgram(program);
        GLint linked;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (linked) {
            rounded_shader.program = program;
            rounded_shader.position = glGetAttribLocation(program, "position");
            rounded_shader.texcoord = glGetAttribLocation(program, "texcoord");
            rounded_shader.screen_size = glGetUniformLocation(program, "screen_size");
            rounded_shader.surface_pos = glGetUniformLocation(program, "surface_pos");
            rounded_shader.surface_size = glGetUniformLocation(program, "surface_size");
            rounded_shader.src_rect = glGetUniformLocation(program, "src_rect");
            rounded_shader.center = glGetUniformLocation(program, "clip_center");
            rounded_shader.half_size = glGetUniformLocation(program, "clip_half_size");
            rounded_shader.radius = glGetUniformLocation(program, "radius");
            rounded_shader.antialias = glGetUniformLocation(program, "antialias");
            rounded_shader.border_width = glGetUniformLocation(program, "border_width");
            rounded_shader.shadow_radius = glGetUniformLocation(program, "shadow_radius");
            rounded_shader.brightness = glGetUniformLocation(program, "brightness");
            rounded_shader.opacity = glGetUniformLocation(program, "opacity");
            rounded_shader.color = glGetUniformLocation(program, "border_color");
            glUseProgram(program);
            glUniform1f(rounded_shader.opacity, 1);
        } else {
            char log[512];
            glGetProgramInfoLog(program, sizeof(log), NULL, log);
            fprintf(stderr, "owl: rounded window shader link error: %s\n", log);
            glDeleteProgram(program);
        }
    }
    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    return rounded_shader.program != 0;
}

static bool init_blur_shader(void) {
    if (blur_shader.initialized) return blur_shader.program != 0;
    blur_shader.initialized = true;
    const char *vertex_source =
        "attribute vec2 position;\n"
        "varying mediump vec2 uv;\n"
        "void main() {\n"
        "    uv = position;\n"
        "    gl_Position = vec4(position * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    const char *fragment_source =
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "varying mediump vec2 uv;\n"
        "uniform sampler2D image;\n"
        "uniform vec2 step_uv;\n"
        "void main() {\n"
        "    vec2 inner = step_uv * 1.384615;\n"
        "    vec2 outer = step_uv * 3.230769;\n"
        "    gl_FragColor = texture2D(image, uv) * 0.227027\n"
        "        + (texture2D(image, uv - inner) + texture2D(image, uv + inner)) * 0.316216\n"
        "        + (texture2D(image, uv - outer) + texture2D(image, uv + outer)) * 0.070270;\n"
        "}\n";
    GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_source);
    GLuint fragment = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
    if (vertex && fragment) {
        blur_shader.program = glCreateProgram();
        glAttachShader(blur_shader.program, vertex);
        glAttachShader(blur_shader.program, fragment);
        glLinkProgram(blur_shader.program);
        GLint linked;
        glGetProgramiv(blur_shader.program, GL_LINK_STATUS, &linked);
        if (linked) {
            blur_shader.position = glGetAttribLocation(blur_shader.program, "position");
            blur_shader.step = glGetUniformLocation(blur_shader.program, "step_uv");
        } else {
            fprintf(stderr, "owl: failed to link background blur shader\n");
            glDeleteProgram(blur_shader.program);
            blur_shader.program = 0;
        }
    }
    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    return blur_shader.program != 0;
}

static bool init_shaders(void) {
    GLuint vertex_shader = compile_shader(GL_VERTEX_SHADER, vertex_shader_source);
    if (!vertex_shader) {
        return false;
    }

    GLuint fragment_shader = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_source);
    if (!fragment_shader) {
        glDeleteShader(vertex_shader);
        return false;
    }

    shader_program = glCreateProgram();
    glAttachShader(shader_program, vertex_shader);
    glAttachShader(shader_program, fragment_shader);
    glLinkProgram(shader_program);

    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);

    GLint status;
    glGetProgramiv(shader_program, GL_LINK_STATUS, &status);
    if (!status) {
        char log[512];
        glGetProgramInfoLog(shader_program, sizeof(log), NULL, log);
        fprintf(stderr, "owl: shader link error: %s\n", log);
        glDeleteProgram(shader_program);
        shader_program = 0;
        return false;
    }

    attr_position = glGetAttribLocation(shader_program, "position");
    attr_texcoord = glGetAttribLocation(shader_program, "texcoord");
    uniform_screen_size = glGetUniformLocation(shader_program, "screen_size");
    uniform_surface_pos = glGetUniformLocation(shader_program, "surface_pos");
    uniform_surface_size = glGetUniformLocation(shader_program, "surface_size");
    uniform_texture = glGetUniformLocation(shader_program, "texture0");
    uniform_opacity = glGetUniformLocation(shader_program, "opacity");
    uniform_brightness = glGetUniformLocation(shader_program, "brightness");
    glUseProgram(shader_program);
    glUniform1f(uniform_opacity, 1);
    uniform_src_rect = glGetUniformLocation(shader_program, "src_rect");

    glGenBuffers(1, &quad_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad_vertices), quad_vertices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    GLuint solid_vs = compile_shader(GL_VERTEX_SHADER, solid_vertex_shader_source);
    GLuint solid_fs = compile_shader(GL_FRAGMENT_SHADER, solid_fragment_shader_source);
    if (!solid_vs || !solid_fs) {
        fprintf(stderr, "owl: failed to compile solid shaders\n");
        return false;
    }

    solid_shader_program = glCreateProgram();
    glAttachShader(solid_shader_program, solid_vs);
    glAttachShader(solid_shader_program, solid_fs);
    glLinkProgram(solid_shader_program);
    glDeleteShader(solid_vs);
    glDeleteShader(solid_fs);

    glGetProgramiv(solid_shader_program, GL_LINK_STATUS, &status);
    if (!status) {
        char log[512];
        glGetProgramInfoLog(solid_shader_program, sizeof(log), NULL, log);
        fprintf(stderr, "owl: solid shader link error: %s\n", log);
        return false;
    }

    solid_attr_position = glGetAttribLocation(solid_shader_program, "position");
    solid_uniform_screen_size = glGetUniformLocation(solid_shader_program, "screen_size");
    solid_uniform_rect_pos = glGetUniformLocation(solid_shader_program, "rect_pos");
    solid_uniform_rect_size = glGetUniformLocation(solid_shader_program, "rect_size");
    solid_uniform_color = glGetUniformLocation(solid_shader_program, "color");

    return true;
}

static uint32_t get_framebuffer_for_bo(owl_display *display, struct gbm_bo *bo) {
    uint32_t *fb_id_ptr = gbm_bo_get_user_data(bo);
    if (fb_id_ptr) {
        return *fb_id_ptr;
    }

    uint32_t width = gbm_bo_get_width(bo);
    uint32_t height = gbm_bo_get_height(bo);
    uint32_t stride = gbm_bo_get_stride(bo);
    uint32_t handle = gbm_bo_get_handle(bo).u32;

    uint32_t *fb_id = malloc(sizeof(uint32_t));
    if (!fb_id) {
        return 0;
    }

    int result = drmModeAddFB(display->drm_fd, width, height, 24, 32, stride, handle, fb_id);
    if (result) {
        fprintf(stderr, "owl: failed to add framebuffer: %d\n", result);
        free(fb_id);
        return 0;
    }

    gbm_bo_set_user_data(bo, fb_id, NULL);

    return *fb_id;
}

static uint32_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static bool has_egl_extension(EGLDisplay dpy, const char *ext) {
	const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
	if (!exts) return false;
	size_t len = strlen(ext);
	const char *p = exts;
	while ((p = strstr(p, ext)) != NULL) {
		if ((p == exts || p[-1] == ' ') && (p[len] == '\0' || p[len] == ' '))
			return true;
		p += len;
	}
	return false;
}

static void init_dmabuf_formats(owl_display *display) {
	if (!eglQueryDmaBufFormatsEXT) return;

	EGLint count = 0;
	if (!eglQueryDmaBufFormatsEXT(display->egl_display, 0, NULL, &count) || count == 0)
		return;

	EGLint *formats = calloc(count, sizeof(EGLint));
	if (!formats) return;

	if (!eglQueryDmaBufFormatsEXT(display->egl_display, count, formats, &count)) {
		free(formats);
		return;
	}

	int added = 0;
	for (int i = 0; i < count && added < OWL_MAX_DRM_FORMATS; i++) {
		uint32_t fmt = formats[i];

		EGLint mod_count = 0;
		uint64_t *modifiers = NULL;

		if (eglQueryDmaBufModifiersEXT) {
			eglQueryDmaBufModifiersEXT(display->egl_display, fmt, 0, NULL, NULL, &mod_count);
			if (mod_count > 0) {
				modifiers = calloc(mod_count, sizeof(uint64_t));
				if (modifiers) {
					eglQueryDmaBufModifiersEXT(display->egl_display, fmt, mod_count,
						modifiers, NULL, &mod_count);
				}
			}
		}

		if (mod_count == 0) {
			modifiers = calloc(1, sizeof(uint64_t));
			if (modifiers) {
				modifiers[0] = DRM_FORMAT_MOD_INVALID;
				mod_count = 1;
			}
		}

		display->dmabuf_formats[added].format = fmt;
		display->dmabuf_formats[added].modifiers = modifiers;
		display->dmabuf_formats[added].modifier_count = mod_count;
		added++;
	}
	display->dmabuf_format_count = added;
	free(formats);
}

void owl_render_init(owl_display *display) {
	if (display->headless) return;
	if (!eglMakeCurrent(display->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, display->egl_context)) {
		fprintf(stderr, "owl: failed to make EGL context current for init\n");
		return;
	}

	if (!init_shaders()) {
		fprintf(stderr, "owl: failed to initialize shaders\n");
	}

	eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");

	if (has_egl_extension(display->egl_display, "EGL_EXT_image_dma_buf_import") &&
	    eglCreateImageKHR && eglDestroyImageKHR && glEGLImageTargetTexture2DOES) {
		dmabuf_import_supported = true;
		display->dmabuf_import_supported = true;
	}

	if (has_egl_extension(display->egl_display, "EGL_EXT_image_dma_buf_import_modifiers")) {
		eglQueryDmaBufFormatsEXT = (PFNEGLQUERYDMABUFFORMATSEXTPROC)
			eglGetProcAddress("eglQueryDmaBufFormatsEXT");
		eglQueryDmaBufModifiersEXT = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)
			eglGetProcAddress("eglQueryDmaBufModifiersEXT");
		if (eglQueryDmaBufFormatsEXT && eglQueryDmaBufModifiersEXT)
			dmabuf_modifiers_supported = true;
	}

	if (dmabuf_import_supported)
		init_dmabuf_formats(display);
}

void owl_render_cleanup(owl_display *display) {
	for (int i = 0; i < display->dmabuf_format_count; i++) {
		free(display->dmabuf_formats[i].modifiers);
	}
	display->dmabuf_format_count = 0;

	if (quad_vbo) {
		glDeleteBuffers(1, &quad_vbo);
		quad_vbo = 0;
	}

	if (shader_program) {
		glDeleteProgram(shader_program);
		shader_program = 0;
	}

	if (solid_shader_program) {
		glDeleteProgram(solid_shader_program);
		solid_shader_program = 0;
	}

	if (blur_shader.program) glDeleteProgram(blur_shader.program);
	blur_shader.program = 0;
	blur_shader.initialized = false;
	if (rounded_shader.program) glDeleteProgram(rounded_shader.program);
	rounded_shader.program = 0;
	rounded_shader.initialized = false;
}

void owl_render_output_cleanup(owl_output *output) {
    struct owl_blur_buffers *buffers = output->blur_buffers;
    if (!buffers && !output->close_animations) return;
    owl_display *display = output->display;
    bool context = eglMakeCurrent(display->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                                  display->egl_context);
    if (buffers && context) {
        glDeleteTextures(2, buffers->textures);
        glDeleteFramebuffers(1, &buffers->framebuffer);
    }
    free(buffers);
    output->blur_buffers = NULL;
    while (output->close_animations) {
        struct owl_close_animation *close = output->close_animations;
        output->close_animations = close->next;
        if (context) glDeleteTextures(1, &close->texture);
        free(close);
    }
}

// Texture uploads and imports can use the context already bound to an output.
static bool ensure_texture_context(owl_display *display) {
	return (display->egl_context != EGL_NO_CONTEXT && eglGetCurrentContext() == display->egl_context) ||
	       eglMakeCurrent(display->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, display->egl_context);
}

bool owl_dmabuf_import(owl_display *display, owl_dmabuf_buffer *buffer) {
	if (!dmabuf_import_supported || !buffer || buffer->plane_count < 1)
		return false;

	if (!ensure_texture_context(display))
		return false;

	bool has_modifier = buffer->modifier != DRM_FORMAT_MOD_INVALID;

	int attr_idx = 0;
	EGLint attribs[64];
	attribs[attr_idx++] = EGL_WIDTH;
	attribs[attr_idx++] = buffer->width;
	attribs[attr_idx++] = EGL_HEIGHT;
	attribs[attr_idx++] = buffer->height;
	attribs[attr_idx++] = EGL_LINUX_DRM_FOURCC_EXT;
	attribs[attr_idx++] = buffer->format;

	struct {
		EGLint fd, offset, pitch, mod_lo, mod_hi;
	} plane_attribs[4] = {
		{ EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
		  EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT },
		{ EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
		  EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT },
		{ EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
		  EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT },
		{ EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
		  EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT },
	};

	for (int i = 0; i < buffer->plane_count; i++) {
		attribs[attr_idx++] = plane_attribs[i].fd;
		attribs[attr_idx++] = buffer->fds[i];
		attribs[attr_idx++] = plane_attribs[i].offset;
		attribs[attr_idx++] = buffer->offsets[i];
		attribs[attr_idx++] = plane_attribs[i].pitch;
		attribs[attr_idx++] = buffer->strides[i];

		if (has_modifier && dmabuf_modifiers_supported) {
			attribs[attr_idx++] = plane_attribs[i].mod_lo;
			attribs[attr_idx++] = buffer->modifier & 0xFFFFFFFF;
			attribs[attr_idx++] = plane_attribs[i].mod_hi;
			attribs[attr_idx++] = buffer->modifier >> 32;
		}
	}
	attribs[attr_idx++] = EGL_NONE;

	EGLImageKHR image = eglCreateImageKHR(display->egl_display, EGL_NO_CONTEXT,
		EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
	if (image == EGL_NO_IMAGE_KHR) {
		fprintf(stderr, "owl: failed to create EGLImage from dmabuf\n");
		return false;
	}

	if (buffer->texture_id == 0)
		glGenTextures(1, &buffer->texture_id);

	glBindTexture(GL_TEXTURE_2D, buffer->texture_id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
	glBindTexture(GL_TEXTURE_2D, 0);

	if (buffer->egl_image)
		eglDestroyImageKHR(display->egl_display, buffer->egl_image);
	buffer->egl_image = image;

	return true;
}

/**
 * dmabufs are shown without a copy, so only release once the surface shows
 * something else or the client draws into a frame that is still on screen
 */
void owl_surface_release_dmabuf(owl_surface *surface) {
	owl_dmabuf_buffer *buffer = surface->held_dmabuf;
	if (!buffer) return;
	surface->held_dmabuf = NULL;
	surface->texture_id = 0;
	surface->shm_texture_valid = false;
	if (buffer->resource) wl_buffer_send_release(buffer->resource);
}

void owl_dmabuf_buffer_destroy(owl_dmabuf_buffer *buffer) {
	if (!buffer) return;

	if (buffer->display) {
		owl_surface *surface;
		wl_list_for_each(surface, &buffer->display->surfaces, link) {
			if (surface->held_dmabuf != buffer) continue;
			surface->held_dmabuf = NULL;
			surface->texture_id = 0;
			owl_display_request_frame(buffer->display);
		}
	}

	if (buffer->egl_image && buffer->display)
		eglDestroyImageKHR(buffer->display->egl_display, buffer->egl_image);

	if (buffer->texture_id)
		glDeleteTextures(1, &buffer->texture_id);

	for (int i = 0; i < buffer->plane_count; i++) {
		if (buffer->fds[i] >= 0)
			close(buffer->fds[i]);
	}

	free(buffer);
}

static void render_rect(
        float x,
        float y,
        float w,
        float h,
        float r,
        float g,
        float b,
        float a
    ) {
    glUseProgram(solid_shader_program);

    glUniform2f(solid_uniform_screen_size, (float)current_screen_width, (float)current_screen_height);
    glUniform2f(solid_uniform_rect_pos,
        snap_to_pixel((float)(x - render_origin_x)), snap_to_pixel((float)(y - render_origin_y)));
    glUniform2f(solid_uniform_rect_size, snap_to_pixel((float)w), snap_to_pixel((float)h));
    glUniform4f(solid_uniform_color, r, g, b, a);

    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glEnableVertexAttribArray(solid_attr_position);
    glVertexAttribPointer(solid_attr_position, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);

    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glDisableVertexAttribArray(solid_attr_position);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void owl_render_rect(int x, int y, int w, int h, float r, float g, float b, float a) {
    render_rect(x, y, w, h, r, g, b, a);
}

uint32_t owl_render_upload_texture(owl_display *display, owl_surface *surface) {
	if (!surface || !surface->current.buffer)
		return 0;

	free(surface->cursor_pixels);
	surface->cursor_pixels = NULL;

	if (display->headless) {
		if (surface->current.buffer_type == OWL_BUFFER_SHM) {
			owl_shm_buffer *headless_buffer = surface->current.buffer;
			surface->texture_width = headless_buffer->width;
			surface->texture_height = headless_buffer->height;
			wl_buffer_send_release(headless_buffer->resource);
		}
		surface->current.buffer = NULL;
		return 0;
	}

	if (surface->current.buffer_type == OWL_BUFFER_DMABUF) {
		owl_dmabuf_buffer *buffer = surface->current.buffer;
		if (!buffer || buffer->failed)
			return 0;

		if (!buffer->egl_image) {
			if (!owl_dmabuf_import(display, buffer)) {
				buffer->failed = true;
				return 0;
			}
		}

		if (surface->held_dmabuf != buffer) {
			if (surface->held_dmabuf) {
				owl_surface_release_dmabuf(surface);
			} else if (surface->texture_id &&
			           ensure_texture_context(display)) {
				glDeleteTextures(1, &surface->texture_id);
			}
			surface->held_dmabuf = buffer;
		}

		surface->texture_id = buffer->texture_id;
		surface->shm_texture_valid = false;
		surface->texture_width = buffer->width;
		surface->texture_height = buffer->height;
		surface->current.buffer = NULL;
		return surface->texture_id;
	}

	owl_shm_buffer *buffer = surface->current.buffer;
	owl_shm_pool *pool = buffer->pool;

	if (!pool || !pool->data)
		return 0;

	if (!ensure_texture_context(display))
		return 0;

	owl_surface_release_dmabuf(surface);
	bool new_texture = surface->texture_id == 0;
	if (new_texture) {
		glGenTextures(1, &surface->texture_id);
	}

	glBindTexture(GL_TEXTURE_2D, surface->texture_id);
	if (new_texture) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}

	bool reuse = !new_texture && surface->shm_texture_valid &&
	             surface->shm_texture_format == buffer->format &&
	             surface->texture_width == buffer->width && surface->texture_height == buffer->height;
	int x = 0, y = 0, width = buffer->width, height = buffer->height;
	owl_surface_state *state = &surface->current;
	if (reuse && state->has_damage && !state->full_damage && buffer->stride % 4 == 0) {
		int64_t left = state->damage_left > 0 ? state->damage_left : 0;
		int64_t top = state->damage_top > 0 ? state->damage_top : 0;
		int64_t right = state->damage_right < width ? state->damage_right : width;
		int64_t bottom = state->damage_bottom < height ? state->damage_bottom : height;
		if (left < right && top < bottom) {
			x = (int)left;
			y = (int)top;
			width = (int)(right - left);
			height = (int)(bottom - top);
		}
	}

	const char *pixels = (const char *)pool->data + buffer->offset +
	                     (size_t)y * buffer->stride + (size_t)x * 4;
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, buffer->stride / 4);
	if (reuse) {
		glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);
	}
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);

	GLenum err = glGetError();
	surface->shm_texture_valid = err == GL_NO_ERROR;
	if (err != GL_NO_ERROR) {
		fprintf(stderr, "owl: shm texture upload failed: 0x%x\n", err);
	} else if (display->render_stats_timer) {
		display->render_stats.shm_uploads++;
		display->render_stats.shm_bytes += (uint64_t)width * height * 4;
	}

	surface->texture_width = buffer->width;
	surface->texture_height = buffer->height;
	surface->shm_texture_format = buffer->format;

	glBindTexture(GL_TEXTURE_2D, 0);

	// The hardware plane consumes premultiplied ARGB directly. Keep a copy
	// before releasing the client buffer so link hovers need no GPU readback.
	if (surface == display->cursor_surface && surface->shm_texture_valid &&
	    buffer->format == WL_SHM_FORMAT_ARGB8888 && buffer->width <= OWL_CURSOR_IMAGE_LIMIT &&
	    buffer->height <= OWL_CURSOR_IMAGE_LIMIT) {
		size_t row_bytes = (size_t)buffer->width * 4;
		surface->cursor_pixels = malloc(row_bytes * buffer->height);
		if (surface->cursor_pixels) {
			const uint8_t *src = (const uint8_t *)pool->data + buffer->offset;
			for (int row = 0; row < buffer->height; row++)
				memcpy(surface->cursor_pixels + row * row_bytes,
				       src + (size_t)row * buffer->stride, row_bytes);
		}
	}

	wl_buffer_send_release(buffer->resource);
	surface->current.buffer = NULL;

	return surface->shm_texture_valid ? surface->texture_id : 0;
}

// Read the committed image only when the cursor plane needs a new shape.
bool owl_render_read_cursor(owl_surface *surface, uint8_t *pixels) {
	GLint previous;
	GLuint framebuffer;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
	glGenFramebuffers(1, &framebuffer);
	if (!framebuffer) return false;
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
	                       surface->texture_id, 0);
	bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	if (ok) {
		glReadPixels(0, 0, surface->texture_width, surface->texture_height,
		             GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		ok = glGetError() == GL_NO_ERROR;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, previous);
	glDeleteFramebuffers(1, &framebuffer);
	if (!ok) return false;

	// Texture row zero is the top row of the uploaded SHM image.
	bool opaque = surface->shm_texture_format == WL_SHM_FORMAT_XRGB8888 ||
	              surface->shm_texture_format == WL_SHM_FORMAT_XBGR8888;
	size_t size = (size_t)surface->texture_width * surface->texture_height * 4;
	for (size_t i = 0; i < size; i += 4) {
		uint8_t red = pixels[i];
		pixels[i] = pixels[i + 2];
		pixels[i + 2] = red;
		if (opaque) pixels[i + 3] = 255;
	}
	return true;
}

static bool should_block_out(owl_render_target target, owl_block_out_from block) {
	if (block == OWL_BLOCK_OUT_NONE) return false;
	if (block == OWL_BLOCK_OUT_SCREENCAST && target == OWL_RENDER_TARGET_SCREENCAST) return true;
	if (block == OWL_BLOCK_OUT_SCREEN_CAPTURE && target != OWL_RENDER_TARGET_OUTPUT) return true;
	return false;
}

static void draw_texture_quad(GLint position, GLint texcoord) {
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glEnableVertexAttribArray(position);
    glEnableVertexAttribArray(texcoord);
    glVertexAttribPointer(position, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
    glVertexAttribPointer(texcoord, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(position);
    glDisableVertexAttribArray(texcoord);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void draw_texture(
        GLuint texture,
        float x,
        float y,
        float width,
        float height,
        float src_x,
        float src_y,
        float src_w,
        float src_h,
        float brightness
    ) {
	glUseProgram(shader_program);

	glUniform2f(uniform_surface_pos, x, y);
	glUniform2f(uniform_surface_size, width, height);
	glUniform4f(uniform_src_rect, src_x, src_y, src_w, src_h);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);
	glUniform1i(uniform_texture, 0);
	glUniform1f(uniform_brightness, brightness);

	draw_texture_quad(attr_position, attr_texcoord);
	glBindTexture(GL_TEXTURE_2D, 0);
}

static void draw_rounded(
        const struct rounded_rect *clip, const float box[4], GLuint texture,
        const float source[4], float border_width, float shadow_radius, const float color[4],
        float brightness
    ) {
    glUseProgram(rounded_shader.program);
    glUniform2f(rounded_shader.screen_size, current_screen_width, current_screen_height);
    glUniform2f(rounded_shader.surface_pos, box[0], box[1]);
    glUniform2f(rounded_shader.surface_size, box[2], box[3]);
    glUniform4fv(rounded_shader.src_rect, 1, source);
    glUniform2f(rounded_shader.center, clip->x + clip->width / 2, clip->y + clip->height / 2);
    glUniform2f(rounded_shader.half_size, clip->width / 2, clip->height / 2);
    glUniform1f(rounded_shader.radius, clip->radius);
    glUniform1f(rounded_shader.antialias, 0.5f / render_scale);
    glUniform1f(rounded_shader.border_width, border_width);
    glUniform1f(rounded_shader.shadow_radius, shadow_radius);
    glUniform1f(rounded_shader.brightness, brightness);
    if (color) glUniform4f(rounded_shader.color, color[0] * color[3],
                          color[1] * color[3], color[2] * color[3], color[3]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    draw_texture_quad(rounded_shader.position, rounded_shader.texcoord);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static void render_surface(
        owl_display *display,
        owl_surface *surface,
        float x,
        float y,
        float scale_x,
        float scale_y,
        const struct rounded_rect *clip,
        float brightness,
        float offset_x,
        float offset_y
    ) {
	if (!surface || surface->texture_id == 0)
		return;

	int width, height;
	owl_surface_get_size(surface, &width, &height);
	float src_x = 0.0f, src_y = 0.0f;
	float src_w = 1.0f, src_h = 1.0f;

	owl_viewport_state *vp = &surface->current.viewport;

	if (vp->has_src) {
		float buffer_scale = surface->current.buffer_scale > 0 ? surface->current.buffer_scale : 1;
		src_x = vp->src_x * buffer_scale / surface->texture_width;
		src_y = vp->src_y * buffer_scale / surface->texture_height;
		src_w = vp->src_width * buffer_scale / surface->texture_width;
		src_h = vp->src_height * buffer_scale / surface->texture_height;
	}

	float left = snap_to_pixel(x - render_origin_x);
	float top = snap_to_pixel(y - render_origin_y);
	float w = snap_to_pixel(x - render_origin_x + width * scale_x) - left;
	float h = snap_to_pixel(y - render_origin_y + height * scale_y) - top;
	left += offset_x;
	top += offset_y;
	if (frame_presentation_output && !wl_list_empty(&surface->current.presentation_feedback) &&
	    w > 0 && h > 0 && left < current_screen_width && top < current_screen_height &&
	    left + w > 0 && top + h > 0 &&
	    (!clip || (left < clip->x + clip->width && top < clip->y + clip->height &&
	               left + w > clip->x && top + h > clip->y))) {
		owl_presentation_surface_drawn(frame_presentation_output, surface);
	}
	if (clip) {
		draw_rounded(clip, (float[]){left, top, w, h}, surface->texture_id,
		             (float[]){src_x, src_y, src_w, src_h}, 0, 0, NULL, brightness);
	} else {
		draw_texture(surface->texture_id, left, top, w, h, src_x, src_y, src_w, src_h, brightness);
	}
}

void owl_render_surface(owl_display *display, owl_surface *surface, int x, int y) {
	render_surface(display, surface, x, y, 1, 1, NULL, 1, 0, 0);
}

/**
 * children draw above the parent in creation order
 */
static void render_surface_tree(
        owl_display *display,
        owl_surface *surface,
        float x,
        float y,
        float scale_x,
        float scale_y,
        const struct rounded_rect *clip,
        float brightness,
        float offset_x,
        float offset_y
    ) {
	if (!surface) return;

	if (surface->has_content) {
		render_surface(display, surface, x, y, scale_x, scale_y, clip, brightness, offset_x, offset_y);
	}

	owl_surface *child;
	wl_list_for_each_reverse(child, &surface->children, child_link) {
		render_surface_tree(display, child, x + child->sub_x * scale_x,
		                    y + child->sub_y * scale_y, scale_x, scale_y, clip, brightness, offset_x, offset_y);
	}
}

void owl_render_surface_tree(owl_display *display, owl_surface *surface, int x, int y) {
	render_surface_tree(display, surface, x, y, 1, 1, NULL, 1, 0, 0);
}

void owl_render_builtin_cursor(owl_display *display, int x, int y) {
	static GLuint cursor_texture = 0;
	static uint32_t loaded_shape = UINT32_MAX;
	static uint32_t loaded_generation = UINT32_MAX;
	static int cursor_width = 0;
	static int cursor_height = 0;
	static int cursor_hotspot_x = 0;
	static int cursor_hotspot_y = 0;

	if (loaded_shape != display->cursor_shape || loaded_generation != display->cursor_generation) {
		const uint8_t *pixels = owl_cursor_shape_image(display->cursor_shape,
			&cursor_width, &cursor_height, &cursor_hotspot_x, &cursor_hotspot_y);

		if (cursor_texture == 0) {
			glGenTextures(1, &cursor_texture);
		}
		glBindTexture(GL_TEXTURE_2D, cursor_texture);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, cursor_width, cursor_height,
			0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);
		glBindTexture(GL_TEXTURE_2D, 0);
		loaded_shape = display->cursor_shape;
		loaded_generation = display->cursor_generation;
	}

	glUseProgram(shader_program);
	glUniform2f(uniform_surface_pos,
		(float)(x - cursor_hotspot_x - render_origin_x),
		(float)(y - cursor_hotspot_y - render_origin_y));
	glUniform2f(uniform_surface_size, (float)cursor_width, (float)cursor_height);
	glUniform4f(uniform_src_rect, 0.0f, 0.0f, 1.0f, 1.0f);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, cursor_texture);
	glUniform1i(uniform_texture, 0);
	glUniform1f(uniform_brightness, 1);

	glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
	glEnableVertexAttribArray(attr_position);
	glEnableVertexAttribArray(attr_texcoord);
	glVertexAttribPointer(attr_position, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
	glVertexAttribPointer(attr_texcoord, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)(2 * sizeof(float)));

	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

	glDisableVertexAttribArray(attr_position);
	glDisableVertexAttribArray(attr_texcoord);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
}

static struct rounded_rect window_clip(owl_box box, float radius);
static void render_box_shadow(const struct rounded_rect *clip, int radius, float opacity);
static bool output_pixel_bounds(owl_box box, owl_output *output, GLint bounds[4]);
static void draw_blur_region(owl_output *output, const struct owl_blur_buffers *buffers,
                             const GLint bounds[4], const struct rounded_rect *clip);

static bool layer_drawable(owl_layer_surface *ls, owl_output *output) {
    return ls->output == output && ls->mapped && ls->surface && ls->surface->has_content;
}

static bool render_layer_surfaces(owl_display *display, owl_output *output, owl_layer layer,
                                  const struct owl_blur_buffers *blur) {
    bool rendered = false;
    for (int i = 0; i < display->layer_surface_count; i++) {
        owl_layer_surface *ls = display->layer_surfaces[i];
        if (ls->layer != layer || !layer_drawable(ls, output)) continue;
        int x, y, width, height;
        owl_layer_surface_get_box(ls, &x, &y, &width, &height);
        if (layer == OWL_LAYER_BACKGROUND ||
            (!ls->corner_radius && !ls->shadow_radius && !(ls->blur_background && blur))) {
            owl_render_surface_tree(display, ls->surface, x, y);
        } else {
            owl_box box = {x, y, width, height};
            struct rounded_rect rect = window_clip(box, ls->corner_radius);
            const struct rounded_rect *clip = rect.radius > 0 && init_rounded_shader() ? &rect : NULL;
            render_box_shadow(&rect, ls->shadow_radius, ls->shadow_opacity);
            GLint bounds[4];
            if (ls->blur_background && blur && output_pixel_bounds(box, output, bounds))
                draw_blur_region(output, blur, bounds, clip);
            render_surface_tree(display, ls->surface, x, y, 1, 1, clip, 1, 0, 0);
        }
        rendered = true;
    }
    return rendered;
}

/**
 * a window pinned to an output is only drawn there, so a scrolled off column
 * doesn't show up on the monitor next to it
 */
static bool window_on_output(owl_window *window, owl_output *output) {
    return !window->output || window->output == output;
}

bool owl_window_get_rendered_size(owl_window *window, int *width, int *height) {
    owl_surface *surface = window->surface;
    if (!surface || !surface->has_content || !surface->texture_id) return false;

    if (window->geometry_width > 0 && window->geometry_height > 0) {
        *width = window->geometry_width;
        *height = window->geometry_height;
    } else {
        owl_surface_get_size(surface, width, height);
    }
    return *width > 0 && *height > 0;
}

void owl_window_get_preview_scale(owl_window *window, float *x, float *y) {
    *x = *y = 1;
    if (!window->resize_preview && !window->animation.active) return;

    int width, height;
    if (!owl_window_get_rendered_size(window, &width, &height)) return;
    owl_box box = owl_window_get_visible_box(window);
    *x = box.width / width;
    *y = box.height / height;
}

static bool window_display_size(owl_window *window, int *width, int *height) {
    if (!owl_window_get_rendered_size(window, width, height)) return false;
    if (window->resize_preview) {
        *width = window->width;
        *height = window->height;
    }
    return true;
}

static owl_box window_target_box(owl_window *window) {
    int width = window->width, height = window->height;
    window_display_size(window, &width, &height);
    return (owl_box){window->x, window->y, width, height};
}

owl_box owl_window_get_visible_box(owl_window *window) {
    owl_box box = {window->x, window->y, window->width, window->height};
    if (window->animation.active && window->animation.painted_valid)
        box = window->animation.painted;
    return box;
}

static bool clip_to_assigned_tile(const owl_window *window) {
    return window->tiled && window->animation.active && !window->animation.workarea;
}

bool owl_window_contains(owl_window *window, double x, double y) {
    if (clip_to_assigned_tile(window) &&
        (x < window->x || y < window->y ||
         x >= window->x + (double)window->width || y >= window->y + (double)window->height))
        return false;
    owl_box box = owl_window_get_visible_box(window);
    return x >= box.x && x < box.x + box.width && y >= box.y && y < box.y + box.height;
}

void owl_window_stop_animation(owl_window *window) {
    window->animation.active = false;
    window->animation.opening = false;
    window->animation.painted_valid = false;
}

static void animate_layout(owl_window *window, bool workarea) {
    if (window->display->animation_duration_ms <= 0 || !window->animation.painted_valid ||
        window->animation.opening || window->resizing ||
        (!workarea && window->tiled && window->animation.active && window->animation.entering) ||
        window->block_out_from != OWL_BLOCK_OUT_NONE) return;
    window->animation.workarea = workarea;
    window->animation.neighbor_dx = window->animation.neighbor_dy = 0;
    window->animation.entering = false;
    window->animation.from = window->animation.painted;
    window->animation.from_radius = window->animation.painted_radius;
    window->animation.active = true;
    window->animation.started = false;
}

void owl_window_animate_layout(owl_window *window) {
    animate_layout(window, false);
}

void owl_window_animate_workarea(owl_window *window) {
    animate_layout(window, true);
}

void owl_window_animate_neighbor(owl_window *window, const owl_window *entry) {
    if (!window->tiled || window->resizing || window->animation.opening ||
        (window->animation.active && window->animation.entering) ||
        window->block_out_from != OWL_BLOCK_OUT_NONE || window->display->animation_duration_ms <= 0)
        return;

    int dx = 0, dy = 0;
    if (window->x == entry->x && window->y != entry->y)
        dy = window->y < entry->y ? -1 : 1;
    else if (window->y < entry->y + entry->height && entry->y < window->y + window->height &&
             window->x != entry->x)
        dx = window->x < entry->x ? -1 : 1;
    else
        return;

    window->animation.workarea = false;
    window->animation.neighbor_dx = dx;
    window->animation.neighbor_dy = dy;
    window->animation.from = window_target_box(window);
    window->animation.entering = false;
    window->animation.started = false;
    window->animation.active = true;
}

static owl_box window_paint_box(owl_window *window) {
    return window->animation.active && window->animation.painted_valid
        ? window->animation.painted : window_target_box(window);
}


static owl_box scale_box(owl_box box, float scale) {
    box.x += box.width * (1 - scale) / 2;
    box.y += box.height * (1 - scale) / 2;
    box.width *= scale;
    box.height *= scale;
    return box;
}

// Limit the inset on large windows while keeping small dialogs proportional.
static float window_scale_delta(owl_box box) {
    float longest = fmaxf(1, fmaxf(box.width, box.height));
    return fminf(0.06f, 32.0f / longest);
}

static float ease_out(float t) {
    float remaining = 1 - t;
    return 1 - remaining * remaining * remaining;
}

static float smoothstep(float t) {
    return t * t * (3 - 2 * t);
}

static int layout_duration(owl_box from, owl_box to, int duration) {
    float dx = to.x - from.x, dy = to.y - from.y;
    float distance = fmaxf(fabsf(dx), fabsf(dy));
    distance = fmaxf(distance, fabsf(dx + to.width - from.width));
    distance = fmaxf(distance, fabsf(dy + to.height - from.height));
    // A panel-sized adjustment settles sooner than a full tile rearrangement.
    return lroundf(duration * (0.5f + 0.5f * fminf(distance / 240, 1)));
}

static bool box_on_output(owl_box box, owl_output *output) {
    return box.x < output->x + output->width && box.x + box.width > output->x &&
           box.y < output->y + output->height && box.y + box.height > output->y;
}

static bool box_inside_output(owl_box box, owl_output *output) {
    return box.x >= output->x && box.x + box.width <= output->x + output->width &&
           box.y >= output->y && box.y + box.height <= output->y + output->height;
}

static float window_corner_radius(owl_window *window, owl_box box) {
    if (window->fullscreen || window->popup || window->override_redirect) return 0;

    owl_output *output = window->output;
    if (window->tiled && output) {
        // Panels reserve space along the edge of the tiled area.
        owl_box area = output->tiled_area;
        if (area.width <= 0 || area.height <= 0)
            area = (owl_box){output->x, output->y, output->width, output->height};
        if (box.x == area.x || box.y == area.y ||
            box.x + box.width == area.x + area.width ||
            box.y + box.height == area.y + area.height) return 0;
    }

    return window->display->corner_radius;
}

static bool window_ready_to_render(owl_window *window);

static bool sample_window_animations(owl_display *display, owl_output *output, uint32_t now) {
    if (display->animation_duration_ms <= 0 || display->locked) return false;
    bool active = false;
    owl_window *window;
    wl_list_for_each(window, &display->windows, link) {
        if (window->popup || window->override_redirect || !window_ready_to_render(window) ||
            !window_on_output(window, output)) continue;
        if (window->block_out_from != OWL_BLOCK_OUT_NONE) {
            owl_window_stop_animation(window);
            continue;
        }

        owl_box target = window_target_box(window);
        if (!window->output && !box_inside_output(target, output)) {
            if (box_on_output(target, output)) {
                window->animation.active = false;
                window->animation.opening = false;
                window->animation.painted_valid = false;
            }
            continue;
        }
        if (!box_on_output(target, output) &&
            !(window->animation.active && box_on_output(window->animation.from, output))) {
            if (window->output == output && window->animation.active && window->animation.workarea)
                owl_window_stop_animation(window);
            continue;
        }

        float radius = window_corner_radius(window, target);
        float opacity = 1;
        if (window->animation.opening && !window->fullscreen) {
            window->animation.neighbor_dx = window->animation.neighbor_dy = 0;
            window->animation.workarea = false;
            window->animation.entering = true;
            if (window->tiled) {
                window->animation.from = target;
            } else {
                window->animation.from = scale_box(target, 1 - window_scale_delta(target));
            }
            window->animation.from_radius = radius;
            window->animation.active = true;
            window->animation.started = false;
        }
        window->animation.opening = false;
        bool geometry_on_output = window->animation.workarea && window->output == output;
        if (!output->current_bo || window->resizing ||
            (!geometry_on_output && !box_on_output(window->animation.from, output)) ||
            (!window->output && !box_inside_output(window->animation.from, output))) {
            window->animation.active = false;
        }
        if (window->animation.active) {
            owl_box from = window->animation.from;
            // The tile's committed buffer already has its destination size.
            // Animate position without stretching that buffer to the old tile.
            bool neighbor = window->animation.neighbor_dx || window->animation.neighbor_dy;
            if (neighbor) {
                from = target;
            } else if (window->tiled && !window->animation.workarea) {
                if (window->animation.entering) {
                    from = target;
                    from.y += fminf(20, target.height * 0.10f);
                } else {
                    float max_x = fminf(64, target.width * 0.20f);
                    float max_y = fminf(64, target.height * 0.20f);
                    from.x = target.x + fminf(max_x, fmaxf(-max_x, from.x - target.x));
                    from.y = target.y + fminf(max_y, fmaxf(-max_y, from.y - target.y));
                }
                from.width = target.width;
                from.height = target.height;
            }
            if (!window->animation.started) {
                window->animation.duration_ms = (window->animation.entering || window->animation.workarea || neighbor) ? display->animation_duration_ms :
                    layout_duration(window->animation.from, target, display->animation_duration_ms);
                window->animation.start_ms = now;
                window->animation.started = true;
            }
            float phase = fminf((float)(now - window->animation.start_ms) /
                                window->animation.duration_ms, 1);
            float t = window->animation.entering && !window->tiled ? ease_out(phase) : smoothstep(phase);
            if (window->tiled && window->animation.entering)
                opacity = 0.8f + 0.2f * t;
            float from_radius = window->animation.from_radius;
            if (!neighbor) radius = from_radius + (radius - from_radius) * t;
            window->animation.active = phase < 1;
            target = (owl_box){
                from.x + (target.x - from.x) * t, from.y + (target.y - from.y) * t,
                from.width + (target.width - from.width) * t,
                from.height + (target.height - from.height) * t,
            };
            if (neighbor) {
                // One smooth push and release. Extend past the fixed clip on the
                // far side so the tile stays covered throughout the response.
                float pulse = 4 * t * (1 - t);
                float dx = window->animation.neighbor_dx * fminf(5, target.width * 0.015f) * pulse;
                float dy = window->animation.neighbor_dy * fminf(5, target.height * 0.015f) * pulse;
                target.x += fminf(dx, 0);
                target.y += fminf(dy, 0);
                target.width += fabsf(dx);
                target.height += fabsf(dy);
            }
            active |= window->animation.active;
        }
        window->animation.painted = target;
        window->animation.painted_radius = radius;
        window->animation.painted_opacity = opacity;
        window->animation.painted_valid = true;
    }
    return active;
}

static float window_paint_radius(owl_window *window, owl_box box) {
    return window->animation.active && window->animation.painted_valid
        ? window->animation.painted_radius : window_corner_radius(window, box);
}

static struct rounded_rect window_clip(owl_box box, float radius) {
    float x = snap_to_pixel(box.x - render_origin_x);
    float y = snap_to_pixel(box.y - render_origin_y);
    float width = snap_to_pixel(box.x - render_origin_x + box.width) - x;
    float height = snap_to_pixel(box.y - render_origin_y + box.height) - y;
    return (struct rounded_rect){x, y, width, height,
                                 fminf(radius, fminf(width, height) / 2)};
}

static bool window_rounded_rect(owl_window *window, owl_box box, struct rounded_rect *rect) {
    if (window->animation.active && (window->animation.neighbor_dx || window->animation.neighbor_dy))
        box = window_target_box(window);
    float radius = window_paint_radius(window, box);
    if (radius <= 0 || !init_rounded_shader()) return false;
    // Snap the footprint once at the destination so rounded edges follow the texture.
    owl_box anchor = box;
    if (clip_to_assigned_tile(window)) {
        anchor.x = window->x;
        anchor.y = window->y;
    }
    *rect = window_clip(anchor, radius);
    rect->x += box.x - anchor.x;
    rect->y += box.y - anchor.y;
    return rect->radius > 0;
}

static int window_shadow_radius(owl_window *window) {
    if (window->tiled || window->fullscreen || window->popup || window->override_redirect ||
        window->block_out_from != OWL_BLOCK_OUT_NONE || window->display->shadow_opacity <= 0)
        return 0;
    return window->display->shadow_radius;
}

static void render_box_shadow(const struct rounded_rect *clip, int radius, float opacity) {
    if (radius <= 0 || opacity <= 0) return;
    float x = clip->x - radius, y = clip->y - radius;
    float w = clip->width + 2 * radius, h = clip->height + 2.25f * radius;
    if (clip->width <= 0 || clip->height <= 0 || x + w <= 0 || y + h <= 0 ||
        x >= current_screen_width || y >= current_screen_height || !init_rounded_shader()) return;
    draw_rounded(clip, (float[]){x, y, w, h}, 0, (float[]){0, 0, 1, 1},
                 0, radius, (float[]){0, 0, 0, opacity}, 1);
}

static void render_window_shadow(owl_window *window) {
    int radius = window_shadow_radius(window);
    if (radius <= 0) return;
    owl_box box = window_paint_box(window);
    struct rounded_rect clip = window_clip(box, window_paint_radius(window, box));
    render_box_shadow(&clip, radius, window->display->shadow_opacity);
}

void owl_render_window_border(owl_window *window, int width, const float color[4]) {
    window->animation.border_width = width;
    if (width <= 0) return;
    owl_box box = clip_to_assigned_tile(window)
        ? (owl_box){window->x, window->y, window->width, window->height}
        : window_paint_box(window);

    struct rounded_rect clip;
    if (window_rounded_rect(window, box, &clip)) {
        float bw = snap_to_pixel(width);
        if (bw > 0) {
            draw_rounded(&clip, (float[]){clip.x - bw, clip.y - bw,
                         clip.width + 2 * bw, clip.height + 2 * bw},
                         0, (float[]){0, 0, 1, 1}, bw, 0, color, 1);
        }
    } else {
        struct rounded_rect bounds = window_clip(box, 0);
        float x = bounds.x + render_origin_x;
        float y = bounds.y + render_origin_y, w = bounds.width, h = bounds.height;
        render_rect(x - width, y - width, w + 2 * width, width,
                        color[0], color[1], color[2], color[3]);
        render_rect(x - width, y + h, w + 2 * width, width,
                        color[0], color[1], color[2], color[3]);
        render_rect(x - width, y, width, h, color[0], color[1], color[2], color[3]);
        render_rect(x + w, y, width, h, color[0], color[1], color[2], color[3]);
    }
}

static float window_brightness(const owl_window *window) {
    if (!window || window->focused || window->fullscreen || window->override_redirect) return 1;
    return 1 - window->display->inactive_dim;
}

static void render_window_content(owl_display *display, owl_window *window, owl_output *output) {
    int width, height;
    if (!owl_window_get_rendered_size(window, &width, &height)) return;
    bool clip_tile = output && clip_to_assigned_tile(window);
    if (clip_tile) {
        GLint bounds[4];
        owl_box tile = {window->x, window->y, window->width, window->height};
        if (!output_pixel_bounds(tile, output, bounds)) return;
        glEnable(GL_SCISSOR_TEST);
        glScissor(bounds[0], output->pixel_height - bounds[1] - bounds[3], bounds[2], bounds[3]);
    }
    owl_box box = window_paint_box(window);
    struct rounded_rect rect;
    const struct rounded_rect *clip = NULL;
    if (window_rounded_rect(window, box, &rect)) {
        clip = &rect;
    }
    float scale_x = box.width / width, scale_y = box.height / height;
    float opacity = window->animation.active ? window->animation.painted_opacity : 1;
    if (opacity < 1) {
        glUseProgram(clip ? rounded_shader.program : shader_program);
        glUniform1f(clip ? rounded_shader.opacity : uniform_opacity, opacity);
    }
    // Keep the entire tiled surface tree on one subpixel trajectory. Snapping
    // each moving edge separately makes slow motion stall and changes widths.
    float anchor_x = clip_to_assigned_tile(window) ? window->x : box.x;
    float anchor_y = clip_to_assigned_tile(window) ? window->y : box.y;
    render_surface_tree(display, window->surface, anchor_x - window->geometry_x * scale_x,
                        anchor_y - window->geometry_y * scale_y, scale_x, scale_y, clip,
                        window_brightness(window), box.x - anchor_x, box.y - anchor_y);
    if (opacity < 1) glUniform1f(clip ? rounded_shader.opacity : uniform_opacity, 1);
    if (clip_tile) glDisable(GL_SCISSOR_TEST);
}

#define OWL_CLOSE_SNAPSHOT_PIXELS (8u * 1024u * 1024u)
#define OWL_CLOSE_SNAPSHOT_COUNT 8
#define OWL_CLOSE_TEXTURE_PIXELS (2u * 1024u * 1024u)

void owl_render_animate_close(owl_window *window) {
    owl_display *display = window->display;
    if (!shader_program || display->headless || display->locked || display->animation_duration_ms <= 0 ||
        window->fullscreen || window->popup || window->override_redirect ||
        window->block_out_from != OWL_BLOCK_OUT_NONE || !window->animation.painted_valid ||
        !window_ready_to_render(window)) return;

    owl_box painted = window->animation.painted;
    owl_output *output = window->output;
    if (!output) output = owl_output_at(display, painted.x + painted.width / 2,
                                        painted.y + painted.height / 2);
    if (!output || output->powered_off || !output->current_bo ||
        !box_inside_output(painted, output)) return;

    int border = window->animation.border_width;
    int padding = fmaxf(border, ceilf(window_shadow_radius(window) * 1.25f));
    int x = floorf(painted.x) - padding, y = floorf(painted.y) - padding;
    int width = ceilf(painted.x + painted.width) + padding - x;
    int height = ceilf(painted.y + painted.height) + padding - y;
    float scale = output->scale > 0 ? output->scale : 1;
    // A briefly fading snapshot needs less texture bandwidth on high-DPI outputs.
    if (width <= 0 || height <= 0) return;
    scale = fminf(scale, sqrtf((float)OWL_CLOSE_TEXTURE_PIXELS / width / height));
    int pixel_width = ceilf(width * scale), pixel_height = ceilf(height * scale);
    if (pixel_width <= 0 || pixel_height <= 0) return;
    size_t pixels = (size_t)pixel_width * pixel_height;
    size_t used = 0;
    unsigned count = 0;
    for (struct owl_close_animation *close = output->close_animations; close; close = close->next) {
        used += close->pixels;
        count++;
    }
    if (count == OWL_CLOSE_SNAPSHOT_COUNT || pixels > OWL_CLOSE_SNAPSHOT_PIXELS - used ||
        !eglMakeCurrent(display->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, display->egl_context)) return;

    struct owl_close_animation *close = calloc(1, sizeof(*close));
    if (!close) return;
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glGenTextures(1, &close->texture);
    glBindTexture(GL_TEXTURE_2D, close->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pixel_width, pixel_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, close->texture, 0);
    bool complete = framebuffer && close->texture &&
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (complete) {
        // Copy the window into a compositor-owned GPU texture before destroying the surface.
        current_screen_width = width;
        current_screen_height = height;
        render_origin_x = x;
        render_origin_y = y;
        render_scale = scale;
        glViewport(0, 0, pixel_width, pixel_height);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(shader_program);
        glUniform2f(uniform_screen_size, width, height);
        bool was_active = window->animation.active;
        window->animation.active = true;
        render_window_shadow(window);
        if (display->render_callback) display->render_callback(display, window, display->render_callback_data);
        render_window_content(display, window, NULL);
        window->animation.active = was_active;
        window->animation.painted_valid = false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    if (!complete) {
        glDeleteTextures(1, &close->texture);
        free(close);
        return;
    }

    close->pixels = pixels;
    close->box = (owl_box){x, y, width, height};
    close->next = output->close_animations;
    output->close_animations = close;
    owl_output_request_frame(output);
}

static bool render_close_animations(owl_display *display, owl_output *output, uint32_t now) {
    struct owl_close_animation **next = &output->close_animations;
    while (*next) {
        struct owl_close_animation *close = *next;
        if (!close->started) {
            close->started = true;
            close->start_ms = now;
        }
        int duration = (display->animation_duration_ms * 3 + 3) / 4;
        if (duration <= 0 || display->locked || !output->current_bo ||
            now - close->start_ms >= (uint32_t)duration) {
            *next = close->next;
            glDeleteTextures(1, &close->texture);
            free(close);
            continue;
        }
        float phase = (float)(now - close->start_ms) / duration;
        owl_box box = scale_box(close->box, 1 - window_scale_delta(close->box) * ease_out(phase));
        glUseProgram(shader_program);
        glUniform1f(uniform_opacity, 1 - smoothstep(phase));
        draw_texture(close->texture, box.x - output->x, box.y - output->y,
                     box.width, box.height, 0, 1, 1, -1, 1);
        glUniform1f(uniform_opacity, 1);
        next = &close->next;
    }
    return output->close_animations != NULL;
}

static bool window_ready_to_render(owl_window *window) {
    return window->mapped && !window->hidden && !window->waiting_for_first_frame &&
           window->surface && window->surface->has_content && window->surface->texture_id;
}

static bool output_pixel_bounds(owl_box box, owl_output *output, GLint bounds[4]) {
    float scale_x = (float)output->pixel_width / output->width;
    float scale_y = (float)output->pixel_height / output->height;
    float x = snap_to_pixel(box.x - output->x);
    float y = snap_to_pixel(box.y - output->y);
    int left = lroundf(fmaxf(x * scale_x, 0));
    int top = lroundf(fmaxf(y * scale_y, 0));
    int right = lroundf(fminf(snap_to_pixel(box.x - output->x + box.width) * scale_x,
                            output->pixel_width));
    int bottom = lroundf(fminf(snap_to_pixel(box.y - output->y + box.height) * scale_y,
                             output->pixel_height));
    if (right <= left || bottom <= top) return false;

    bounds[0] = left;
    bounds[1] = top;
    bounds[2] = right - left;
    bounds[3] = bottom - top;
    return true;
}

static bool window_blur_bounds(owl_window *window, owl_output *output, GLint bounds[4]) {
    if (!window->blur_background || window->fullscreen || !window_on_output(window, output) ||
        !window_ready_to_render(window)) return false;
    owl_box box = window_paint_box(window);
    if (clip_to_assigned_tile(window)) {
        owl_box tile = {window->x, window->y, window->width, window->height};
        float right = fminf(box.x + box.width, tile.x + tile.width);
        float bottom = fminf(box.y + box.height, tile.y + tile.height);
        box.x = fmaxf(box.x, tile.x);
        box.y = fmaxf(box.y, tile.y);
        box.width = right - box.x;
        box.height = bottom - box.y;
    }
    return output_pixel_bounds(box, output, bounds);
}

static struct owl_blur_buffers *prepare_blur_buffers(owl_output *output) {
    struct owl_blur_buffers *buffers = output->blur_buffers;
    if (!buffers) {
        buffers = calloc(1, sizeof(*buffers));
        if (!buffers) return NULL;
        output->blur_buffers = buffers;
        glGenFramebuffers(1, &buffers->framebuffer);
        glGenTextures(2, buffers->textures);
    }
    int width = (output->pixel_width + 3) / 4;
    int height = (output->pixel_height + 3) / 4;
    if (buffers->width == width && buffers->height == height) return buffers;
    if (!buffers->framebuffer || !buffers->textures[0] || !buffers->textures[1]) return NULL;

    buffers->valid = false;
    glBindFramebuffer(GL_FRAMEBUFFER, buffers->framebuffer);
    bool complete = true;
    glActiveTexture(GL_TEXTURE0);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, buffers->textures[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffers->textures[i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) complete = false;
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (!complete) return NULL;
    buffers->width = width;
    buffers->height = height;
    return buffers;
}

static void blur_pass(GLuint source, GLuint target, float step_x, float step_y) {
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glBindTexture(GL_TEXTURE_2D, source);
    glUniform2f(blur_shader.step, step_x, step_y);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static bool blur_needs_refresh(owl_output *output, const struct owl_blur_buffers *buffers) {
    owl_display *display = output->display;
    return !buffers->valid || buffers->background_revision != output->background_revision ||
           buffers->output_width != output->width || buffers->output_height != output->height ||
           buffers->scale != render_scale || buffers->strength != display->blur_strength ||
           buffers->passes != display->blur_passes;
}

static void refresh_background_blur(owl_display *display, owl_output *output,
                                    struct owl_blur_buffers *buffers) {
    if (display->render_stats_timer) display->render_stats.blur_refreshes++;
    /* Render the wallpaper directly at low resolution, without copying the output. */
    glBindFramebuffer(GL_FRAMEBUFFER, buffers->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffers->textures[0], 0);
    glViewport(0, 0, buffers->width, buffers->height);
    glClear(GL_COLOR_BUFFER_BIT);
    owl_output *presenting = frame_presentation_output;
    frame_presentation_output = NULL;
    render_layer_surfaces(display, output, OWL_LAYER_BACKGROUND, NULL);
    frame_presentation_output = presenting;

    glDisable(GL_BLEND);
    glUseProgram(blur_shader.program);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glEnableVertexAttribArray(blur_shader.position);
    glVertexAttribPointer(blur_shader.position, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
    float step_x = display->blur_strength / buffers->width;
    float step_y = display->blur_strength / buffers->height;
    for (int i = 0; i < display->blur_passes; i++) {
        blur_pass(buffers->textures[0], buffers->textures[1], step_x, 0.0f);
        blur_pass(buffers->textures[1], buffers->textures[0], 0.0f, step_y);
    }
    glDisableVertexAttribArray(blur_shader.position);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, output->pixel_width, output->pixel_height);
    glEnable(GL_BLEND);

    buffers->background_revision = output->background_revision;
    buffers->output_width = output->width;
    buffers->output_height = output->height;
    buffers->scale = render_scale;
    buffers->strength = display->blur_strength;
    buffers->passes = display->blur_passes;
    buffers->valid = true;
}

static const struct owl_blur_buffers *render_background_blur(owl_display *display, owl_output *output) {
    if (display->blur_strength <= 0.0f || output->width <= 0 || output->height <= 0 ||
        output->pixel_width <= 0 || output->pixel_height <= 0) return NULL;

    GLint bounds[4];
    owl_window *window;
    bool window_needs_blur = false, layer_needs_blur = false;
    wl_list_for_each(window, &display->windows, link) {
        if (window_blur_bounds(window, output, bounds)) {
            window_needs_blur = true;
            break;
        }
    }
    for (int i = 0; !window_needs_blur && i < display->layer_surface_count; i++) {
        owl_layer_surface *ls = display->layer_surfaces[i];
        if (ls->layer != OWL_LAYER_BACKGROUND && ls->blur_background && layer_drawable(ls, output)) {
            layer_needs_blur = true;
            break;
        }
    }
    if ((!window_needs_blur && !layer_needs_blur) || !init_blur_shader()) return NULL;
    struct owl_blur_buffers *buffers = prepare_blur_buffers(output);
    if (!buffers) return NULL;
    if (blur_needs_refresh(output, buffers)) refresh_background_blur(display, output, buffers);
    if (!window_needs_blur) return buffers;

    if (display->corner_radius <= 0) glDisable(GL_BLEND);
    wl_list_for_each(window, &display->windows, link) {
        if (!window_blur_bounds(window, output, bounds)) continue;
        struct rounded_rect rect;
        const struct rounded_rect *clip = window_rounded_rect(window, window_paint_box(window), &rect)
            ? &rect : NULL;
        draw_blur_region(output, buffers, bounds, clip);
    }
    glEnable(GL_BLEND);
    return buffers;
}

static void draw_blur_region(owl_output *output, const struct owl_blur_buffers *buffers,
                             const GLint bounds[4], const struct rounded_rect *clip) {
    float u = (float)bounds[0] / output->pixel_width;
    float v = (float)bounds[1] / output->pixel_height;
    float w = (float)bounds[2] / output->pixel_width;
    float h = (float)bounds[3] / output->pixel_height;
    float x = u * output->width, y = v * output->height;
    float width = w * output->width, height = h * output->height;
    if (clip) {
        draw_rounded(clip, (float[]){x, y, width, height}, buffers->textures[0],
                     (float[]){u, 1.0f - v, w, -h}, 0, 0, NULL, 1);
    } else {
        draw_texture(buffers->textures[0], x, y, width, height, u, 1.0f - v, w, -h, 1);
    }
}

static bool output_waiting_for_window(owl_output *output) {
    owl_window *window;
    wl_list_for_each(window, &output->display->windows, link) {
        if (window->resize_output != output || window->hidden || !window_on_output(window, output)) continue;
        if (window->x < output->x + output->width && window->x + window->width > output->x &&
            window->y < output->y + output->height && window->y + window->height > output->y) {
            return true;
        }
    }
    return false;
}

static bool hold_layout_frame(owl_display *display, owl_output *output) {
    return !display->locked && output->current_bo && output->layout_waiting &&
           output_waiting_for_window(output);
}

static void render_blocked_window(owl_window *window) {
    owl_box box = window_paint_box(window);
    int x = floorf(box.x), y = floorf(box.y);
    owl_render_rect(x, y, ceilf(box.x + box.width) - x, ceilf(box.y + box.height) - y, 0, 0, 0, 1);
}

static void render_windows(owl_display *display, owl_output *output, bool fullscreen) {
    owl_window *window;
    wl_list_for_each_reverse(window, &display->windows, link) {
        if (!window_ready_to_render(window) || window->popup) {
            continue;
        }
        if (!window_on_output(window, output)) continue;
        if (window->fullscreen != fullscreen) {
            continue;
        }
        render_window_shadow(window);
        if (display->render_callback) {
            display->render_callback(display, window, display->render_callback_data);
        }
        if (should_block_out(display->current_render_target, window->block_out_from)) {
            render_blocked_window(window);
        } else {
            render_window_content(display, window, output);
        }
    }
}

static void render_popups(owl_display *display, owl_output *output) {
    owl_popup *popup;
    wl_list_for_each_reverse(popup, &display->popups, link) {
        if (!popup->mapped || !popup->window || !popup->window->surface) {
            continue;
        }
        if (!popup->window->surface->has_content) {
            continue;
        }
        float x, y;
        owl_popup_get_position(popup, &x, &y);
        owl_window *root = owl_popup_root_window(popup);
        if (root && (root->hidden || root->waiting_for_first_frame || !window_on_output(root, output))) continue;
        if (root && should_block_out(display->current_render_target, root->block_out_from)) {
            render_rect(x, y, popup->width, popup->height, 0.0f, 0.0f, 0.0f, 1.0f);
        } else {
            render_surface_tree(display, popup->window->surface,
                                x - popup->window->geometry_x,
                                y - popup->window->geometry_y, 1, 1, NULL,
                                window_brightness(root), 0, 0);
        }
    }
}

void owl_render_frame(owl_display *display, owl_output *output) {
    if (!display || !output || display->headless) {
        return;
    }

    if (output->powered_off) {
        return;
    }

    if (output->page_flip_pending) {
        output->frame_requested = true;
        return;
    }

    output->frame_requested = false;

    /* Keep the last complete layout on screen while the affected tiles redraw. */
    if (hold_layout_frame(display, output)) {
        owl_surface_send_frame_done(display, get_time_ms());
        return;
    }

    display->current_render_target = OWL_RENDER_TARGET_OUTPUT;

    if (!eglMakeCurrent(display->egl_display, output->egl_surface,
                        output->egl_surface, display->egl_context)) {
        fprintf(stderr, "owl: failed to make EGL context current\n");
        owl_presentation_discard_unsampled(output);
        return;
    }

    bool has_pending_screencopy = false;
    for (int i = 0; i < display->screencopy_frame_count; i++) {
        owl_screencopy_frame *frame = display->screencopy_frames[i];
        if (frame && frame->state == OWL_SCREENCOPY_FRAME_COPYING && frame->output == output) {
            has_pending_screencopy = true;
            break;
        }
    }

    bool plane_cursor = owl_drm_cursor_prepare(output, has_pending_screencopy ||
        (display->cursor_surface &&
         !wl_list_empty(&display->cursor_surface->current.presentation_feedback)));

    glViewport(0, 0, output->pixel_width, output->pixel_height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    current_screen_width = output->width;
    current_screen_height = output->height;
    render_origin_x = output->x;
    render_origin_y = output->y;
    render_scale = output->scale > 0.0f ? output->scale : 1.0f;

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    glUseProgram(shader_program);
    glUniform2f(uniform_screen_size, (float)output->width, (float)output->height);

    uint32_t now = get_time_ms();
    bool animate = !display->locked && display->output_frame_callback &&
        display->output_frame_callback(output, display->output_frame_data);
    animate |= sample_window_animations(display, output, now);
    frame_presentation_output = output;
    if (display->locked) {
        render_close_animations(display, output, now);
        for (int i = 0; i < display->lock_surface_count; i++) {
            owl_session_lock_surface *ls = display->lock_surfaces[i];
            if (ls && ls->output == output && ls->surface && ls->surface->has_content) {
                owl_render_surface_tree(display, ls->surface, output->x, output->y);
            }
        }
    } else {
        const struct owl_blur_buffers *blur = NULL;
        if (render_layer_surfaces(display, output, OWL_LAYER_BACKGROUND, NULL))
            blur = render_background_blur(display, output);
        render_layer_surfaces(display, output, OWL_LAYER_BOTTOM, blur);
        render_windows(display, output, false);
        animate |= render_close_animations(display, output, now);
        render_layer_surfaces(display, output, OWL_LAYER_TOP, blur);
        render_windows(display, output, true);
        render_popups(display, output);
        render_layer_surfaces(display, output, OWL_LAYER_OVERLAY, blur);
    }

    if (!plane_cursor && display->cursor_surface && display->cursor_surface->has_content) {
        int cursor_x = (int)display->pointer_x - display->cursor_hotspot_x;
        int cursor_y = (int)display->pointer_y - display->cursor_hotspot_y;
        owl_render_surface(display, display->cursor_surface, cursor_x, cursor_y);
    } else if (!plane_cursor && !display->cursor_hidden) {
        owl_render_builtin_cursor(display, (int)display->pointer_x, (int)display->pointer_y);
    }
    frame_presentation_output = NULL;
    owl_presentation_discard_unsampled(output);

    glDisable(GL_BLEND);

    if (has_pending_screencopy && !display->locked) {
        bool blocked = false;
        owl_window *sc_window;
        wl_list_for_each(sc_window, &display->windows, link) {
            if (window_ready_to_render(sc_window) && window_on_output(sc_window, output) &&
                should_block_out(OWL_RENDER_TARGET_SCREENSHOT, sc_window->block_out_from)) {
                blocked = true;
                break;
            }
        }

        if (blocked) {
            display->current_render_target = OWL_RENDER_TARGET_SCREENSHOT;

            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(shader_program);

            wl_list_for_each_reverse(sc_window, &display->windows, link) {
                if (window_ready_to_render(sc_window) &&
                    window_on_output(sc_window, output)) {
                    if (should_block_out(display->current_render_target, sc_window->block_out_from)) {
                        render_blocked_window(sc_window);
                    } else {
                        render_window_content(display, sc_window, output);
                    }
                }
            }

            glDisable(GL_BLEND);
        }

        for (int i = 0; i < display->screencopy_frame_count; i++) {
            owl_screencopy_frame *frame = display->screencopy_frames[i];
            if (frame && frame->state == OWL_SCREENCOPY_FRAME_COPYING && frame->output == output) {
                owl_screencopy_do_copy(frame);
            }
        }

        if (blocked) {
            display->current_render_target = OWL_RENDER_TARGET_OUTPUT;

            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(shader_program);

            wl_list_for_each_reverse(sc_window, &display->windows, link) {
                if (window_ready_to_render(sc_window) &&
                    window_on_output(sc_window, output)) {
                    render_window_content(display, sc_window, output);
                }
            }

            glDisable(GL_BLEND);
        }
    }

    if (!eglSwapBuffers(display->egl_display, output->egl_surface)) {
        fprintf(stderr, "owl: failed to swap buffers\n");
        goto discard_frame;
    }

    struct gbm_bo *bo = gbm_surface_lock_front_buffer(output->gbm_surface);
    if (!bo) {
        fprintf(stderr, "owl: failed to lock front buffer\n");
        goto discard_frame;
    }

    uint32_t fb_id = get_framebuffer_for_bo(display, bo);
    if (!fb_id) {
        gbm_surface_release_buffer(output->gbm_surface, bo);
        goto discard_frame;
    }

    if (!output->current_bo) {
        int result = drmModeSetCrtc(
            display->drm_fd,
            output->drm_crtc_id,
            fb_id,
            0,
            0,
            &output->drm_connector_id,
            1,
            (drmModeModeInfoPtr)output->drm_mode
        );
        if (result) {
            fprintf(stderr, "owl: failed to set CRTC: %d\n", result);
            gbm_surface_release_buffer(output->gbm_surface, bo);
            goto discard_frame;
        }
        output->current_bo = bo;
        owl_presentation_modeset(output);
        if (animate) owl_output_request_frame(output);
        if (display->render_stats_timer) display->render_stats.frames++;

        owl_surface_send_frame_done(display, get_time_ms());
        return;
    }

    int result = owl_output_submit_page_flip(output, fb_id);
    if (result) {
        fprintf(stderr, "owl: page flip failed: %d\n", result);
        gbm_surface_release_buffer(output->gbm_surface, bo);
        goto discard_frame;
    }

    output->next_bo = bo;
    output->page_flip_pending = true;
    if (animate) owl_output_request_frame(output);
    if (display->render_stats_timer) display->render_stats.frames++;

    owl_surface_send_frame_done(display, get_time_ms());
    return;

discard_frame:
    owl_presentation_discard_frame(output);
}

void owl_set_background_blur(owl_display *display, float strength, int passes) {
    display->blur_strength = strength;
    display->blur_passes = passes;
}

void owl_set_animation_duration(owl_display *display, int duration_ms) {
    if (duration_ms == display->animation_duration_ms) return;
    display->animation_duration_ms = duration_ms;
    if (duration_ms == 0) {
        owl_window *window;
        wl_list_for_each(window, &display->windows, link) owl_window_stop_animation(window);
    }
    owl_display_request_frame(display);
}

void owl_set_corner_radius(owl_display *display, int radius) {
    display->corner_radius = radius;
}

void owl_set_shadow(owl_display *display, int radius, float opacity) {
    if (display->shadow_radius == radius && display->shadow_opacity == opacity) return;
    display->shadow_radius = radius;
    display->shadow_opacity = opacity;
    owl_display_request_frame(display);
}

void owl_set_inactive_dim(owl_display *display, float dim) {
    if (display->inactive_dim == dim) return;
    display->inactive_dim = dim;
    owl_display_request_frame(display);
}

void owl_set_output_frame_callback(owl_display *display, owl_output_frame_callback callback, void *data) {
    if (!display) return;
    display->output_frame_callback = callback;
    display->output_frame_data = data;
}

void owl_set_render_callback(owl_display *display, owl_render_callback callback, void *data) {
    if (!display) return;
    display->render_callback = callback;
    display->render_callback_data = data;
}

static bool screencopy_copy_shm(owl_screencopy_frame *frame) {
    owl_display *display = frame->display;
    owl_output *output = frame->output;
    owl_shm_buffer *buffer = frame->buffer;

    if (!buffer->pool || !buffer->pool->data) {
        return false;
    }

    if ((uint32_t)buffer->stride != (uint32_t)frame->width * 4) {
        return false;
    }

    size_t row_size = (size_t)buffer->stride;
    if (buffer->offset + row_size * buffer->height > (size_t)buffer->pool->size) {
        return false;
    }

    if (!eglMakeCurrent(display->egl_display, output->egl_surface,
                        output->egl_surface, display->egl_context)) {
        return false;
    }

    uint8_t *top = (uint8_t *)buffer->pool->data + buffer->offset;
    int gl_y = output->pixel_height - frame->y - frame->height;

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
    glReadPixels(frame->x, gl_y, frame->width, frame->height,
                 GL_BGRA_EXT, GL_UNSIGNED_BYTE, top);

    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        fprintf(stderr, "owl: glReadPixels failed: 0x%x\n", err);
        return false;
    }

    uint8_t *row = malloc(row_size);
    if (!row) {
        return false;
    }

    uint8_t *bottom = top + row_size * (size_t)(frame->height - 1);
    while (top < bottom) {
        memcpy(row, top, row_size);
        memcpy(top, bottom, row_size);
        memcpy(bottom, row, row_size);
        top += row_size;
        bottom -= row_size;
    }
    free(row);
    return true;
}

static bool screencopy_copy_dmabuf(owl_screencopy_frame *frame) {
    static GLuint scratch = 0;
    static GLuint framebuffer = 0;

    owl_display *display = frame->display;
    owl_output *output = frame->output;
    owl_dmabuf_buffer *buffer = frame->dmabuf;

    if (buffer->failed) {
        return false;
    }

    if (!buffer->egl_image && !owl_dmabuf_import(display, buffer)) {
        buffer->failed = true;
        return false;
    }

    if (!eglMakeCurrent(display->egl_display, output->egl_surface,
                        output->egl_surface, display->egl_context)) {
        return false;
    }

    if (!scratch) {
        glGenFramebuffers(1, &framebuffer);
        glGenTextures(1, &scratch);
        glBindTexture(GL_TEXTURE_2D, scratch);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    int gl_y = output->pixel_height - frame->y - frame->height;
    glBindTexture(GL_TEXTURE_2D, scratch);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, frame->x, gl_y, frame->width, frame->height, 0);

    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer->texture_id, 0);

    bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (complete) {
        glViewport(0, 0, frame->width, frame->height);
        glDisable(GL_BLEND);
        glUseProgram(shader_program);
        glUniform2f(uniform_screen_size, (float)frame->width, (float)frame->height);
        draw_texture(scratch, 0.0f, 0.0f, (float)frame->width, (float)frame->height, 0, 0, 1, 1, 1);
        glFinish();
        glUniform2f(uniform_screen_size, (float)current_screen_width, (float)current_screen_height);
    } else {
        buffer->failed = true;
    }

    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, output->pixel_width, output->pixel_height);
    return complete;
}

void owl_screencopy_do_copy(owl_screencopy_frame *frame) {
    if (!frame || !frame->resource) {
        return;
    }

    bool copied = false;
    if (frame->output && frame->display) {
        if (frame->dmabuf) {
            copied = screencopy_copy_dmabuf(frame);
        } else if (frame->buffer) {
            copied = screencopy_copy_shm(frame);
        }
    }

    frame->state = OWL_SCREENCOPY_FRAME_PENDING;
    frame->buffer = NULL;
    frame->dmabuf = NULL;

    if (!copied) {
        zwlr_screencopy_frame_v1_send_failed(frame->resource);
        return;
    }

    zwlr_screencopy_frame_v1_send_flags(frame->resource, 0);
    if (frame->with_damage && wl_resource_get_version(frame->resource) >= 2) {
        zwlr_screencopy_frame_v1_send_damage(frame->resource, 0, 0, frame->width, frame->height);
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t tv_sec_hi = (uint32_t)(ts.tv_sec >> 32);
    uint32_t tv_sec_lo = (uint32_t)(ts.tv_sec & 0xFFFFFFFF);
    uint32_t tv_nsec = (uint32_t)ts.tv_nsec;

    zwlr_screencopy_frame_v1_send_ready(frame->resource, tv_sec_hi, tv_sec_lo, tv_nsec);
}
