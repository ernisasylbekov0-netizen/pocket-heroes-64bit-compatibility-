// Offscreen EGL (Mesa llvmpipe) context for rendering the game on the host.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <cstdio>
#include <vector>
#include <string>

static int g_w = 0, g_h = 0;

bool egl_init(int w, int h) {
    g_w = w; g_h = h;
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, nullptr, nullptr)) { fprintf(stderr, "eglInitialize failed\n"); return false; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_DEPTH_SIZE, 16, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLConfig cfg; EGLint n = 0;
    if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &n) || n < 1) { fprintf(stderr, "eglChooseConfig failed\n"); return false; }
    const EGLint pb[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
    EGLSurface s = eglCreatePbufferSurface(d, cfg, pb);
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (s == EGL_NO_SURFACE || c == EGL_NO_CONTEXT || !eglMakeCurrent(d, s, s, c)) { fprintf(stderr, "EGL context failed\n"); return false; }
    fprintf(stderr, "EGL: %s / %s, %dx%d\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), w, h);
    return true;
}

// binary PPM, top-down
void egl_dump(const std::string& path) {
    std::vector<unsigned char> px(size_t(g_w) * g_h * 4);
    glFinish();
    glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", g_w, g_h);
    for (int y = g_h - 1; y >= 0; y--)
        for (int x = 0; x < g_w; x++) fwrite(&px[(size_t(y) * g_w + x) * 4], 1, 3, f);
    fclose(f);
}
