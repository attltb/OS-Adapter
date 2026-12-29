/*
 * host/win/egl_wgl.h — the EGL subset our GL pass-through speaks, on WGL (DESIGN-WINDOWS-PORT 할 일 12).
 *
 * guest/glidept/mesapt_cntx.c (Mesa GL PT) and openglide's OSA platform (tools/glide-host · Glide PT) are written on
 * a surfaceless EGL display: desktop-GL contexts, pbuffer surfaces, or no surface at all (framebuffer objects only).
 * Windows has no EGL for desktop GL — the same calls go to WGL here, so both keep one source:
 *   · a display = one hidden window (never shown) whose pixel format draws to windows AND pbuffers, so a context made
 *     on its DC can be current on any pbuffer of ours;
 *   · EGL_NO_SURFACE (surfaceless) = that window's DC — the program draws into its own framebuffer objects only;
 *   · eglCreatePbufferSurface = WGL_ARB_pbuffer, double-buffered (the guest draws GL_BACK and we read it at the swap);
 *   · eglCreateContext = wglCreateContextAttribsARB (EGL's version · profile · flags attributes → WGL's);
 *   · eglGetProcAddress = wglGetProcAddress, else opengl32.dll's own export (GL 1.1 is not given out by WGL), with a
 *     context current — EGL needs none, WGL does: a call without one borrows the display's own context.
 * One copy per module: the VMM has one (Mesa GL PT's thread), the Glide DLL its own — each its own window, so two
 * threads never share a DC.  The names are #defined over EGL's after <EGL/egl.h> (types and constants are EGL's).
 */
#ifndef OSA_EGL_WGL_H
#define OSA_EGL_WGL_H
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef __cplusplus
extern "C" {
#endif
EGLDisplay  osa_eglGetDisplay(EGLNativeDisplayType d);
EGLDisplay  osa_eglGetPlatformDisplayEXT(EGLenum platform, void *native, const EGLint *attr);
EGLBoolean  osa_eglInitialize(EGLDisplay d, EGLint *major, EGLint *minor);
EGLBoolean  osa_eglTerminate(EGLDisplay d);
EGLBoolean  osa_eglBindAPI(EGLenum api);
EGLint      osa_eglGetError(void);
const char *osa_eglQueryString(EGLDisplay d, EGLint name);
EGLBoolean  osa_eglChooseConfig(EGLDisplay d, const EGLint *attr, EGLConfig *cfg, EGLint n, EGLint *num);
EGLBoolean  osa_eglGetConfigAttrib(EGLDisplay d, EGLConfig cfg, EGLint attr, EGLint *v);
EGLSurface  osa_eglCreatePbufferSurface(EGLDisplay d, EGLConfig cfg, const EGLint *attr);
EGLBoolean  osa_eglDestroySurface(EGLDisplay d, EGLSurface s);
EGLContext  osa_eglCreateContext(EGLDisplay d, EGLConfig cfg, EGLContext share, const EGLint *attr);
EGLBoolean  osa_eglDestroyContext(EGLDisplay d, EGLContext c);
EGLBoolean  osa_eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext c);
EGLContext  osa_eglGetCurrentContext(void);
EGLSurface  osa_eglGetCurrentSurface(EGLint which);
void      (*osa_eglGetProcAddress(const char *name))(void);
#ifdef __cplusplus
}
#endif

#define eglGetDisplay          osa_eglGetDisplay
#define eglInitialize          osa_eglInitialize
#define eglTerminate           osa_eglTerminate
#define eglBindAPI             osa_eglBindAPI
#define eglGetError            osa_eglGetError
#define eglQueryString         osa_eglQueryString
#define eglChooseConfig        osa_eglChooseConfig
#define eglGetConfigAttrib     osa_eglGetConfigAttrib
#define eglCreatePbufferSurface osa_eglCreatePbufferSurface
#define eglDestroySurface      osa_eglDestroySurface
#define eglCreateContext       osa_eglCreateContext
#define eglDestroyContext      osa_eglDestroyContext
#define eglMakeCurrent         osa_eglMakeCurrent
#define eglGetCurrentContext   osa_eglGetCurrentContext
#define eglGetCurrentSurface   osa_eglGetCurrentSurface
#define eglGetProcAddress      osa_eglGetProcAddress
#endif
