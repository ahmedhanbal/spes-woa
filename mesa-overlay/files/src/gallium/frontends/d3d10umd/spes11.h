/* SpesGpu: D3D11.1 DDI (Ddi11.cpp) and D3D11 video (Video.cpp) on top of the D3D10 frontend. */
#pragma once

#include "State.h"

/* NV12 textures are two pipe resources (R8 luma, R8G8 chroma) and/or system memory (staging, dynamic maps).
 * Decoder buffers are system memory only: the CPU writes and reads them, the GPU never does. */
static inline bool SpesIsNv12(const Resource *r) { return r && r->Format == DXGI_FORMAT_NV12; }
bool SpesCreateSpecial(Device *pDevice, const D3D10DDIARG_CREATERESOURCE *pCreate, Resource *pResource, HRESULT *phr);
void SpesDestroySpecial(Device *pDevice, Resource *pResource);
bool SpesMapSpecial(Resource *pResource, UINT sub, D3D10DDI_MAPPED_SUBRESOURCE *pMapped);
bool SpesUnmapSpecial(Device *pDevice, Resource *pResource, UINT sub);
bool SpesCopySpecial(Device *pDevice, Resource *dst, UINT dstSub, UINT dx, UINT dy, Resource *src, UINT srcSub,
                     const D3D10_DDI_BOX *box);
bool SpesUpdateSpecial(Device *pDevice, Resource *dst, UINT sub, const D3D10_DDI_BOX *box, const void *data, UINT pitch);
void SpesNv12Write(Device *pDevice, Resource *r, UINT layer, UINT x, UINT y, UINT w, UINT h,
                   const uint8_t *luma, UINT lumaPitch, const uint8_t *chroma, UINT chromaPitch);

/* Device.cpp */
void APIENTRY DestroyDevice(D3D10DDI_HDEVICE hDevice);
void APIENTRY CheckFormatSupport(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pFormatCaps);
void APIENTRY CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT SampleCount,
                                            UINT *pNumQualityLevels);
void APIENTRY SetTextFilterSize(D3D10DDI_HDEVICE hDevice, UINT Width, UINT Height);

/* Ddi11.cpp */
void SpesFillDevice11(D3D10DDIARG_CREATEDEVICE *pCreateData);
HRESULT SpesGetCaps11(const D3D10_2DDIARG_GETCAPS *pData);
unsigned SpesD3D11Level(void);   /* registry D3D11Ddi: 0 off, 1 every process except dwm.exe, 2 every process */
HRESULT SpesDxgiBlt(DXGI_DDI_HDEVICE hDevice, DXGI_DDI_HRESOURCE hDst, UINT dstSub, const RECT *dst,
                    DXGI_DDI_HRESOURCE hSrc, UINT srcSub, const RECT *src);

/* Video.cpp */
void SpesFillVideo(D3D11_1DDI_VIDEODEVICEFUNCS *f);
void SpesVideoDestroy(Device *pDevice);
UINT SpesVideoFormatCaps(Device *pDevice, DXGI_FORMAT Format, UINT caps);
bool SpesVideoClearView(Device *pDevice, D3D11DDI_HANDLETYPE type, void *view, const FLOAT c[4]);

/* Shader.cpp */
void SpesSetConstantBuffers(enum pipe_shader_type type, D3D10DDI_HDEVICE hDevice, UINT start, UINT num,
                            const D3D10DDI_HRESOURCE *phBuffers, const UINT *pFirst, const UINT *pNum);
