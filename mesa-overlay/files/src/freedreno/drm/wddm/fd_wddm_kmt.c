/*
 * SpesGpu: the escape channel for drivers without a D3D runtime behind them (Turnip, docs/spes/P11_graphics_apis.md stage C).
 *
 * The D3D10 UMD escapes through the runtime's callbacks and the OpenGL ICD through gallium's gdikmt helper. Vulkan has neither, so
 * this file finds the adapter that answers the SpesGpu version escape, creates a D3DKMT device on it and binds a shim "fd" to it.
 * The device gives the KMD an owner: when the process dies, Dxgkrnl destroys the device and the KMD frees its buffers.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include "xf86drm.h"
#include "fd_wddm_kmt.h"
#include "spesgpu_escape.h"

struct fd_wddm_kmt {
   D3DKMT_HANDLE adapter;
   D3DKMT_HANDLE device;
};

static struct {
   PFND3DKMT_ENUMADAPTERS2 enum_adapters2;
   PFND3DKMT_CLOSEADAPTER close_adapter;
   PFND3DKMT_CREATEDEVICE create_device;
   PFND3DKMT_DESTROYDEVICE destroy_device;
   PFND3DKMT_ESCAPE escape;
} kmt;

static BOOL CALLBACK
kmt_load(PINIT_ONCE once, PVOID param, PVOID *out)
{
   HMODULE gdi = LoadLibraryA("gdi32.dll");
   (void)once;
   (void)param;
   (void)out;
   if (!gdi)
      return FALSE;
   kmt.enum_adapters2 = (PFND3DKMT_ENUMADAPTERS2)(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
   kmt.close_adapter = (PFND3DKMT_CLOSEADAPTER)(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
   kmt.create_device = (PFND3DKMT_CREATEDEVICE)(void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
   kmt.destroy_device = (PFND3DKMT_DESTROYDEVICE)(void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
   kmt.escape = (PFND3DKMT_ESCAPE)(void *)GetProcAddress(gdi, "D3DKMTEscape");
   return kmt.enum_adapters2 && kmt.close_adapter && kmt.create_device && kmt.destroy_device && kmt.escape;
}

static INIT_ONCE kmt_once = INIT_ONCE_STATIC_INIT;

static int
kmt_escape(void *ctx, void *data, unsigned size)
{
   struct fd_wddm_kmt *k = (struct fd_wddm_kmt *)ctx;
   D3DKMT_ESCAPE e;

   memset(&e, 0, sizeof(e));
   e.hAdapter = k->adapter;
   e.hDevice = k->device;
   e.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
   e.pPrivateDriverData = data;
   e.PrivateDriverDataSize = size;
   return kmt.escape(&e) >= 0 ? 0 : -1;
}

static void
close_adapter(D3DKMT_HANDLE adapter)
{
   D3DKMT_CLOSEADAPTER c;
   memset(&c, 0, sizeof(c));
   c.hAdapter = adapter;
   kmt.close_adapter(&c);
}

static void
destroy_device(D3DKMT_HANDLE device)
{
   D3DKMT_DESTROYDEVICE d;
   memset(&d, 0, sizeof(d));
   d.hDevice = device;
   kmt.destroy_device(&d);
}

/* another driver ignores or refuses the private escape: only ours writes the name back */
static int
is_spesgpu(struct fd_wddm_kmt *k)
{
   struct spesgpu_escape *e = (struct spesgpu_escape *)calloc(1, sizeof(*e));
   int ok = 0;

   if (!e)
      return 0;
   e->magic = SPESGPU_ESC_MAGIC;
   e->nr = SPESGPU_NR_VERSION;
   e->size = sizeof(struct spesgpu_version);
   if (kmt_escape(k, e, sizeof(*e)) == 0 && e->ret == 0)
      ok = strcmp(((struct spesgpu_version *)e->data)->name, "msm") == 0;
   free(e);
   return ok;
}

int
fd_wddm_kmt_open(struct fd_wddm_kmt **out)
{
   D3DKMT_ENUMADAPTERS2 en;
   D3DKMT_ADAPTERINFO info[16];
   struct fd_wddm_kmt *k;
   int fd = -1;

   *out = NULL;
   if (!InitOnceExecuteOnce(&kmt_once, kmt_load, NULL, NULL))
      return -1;
   memset(&en, 0, sizeof(en));
   memset(info, 0, sizeof(info));
   en.NumAdapters = 16;
   en.pAdapters = info;
   if (kmt.enum_adapters2(&en) < 0)
      return -1;
   k = (struct fd_wddm_kmt *)calloc(1, sizeof(*k));
   for (ULONG i = 0; i < en.NumAdapters; i++) {
      D3DKMT_CREATEDEVICE c;

      if (k && fd < 0) {
         memset(&c, 0, sizeof(c));
         c.hAdapter = info[i].hAdapter;
         if (kmt.create_device(&c) >= 0) {
            k->adapter = info[i].hAdapter;
            k->device = c.hDevice;
            if (is_spesgpu(k))
               fd = fd_wddm_open(kmt_escape, k);
            if (fd >= 0)
               continue;                         /* keeps this adapter handle */
            destroy_device(c.hDevice);
         }
      }
      close_adapter(info[i].hAdapter);
   }
   if (fd < 0) {
      free(k);
      return -1;
   }
   *out = k;
   return fd;
}

void
fd_wddm_kmt_close(struct fd_wddm_kmt *k)
{
   if (!k)
      return;
   fd_wddm_detach(k);
   destroy_device(k->device);
   close_adapter(k->adapter);
   free(k);
}

/* ---- registry switches and log, as in the other two drivers (HKLM\SOFTWARE\Spes\Gpu) ---- */

unsigned
fd_wddm_reg_dword(const char *name, unsigned def)
{
   DWORD v = 0, sz = sizeof(v);
   HMODULE adv = LoadLibraryA("advapi32.dll");
   typedef LONG(WINAPI * PFN_GET)(HKEY, LPCSTR, LPCSTR, DWORD, LPDWORD, PVOID, LPDWORD);
   PFN_GET get = adv ? (PFN_GET)(void *)GetProcAddress(adv, "RegGetValueA") : NULL;

   if (!get || get(HKEY_LOCAL_MACHINE, "SOFTWARE\\Spes\\Gpu", name, RRF_RT_REG_DWORD, NULL, &v, &sz) != ERROR_SUCCESS)
      return def;
   return v;
}

static FILE *log_file;

static BOOL CALLBACK
log_open(PINIT_ONCE once, PVOID param, PVOID *out)
{
   char path[MAX_PATH];
   (void)once;
   (void)param;
   (void)out;
   if (fd_wddm_reg_dword("UmdLog", 0) != 0) {
      CreateDirectoryA("C:\\Windows\\Logs\\spes", NULL);
      snprintf(path, sizeof(path), "C:\\Windows\\Logs\\spes\\vk-%lu.log", (unsigned long)GetCurrentProcessId());
      log_file = fopen(path, "a");
   }
   return TRUE;
}

/* fd_wddm.c logs through this name in all three drivers */
void
SpesWddmLogf(const char *fmt, ...)
{
   static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
   va_list ap;

   InitOnceExecuteOnce(&once, log_open, NULL, NULL);
   if (!log_file)
      return;
   va_start(ap, fmt);
   vfprintf(log_file, fmt, ap);
   va_end(ap);
   fflush(log_file);
}
