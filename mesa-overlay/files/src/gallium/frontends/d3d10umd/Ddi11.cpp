/*
 * SpesGpu: the D3D11.1 device interface (WDDM 1.2) for the D3D10 frontend. SPDX-License-Identifier: MIT
 *
 * The hardware level stays 10_0; this interface exists because the D3D11 runtime offers ID3D11VideoDevice,
 * constant buffer offsets, ClearView, ... only to drivers that speak it. Everything that a level 10_0 device
 * cannot be asked for (tessellation, compute, UAVs, deferred contexts) is a stub.
 */
#include "spes11.h"
#include "Device.h"
#include "Draw.h"
#include "DxgiFns.h"
#include "Format.h"
#include "InputAssembly.h"
#include "OutputMerger.h"
#include "Query.h"
#include "Rasterizer.h"
#include "Resource.h"
#include "Shader.h"
#include "util/u_surface.h"
#include "util/u_math.h"

unsigned
SpesD3D11Level(void)
{
   static int level = -1;
   if (level < 0) {
      char path[MAX_PATH] = "";
      DWORD v = SpesRegGetDword("D3D11Ddi", 0);
      GetModuleFileNameA(NULL, path, sizeof(path));
      const char *name = strrchr(path, '\\');
      if (v == 1 && name && !_stricmp(name + 1, "dwm.exe"))
         v = 0;
      level = (int)v;
   }
   return (unsigned)level;
}

HRESULT
SpesGetCaps11(const D3D10_2DDIARG_GETCAPS *pData)
{
   memset(pData->pData, 0, pData->DataSize);
   if (!SpesD3D11Level())   /* the D3D10 interface always answered with zeros; dwm.exe is known to work with that */
      return S_OK;
   if (pData->Type == D3D11DDICAPS_3DPIPELINESUPPORT && pData->DataSize >= sizeof(D3D11DDI_3DPIPELINESUPPORT_CAPS))
      ((D3D11DDI_3DPIPELINESUPPORT_CAPS *)pData->pData)->Caps =
         D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0);
   if (pData->Type == D3D11_1DDICAPS_ARCHITECTURE_INFO && pData->DataSize >= sizeof(D3D11_1DDI_ARCHITECTURE_INFO_DATA))
      ((D3D11_1DDI_ARCHITECTURE_INFO_DATA *)pData->pData)->TileBasedDeferredRenderer = TRUE;
   SpesWddmLogf("GetCaps type %d size %u\n", (int)pData->Type, pData->DataSize);
   return S_OK;
}

/* ---- NV12 textures and decoder buffers ---- */

bool
SpesCreateSpecial(Device *pDevice, const D3D10DDIARG_CREATERESOURCE *c, Resource *r, HRESULT *phr)
{
   struct pipe_screen *screen = pDevice->screen;
   const bool decoderBuffer = c->ResourceDimension == D3D10DDIRESOURCE_BUFFER && (c->BindFlags & D3D11_DDI_BIND_DECODER);

   *phr = S_OK;   /* on failure CreateResource frees what was made */
   if (!decoderBuffer && c->Format != DXGI_FORMAT_NV12)
      return false;

   memset(r, 0, sizeof *r);
   r->Format = c->Format;
   r->MipLevels = 1;
   r->specialW = c->pMipInfoList[0].TexelWidth;
   r->specialH = c->pMipInfoList[0].TexelHeight;
   r->NumSubResources = c->ArraySize ? c->ArraySize : 1;
   r->transfers = (struct pipe_transfer **)calloc(r->NumSubResources, sizeof *r->transfers);
   if (decoderBuffer) {
      r->buffer = true;
      r->sysPitch = r->specialW;
      r->sysSize = r->specialW;
      r->sysmem = (uint8_t *)calloc(1, r->sysSize ? r->sysSize : 1);
      if (!r->sysmem)
         *phr = E_OUTOFMEMORY;
      return true;
   }

   r->sysPitch = align(r->specialW, 128);
   r->sysSize = r->sysPitch * (r->specialH + (r->specialH + 1) / 2);
   if (c->MipLevels > 1 || c->SampleDesc.Count > 1 || (c->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) || c->pPrimaryDesc) {
      /* a shared texture is one allocation that names one buffer; two planes do not fit into that yet */
      SpesWddmLogf("NV12 texture with mips/samples/sharing is not supported (misc 0x%x)\n", c->MiscFlags);
      *phr = E_OUTOFMEMORY;
      return true;
   }
   if (c->Usage != D3D10_DDI_USAGE_STAGING) {
      struct pipe_resource t;
      memset(&t, 0, sizeof t);
      t.target = c->ArraySize > 1 ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D;
      t.format = PIPE_FORMAT_R8_UNORM;
      t.width0 = r->specialW;
      t.height0 = r->specialH;
      t.depth0 = 1;
      t.array_size = r->NumSubResources;
      t.nr_samples = t.nr_storage_samples = 1;
      t.usage = PIPE_USAGE_DEFAULT;
      t.bind = PIPE_BIND_SAMPLER_VIEW | ((c->BindFlags & D3D10_DDI_BIND_RENDER_TARGET) ? PIPE_BIND_RENDER_TARGET : 0);
      r->resource = screen->resource_create(screen, &t);
      t.format = PIPE_FORMAT_R8G8_UNORM;
      t.width0 = (r->specialW + 1) / 2;
      t.height0 = (r->specialH + 1) / 2;
      r->chroma = screen->resource_create(screen, &t);
      if (!r->resource || !r->chroma) {
         *phr = E_OUTOFMEMORY;
         return true;
      }
   } else {
      r->sysmem = (uint8_t *)calloc(r->NumSubResources, r->sysSize);
      if (!r->sysmem) {
         *phr = E_OUTOFMEMORY;
         return true;
      }
   }
   if (c->pInitialDataUP)
      for (UINT i = 0; i < r->NumSubResources; i++)
         SpesUpdateSpecial(pDevice, r, i, NULL, c->pInitialDataUP[i].pSysMem, c->pInitialDataUP[i].SysMemPitch);
   return true;
}

void
SpesDestroySpecial(Device *pDevice, Resource *r)
{
   pipe_resource_reference(&r->chroma, NULL);
   free(r->sysmem);
   r->sysmem = NULL;
}

void
SpesNv12Write(Device *pDevice, Resource *r, UINT layer, UINT x, UINT y, UINT w, UINT h,
              const uint8_t *luma, UINT lumaPitch, const uint8_t *chroma, UINT chromaPitch)
{
   if (x >= r->specialW || y >= r->specialH)
      return;
   w = MIN2(w, r->specialW - x);
   h = MIN2(h, r->specialH - y);
   if (!w || !h)
      return;
   if (r->resource) {
      struct pipe_context *pipe = pDevice->pipe;
      struct pipe_box box;
      u_box_3d(x, y, layer, w, h, 1, &box);
      pipe->texture_subdata(pipe, r->resource, 0, PIPE_MAP_WRITE, &box, luma, lumaPitch, 0);
      u_box_3d(x / 2, y / 2, layer, (w + 1) / 2, (h + 1) / 2, 1, &box);
      pipe->texture_subdata(pipe, r->chroma, 0, PIPE_MAP_WRITE, &box, chroma, chromaPitch, 0);
   } else {
      uint8_t *d = r->sysmem + (size_t)layer * r->sysSize;
      for (UINT i = 0; i < h; i++)
         memcpy(d + (size_t)(y + i) * r->sysPitch + x, luma + (size_t)i * lumaPitch, w);
      d += (size_t)r->sysPitch * r->specialH;
      for (UINT i = 0; i < (h + 1) / 2; i++)
         memcpy(d + (size_t)(y / 2 + i) * r->sysPitch + (x & ~1u), chroma + (size_t)i * chromaPitch, align(w, 2));
   }
}

bool
SpesMapSpecial(Resource *r, UINT sub, D3D10DDI_MAPPED_SUBRESOURCE *m)
{
   if (!SpesIsNv12(r) && !r->sysmem)
      return false;
   if (!r->sysmem)   /* dynamic texture: the CPU writes here, Unmap uploads */
      r->sysmem = (uint8_t *)calloc(r->NumSubResources, r->sysSize);
   m->pData = r->sysmem ? r->sysmem + (size_t)sub * r->sysSize : NULL;
   m->RowPitch = r->sysPitch;
   m->DepthPitch = r->sysSize;
   return true;
}

bool
SpesUnmapSpecial(Device *pDevice, Resource *r, UINT sub)
{
   if (!SpesIsNv12(r))
      return r->sysmem != NULL;
   if (r->resource && r->sysmem) {
      const uint8_t *s = r->sysmem + (size_t)sub * r->sysSize;
      SpesNv12Write(pDevice, r, sub, 0, 0, r->specialW, r->specialH, s, r->sysPitch,
                    s + (size_t)r->sysPitch * r->specialH, r->sysPitch);
   }
   return true;
}

bool
SpesUpdateSpecial(Device *pDevice, Resource *r, UINT sub, const D3D10_DDI_BOX *box, const void *data, UINT pitch)
{
   if (!SpesIsNv12(r)) {
      if (!r->sysmem)
         return false;
      UINT o = box ? box->left : 0, n = box ? box->right - box->left : r->sysSize;
      if (o < r->sysSize)
         memcpy(r->sysmem + o, data, MIN2(n, r->sysSize - o));
      return true;
   }
   UINT x = box ? box->left : 0, y = box ? box->top : 0;
   UINT w = box ? box->right - box->left : r->specialW, h = box ? box->bottom - box->top : r->specialH;
   SpesNv12Write(pDevice, r, sub, x, y, w, h, (const uint8_t *)data, pitch,
                 (const uint8_t *)data + (size_t)pitch * h, pitch);
   return true;
}

bool
SpesCopySpecial(Device *pDevice, Resource *dst, UINT dstSub, UINT dx, UINT dy, Resource *src, UINT srcSub,
                const D3D10_DDI_BOX *box)
{
   struct pipe_context *pipe = pDevice->pipe;

   if (!SpesIsNv12(dst) || !SpesIsNv12(src))
      return dst->sysmem != NULL || src->sysmem != NULL || SpesIsNv12(dst) || SpesIsNv12(src);

   UINT x = box ? box->left : 0, y = box ? box->top : 0;
   UINT w = box ? box->right - box->left : src->specialW, h = box ? box->bottom - box->top : src->specialH;
   if (x >= src->specialW || y >= src->specialH || dx >= dst->specialW || dy >= dst->specialH)
      return true;
   w = MIN3(w, src->specialW - x, dst->specialW - dx);
   h = MIN3(h, src->specialH - y, dst->specialH - dy);

   if (!src->resource) {
      const uint8_t *s = src->sysmem + (size_t)srcSub * src->sysSize;
      SpesNv12Write(pDevice, dst, dstSub, dx, dy, w, h, s + (size_t)y * src->sysPitch + x, src->sysPitch,
                    s + (size_t)src->sysPitch * (src->specialH + y / 2) + (x & ~1u), src->sysPitch);
      return true;
   }
   for (int plane = 0; plane < 2; plane++) {
      struct pipe_resource *s = plane ? src->chroma : src->resource;
      struct pipe_box b;
      if (plane)
         u_box_3d(x / 2, y / 2, srcSub, (w + 1) / 2, (h + 1) / 2, 1, &b);
      else
         u_box_3d(x, y, srcSub, w, h, 1, &b);
      if (dst->resource) {
         pipe->resource_copy_region(pipe, plane ? dst->chroma : dst->resource, 0, plane ? dx / 2 : dx,
                                    plane ? dy / 2 : dy, dstSub, s, 0, &b);
      } else {
         struct pipe_transfer *t = NULL;
         const uint8_t *m = (const uint8_t *)pipe->texture_map(pipe, s, 0, PIPE_MAP_READ, &b, &t);
         if (!m) {
            SpesWddmLogf("NV12 read back failed\n");
            return true;
         }
         uint8_t *d = dst->sysmem + (size_t)dstSub * dst->sysSize +
                      (plane ? (size_t)dst->sysPitch * (dst->specialH + dy / 2) + (dx & ~1u)
                             : (size_t)dst->sysPitch * dy + dx);
         for (int i = 0; i < b.height; i++)
            memcpy(d + (size_t)i * dst->sysPitch, m + (size_t)i * t->stride, (size_t)b.width << plane);
         pipe->texture_unmap(pipe, t);
      }
   }
   return true;
}

/* ---- DXGI Blt ---- */

HRESULT
SpesDxgiBlt(DXGI_DDI_HDEVICE hDevice, DXGI_DDI_HRESOURCE hDst, UINT dstSub, const RECT *dst,
            DXGI_DDI_HRESOURCE hSrc, UINT srcSub, const RECT *src)
{
   Device *pDevice = CastDevice(hDevice);
   struct pipe_context *pipe = pDevice->pipe;
   struct pipe_resource *d = CastPipeResource(hDst), *s = CastPipeResource(hSrc);
   struct pipe_blit_info b;

   if (!d || !s || SpesIsNv12(CastResource(hDst)) || SpesIsNv12(CastResource(hSrc)))
      return E_INVALIDARG;
   SpesStripsRestore(pDevice);
   memset(&b, 0, sizeof b);
   b.dst.resource = d;
   b.dst.level = dstSub % (d->last_level + 1);
   b.dst.format = d->format;
   b.src.resource = s;
   b.src.level = srcSub % (s->last_level + 1);
   b.src.format = s->format;
   u_box_3d(dst->left, dst->top, dstSub / (d->last_level + 1), dst->right - dst->left, dst->bottom - dst->top, 1, &b.dst.box);
   if (src)
      u_box_3d(src->left, src->top, srcSub / (s->last_level + 1), src->right - src->left, src->bottom - src->top, 1, &b.src.box);
   else
      u_box_3d(0, 0, srcSub / (s->last_level + 1), u_minify(s->width0, b.src.level), u_minify(s->height0, b.src.level), 1, &b.src.box);
   b.mask = PIPE_MASK_RGBA;
   b.filter = (b.src.box.width == b.dst.box.width && b.src.box.height == b.dst.box.height) ?
              PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
   pipe->blit(pipe, &b);
   return S_OK;
}

static HRESULT APIENTRY
Blt1(DXGI_DDI_ARG_BLT1 *a)
{
   RECT d = { (LONG)a->DstLeft, (LONG)a->DstTop, (LONG)a->DstRight, (LONG)a->DstBottom };
   RECT s = { (LONG)a->SrcLeft, (LONG)a->SrcTop, (LONG)a->SrcRight, (LONG)a->SrcBottom };
   if (a->Rotate > DXGI_DDI_MODE_ROTATION_IDENTITY)
      SpesWddmLogf("DXGI Blt1 with rotation %d is not rotated\n", (int)a->Rotate);
   return SpesDxgiBlt(a->hDevice, a->hDstResource, a->DstSubresource, &d, a->hSrcResource, a->SrcSubresource,
                      s.right > s.left && s.bottom > s.top ? &s : NULL);
}

static HRESULT APIENTRY
ResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *a)
{
   struct pipe_context *pipe = CastPipeDevice(a->hDevice);
   SpesStripsRestore(CastDevice(a->hDevice));
   pipe->flush(pipe, NULL, 0);
   return S_OK;
}

static HRESULT APIENTRY
OfferResources(DXGI_DDI_ARG_OFFERRESOURCES *a)
{
   return S_OK;   /* nothing is ever thrown away */
}

static HRESULT APIENTRY
ReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *a)
{
   if (a->pDiscarded)
      memset(a->pDiscarded, 0, a->Resources * sizeof(BOOL));
   return S_OK;
}

static HRESULT APIENTRY
GetMultiplaneOverlayCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *a)
{
   memset(&a->MultiplaneOverlayCaps, 0, sizeof a->MultiplaneOverlayCaps);
   return S_OK;
}

static HRESULT APIENTRY
CheckMultiplaneOverlaySupport(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYSUPPORT *a)
{
   a->Supported = FALSE;
   return S_OK;
}

/* ---- device functions with other signatures than in D3D10 ---- */

static SIZE_T APIENTRY Stub(void) { return 0; }

static void APIENTRY
UpdateSubresource11(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub, const D3D10_DDI_BOX *box, const void *p,
                    UINT row, UINT depth, UINT CopyFlags)
{
   ResourceUpdateSubResourceUP(h, r, sub, box, p, row, depth);
}

static void APIENTRY
CopyRegion11(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hDst, UINT dstSub, UINT x, UINT y, UINT z,
             D3D10DDI_HRESOURCE hSrc, UINT srcSub, const D3D10_DDI_BOX *box, UINT CopyFlags)
{
   Resource *src = CastResource(hSrc);

   if (box && (box->right <= box->left || box->bottom <= box->top || box->back <= box->front))
      return;
   /* 11.1 allows overlapping copies inside one subresource: go through a temporary */
   if (hDst.pDrvPrivate == hSrc.pDrvPrivate && dstSub == srcSub && box && src->resource && !SpesIsNv12(src) &&
       x < box->right && box->left < x + (box->right - box->left) &&
       y < box->bottom && box->top < y + (box->bottom - box->top) &&
       z < box->back && box->front < z + (box->back - box->front)) {
      Device *pDevice = CastDevice(h);
      struct pipe_context *pipe = pDevice->pipe;
      struct pipe_resource t = *src->resource, *tmp;
      unsigned level = srcSub % (t.last_level + 1), layer = srcSub / (t.last_level + 1);
      struct pipe_box b;

      t.reference.count = 0;
      t.next = NULL;
      t.screen = NULL;
      t.width0 = box->right - box->left;
      t.height0 = box->bottom - box->top;
      t.depth0 = box->back - box->front;
      t.array_size = 1;
      t.last_level = 0;
      t.flags = 0;
      t.usage = PIPE_USAGE_DEFAULT;
      if (t.target == PIPE_TEXTURE_2D_ARRAY || t.target == PIPE_TEXTURE_CUBE || t.target == PIPE_TEXTURE_CUBE_ARRAY)
         t.target = PIPE_TEXTURE_2D;
      if (t.target == PIPE_TEXTURE_1D_ARRAY)
         t.target = PIPE_TEXTURE_1D;
      if (t.target != PIPE_BUFFER)
         t.bind = PIPE_BIND_SAMPLER_VIEW | (t.bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL));
      tmp = pDevice->screen->resource_create(pDevice->screen, &t);
      if (!tmp) {
         SetError(h, E_OUTOFMEMORY);
         return;
      }
      SpesStripsRestore(pDevice);
      u_box_3d(box->left, box->top, box->front + layer, t.width0, t.height0, t.depth0, &b);
      pipe->resource_copy_region(pipe, tmp, 0, 0, 0, 0, src->resource, level, &b);
      u_box_3d(0, 0, 0, t.width0, t.height0, t.depth0, &b);
      pipe->resource_copy_region(pipe, src->resource, level, x, y, z + layer, tmp, 0, &b);
      pipe_resource_reference(&tmp, NULL);
      return;
   }
   ResourceCopyRegion(h, hDst, dstSub, x, y, z, hSrc, srcSub, box);
}

#define CB11(name, stage)                                                                                      \
static void APIENTRY name(D3D10DDI_HDEVICE h, UINT start, UINT n, const D3D10DDI_HRESOURCE *b, const UINT *f, \
                          const UINT *c)                                                                       \
{ SpesSetConstantBuffers(stage, h, start, n, b, f, c); }
CB11(VsCb11, PIPE_SHADER_VERTEX)
CB11(GsCb11, PIPE_SHADER_GEOMETRY)
CB11(PsCb11, PIPE_SHADER_FRAGMENT)

static void APIENTRY
SetRenderTargets11(D3D10DDI_HDEVICE h, const D3D10DDI_HRENDERTARGETVIEW *rtv, UINT n, UINT clear,
                   D3D10DDI_HDEPTHSTENCILVIEW dsv, const D3D11DDI_HUNORDEREDACCESSVIEW *, const UINT *, UINT, UINT, UINT, UINT)
{
   SetRenderTargets(h, rtv, n, clear, dsv);
}

static BOOL APIENTRY
Flush11(D3D10DDI_HDEVICE h, UINT flags)
{
   struct pipe_context *pipe = CastPipeContext(h);
   pipe->flush(pipe, NULL, 0);
   return TRUE;
}

static void APIENTRY Relocate11(D3D10DDI_HDEVICE, D3D11_1DDI_DEVICEFUNCS *) {}

/* D3D11DDIARG_CREATERESOURCE only adds fields at the end */
#define SAME(a, b, m) static_assert(offsetof(a, m) == offsetof(b, m), "layout of " #m)
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, pMipInfoList);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, pInitialDataUP);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, ResourceDimension);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, BindFlags);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, MiscFlags);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, Format);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, SampleDesc);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, ArraySize);
SAME(D3D11DDIARG_CREATERESOURCE, D3D10DDIARG_CREATERESOURCE, pPrimaryDesc);
static_assert(sizeof(((D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *)0)->TexCube) >=
              sizeof(((D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *)0)->Tex2D), "TexCube is the largest view");
static_assert(sizeof(D3D11_1DDI_DEVICEFUNCS) >= sizeof(D3D10_1DDI_DEVICEFUNCS), "CreateDevice writes the old table first");

static SIZE_T APIENTRY
CalcResource11(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATERESOURCE *) { return sizeof(Resource); }

static void APIENTRY
CreateResource11(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATERESOURCE *c, D3D10DDI_HRESOURCE r, D3D10DDI_HRTRESOURCE rt)
{
   CreateResource(h, (const D3D10DDIARG_CREATERESOURCE *)c, r, rt);
}

static SIZE_T APIENTRY
CalcSrv11(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *) { return sizeof(ShaderResourceView); }

static void APIENTRY
CreateSrv11(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *c, D3D10DDI_HSHADERRESOURCEVIEW v,
            D3D10DDI_HRTSHADERRESOURCEVIEW rt)
{
   D3D10_1DDIARG_CREATESHADERRESOURCEVIEW a;
   memset(v.pDrvPrivate, 0, sizeof(ShaderResourceView));
   if (c->ResourceDimension == D3D11DDIRESOURCE_BUFFEREX) {   /* raw/structured views: not at level 10_0 */
      SetError(h, E_OUTOFMEMORY);
      return;
   }
   memset(&a, 0, sizeof a);
   a.hDrvResource = c->hDrvResource;
   a.Format = c->Format;
   a.ResourceDimension = c->ResourceDimension;
   memcpy(&a.TexCube, &c->TexCube, sizeof a.TexCube);   /* the largest member of both unions */
   CreateShaderResourceView1(h, &a, v, rt);
}

static SIZE_T APIENTRY
CalcDsv11(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *) { return sizeof(DepthStencilView); }

static void APIENTRY
CreateDsv11(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *c, D3D10DDI_HDEPTHSTENCILVIEW v,
            D3D10DDI_HRTDEPTHSTENCILVIEW rt)
{
   D3D10DDIARG_CREATEDEPTHSTENCILVIEW a;
   memset(&a, 0, sizeof a);
   a.hDrvResource = c->hDrvResource;
   a.Format = c->Format;
   a.ResourceDimension = c->ResourceDimension;
   memcpy(&a.Tex2D, &c->Tex2D, sizeof a.Tex2D);
   CreateDepthStencilView(h, &a, v, rt);
}

static SIZE_T APIENTRY
CalcBlend11(D3D10DDI_HDEVICE, const D3D11_1_DDI_BLEND_DESC *) { return sizeof(BlendState); }

static void APIENTRY
CreateBlend11(D3D10DDI_HDEVICE h, const D3D11_1_DDI_BLEND_DESC *c, D3D10DDI_HBLENDSTATE v, D3D10DDI_HRTBLENDSTATE rt)
{
   D3D10_1_DDI_BLEND_DESC a;
   memset(&a, 0, sizeof a);
   a.AlphaToCoverageEnable = c->AlphaToCoverageEnable;
   a.IndependentBlendEnable = c->IndependentBlendEnable;
   for (unsigned i = 0; i < ARRAY_SIZE(a.RenderTarget); i++) {
      a.RenderTarget[i].BlendEnable = c->RenderTarget[i].BlendEnable;
      a.RenderTarget[i].SrcBlend = c->RenderTarget[i].SrcBlend;
      a.RenderTarget[i].DestBlend = c->RenderTarget[i].DestBlend;
      a.RenderTarget[i].BlendOp = c->RenderTarget[i].BlendOp;
      a.RenderTarget[i].SrcBlendAlpha = c->RenderTarget[i].SrcBlendAlpha;
      a.RenderTarget[i].DestBlendAlpha = c->RenderTarget[i].DestBlendAlpha;
      a.RenderTarget[i].BlendOpAlpha = c->RenderTarget[i].BlendOpAlpha;
      a.RenderTarget[i].RenderTargetWriteMask = c->RenderTarget[i].RenderTargetWriteMask;
   }
   CreateBlendState1(h, &a, v, rt);
}

static SIZE_T APIENTRY
CalcRast11(D3D10DDI_HDEVICE, const D3D11_1_DDI_RASTERIZER_DESC *) { return sizeof(RasterizerState); }

static void APIENTRY
CreateRast11(D3D10DDI_HDEVICE h, const D3D11_1_DDI_RASTERIZER_DESC *c, D3D10DDI_HRASTERIZERSTATE v,
             D3D10DDI_HRTRASTERIZERSTATE rt)
{
   D3D10_DDI_RASTERIZER_DESC a;
   memset(&a, 0, sizeof a);
   a.FillMode = c->FillMode;
   a.CullMode = c->CullMode;
   a.FrontCounterClockwise = c->FrontCounterClockwise;
   a.DepthBias = c->DepthBias;
   a.DepthBiasClamp = c->DepthBiasClamp;
   a.SlopeScaledDepthBias = c->SlopeScaledDepthBias;
   a.DepthClipEnable = c->DepthClipEnable;
   a.ScissorEnable = c->ScissorEnable;
   a.MultisampleEnable = c->MultisampleEnable;
   a.AntialiasedLineEnable = c->AntialiasedLineEnable;
   CreateRasterizerState(h, &a, v, rt);
}

/* the frontend takes everything from the shader code; the signatures (another layout in 11.1) are not read */
static SIZE_T APIENTRY
CalcShader11(D3D10DDI_HDEVICE, const UINT *, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *) { return sizeof(Shader); }
static SIZE_T APIENTRY
CalcTess11(D3D10DDI_HDEVICE, const UINT *, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *) { return sizeof(Shader); }
static SIZE_T APIENTRY
CalcGsSo11(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *,
           const D3D11_1DDIARG_STAGE_IO_SIGNATURES *) { return sizeof(Shader); }

#define SHADER11(name, fn)                                                                                          \
static void APIENTRY name(D3D10DDI_HDEVICE h, const UINT *code, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER rt,          \
                          const D3D11_1DDIARG_STAGE_IO_SIGNATURES *)                                                \
{ fn(h, code, s, rt, NULL); }
SHADER11(CreateVs11, CreateVertexShader)
SHADER11(CreateGs11, CreateGeometryShader)
SHADER11(CreatePs11, CreatePixelShader)

static void APIENTRY
CreateGsSo11(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *c, D3D10DDI_HSHADER s,
             D3D10DDI_HRTSHADER rt, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *)
{
   D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT a;
   D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *e =
      (D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *)calloc(c->NumEntries ? c->NumEntries : 1, sizeof *e);
   if (!e) {
      memset(s.pDrvPrivate, 0, sizeof(Shader));
      SetError(h, E_OUTOFMEMORY);
      return;
   }
   memset(&a, 0, sizeof a);
   for (UINT i = 0; i < c->NumEntries; i++) {
      e[i].OutputSlot = c->pOutputStreamDecl[i].OutputSlot;
      e[i].RegisterIndex = c->pOutputStreamDecl[i].RegisterIndex;
      e[i].RegisterMask = c->pOutputStreamDecl[i].RegisterMask;
   }
   a.pShaderCode = c->pShaderCode;
   a.pOutputStreamDecl = e;
   a.NumEntries = c->NumEntries;
   a.StreamOutputStrideInBytes = c->NumStrides ? c->BufferStridesInBytes[0] : 0;
   CreateGeometryShaderWithStreamOutput(h, &a, s, rt, NULL);
   free(e);
}

/* never asked for at level 10_0, but the handle must stay destroyable */
static void APIENTRY
CreateNoShader11(D3D10DDI_HDEVICE h, const UINT *, D3D10DDI_HSHADER s, D3D10DDI_HRTSHADER,
                 const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *)
{
   memset(s.pDrvPrivate, 0, sizeof(Shader));
   SetError(h, E_OUTOFMEMORY);
}

#define IFACE11(name, fn)                                                                                    \
static void APIENTRY name(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER s, UINT, const UINT *, const D3D11DDIARG_POINTERDATA *) \
{ fn(h, s); }
IFACE11(VsIface11, VsSetShader)
IFACE11(GsIface11, GsSetShader)
IFACE11(PsIface11, PsSetShader)

static void APIENTRY
CreateQuery11(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY *c, D3D10DDI_HQUERY q, D3D10DDI_HRTQUERY rt)
{
   D3D10DDIARG_CREATEQUERY a = *c;
   if (a.Query == D3D11DDI_QUERY_PIPELINESTATS)
      a.Query = D3D10DDI_QUERY_PIPELINESTATS;   /* the 11 structure starts with the 10 one */
   else if (a.Query >= D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0 && a.Query <= D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM3)
      a.Query = D3D10DDI_QUERY_STREAMOUTPUTSTATS;
   else if (a.Query >= D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0 && a.Query <= D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM3)
      a.Query = D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE;
   CreateQuery(h, &a, q, rt);
}

static void APIENTRY
QueryGetData11(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY q, void *p, UINT size, UINT flags)
{
   if (p && size)
      memset(p, 0, size);
   QueryGetData(h, q, p, size, flags);
}

static void APIENTRY
CheckFormatSupport11(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT *caps)
{
   Device *pDevice = CastDevice(h);
   struct pipe_screen *screen = pDevice->screen;

   CheckFormatSupport(h, f, caps);
   if (!(*caps & D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED)) {
      enum pipe_format pf = FormatTranslate(f, false);
      if (screen->is_format_supported(screen, pf, PIPE_BUFFER, 0, 0, PIPE_BIND_VERTEX_BUFFER))
         *caps |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
      if (screen->is_format_supported(screen, pf, PIPE_BUFFER, 0, 0, PIPE_BIND_SAMPLER_VIEW))
         *caps |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
   }
   *caps = SpesVideoFormatCaps(pDevice, f, *caps);
}

static void APIENTRY
CheckDirectFlip11(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, D3D10DDI_HRESOURCE, UINT, BOOL *p) { *p = FALSE; }

static void APIENTRY
ClearView11(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE type, void *view, const FLOAT c[4], const D3D10_DDI_RECT *r, UINT n)
{
   Device *pDevice = CastDevice(h);
   struct pipe_context *pipe = pDevice->pipe;

   if (type == D3D10DDI_HT_RENDERTARGETVIEW) {
      D3D10DDI_HRENDERTARGETVIEW v;
      v.pDrvPrivate = view;
      if (!r || !n) {
         FLOAT color[4] = { c[0], c[1], c[2], c[3] };
         ClearRenderTargetView(h, v, color);
         return;
      }
      struct pipe_surface *s = CastPipeRenderTargetView(v);
      if (!s)
         return;
      SpesStripsRestore(pDevice);
      union pipe_color_union color;
      for (int i = 0; i < 4; i++) {
         if (util_format_is_pure_sint(s->format))
            color.i[i] = (int)c[i];
         else if (util_format_is_pure_uint(s->format))
            color.ui[i] = c[i] > 0 ? (unsigned)c[i] : 0;
         else
            color.f[i] = c[i];
      }
      for (UINT i = 0; i < n; i++) {
         int x0 = MAX2(r[i].left, 0), y0 = MAX2(r[i].top, 0);
         int x1 = MIN2(r[i].right, (LONG)s->width), y1 = MIN2(r[i].bottom, (LONG)s->height);
         if (x1 > x0 && y1 > y0)
            pipe->clear_render_target(pipe, s, &color, x0, y0, x1 - x0, y1 - y0, true);
      }
   } else if (type == D3D10DDI_HT_DEPTHSTENCILVIEW) {
      D3D10DDI_HDEPTHSTENCILVIEW v;
      v.pDrvPrivate = view;
      if (!r || !n) {
         ClearDepthStencilView(h, v, D3D10_DDI_CLEAR_DEPTH, c[0], 0);
         return;
      }
      struct pipe_surface *s = CastPipeDepthStencilView(v);
      for (UINT i = 0; s && i < n; i++) {
         int x0 = MAX2(r[i].left, 0), y0 = MAX2(r[i].top, 0);
         int x1 = MIN2(r[i].right, (LONG)s->width), y1 = MIN2(r[i].bottom, (LONG)s->height);
         if (x1 > x0 && y1 > y0)
            pipe->clear_depth_stencil(pipe, s, PIPE_CLEAR_DEPTH, c[0], 0, x0, y0, x1 - x0, y1 - y0, true);
      }
   } else if (!SpesVideoClearView(pDevice, type, view, c)) {
      SpesWddmLogf("ClearView of handle type %d is not supported\n", (int)type);
   }
}

static HRESULT APIENTRY
RetrieveSubObject(D3D10DDI_HDEVICE h, UINT32 id, SIZE_T inSize, void *in, SIZE_T outSize, void *out)
{
   SpesWddmLogf("RetrieveSubObject %u in %u out %u\n", id, (unsigned)inSize, (unsigned)outSize);
   if (id != D3D11_1DDI_VIDEO_FUNCTIONS || inSize < sizeof(D3D11_1DDI_VIDEO_INPUT) || !in)
      return E_INVALIDARG;
   D3D11_1DDI_VIDEO_INPUT *v = (D3D11_1DDI_VIDEO_INPUT *)in;
   if (!v->Relocate)
      SpesFillVideo(v->p11VideoDeviceFuncs);
   return S_OK;
}

void
SpesFillDevice11(D3D10DDIARG_CREATEDEVICE *pCreateData)
{
   D3D11_1DDI_DEVICEFUNCS *f = pCreateData->p11_1DeviceFuncs;

   /* every entry gets something callable first (the caller cleans up the stack, so one stub fits all) */
   for (unsigned i = 0; i < sizeof(*f) / sizeof(void *); i++)
      ((void **)f)[i] = (void *)Stub;

   f->pfnDefaultConstantBufferUpdateSubresourceUP = UpdateSubresource11;
   f->pfnVsSetConstantBuffers = VsCb11;
   f->pfnPsSetShaderResources = PsSetShaderResources;
   f->pfnPsSetShader = PsSetShader;
   f->pfnPsSetSamplers = PsSetSamplers;
   f->pfnVsSetShader = VsSetShader;
   f->pfnDrawIndexed = DrawIndexed;
   f->pfnDraw = Draw;
   f->pfnDynamicIABufferMapNoOverwrite = ResourceMap;
   f->pfnDynamicIABufferUnmap = ResourceUnmap;
   f->pfnDynamicConstantBufferMapDiscard = ResourceMap;
   f->pfnDynamicIABufferMapDiscard = ResourceMap;
   f->pfnDynamicConstantBufferUnmap = ResourceUnmap;
   f->pfnPsSetConstantBuffers = PsCb11;
   f->pfnIaSetInputLayout = IaSetInputLayout;
   f->pfnIaSetVertexBuffers = IaSetVertexBuffers;
   f->pfnIaSetIndexBuffer = IaSetIndexBuffer;
   f->pfnDrawIndexedInstanced = DrawIndexedInstanced;
   f->pfnDrawInstanced = DrawInstanced;
   f->pfnDynamicResourceMapDiscard = ResourceMap;
   f->pfnDynamicResourceUnmap = ResourceUnmap;
   f->pfnGsSetConstantBuffers = GsCb11;
   f->pfnGsSetShader = GsSetShader;
   f->pfnIaSetTopology = IaSetTopology;
   f->pfnStagingResourceMap = ResourceMap;
   f->pfnStagingResourceUnmap = ResourceUnmap;
   f->pfnVsSetShaderResources = VsSetShaderResources;
   f->pfnVsSetSamplers = VsSetSamplers;
   f->pfnGsSetShaderResources = GsSetShaderResources;
   f->pfnGsSetSamplers = GsSetSamplers;
   f->pfnSetRenderTargets = SetRenderTargets11;
   f->pfnShaderResourceViewReadAfterWriteHazard = ShaderResourceViewReadAfterWriteHazard;
   f->pfnResourceReadAfterWriteHazard = ResourceReadAfterWriteHazard;
   f->pfnSetBlendState = SetBlendState;
   f->pfnSetDepthStencilState = SetDepthStencilState;
   f->pfnSetRasterizerState = SetRasterizerState;
   f->pfnQueryEnd = QueryEnd;
   f->pfnQueryBegin = QueryBegin;
   f->pfnResourceCopyRegion = CopyRegion11;
   f->pfnResourceUpdateSubresourceUP = UpdateSubresource11;
   f->pfnSoSetTargets = SoSetTargets;
   f->pfnDrawAuto = DrawAuto;
   f->pfnSetViewports = SetViewports;
   f->pfnSetScissorRects = SetScissorRects;
   f->pfnClearRenderTargetView = ClearRenderTargetView;
   f->pfnClearDepthStencilView = ClearDepthStencilView;
   f->pfnSetPredication = SetPredication;
   f->pfnQueryGetData = QueryGetData11;
   f->pfnFlush = Flush11;
   f->pfnGenMips = GenMips;
   f->pfnResourceCopy = ResourceCopy;
   f->pfnResourceResolveSubresource = ResourceResolveSubResource;
   f->pfnResourceMap = ResourceMap;
   f->pfnResourceUnmap = ResourceUnmap;
   f->pfnResourceIsStagingBusy = ResourceIsStagingBusy;
   f->pfnRelocateDeviceFuncs = Relocate11;
   f->pfnCalcPrivateResourceSize = CalcResource11;
   f->pfnCalcPrivateOpenedResourceSize = CalcPrivateOpenedResourceSize;
   f->pfnCreateResource = CreateResource11;
   f->pfnOpenResource = OpenResource;
   f->pfnDestroyResource = DestroyResource;
   f->pfnCalcPrivateShaderResourceViewSize = CalcSrv11;
   f->pfnCreateShaderResourceView = CreateSrv11;
   f->pfnDestroyShaderResourceView = DestroyShaderResourceView;
   f->pfnCalcPrivateRenderTargetViewSize = CalcPrivateRenderTargetViewSize;
   f->pfnCreateRenderTargetView = CreateRenderTargetView;
   f->pfnDestroyRenderTargetView = DestroyRenderTargetView;
   f->pfnCalcPrivateDepthStencilViewSize = CalcDsv11;
   f->pfnCreateDepthStencilView = CreateDsv11;
   f->pfnDestroyDepthStencilView = DestroyDepthStencilView;
   f->pfnCalcPrivateElementLayoutSize = CalcPrivateElementLayoutSize;
   f->pfnCreateElementLayout = CreateElementLayout;
   f->pfnDestroyElementLayout = DestroyElementLayout;
   f->pfnCalcPrivateBlendStateSize = CalcBlend11;
   f->pfnCreateBlendState = CreateBlend11;
   f->pfnDestroyBlendState = DestroyBlendState;
   f->pfnCalcPrivateDepthStencilStateSize = CalcPrivateDepthStencilStateSize;
   f->pfnCreateDepthStencilState = CreateDepthStencilState;
   f->pfnDestroyDepthStencilState = DestroyDepthStencilState;
   f->pfnCalcPrivateRasterizerStateSize = CalcRast11;
   f->pfnCreateRasterizerState = CreateRast11;
   f->pfnDestroyRasterizerState = DestroyRasterizerState;
   f->pfnCalcPrivateShaderSize = CalcShader11;
   f->pfnCreateVertexShader = CreateVs11;
   f->pfnCreateGeometryShader = CreateGs11;
   f->pfnCreatePixelShader = CreatePs11;
   f->pfnCalcPrivateGeometryShaderWithStreamOutput = CalcGsSo11;
   f->pfnCreateGeometryShaderWithStreamOutput = CreateGsSo11;
   f->pfnDestroyShader = DestroyShader;
   f->pfnCalcPrivateSamplerSize = CalcPrivateSamplerSize;
   f->pfnCreateSampler = CreateSampler;
   f->pfnDestroySampler = DestroySampler;
   f->pfnCalcPrivateQuerySize = CalcPrivateQuerySize;
   f->pfnCreateQuery = CreateQuery11;
   f->pfnDestroyQuery = DestroyQuery;
   f->pfnCheckFormatSupport = CheckFormatSupport11;
   f->pfnCheckMultisampleQualityLevels = CheckMultisampleQualityLevels;
   f->pfnCheckCounterInfo = CheckCounterInfo;
   f->pfnCheckCounter = CheckCounter;
   f->pfnDestroyDevice = DestroyDevice;
   f->pfnSetTextFilterSize = SetTextFilterSize;
   f->pfnResourceConvert = ResourceCopy;
   f->pfnResourceConvertRegion = CopyRegion11;
   f->pfnCreateHullShader = CreateNoShader11;
   f->pfnCreateDomainShader = CreateNoShader11;
   f->pfnCalcPrivateTessellationShaderSize = CalcTess11;
   f->pfnPsSetShaderWithIfaces = PsIface11;
   f->pfnVsSetShaderWithIfaces = VsIface11;
   f->pfnGsSetShaderWithIfaces = GsIface11;
   f->pfnDynamicConstantBufferMapNoOverwrite = ResourceMap;
   f->pfnCheckDirectFlipSupport = CheckDirectFlip11;
   f->pfnClearView = ClearView11;

   if (pCreateData->ppfnRetrieveSubObject)
      *pCreateData->ppfnRetrieveSubObject = RetrieveSubObject;

   DXGI1_2_DDI_BASE_FUNCTIONS *g = pCreateData->DXGIBaseDDI.pDXGIDDIBaseFunctions3;
   g->pfnResolveSharedResource = ResolveSharedResource;
   g->pfnBlt1 = Blt1;
   g->pfnOfferResources = OfferResources;
   g->pfnReclaimResources = ReclaimResources;
   g->pfnGetMultiplaneOverlayCaps = GetMultiplaneOverlayCaps;
   g->pfnGetMultiplaneOverlayFilterRange = NULL;
   g->pfnCheckMultiplaneOverlaySupport = CheckMultiplaneOverlaySupport;
   g->pfnPresentMultiplaneOverlay = NULL;
}
