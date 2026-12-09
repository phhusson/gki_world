// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal surfaceless EGL/GLES2 test for the Adreno bring-up.
 * Build with an armhf sysroot that has the Mesa/GLVND runtime, e.g.:
 *   arm-linux-gnueabihf-gcc --sysroot=$SYSROOT -O2 -o egltest \
 *     gkiw-egltest.c -L$MESA/usr/lib/arm-linux-gnueabihf \
 *     -l:libEGL.so.1 -l:libGLESv2.so.2 -l:libGLdispatch.so.0 -l:libglapi.so.0
 * Run it from an initramfs that contains the Mesa runtime and
 * /usr/share/glvnd/egl_vendor.d/50_mesa.json.
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef void *EGLDisplay; typedef void *EGLConfig; typedef void *EGLContext; typedef void *EGLSurface;
typedef unsigned int EGLBoolean; typedef unsigned int EGLenum; typedef int32_t EGLint;
#define EGL_DEFAULT_DISPLAY ((void*)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_NONE 0x3038
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_CLIENT_APIS 0x308D
#define GL_RENDERER 0x1F01
#define GL_VENDOR 0x1F00
#define GL_VERSION 0x1F02
#define GL_COLOR_BUFFER_BIT 0x00004000
extern EGLDisplay eglGetPlatformDisplay(EGLenum, void*, const EGLint*);
extern EGLBoolean eglInitialize(EGLDisplay, EGLint*, EGLint*);
extern const char *eglQueryString(EGLDisplay, EGLint);
extern EGLBoolean eglBindAPI(EGLenum);
extern EGLBoolean eglChooseConfig(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
extern EGLContext eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
extern EGLBoolean eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
extern EGLint eglGetError(void);
extern const unsigned char *glGetString(unsigned int);
extern void glClearColor(float,float,float,float);
extern void glClear(unsigned int);
extern void glFinish(void);
int main(void) {
    EGLDisplay dpy; EGLint major, minor, n; EGLConfig cfg; EGLContext ctx;
    EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
    EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
    if (!dpy) { printf("no display\n"); return 1; }
    if (!eglInitialize(dpy, &major, &minor)) { printf("eglInitialize failed 0x%x\n", eglGetError()); return 1; }
    printf("EGL %d.%d vendor=%s version=%s apis=%s\n", major, minor,
           eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION), eglQueryString(dpy, EGL_CLIENT_APIS));
    if (!eglBindAPI(EGL_OPENGL_ES_API)) { printf("bind failed\n"); return 1; }
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) { printf("choose failed 0x%x n=%d\n", eglGetError(), n); return 1; }
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT) { printf("ctx failed 0x%x\n", eglGetError()); return 1; }
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("makecurrent failed 0x%x\n", eglGetError()); return 1; }
    printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
    glClearColor(1.0, 0.0, 0.0, 1.0); glClear(GL_COLOR_BUFFER_BIT); glFinish();
    printf("clear ok\n");
    return 0;
}
