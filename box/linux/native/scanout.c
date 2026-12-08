/* SPDX-License-Identifier: GPL-3.0-only */
#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

typedef struct LinuxScanout {
    int fd;
    uint32_t connector;
    uint32_t saved_connector;
    drmModeCrtc *saved;
    drmModeModeInfo mode;
    struct gbm_device *gbm;
    struct gbm_surface *surface;
    struct gbm_bo *front, *pending;
    uint32_t front_fb, pending_fb;
    EGLDisplay display;
    EGLContext context;
    EGLSurface window;
    bool modifiers;
    bool flipped;
    GLuint copy_shader, mesh_shader, external, fbo;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
} LinuxScanout;

typedef struct LinuxVertex {
    float xyz[3], uv[2];
} LinuxVertex;

static const char *vertex_source =
    "attribute vec3 xyz; attribute vec2 uv; varying vec2 tex; "
    "uniform mat4 clip; uniform mat4 view; "
    "void main() { tex = uv; gl_Position = clip * view * vec4(xyz, 1.0); }";
static const char *copy_source =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float; varying vec2 tex; uniform samplerExternalOES picture; "
    "void main() { gl_FragColor = texture2D(picture, tex); }";
static const char *mesh_source =
    "precision mediump float; varying vec2 tex; uniform sampler2D picture; "
    "void main() { gl_FragColor = texture2D(picture, tex); }";
static const float identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};

static bool extension(const char *list, const char *name) {
    if (!list)
        return false;
    const size_t n = strlen(name);
    for (const char *p = list; (p = strstr(p, name)); p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == '\0' || p[n] == ' '))
            return true;
    return false;
}

static GLuint shader(GLenum kind, const char *source) {
    GLuint id = glCreateShader(kind);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint ok;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (ok)
        return id;
    glDeleteShader(id);
    return 0;
}

static GLuint program(const char *fragment) {
    GLuint vert = shader(GL_VERTEX_SHADER, vertex_source), frag = shader(GL_FRAGMENT_SHADER, fragment);
    GLuint id = 0;
    if (vert && frag) {
        id = glCreateProgram();
        glAttachShader(id, vert);
        glAttachShader(id, frag);
        glBindAttribLocation(id, 0, "xyz");
        glBindAttribLocation(id, 1, "uv");
        glLinkProgram(id);
        GLint ok;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(id);
            id = 0;
        }
    }
    glDeleteShader(vert);
    glDeleteShader(frag);
    return id;
}

static drmModeCrtc *choose_crtc(LinuxScanout *s, drmModeRes *res, drmModeConnector *conn) {
    uint32_t mask = 0, current = 0;
    for (int i = 0; i < conn->count_encoders; i++) {
        drmModeEncoder *enc = drmModeGetEncoder(s->fd, conn->encoders[i]);
        if (!enc)
            continue;
        mask |= enc->possible_crtcs;
        if (enc->encoder_id == conn->encoder_id)
            current = enc->crtc_id;
        drmModeFreeEncoder(enc);
    }
    if (current) {
        // Restoring clone groups requires an atomic connector snapshot.
        for (int i = 0; i < res->count_connectors; i++) {
            if (res->connectors[i] == conn->connector_id)
                continue;
            drmModeConnector *other = drmModeGetConnectorCurrent(s->fd, res->connectors[i]);
            drmModeEncoder *enc = other && other->encoder_id ? drmModeGetEncoder(s->fd, other->encoder_id) : NULL;
            bool cloned = enc && enc->crtc_id == current;
            drmModeFreeEncoder(enc);
            drmModeFreeConnector(other);
            if (cloned)
                return NULL;
        }
        return drmModeGetCrtc(s->fd, current);
    }
    for (int i = 0; i < res->count_crtcs && i < 32; i++) {
        if (!(mask & (1u << i)))
            continue;
        drmModeCrtc *crtc = drmModeGetCrtc(s->fd, res->crtcs[i]);
        if (crtc && !crtc->mode_valid)
            return crtc;
        drmModeFreeCrtc(crtc);
    }
    return NULL;
}

static bool choose_mode(LinuxScanout *s, uint32_t width, uint32_t height, double hz) {
    drmModeRes *res = drmModeGetResources(s->fd);
    if (!res)
        return false;
    for (int i = 0; !s->saved && i < res->count_connectors; i++) {
        drmModeConnector *conn = drmModeGetConnector(s->fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED) {
            for (int j = 0; j < conn->count_modes; j++) {
                drmModeModeInfo mode = conn->modes[j];
                if (mode.hdisplay != width || mode.vdisplay != height ||
                    mode.vrefresh - hz < -0.6 || mode.vrefresh - hz > 0.6)
                    continue;
                s->saved = choose_crtc(s, res, conn);
                if (s->saved) {
                    s->mode = mode;
                    s->connector = conn->connector_id;
                    s->saved_connector = s->saved->mode_valid ? conn->connector_id : 0;
                    break;
                }
            }
        }
        drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);
    return s->saved != NULL;
}

void linux_scanout_close(LinuxScanout *s) {
    if (!s)
        return;
    if (s->front_fb) {
        drmModeCrtc *c = s->saved;
        drmModeSetCrtc(s->fd, c->crtc_id, s->saved_connector ? c->buffer_id : 0, c->x, c->y,
                       s->saved_connector ? &s->saved_connector : NULL, !!s->saved_connector,
                       s->saved_connector ? &c->mode : NULL);
        drmModeRmFB(s->fd, s->front_fb);
        gbm_surface_release_buffer(s->surface, s->front);
    }
    if (s->pending) {
        if (s->pending_fb)
            drmModeRmFB(s->fd, s->pending_fb);
        gbm_surface_release_buffer(s->surface, s->pending);
    }
    if (s->display != EGL_NO_DISPLAY) {
        eglMakeCurrent(s->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (s->window != EGL_NO_SURFACE)
            eglDestroySurface(s->display, s->window);
        if (s->context != EGL_NO_CONTEXT)
            eglDestroyContext(s->display, s->context);
        eglTerminate(s->display);
    }
    if (s->surface)
        gbm_surface_destroy(s->surface);
    if (s->gbm)
        gbm_device_destroy(s->gbm);
    drmModeFreeCrtc(s->saved);
    if (s->fd >= 0)
        close(s->fd);
    free(s);
}

static bool setup_egl(LinuxScanout *s) {
    s->gbm = gbm_create_device(s->fd);
    if (!s->gbm)
        return false;
    s->surface = gbm_surface_create(s->gbm, s->mode.hdisplay, s->mode.vdisplay, GBM_FORMAT_XRGB8888,
                                    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    if (!s->surface)
        return false;
    s->display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, s->gbm, NULL);
    if (s->display == EGL_NO_DISPLAY || !eglInitialize(s->display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API))
        return false;
    const char *extensions = eglQueryString(s->display, EGL_EXTENSIONS);
    if (!extension(extensions, "EGL_EXT_image_dma_buf_import"))
        return false;
    s->modifiers = extension(extensions, "EGL_EXT_image_dma_buf_import_modifiers");
    EGLConfig configs[64], config = NULL;
    EGLint count;
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    if (!eglChooseConfig(s->display, attrs, configs, 64, &count))
        return false;
    for (int i = 0; i < count; i++) {
        EGLint fourcc;
        if (eglGetConfigAttrib(s->display, configs[i], EGL_NATIVE_VISUAL_ID, &fourcc) &&
            fourcc == GBM_FORMAT_XRGB8888) {
            config = configs[i];
            break;
        }
    }
    if (!config)
        return false;
    EGLint context[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    s->context = eglCreateContext(s->display, config, EGL_NO_CONTEXT, context);
    s->window = eglCreateWindowSurface(s->display, config, (EGLNativeWindowType)s->surface, NULL);
    if (s->context == EGL_NO_CONTEXT || s->window == EGL_NO_SURFACE ||
        !eglMakeCurrent(s->display, s->window, s->window, s->context))
        return false;
    (void)eglSwapInterval(s->display, 0);
    s->image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!s->image_target)
        return false;
    s->copy_shader = program(copy_source);
    s->mesh_shader = program(mesh_source);
    glGenTextures(1, &s->external);
    glGenFramebuffers(1, &s->fbo);
    return s->copy_shader && s->mesh_shader && s->external && s->fbo;
}

int linux_scanout_open(const char *node, uint32_t width, uint32_t height, double hz, LinuxScanout **out) {
    LinuxScanout *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->fd = open(node, O_RDWR | O_CLOEXEC);
    int rc = s->fd < 0 ? -errno : -EACCES;
    if (s->fd >= 0 && drmIsMaster(s->fd)) {
        rc = -ENODEV;
        if (choose_mode(s, width, height, hz)) {
            rc = -ENOTSUP;
            if (setup_egl(s)) {
                *out = s;
                return 0;
            }
        }
    }
    linux_scanout_close(s);
    return rc;
}

static void texture(GLenum target, GLuint id) {
    glBindTexture(target, id);
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void draw(GLuint shader_id, const float *clip, const float *view, const LinuxVertex *vertices,
                 const uint16_t *indices, int count) {
    glUseProgram(shader_id);
    glUniformMatrix4fv(glGetUniformLocation(shader_id, "clip"), 1, GL_FALSE, clip);
    glUniformMatrix4fv(glGetUniformLocation(shader_id, "view"), 1, GL_FALSE, view);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(*vertices), vertices[0].xyz);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(*vertices), vertices[0].uv);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, indices);
}

int linux_scanout_texture(LinuxScanout *s, const LumeFrameDescriptor *d, GLuint *out) {
    if (d->handle_kind != LUME_HANDLE_DMABUF_FD ||
        (d->format != LUME_FMT_NV12 && d->format != LUME_FMT_P010) ||
        (d->modifier && !s->modifiers))
        return -ENOTSUP;
    EGLAttrib fd = (EGLAttrib)d->native_handle;
    EGLAttrib attrs[28] = {
        EGL_WIDTH, d->width, EGL_HEIGHT, d->height, EGL_LINUX_DRM_FOURCC_EXT,
        d->format == LUME_FMT_NV12 ? DRM_FORMAT_NV12 : DRM_FORMAT_P010,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, d->offset[0],
        EGL_DMA_BUF_PLANE0_PITCH_EXT, d->stride[0],
        EGL_DMA_BUF_PLANE1_FD_EXT, fd, EGL_DMA_BUF_PLANE1_OFFSET_EXT, d->offset[1],
        EGL_DMA_BUF_PLANE1_PITCH_EXT, d->stride[1],
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)d->modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(d->modifier >> 32),
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, (EGLint)d->modifier,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, (EGLint)(d->modifier >> 32), EGL_NONE,
    };
    if (!s->modifiers)
        attrs[18] = EGL_NONE;
    EGLImage image = eglCreateImage(s->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (image == EGL_NO_IMAGE)
        return -ENOTSUP;
    GLuint id = 0;
    glGenTextures(1, &id);
    texture(GL_TEXTURE_2D, id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, d->width, d->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);
    int rc = -EIO;
    if (id && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        static const LinuxVertex quad[] = {
            {{-1,-1,0},{0,0}}, {{1,-1,0},{1,0}}, {{-1,1,0},{0,1}}, {{1,1,0},{1,1}},
        };
        static const uint16_t indices[] = {0,1,2, 2,1,3};
        glViewport(0, 0, d->width, d->height);
        texture(GL_TEXTURE_EXTERNAL_OES, s->external);
        s->image_target(GL_TEXTURE_EXTERNAL_OES, image);
        draw(s->copy_shader, identity, identity, quad, indices, 6);
        rc = glGetError() == GL_NO_ERROR ? 0 : -EIO;
    }
    glFinish();
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(1, &s->external);
    glGenTextures(1, &s->external);
    eglDestroyImage(s->display, image);
    if (rc) {
        glDeleteTextures(1, &id);
        return rc;
    }
    *out = id;
    return 0;
}

void linux_scanout_delete_texture(GLuint id) { glDeleteTextures(1, &id); }

void linux_scanout_begin(void) {
    glClearColor(0.0, 0.0, 0.0, 1.0);
    glClear(GL_COLOR_BUFFER_BIT);
}

void linux_scanout_draw(LinuxScanout *s, GLuint id, const uint32_t *viewport,
                        const float *clip, const float *view, const LinuxVertex *vertices,
                        const uint16_t *indices, int count) {
    glViewport(viewport[0], s->mode.vdisplay - viewport[1] - viewport[3], viewport[2], viewport[3]);
    glBindTexture(GL_TEXTURE_2D, id);
    draw(s->mesh_shader, clip, view, vertices, indices, count);
}

static void flip_event(int fd, unsigned sequence, unsigned sec, unsigned usec, void *ctx) {
    (void)fd;
    (void)sequence;
    (void)sec;
    (void)usec;
    ((LinuxScanout *)ctx)->flipped = true;
}

int linux_scanout_present(LinuxScanout *s) {
    if (glGetError() != GL_NO_ERROR || !eglSwapBuffers(s->display, s->window))
        return -EIO;
    s->pending = gbm_surface_lock_front_buffer(s->surface);
    if (!s->pending)
        return -EIO;
    uint32_t handles[4] = {gbm_bo_get_handle(s->pending).u32};
    uint32_t strides[4] = {gbm_bo_get_stride(s->pending)}, offsets[4] = {0};
    if (drmModeAddFB2(s->fd, s->mode.hdisplay, s->mode.vdisplay, DRM_FORMAT_XRGB8888,
                      handles, strides, offsets, &s->pending_fb, 0))
        return -errno;
    if (!s->front) {
        if (drmModeSetCrtc(s->fd, s->saved->crtc_id, s->pending_fb, 0, 0, &s->connector, 1, &s->mode))
            return -errno;
    } else {
        s->flipped = false;
        if (drmModePageFlip(s->fd, s->saved->crtc_id, s->pending_fb, DRM_MODE_PAGE_FLIP_EVENT, s))
            return -errno;
        drmEventContext event = { .version = 2, .page_flip_handler = flip_event };
        struct pollfd fd = { .fd = s->fd, .events = POLLIN };
        uint64_t deadline = linux_box_clock_ns() + 500000000;
        int ready;
        do {
            uint64_t now = linux_box_clock_ns();
            ready = now >= deadline ? 0 : poll(&fd, 1, (int)((deadline - now + 999999) / 1000000));
        } while (ready < 0 && errno == EINTR);
        if (ready < 1 || !(fd.revents & POLLIN) || drmHandleEvent(s->fd, &event) || !s->flipped)
            return ready == 0 ? -ETIMEDOUT : -EIO;
        drmModeRmFB(s->fd, s->front_fb);
        gbm_surface_release_buffer(s->surface, s->front);
    }
    s->front = s->pending;
    s->front_fb = s->pending_fb;
    s->pending = NULL;
    s->pending_fb = 0;
    return 0;
}
