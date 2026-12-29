/*
 * glfront.c — a front-buffer OpenGL program for Glide PT / Mesa GL PT §win (SPEC-GLIDE-PT §8).
 *
 * A single-buffered pixel format (no PFD_DOUBLEBUFFER), never SwapBuffers: each frame clears to blue, draws a turning
 * red-green-blue triangle and calls glFlush (`glfront finish` → glFinish) — the path old GL demos and wined3d's
 * DirectDraw primary take.  A 400×300 client area at (100,100); runs until closed (or `glfront ... <seconds>`).
 * `kill`: at the end TerminateProcess instead of returning — no DLL detach, as «End Task» (SPEC-GLIDE-PT §8 one program:
 * the next OpenGL program takes over a dead owner).
 * Copy our OPENGL32.DLL next to it.  Build: tools/guesttest/glfront/build.sh (i686 mingw · msvcrt — 98 and XP).
 */
#include <windows.h>
#include <GL/gl.h>
#include <stdlib.h>
#include <string.h>

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE) { PostQuitMessage(0); return 0; }
    return DefWindowProc(w, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    int use_finish = cmd && strstr(cmd, "finish") != NULL;
    int use_kill = cmd && strstr(cmd, "kill") != NULL;
    int secs = 0;
    WNDCLASS wc;
    RECT r = { 0, 0, 400, 300 };
    PIXELFORMATDESCRIPTOR pfd;
    HWND w;
    HDC dc;
    HGLRC rc;
    MSG msg;
    DWORD t0;
    float a = 0;
    unsigned frames = 0;
    (void)prev; (void)show;
    for (const char *p = cmd; p && *p; p++)
        if (*p >= '0' && *p <= '9') { secs = atoi(p); break; }

    memset(&wc, 0, sizeof wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "glfront";
    RegisterClass(&wc);
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    w = CreateWindow("glfront", use_finish ? "glfront (glFinish)" : "glfront (glFlush)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                     100, 100, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    dc = GetDC(w);

    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL;          /* single-buffered: the front buffer */
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 24;
    pfd.cDepthBits = 16;
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    rc = wglCreateContext(dc);
    wglMakeCurrent(dc, rc);
    glDrawBuffer(GL_FRONT);

    t0 = GetTickCount();
    for (;;) {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto out;
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        if (secs && GetTickCount() - t0 > (DWORD)secs * 1000u) break;
        glViewport(0, 0, 400, 300);
        glClearColor(0.1f, 0.2f, 0.6f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glLoadIdentity();
        glRotatef(a, 0, 0, 1);
        glBegin(GL_TRIANGLES);
        glColor3f(1, 0, 0); glVertex2f(0.0f, 0.8f);
        glColor3f(0, 1, 0); glVertex2f(-0.7f, -0.6f);
        glColor3f(0, 0, 1); glVertex2f(0.7f, -0.6f);
        glEnd();
        if (use_finish) glFinish(); else glFlush();
        a += 2.0f;
        frames++;
        Sleep(16);
    }
out:
    if (use_kill) TerminateProcess(GetCurrentProcess(), 0);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    ReleaseDC(w, dc);
    return (int)(frames & 0x7F);
}
