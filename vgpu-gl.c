#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

#include "vgpu-gl-internal.h"

struct vgpu_gl_context {
    SDL_GLContext handle;
    SDL_Window *window;
    struct vgpu_gl_context *next;
};

struct vgpu_gl_domain {
    SDL_Window *window;
    struct vgpu_gl_context root;
    struct vgpu_gl_context *contexts, *current;
    /* A detach cannot consume the departing context's fence. Carry it until
     * the next valid context, including root during final teardown, waits. */
    GLsync pending;
    bool ready, closing, failed;
    struct vgpu_image_pool *pool;
};

/* The sole native current-context boundary, including CreateContext's implicit
 * switch. Fence/flush MUST precede creation, not merely MakeCurrent: SDL makes
 * the new context current itself. Failure restores the old native binding;
 * a pending fence remains owned by the domain until a successful consumer.
 */
static int switch_context(struct vgpu_gl_domain *d,
                          struct vgpu_gl_context *ctx,
                          bool create)
{
    if (d->failed) {
        /* Native teardown remains possible after a lost current context or
         * failed ordering primitive. Do not issue any GL commands or resume
         * rendering on this domain: last-context deletion releases its share
         * group, including objects/syncs that cannot safely be deleted by GL.
         */
        if (ctx || create)
            return -1;
        int rc = SDL_GL_MakeCurrent(d->window, NULL);
        d->current = NULL;
        return rc;
    }
    struct vgpu_gl_context *old = d->current;
    if (!create && old == ctx)
        return 0;
    if (old && d->ready) {
        d->pending = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        if (!d->pending) {
            d->failed = true;
            return -1;
        }
        if (d->closing && !ctx) {
            /* Final detach has no later consumer. Deleting a submitted sync
             * does not cancel GPU commands or require a CPU-side finish. */
            glDeleteSync(d->pending);
            d->pending = NULL;
        }
    }
    if (create)
        ctx->handle = SDL_GL_CreateContext(ctx->window);
    int rc = create ? (ctx->handle ? 0 : -1)
                    : SDL_GL_MakeCurrent(ctx ? ctx->window : d->window,
                                         ctx ? ctx->handle : NULL);
    if (rc) {
        /* SDL may have changed native current state even though the requested
         * transition failed. A failed rollback gives no GL execution right;
         * retain the sync until native share-group teardown instead of waiting
         * or deleting it under an assumed current context. */
        if (SDL_GL_MakeCurrent(old ? old->window : d->window,
                               old ? old->handle : NULL)) {
            d->current = NULL;
            d->failed = true;
            return -1;
        }
        if (old && d->pending) {
            glWaitSync(d->pending, 0, GL_TIMEOUT_IGNORED);
            glDeleteSync(d->pending);
            d->pending = NULL;
        }
        return -1;
    }
    d->current = ctx;
    if (ctx) {
        if (d->pending) {
            glWaitSync(d->pending, 0, GL_TIMEOUT_IGNORED);
            glDeleteSync(d->pending);
            d->pending = NULL;
        }
        /* Visibility binds belong to the actual consumer owner. In particular
         * a renderer binding may retain a deleted object whose numeric name
         * now denotes another object; replaying that name changes identity.
         * Presenters explicitly bind their owned textures and containers. */
    }
    return 0;
}

struct vgpu_gl_context *vgpu_gl_current(struct vgpu_gl_domain *d)
{
    return d->current;
}

struct vgpu_gl_context *vgpu_gl_root(struct vgpu_gl_domain *d)
{
    return &d->root;
}

struct vgpu_image_pool *vgpu_gl_pool(struct vgpu_gl_domain *d)
{
    return d->pool;
}

void vgpu_gl_domain_fail(struct vgpu_gl_domain *d)
{
    d->failed = true;
}

bool vgpu_gl_domain_failed(const struct vgpu_gl_domain *d)
{
    return d->failed;
}

/* switch_context rolls a failed bind back to the last known context. Only
 * that successful rollback permits a second try. Never replay plane updates. */
bool vgpu_gl_restore(struct vgpu_gl_domain *d, struct vgpu_gl_context *saved)
{
    if (d->failed)
        return false;
    if (!switch_context(d, saved, false))
        return true;
    fprintf(stderr, "GL context restore failed: %s\n", SDL_GetError());
    if (!d->failed && switch_context(d, saved, false))
        d->failed = true;
    if (d->failed)
        fprintf(stderr, "GL context recovery failed, stopping rendering\n");
    return false;
}

int vgpu_gl_context_make_current(struct vgpu_gl_domain *d,
                                 struct vgpu_gl_context *ctx)
{
    return switch_context(d, ctx, false);
}

static struct vgpu_gl_context *create_context(struct vgpu_gl_domain *d,
                                              SDL_Window *window,
                                              int major,
                                              int minor)
{
    if (major < 3 || (major == 3 && minor < 3))
        return NULL;
    struct vgpu_gl_context *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;
    struct vgpu_gl_context *saved = d->current;
    /* SDL shares with whichever context is current at creation. Always use
     * root, whose lifetime encloses every renderer and presenter context. */
    if (switch_context(d, &d->root, false)) {
        free(ctx);
        return NULL;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    ctx->window = window;
    int created = switch_context(d, ctx, true);
    /* SDL stores creation attributes globally. A rejected high-version guest
     * context must not poison a later visible window's pixel-format request. */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    if (created) {
        vgpu_gl_restore(d, saved);
        free(ctx);
        return NULL;
    }
    GLint actual_major, actual_minor;
    glGetIntegerv(GL_MAJOR_VERSION, &actual_major);
    glGetIntegerv(GL_MINOR_VERSION, &actual_minor);
    bool valid = actual_major > major ||
                 (actual_major == major && actual_minor >= minor);
    ctx->next = d->contexts;
    d->contexts = ctx;
    vgpu_gl_restore(d, saved);
    if (d->failed || !valid) {
        vgpu_gl_context_destroy(d, ctx);
        return NULL;
    }
    return ctx;
}

struct vgpu_gl_context *vgpu_gl_context_create(struct vgpu_gl_domain *d,
                                               int major,
                                               int minor)
{
    return create_context(d, d->window, major, minor);
}

struct vgpu_gl_context *vgpu_gl_window_context_create(struct vgpu_gl_domain *d,
                                                      SDL_Window *window)
{
    return create_context(d, window, 3, 3);
}

void vgpu_gl_context_destroy(struct vgpu_gl_domain *d,
                             struct vgpu_gl_context *ctx)
{
    if (!ctx)
        return;
    /* A current context must first submit its last uses and transfer ordering
     * to the surviving root. Never delete it and silently detach a renderer. */
    if (d->current == ctx && switch_context(d, &d->root, false)) {
        /* Destruction must unlink exactly once even if native switching or
         * fence allocation keeps failing. Give up further GL execution, make
         * one native detach attempt, then let context deletion release driver
         * references; never retry this list node in domain_destroy forever. */
        fprintf(stderr, "GL context shutdown: failed to select root\n");
        d->failed = true;
        switch_context(d, NULL, false);
    }
    struct vgpu_gl_context **link = &d->contexts;
    while (*link && *link != ctx)
        link = &(*link)->next;
    if (*link)
        *link = ctx->next;
    SDL_GL_DeleteContext(ctx->handle);
    free(ctx);
}

struct vgpu_gl_domain *vgpu_gl_domain_create(void)
{
    struct vgpu_gl_domain *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        free(d);
        return NULL;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    d->window = SDL_CreateWindow("semu GL root", 0, 0, 1, 1,
                                 SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    d->root.window = d->window;
    if (!d->window || switch_context(d, &d->root, true))
        goto fail;
    if (!epoxy_is_desktop_gl() || epoxy_gl_version() < 33)
        goto fail;
    d->ready = true;

    /* Validate real sharing and renderability before a guest can start. A
     * context handle alone does not prove the driver shares texture storage. */
    GLuint texture = 0, fbo = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 NULL);
    struct vgpu_gl_context *probe = vgpu_gl_context_create(d, 3, 3);
    bool valid = probe && !switch_context(d, probe, false);
    if (valid) {
        valid = glIsTexture(texture);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texture, 0);
        valid &=
            glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glDeleteFramebuffers(1, &fbo);
    }
    bool root_current = !switch_context(d, &d->root, false);
    vgpu_gl_context_destroy(d, probe);
    /* A failed native restore can leave no current context at all. In that
     * case only native teardown is permitted; share-group destruction releases
     * the probe texture along with its driver references. */
    if (root_current)
        glDeleteTextures(1, &texture);
    valid &= root_current;
    if (valid) {
        d->pool = vgpu_image_pool_create();
        if (d->pool)
            return d;
    }
fail:
    fprintf(stderr, "GL domain initialization failed: %s\n", SDL_GetError());
    vgpu_gl_domain_destroy(d);
    return NULL;
}

void vgpu_gl_domain_destroy(struct vgpu_gl_domain *d)
{
    if (!d)
        return;
    while (d->contexts)
        vgpu_gl_context_destroy(d, d->contexts);
    /* A failed bind can successfully roll back to no context. In that case
     * let native share-group teardown reclaim all remaining GL objects. */
    bool root_current = d->ready && !switch_context(d, &d->root, false);
    vgpu_image_pool_destroy(d->pool, root_current);
    if (d->root.handle) {
        d->closing = true;
        switch_context(d, NULL, false);
        SDL_GL_DeleteContext(d->root.handle);
    }
    if (d->window)
        SDL_DestroyWindow(d->window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    free(d);
}

static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "GL shader: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint vgpu_gl_program_create(const char *vs, const char *fs)
{
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    GLuint program = v && f ? glCreateProgram() : 0;
    if (program) {
        glAttachShader(program, v);
        glAttachShader(program, f);
        glLinkProgram(program);
    }
    if (v)
        glDeleteShader(v);
    if (f)
        glDeleteShader(f);
    if (!program)
        return 0;
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(program);
        return 0;
    }
    return program;
}
