/* SpesGpu OpenGL ICD: freedreno screen over D3DKMT escapes, present by CPU copy (spes_wgl.c) */
#ifndef SPES_WGL_H
#define SPES_WGL_H

#include <windows.h>

struct pipe_screen;
struct pipe_context;
struct pipe_resource;

#ifdef __cplusplus
extern "C" {
#endif

struct pipe_screen *spes_wgl_create_screen(HDC hdc);
void spes_wgl_present(struct pipe_screen *screen, struct pipe_context *ctx, struct pipe_resource *res, HDC hdc);
void spes_wgl_log(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif
