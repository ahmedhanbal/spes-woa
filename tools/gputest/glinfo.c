/*
 * glinfo: checks the OpenGL driver of the desktop (docs/spes/P11_graphics_apis.md, stage A4).
 * Opens a small window, prints vendor / renderer / version, draws a known picture, reads pixels back to see that it was really
 * drawn, then measures how many frames per second reach the window (clear + swap: that is the present path).
 *
 *   glinfo [frames]       default 120 frames; also writes the same text to %TEMP%\glinfo.txt
 * Exit code: 0 = hardware OpenGL drew correctly, 1 = no context, 2 = drew wrong, 3 = only Windows' software OpenGL ("GDI Generic").
 * Run it in the user's session (over SSH: a scheduled task with an interactive logon), not in session 0.
 */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define GL_SHADING_LANGUAGE_VERSION 0x8B8C

static FILE *out;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (out) {
        va_start(ap, fmt);
        vfprintf(out, fmt, ap);
        va_end(ap);
        fflush(out);
    }
}

static const char *str(GLenum e)
{
    const char *s = (const char *)glGetString(e);
    return s ? s : "(null)";
}

static int close_to(unsigned char a, unsigned char b)
{
    return abs((int)a - (int)b) <= 4;
}

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 120, i, ok = 1;
    char path[MAX_PATH];
    WNDCLASSA wc = { 0 };
    PIXELFORMATDESCRIPTOR pfd = { 0 };
    HWND wnd;
    HDC dc;
    HGLRC rc;
    LARGE_INTEGER f, t0, t1;
    unsigned char px[4], corner[4];
    int fmt;

    GetTempPathA(sizeof(path), path);
    strncat(path, "glinfo.txt", sizeof(path) - strlen(path) - 1);
    out = fopen(path, "w");

    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "spes-glinfo";
    RegisterClassA(&wc);
    wnd = CreateWindowA("spes-glinfo", "glinfo", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 320, 320, NULL, NULL, wc.hInstance, NULL);
    dc = GetDC(wnd);

    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;
    fmt = ChoosePixelFormat(dc, &pfd);
    if (fmt == 0 || !SetPixelFormat(dc, fmt, &pfd)) {
        say("pixel format: failed (%lu)\n", GetLastError());
        return 1;
    }
    DescribePixelFormat(dc, fmt, sizeof(pfd), &pfd);
    say("pixel format %d: color %u depth %u, flags %08lx%s\n", fmt, pfd.cColorBits, pfd.cDepthBits, pfd.dwFlags,
        (pfd.dwFlags & PFD_GENERIC_FORMAT) ? " (generic = Windows software)" : "");
    rc = wglCreateContext(dc);
    if (!rc || !wglMakeCurrent(dc, rc)) {
        say("context: failed (%lu)\n", GetLastError());
        return 1;
    }
    say("vendor:   %s\nrenderer: %s\nversion:  %s\nGLSL:     %s\n", str(GL_VENDOR), str(GL_RENDERER), str(GL_VERSION),
        str(GL_SHADING_LANGUAGE_VERSION));
    say("extensions: %u characters\n", (unsigned)strlen(str(GL_EXTENSIONS)));

    /* known picture: blue-grey background, red triangle over the middle */
    glViewport(0, 0, 256, 256);
    glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f);
    glVertex2f(-0.8f, -0.8f);
    glVertex2f(0.8f, -0.8f);
    glVertex2f(0.0f, 0.8f);
    glEnd();
    glFinish();
    glReadPixels(128, 100, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glReadPixels(2, 250, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    say("pixel in the triangle: %u %u %u (want 255 0 0)\n", px[0], px[1], px[2]);
    say("pixel in the corner:   %u %u %u (want 64 128 191)\n", corner[0], corner[1], corner[2]);
    if (!close_to(px[0], 255) || !close_to(px[1], 0) || !close_to(px[2], 0) || !close_to(corner[0], 64) || !close_to(corner[1], 128) ||
        !close_to(corner[2], 191)) {
        say("RESULT: drawn wrong\n");
        ok = 0;
    }
    SwapBuffers(dc);

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < frames; i++) {
        MSG m;
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            DispatchMessageA(&m);
        }
        glClearColor((float)(i % 60) / 60.0f, 0.3f, 0.6f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        SwapBuffers(dc);
    }
    glFinish();
    QueryPerformanceCounter(&t1);
    say("%d frames in %.2f s: %.1f fps (window 320x320)\n", frames, (double)(t1.QuadPart - t0.QuadPart) / f.QuadPart,
        frames * (double)f.QuadPart / (double)(t1.QuadPart - t0.QuadPart));

    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    ReleaseDC(wnd, dc);
    DestroyWindow(wnd);
    if (!ok) {
        return 2;
    }
    if (strstr(str(GL_RENDERER), "GDI Generic") != NULL || (pfd.dwFlags & PFD_GENERIC_FORMAT)) {
        say("RESULT: Windows' software OpenGL, the Adreno driver is not in use\n");
        return 3;
    }
    say("RESULT: hardware OpenGL drew correctly\n");
    return 0;
}
