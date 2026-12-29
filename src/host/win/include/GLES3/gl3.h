/* host/win/include/GLES3/gl3.h — §win-gles: the GLES 3.0 that render/gl_postfx.c and host/sdl_fb.c use, on Windows.
 * There is no GLES library to link: the context is the graphics driver's own (SDL → WGL_EXT_create_context_es2_profile)
 * and its functions are fetched at run time (host/win/gles_win.c osa_gles_load, after SDL_GL_CreateContext).  Types and
 * constants come from SDL's Khronos GLES2 header; each gl* name below is a pointer the loader fills.  A driver that
 * gives no GLES context leaves gl_postfx off: the CPU path, as on a computer without a GPU. */
#pragma once
#define GL_GLES_PROTOTYPES 0
#include <SDL_opengles2_khrplatform.h>
#include <SDL_opengles2_gl2platform.h>
#include <SDL_opengles2_gl2.h>

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#endif
typedef void (GL_APIENTRYP PFNGLBINDVERTEXARRAYPROC)(GLuint array);
typedef void (GL_APIENTRYP PFNGLGENVERTEXARRAYSPROC)(GLsizei n, GLuint *arrays);

#define OSA_GLES_FUNCS(X) \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture) X(PFNGLATTACHSHADERPROC, glAttachShader) \
    X(PFNGLBINDTEXTUREPROC, glBindTexture) X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) \
    X(PFNGLCLEARPROC, glClear) X(PFNGLCLEARCOLORPROC, glClearColor) X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram) X(PFNGLCREATESHADERPROC, glCreateShader) \
    X(PFNGLDELETEPROGRAMPROC, glDeleteProgram) X(PFNGLDELETESHADERPROC, glDeleteShader) \
    X(PFNGLDISABLEPROC, glDisable) X(PFNGLDRAWARRAYSPROC, glDrawArrays) X(PFNGLGENTEXTURESPROC, glGenTextures) \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) X(PFNGLGETERRORPROC, glGetError) \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) X(PFNGLGETSHADERIVPROC, glGetShaderiv) \
    X(PFNGLGETSTRINGPROC, glGetString) X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram) X(PFNGLPIXELSTOREIPROC, glPixelStorei) X(PFNGLREADPIXELSPROC, glReadPixels) \
    X(PFNGLSHADERSOURCEPROC, glShaderSource) X(PFNGLTEXIMAGE2DPROC, glTexImage2D) \
    X(PFNGLTEXPARAMETERIPROC, glTexParameteri) X(PFNGLTEXSUBIMAGE2DPROC, glTexSubImage2D) \
    X(PFNGLUNIFORM1FPROC, glUniform1f) X(PFNGLUNIFORM1IPROC, glUniform1i) X(PFNGLUNIFORM2FPROC, glUniform2f) \
    X(PFNGLUNIFORM3FVPROC, glUniform3fv) X(PFNGLUSEPROGRAMPROC, glUseProgram) X(PFNGLVIEWPORTPROC, glViewport)

#define OSA_GLES_DECL(t, n) extern t osa_##n;
OSA_GLES_FUNCS(OSA_GLES_DECL)
#undef OSA_GLES_DECL
#define glActiveTexture osa_glActiveTexture
#define glAttachShader osa_glAttachShader
#define glBindTexture osa_glBindTexture
#define glBindVertexArray osa_glBindVertexArray
#define glClear osa_glClear
#define glClearColor osa_glClearColor
#define glCompileShader osa_glCompileShader
#define glCreateProgram osa_glCreateProgram
#define glCreateShader osa_glCreateShader
#define glDeleteProgram osa_glDeleteProgram
#define glDeleteShader osa_glDeleteShader
#define glDisable osa_glDisable
#define glDrawArrays osa_glDrawArrays
#define glGenTextures osa_glGenTextures
#define glGenVertexArrays osa_glGenVertexArrays
#define glGetError osa_glGetError
#define glGetProgramInfoLog osa_glGetProgramInfoLog
#define glGetProgramiv osa_glGetProgramiv
#define glGetShaderInfoLog osa_glGetShaderInfoLog
#define glGetShaderiv osa_glGetShaderiv
#define glGetString osa_glGetString
#define glGetUniformLocation osa_glGetUniformLocation
#define glLinkProgram osa_glLinkProgram
#define glPixelStorei osa_glPixelStorei
#define glReadPixels osa_glReadPixels
#define glShaderSource osa_glShaderSource
#define glTexImage2D osa_glTexImage2D
#define glTexParameteri osa_glTexParameteri
#define glTexSubImage2D osa_glTexSubImage2D
#define glUniform1f osa_glUniform1f
#define glUniform1i osa_glUniform1i
#define glUniform2f osa_glUniform2f
#define glUniform3fv osa_glUniform3fv
#define glUseProgram osa_glUseProgram
#define glViewport osa_glViewport

/* after SDL_GL_CreateContext: fetch them all · 0 = every one is there */
int osa_gles_load(void);
