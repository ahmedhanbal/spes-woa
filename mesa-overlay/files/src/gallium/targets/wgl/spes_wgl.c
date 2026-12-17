/*
 * SpesGpu OpenGL ICD (docs/spes/P11_graphics_apis.md, stage A): the gallium WGL target on freedreno.
 *
 * The D3D10 UMD sends freedreno's DRM ioctls as escapes through the D3D runtime callbacks. An OpenGL ICD has no D3D runtime, so here
 * the same escapes go through the D3DKMT thunks of gdi32 (gdikmt_create_from_hdc: D3DKMTOpenAdapterFromHdc + D3DKMTCreateDevice +
 * D3DKMTEscape). The KMD sees an ordinary WDDM device and keeps its per-device BO bookkeeping.
 *
 * Present, first version: the back buffer is mapped (freedreno resolves tiling/UBWC into a linear staging copy) and copied into the
 * window with StretchDIBits. Slow, but it depends on nothing else.
 *
 * Registry, HKLM\SOFTWARE\Spes\Gpu (DWORD): WglEnable (default 1) - 0 makes screen creation fail, so the app sees no hardware OpenGL.
 * Logging uses the D3D10 UMD's switch: UmdLog = 1 writes C:\Windows\Logs\spes\wgl-<pid>.log.
 */
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

#include "gdikmt/gdikmt.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_debug.h"

#include "xf86drm.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "renderonly/renderonly.h"
#include "compiler/glsl_types.h"

#include "spes_wgl.h"

struct pipe_screen *fd_screen_create(int fd, const struct pipe_screen_config *config, struct renderonly *ro);

static const driOptionDescription fd_driconf[] = {
#include "freedreno/driinfo_freedreno.h"
};
static driOptionCache fd_options;
static struct pipe_screen_config fd_config;

/* renderonly.c needs libdrm and is not built on Windows; freedreno only calls these with screen->ro != NULL, we pass NULL */
void
renderonly_scanout_destroy(struct renderonly_scanout *scanout, struct renderonly *ro)
{
}

struct renderonly_scanout *
renderonly_create_gpu_import_for_resource(struct pipe_resource *rsc, struct renderonly *ro, struct winsys_handle *out_handle)
{
   return NULL;
}

static DWORD
reg_dword(const char *name, DWORD def)
{
   HKEY hk;
   DWORD v = def, type = 0, sz = sizeof(v);

   if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Spes\\Gpu", 0, KEY_READ, &hk) != ERROR_SUCCESS)
      return def;
   if (RegQueryValueExA(hk, name, NULL, &type, (LPBYTE)&v, &sz) != ERROR_SUCCESS || type != REG_DWORD)
      v = def;
   RegCloseKey(hk);
   return v;
}

static FILE *log_file;

static void
spes_wgl_vlog(const char *fmt, va_list ap)
{
   static bool tried;

   if (!tried) {
      char path[MAX_PATH];
      tried = true;
      if (reg_dword("UmdLog", 0) != 0) {
         CreateDirectoryA("C:\\Windows\\Logs\\spes", NULL);
         snprintf(path, sizeof(path), "C:\\Windows\\Logs\\spes\\wgl-%lu.log", (unsigned long)GetCurrentProcessId());
         log_file = fopen(path, "a");
      }
   }
   if (!log_file)
      return;
   vfprintf(log_file, fmt, ap);
   fflush(log_file);
}

void
spes_wgl_log(const char *fmt, ...)
{
   va_list ap;

   va_start(ap, fmt);
   spes_wgl_vlog(fmt, ap);
   va_end(ap);
}

/* fd_wddm.c logs through the D3D10 UMD's SpesWddmLogf; this DLL has no D3D10 frontend */
void
SpesWddmLogf(const char *fmt, ...)
{
   va_list ap;

   va_start(ap, fmt);
   spes_wgl_vlog(fmt, ap);
   va_end(ap);
}

/* freedreno's DRM ioctls as escapes on the D3DKMT device (gdikmt returns an NTSTATUS) */
static int
wgl_fd_escape(void *ctx, void *data, unsigned size)
{
   struct gdikmt_device *device = (struct gdikmt_device *)ctx;
   return device->escape(device, data, size) >= 0 ? 0 : -1;
}

struct pipe_screen *
spes_wgl_create_screen(HDC hdc)
{
   struct gdikmt_device *device;
   struct pipe_screen *screen;
   HDC screen_dc = NULL;
   int fd;

   if (reg_dword("WglEnable", 1) == 0) {
      spes_wgl_log("spes wgl: WglEnable = 0, no hardware OpenGL\n");
      return NULL;
   }
   /* stw passes the window's DC; without one, the desktop DC names the same adapter (there is one) */
   if (!hdc)
      hdc = screen_dc = GetDC(NULL);
   device = gdikmt_create_from_hdc(hdc);
   if (screen_dc)
      ReleaseDC(NULL, screen_dc);
   if (!device) {
      spes_wgl_log("spes wgl: no D3DKMT device for the DC\n");
      return NULL;
   }
   /* freedreno/NIR need the GLSL type cache; on Linux the GL frontend creates it first */
   glsl_type_singleton_init_or_ref();
   fd = fd_wddm_open(wgl_fd_escape, device);
   if (fd < 0) {
      device->destroy(device);
      return NULL;
   }
   if (!fd_config.options) {
      driParseOptionInfo(&fd_options, fd_driconf, ARRAY_SIZE(fd_driconf));
      fd_config.options = &fd_options;
      fd_config.options_info = &fd_options;
   }
   screen = fd_screen_create(fd, &fd_config, NULL);
   spes_wgl_log("spes wgl: freedreno screen %p (%s)\n", (void *)screen, screen ? screen->get_name(screen) : "-");
   if (!screen) {
      fd_wddm_detach(device);
      device->destroy(device);
   }
   /* the device lives as long as the screen, i.e. the process: stw creates one screen per process */
   return screen;
}

/* ---- present by CPU copy ---- */

static CRITICAL_SECTION present_lock;
static INIT_ONCE present_once = INIT_ONCE_STATIC_INIT;
static struct pipe_context *present_ctx;   /* for presents without a current context */

static BOOL CALLBACK
present_init(PINIT_ONCE once, PVOID param, PVOID *out)
{
   InitializeCriticalSection(&present_lock);
   return TRUE;
}

void
spes_wgl_present(struct pipe_screen *screen, struct pipe_context *ctx, struct pipe_resource *res, HDC hdc)
{
   struct pipe_transfer *transfer = NULL;
   BITMAPV5HEADER bmi;
   unsigned cpp, w, h;
   void *map;

   if (!screen || !res || !hdc)
      return;
   InitOnceExecuteOnce(&present_once, present_init, NULL, NULL);
   EnterCriticalSection(&present_lock);
   if (!ctx) {
      if (!present_ctx)
         present_ctx = screen->context_create(screen, NULL, 0);
      ctx = present_ctx;
   }
   if (!ctx)
      goto out;

   w = res->width0;
   h = res->height0;
   cpp = util_format_get_blocksize(res->format);
   if (cpp != 4)
      goto out;
   map = pipe_texture_map(ctx, res, 0, 0, PIPE_MAP_READ, 0, 0, w, h, &transfer);
   if (!map)
      goto out;

   memset(&bmi, 0, sizeof(bmi));
   bmi.bV5Size = sizeof(bmi);
   bmi.bV5Width = transfer->stride / cpp;      /* GDI wants whole DWORD rows: the stride in pixels */
   bmi.bV5Height = -(LONG)h;                    /* top-down, like gallium resources */
   bmi.bV5Planes = 1;
   bmi.bV5BitCount = 32;
   bmi.bV5Compression = BI_RGB;                 /* B8G8R8A8 / B8G8R8X8 */
   if (res->format == PIPE_FORMAT_R8G8B8A8_UNORM || res->format == PIPE_FORMAT_R8G8B8X8_UNORM) {
      bmi.bV5Compression = BI_BITFIELDS;
      bmi.bV5RedMask = 0x000000ff;
      bmi.bV5GreenMask = 0x0000ff00;
      bmi.bV5BlueMask = 0x00ff0000;
   } else if (res->format == PIPE_FORMAT_R10G10B10A2_UNORM) {
      bmi.bV5Compression = BI_BITFIELDS;
      bmi.bV5RedMask = 0x000003ff;
      bmi.bV5GreenMask = 0x000ffc00;
      bmi.bV5BlueMask = 0x3ff00000;
   }
   StretchDIBits(hdc, 0, 0, w, h, 0, 0, w, h, map, (BITMAPINFO *)&bmi, DIB_RGB_COLORS, SRCCOPY);
   pipe_texture_unmap(ctx, transfer);
out:
   LeaveCriticalSection(&present_lock);
}
