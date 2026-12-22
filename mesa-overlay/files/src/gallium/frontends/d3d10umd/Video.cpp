/*
 * SpesGpu: D3D11 video (ID3D11VideoDevice / ID3D11VideoContext). SPDX-License-Identifier: MIT
 *
 * Decoder: DXVA H.264 and VP9 on the Venus firmware through SpesVenus. Venus parses whole streams itself, so for
 * H.264 the SPS and PPS that DXVA leaves out are written again from the DXVA picture parameters.
 * HEVC is not offered: its slices use reference picture sets of the SPS, which DXVA does not hand over.
 * Processor: NV12 or RGB to RGB with scaling, drawn on a gallium context of its own so the app's state stays as it is.
 */
#include <initguid.h>
#include "spes11.h"
#include "Format.h"

#include <winioctl.h>
#include "spes_venus_if.h"

#include "tgsi/tgsi_text.h"
#include "tgsi/tgsi_ureg.h"
#include "util/u_draw.h"
#include "util/u_draw_quad.h"
#include "util/u_math.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"
#include "util/u_upload_mgr.h"

/* The structures of dxva.h that are needed here, byte for byte. The header itself does not compile with clang in C++:
 * its colour masks shift negative numbers in enum constants. */
#pragma pack(push, 1)
struct DXVA_PicParams_H264
{
   USHORT wFrameWidthInMbsMinus1, wFrameHeightInMbsMinus1;
   UCHAR CurrPic, num_ref_frames;
   USHORT field_pic_flag : 1, MbaffFrameFlag : 1, residual_colour_transform_flag : 1, sp_for_switch_flag : 1,
          chroma_format_idc : 2, RefPicFlag : 1, constrained_intra_pred_flag : 1, weighted_pred_flag : 1,
          weighted_bipred_idc : 2, MbsConsecutiveFlag : 1, frame_mbs_only_flag : 1, transform_8x8_mode_flag : 1,
          MinLumaBipredSize8x8Flag : 1, IntraPicFlag : 1;
   UCHAR bit_depth_luma_minus8, bit_depth_chroma_minus8;
   USHORT Reserved16Bits;
   UINT StatusReportFeedbackNumber;
   UCHAR RefFrameList[16];
   INT CurrFieldOrderCnt[2], FieldOrderCntList[16][2];
   signed char pic_init_qs_minus26, chroma_qp_index_offset, second_chroma_qp_index_offset;
   UCHAR ContinuationFlag;
   signed char pic_init_qp_minus26;
   UCHAR num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1, Reserved8BitsA;
   USHORT FrameNumList[16];
   UINT UsedForReferenceFlags;
   USHORT NonExistingFrameFlags, frame_num;
   UCHAR log2_max_frame_num_minus4, pic_order_cnt_type, log2_max_pic_order_cnt_lsb_minus4, delta_pic_order_always_zero_flag;
   UCHAR direct_8x8_inference_flag, entropy_coding_mode_flag, pic_order_present_flag, num_slice_groups_minus1;
   UCHAR slice_group_map_type, deblocking_filter_control_present_flag, redundant_pic_cnt_present_flag, Reserved8BitsB;
   USHORT slice_group_change_rate_minus1;
   UCHAR SliceGroupMap[810];
};
struct DXVA_Qmatrix_H264 { UCHAR bScalingLists4x4[6][16], bScalingLists8x8[2][64]; };
struct DXVA_Slice_H264_Short { UINT BSNALunitDataLocation, SliceBytesInBuffer; USHORT wBadSliceChopping; };
#pragma pack(pop)
static_assert(offsetof(DXVA_PicParams_H264, bit_depth_luma_minus8) == 8, "DXVA layout");
static_assert(sizeof(DXVA_PicParams_H264) == 1040, "DXVA layout");
static_assert(sizeof(DXVA_Slice_H264_Short) == 10, "DXVA layout");

DEFINE_GUID(SPES_NoEncrypt, 0x1b81bed0, 0xa0c7, 0x11d3, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5);

#define MAX_STREAMS   8
#define MAX_PENDING   16
#define MAX_BITSTREAM (1024 * 1024 - 16384)   /* SpesVenus takes 1 MB per picture, incl. SPS and PPS */

struct VideoView   /* decoder output, processor input and processor output views */
{
   Resource *resource;
   UINT layer, level;
};

struct Pending
{
   ULONGLONG tag;
   Resource planes;   /* only resource, chroma, specialW/H and Format are used; holds references */
   UINT layer;
};

struct Decoder
{
   HANDLE dev;
   bool h264;
   UINT width, height;
   VideoView *target;
   uint8_t *pic, *qm, *slices, *bits;   /* copies of the DXVA buffers of the current picture */
   UINT picSize, qmSize, slicesSize, bitsSize, bitsCap;
   uint8_t *in, *out;                   /* DECODE_IN and DECODE_OUT buffers */
   UINT inCap, outCap;
   ULONGLONG nextTag;
   uint8_t sps[64], pps[256][512];
   UINT spsSize, ppsSize[256];
   Pending pending[MAX_PENDING];
   unsigned misses, frames;
   bool haveFrame;                      /* out holds the last decoded picture */
   bool failed;
};

struct ProcessorEnum { D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC desc; };

struct ProcessorStream
{
   bool srcSet, dstSet;
   RECT src, dst;
   D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE space;
};

struct Processor
{
   bool targetSet;
   RECT target;
   float background[4];
   D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE space;
   ProcessorStream stream[MAX_STREAMS];
};

struct SpesVideo   /* per device, made at the first Blt */
{
   struct pipe_context *pipe;
   struct cso_context *cso;
   void *vs, *fsYuv, *fsRgb;
};

/* ---- bit writer for the parameter sets ---- */

struct Bits { uint8_t raw[1024]; unsigned n; };

static void
put(Bits *b, unsigned v, unsigned count)
{
   while (count--) {
      if (b->n < sizeof(b->raw) * 8) {
         if (!(b->n & 7))
            b->raw[b->n >> 3] = 0;
         b->raw[b->n >> 3] |= ((v >> count) & 1) << (7 - (b->n & 7));
         b->n++;
      }
   }
}

static void
ue(Bits *b, unsigned v)
{
   unsigned len = util_logbase2(v + 1);
   put(b, 0, len);
   put(b, v + 1, len + 1);
}

static void
se(Bits *b, int v)
{
   ue(b, v > 0 ? 2 * v - 1 : -2 * v);
}

/* start code + NAL header + payload with emulation prevention; returns the size, 0 = does not fit */
static UINT
nal(Bits *b, uint8_t header, uint8_t *out, UINT cap)
{
   UINT n = 0, zeros = 0;
   put(b, 1, 1);
   while (b->n & 7)
      put(b, 0, 1);
   const uint8_t start[5] = { 0, 0, 0, 1, header };
   if (cap < sizeof(start))
      return 0;
   memcpy(out, start, sizeof(start));
   n = sizeof(start);
   for (unsigned i = 0; i < b->n / 8; i++) {
      if (n + 2 > cap)
         return 0;
      if (zeros >= 2 && b->raw[i] <= 3) {
         out[n++] = 3;
         zeros = 0;
      }
      out[n++] = b->raw[i];
      zeros = b->raw[i] ? 0 : zeros + 1;
   }
   return n;
}

static UINT
writeSps(const DXVA_PicParams_H264 *p, uint8_t *out, UINT cap)
{
   Bits b;
   UINT w = p->wFrameWidthInMbsMinus1 + 1, h = p->wFrameHeightInMbsMinus1 + 1;
   UINT dpb = w * h * MAX2(p->num_ref_frames, 1);
   /* the real level is not in the DXVA data: the smallest one from 4.0 up whose picture buffer fits */
   unsigned level = dpb <= 32768 && w * h <= 8192 ? 40 : dpb <= 34816 && w * h <= 8704 ? 42 :
                    dpb <= 110400 && w * h <= 22080 ? 50 : 51;
   b.n = 0;
   put(&b, 100, 8);   /* High: a superset of what the DXVA profile covers */
   put(&b, 0, 8);
   put(&b, level, 8);
   ue(&b, 0);
   ue(&b, p->chroma_format_idc);
   ue(&b, p->bit_depth_luma_minus8);
   ue(&b, p->bit_depth_chroma_minus8);
   put(&b, 0, 2);     /* no lossless bypass, scaling lists are in the PPS */
   ue(&b, p->log2_max_frame_num_minus4);
   ue(&b, p->pic_order_cnt_type);
   if (p->pic_order_cnt_type == 0) {
      ue(&b, p->log2_max_pic_order_cnt_lsb_minus4);
   } else if (p->pic_order_cnt_type == 1) {   /* its offsets are not in the DXVA data */
      put(&b, p->delta_pic_order_always_zero_flag, 1);
      se(&b, 0);
      se(&b, 0);
      ue(&b, 0);
   }
   ue(&b, p->num_ref_frames);
   put(&b, 1, 1);     /* gaps in frame_num allowed */
   ue(&b, w - 1);
   ue(&b, (p->frame_mbs_only_flag ? h : h / 2) - 1);
   put(&b, p->frame_mbs_only_flag, 1);
   if (!p->frame_mbs_only_flag)
      put(&b, p->MbaffFrameFlag, 1);
   put(&b, p->direct_8x8_inference_flag, 1);
   put(&b, 0, 1);     /* no cropping: the app crops */
   put(&b, 1, 1);     /* VUI: only the bitstream restriction, so that nothing waits for reordering */
   put(&b, 0, 1); put(&b, 0, 1); put(&b, 0, 1); put(&b, 0, 1); put(&b, 0, 1);   /* aspect .. timing */
   put(&b, 0, 1); put(&b, 0, 1); put(&b, 0, 1);                                 /* HRDs, pic_struct */
   put(&b, 1, 1);
   put(&b, 1, 1);
   ue(&b, 0);
   ue(&b, 0);
   ue(&b, 16);
   ue(&b, 16);
   ue(&b, 0);
   ue(&b, MAX2(p->num_ref_frames, 1));
   return nal(&b, 0x67, out, cap);
}

static void
scalingList(Bits *b, const UCHAR *list, unsigned count)   /* DXVA lists are in zig-zag order, like the bitstream */
{
   int last = 8;
   put(b, 1, 1);
   for (unsigned i = 0; i < count; i++) {
      se(b, (int8_t)(list[i] - last));
      last = list[i];
   }
}

static UINT
writePps(const DXVA_PicParams_H264 *p, const DXVA_Qmatrix_H264 *q, unsigned id, uint8_t *out, UINT cap)
{
   Bits b;
   bool flat = true;
   if (q) {
      const UCHAR *m = (const UCHAR *)q;
      for (unsigned i = 0; i < sizeof(*q); i++)
         flat = flat && m[i] == 16;
      for (unsigned i = 0; i < sizeof(*q); i++)
         if (!m[i])
            flat = true;   /* not a valid list */
   }
   b.n = 0;
   ue(&b, id);
   ue(&b, 0);
   put(&b, p->entropy_coding_mode_flag, 1);
   put(&b, p->pic_order_present_flag, 1);
   ue(&b, 0);
   ue(&b, p->num_ref_idx_l0_active_minus1);
   ue(&b, p->num_ref_idx_l1_active_minus1);
   put(&b, p->weighted_pred_flag, 1);
   put(&b, p->weighted_bipred_idc, 2);
   se(&b, p->pic_init_qp_minus26);
   se(&b, p->pic_init_qs_minus26);
   se(&b, p->chroma_qp_index_offset);
   put(&b, p->deblocking_filter_control_present_flag, 1);
   put(&b, p->constrained_intra_pred_flag, 1);
   put(&b, p->redundant_pic_cnt_present_flag, 1);
   put(&b, p->transform_8x8_mode_flag, 1);
   put(&b, !flat, 1);
   if (!flat) {
      for (unsigned i = 0; i < 6; i++)
         scalingList(&b, q->bScalingLists4x4[i], 16);
      if (p->transform_8x8_mode_flag)
         for (unsigned i = 0; i < 2; i++)
            scalingList(&b, q->bScalingLists8x8[i], 64);
   }
   se(&b, p->second_chroma_qp_index_offset);
   return nal(&b, 0x68, out, cap);
}

/* reader for slice and frame headers; skips emulation prevention bytes if asked */
struct Reader { const uint8_t *p; UINT size, bit; };

static unsigned
get(Reader *r, unsigned count)
{
   unsigned v = 0;
   while (count--) {
      UINT byte = r->bit >> 3;
      v = (v << 1) | (byte < r->size ? (r->p[byte] >> (7 - (r->bit & 7))) & 1 : 0);
      r->bit++;
   }
   return v;
}

static unsigned
getUe(Reader *r)
{
   unsigned zeros = 0;
   while (zeros < 31 && r->bit < r->size * 8 && !get(r, 1))
      zeros++;
   return (1u << zeros) - 1 + get(r, zeros);
}

/* ---- decoder ---- */

static bool
venusIoctl(HANDLE dev, DWORD code, void *in, DWORD inSize, void *out, DWORD outSize, DWORD *got)
{
   DWORD n = 0;
   BOOL ok = DeviceIoControl(dev, code, in, inSize, out, outSize, &n, NULL);
   if (got)
      *got = n;
   return ok != FALSE;
}

static void
releasePending(Pending *p)
{
   pipe_resource_reference(&p->planes.resource, NULL);
   pipe_resource_reference(&p->planes.chroma, NULL);
   p->tag = 0;
}

static void
decoderFree(Decoder *d)
{
   if (d->dev && d->dev != INVALID_HANDLE_VALUE) {
      CloseHandle(d->dev);   /* also ends the session */
   }
   for (unsigned i = 0; i < MAX_PENDING; i++)
      releasePending(&d->pending[i]);
   free(d->pic);
   free(d->qm);
   free(d->slices);
   free(d->bits);
   free(d->in);
   free(d->out);
   memset(d, 0, sizeof *d);
}

static bool
keep(uint8_t **p, UINT *size, const uint8_t *data, UINT n)
{
   free(*p);
   *p = (uint8_t *)malloc(n ? n : 1);
   *size = *p ? n : 0;
   if (*p)
      memcpy(*p, data, n);
   return *p != NULL;
}

static bool
append(Decoder *d, UINT *n, const void *data, UINT size)
{
   if (*n + size > d->inCap || *n + size < *n)
      return false;
   memcpy(d->in + *n, data, size);
   *n += size;
   return true;
}

/* writes the access unit behind the DECODE_IN header; returns the size incl. header, 0 = cannot be decoded */
static UINT
buildH264(Decoder *d)
{
   DXVA_PicParams_H264 p;
   UINT n = sizeof(VENUS_DECODE_IN_HDR);

   if (d->picSize < sizeof p || !d->slicesSize)
      return 0;
   memcpy(&p, d->pic, sizeof p);
   if (p.field_pic_flag || p.num_slice_groups_minus1 || p.chroma_format_idc != 1 || p.bit_depth_luma_minus8) {
      SpesWddmLogf("H.264: fields, slice groups and other formats than 8 bit 4:2:0 are not supported\n");
      return 0;
   }
   uint8_t sps[sizeof d->sps];
   UINT spsSize = writeSps(&p, sps, sizeof sps);
   if (!spsSize)
      return 0;
   if (spsSize != d->spsSize || memcmp(sps, d->sps, spsSize)) {
      memcpy(d->sps, sps, spsSize);
      d->spsSize = spsSize;
      memset(d->ppsSize, 0, sizeof d->ppsSize);   /* a new SPS needs its PPSs again */
      if (!append(d, &n, sps, spsSize))
         return 0;
   }

   const DXVA_Slice_H264_Short *s = (const DXVA_Slice_H264_Short *)d->slices;
   const UINT count = d->slicesSize / sizeof *s;
   for (int pass = 0; pass < 2; pass++) {   /* first the parameter sets, then the slices */
      for (UINT i = 0; i < count; i++) {
         UINT at = s[i].BSNALunitDataLocation, size = s[i].SliceBytesInBuffer;
         if (s[i].wBadSliceChopping || at >= d->bitsSize || size > d->bitsSize - at || size < 5) {
            SpesWddmLogf("H.264: slice %u of %u is cut (at %u size %u of %u)\n", i, count, at, size, d->bitsSize);
            return 0;
         }
         const uint8_t *b = d->bits + at;
         const UINT code = !b[0] && !b[1] && b[2] == 1 ? 3 : !b[0] && !b[1] && !b[2] && b[3] == 1 ? 4 : 0;
         if (pass) {
            static const uint8_t start[4] = { 0, 0, 0, 1 };
            if (!append(d, &n, start, 4) || !append(d, &n, b + code, size - code))
               return 0;
            continue;
         }
         /* first_mb, slice_type and pps_id are at most a few bytes: undo emulation prevention there */
         uint8_t head[24];
         UINT hn = 0, zeros = 0;
         for (UINT k = code + 1; k < size && hn < sizeof head; k++) {
            if (zeros >= 2 && b[k] == 3) {
               zeros = 0;
               continue;
            }
            zeros = b[k] ? 0 : zeros + 1;
            head[hn++] = b[k];
         }
         Reader r = { head, hn, 0 };
         getUe(&r);
         getUe(&r);
         unsigned id = getUe(&r);
         uint8_t pps[sizeof d->pps[0]];
         if (id > 255)
            return 0;
         UINT ppsSize = writePps(&p, d->qmSize >= sizeof(DXVA_Qmatrix_H264) ? (const DXVA_Qmatrix_H264 *)d->qm : NULL,
                                 id, pps, sizeof pps);
         if (!ppsSize)
            return 0;
         if (ppsSize != d->ppsSize[id] || memcmp(pps, d->pps[id], ppsSize)) {
            memcpy(d->pps[id], pps, ppsSize);
            d->ppsSize[id] = ppsSize;
            if (!append(d, &n, pps, ppsSize))
               return 0;
         }
      }
   }
   return n;
}

/* *shown: whether the frame comes out of the decoder by itself */
static UINT
buildVp9(Decoder *d, bool *shown)
{
   UINT n = sizeof(VENUS_DECODE_IN_HDR);
   if (!d->bitsSize)
      return 0;
   Reader r = { d->bits, d->bitsSize, 0 };
   if (get(&r, 2) != 2) {
      SpesWddmLogf("VP9: no frame marker\n");
      return 0;
   }
   get(&r, 2);                       /* profile 0 */
   const bool existing = get(&r, 1); /* show_existing_frame */
   if (!existing) {
      get(&r, 1);
      *shown = get(&r, 1);
   }
   return append(d, &n, d->bits, d->bitsSize) ? n : 0;
}

/* reads one frame if there is one and puts it into the texture it belongs to; 1 = got tag, 0 = other frame, -1 = none */
static int
fetch(Device *pDevice, Decoder *d, ULONGLONG tag)
{
   VENUS_DECODE_OUT_HDR *h = (VENUS_DECODE_OUT_HDR *)d->out;
   DWORD got = 0;

   if (!venusIoctl(d->dev, IOCTL_VENUS_DECODE_OUT, NULL, 0, d->out, d->outCap, &got) || got < sizeof *h || h->Status)
      return -1;
   if (sizeof *h + (size_t)h->YStride * h->YScanlines + (size_t)h->YStride * ((h->Height + 1) / 2) > got) {
      SpesWddmLogf("Venus: frame %ux%u stride %u/%u is cut at %lu bytes\n", h->Width, h->Height, h->YStride, h->YScanlines, got);
      return -1;
   }
   d->haveFrame = true;
   for (unsigned i = 0; i < MAX_PENDING; i++) {
      Pending *p = &d->pending[i];
      if (p->tag && p->tag == h->TimestampUs) {
         const uint8_t *luma = d->out + sizeof *h;
         SpesNv12Write(pDevice, &p->planes, p->layer, 0, 0, h->Width, h->Height, luma, h->YStride,
                       luma + (size_t)h->YStride * h->YScanlines, h->YStride);
         releasePending(p);
         return h->TimestampUs == tag ? 1 : 0;
      }
   }
   return 0;
}

static void
decodeFrame(Device *pDevice, Decoder *d)
{
   bool shown = true;
   Resource *t = d->target ? d->target->resource : NULL;
   if (!t || !t->resource || !t->chroma || d->failed)
      return;

   UINT size = d->h264 ? buildH264(d) : buildVp9(d, &shown);
   if (!size) {
      SpesWddmLogf("video: frame %u was not sent (pic %u qm %u slices %u bits %u)\n", d->frames, d->picSize, d->qmSize,
                   d->slicesSize, d->bitsSize);
      return;
   }
   VENUS_DECODE_IN_HDR *h = (VENUS_DECODE_IN_HDR *)d->in;
   d->nextTag += 33333;
   h->TimestampUs = d->nextTag;
   h->Flags = 0;
   h->DataLen = size - sizeof *h;
   d->frames++;

   Pending *slot = &d->pending[0];
   for (unsigned i = 0; i < MAX_PENDING; i++) {
      Pending *p = &d->pending[i];
      /* a texture that is decoded into again no longer waits for its old picture */
      if (p->tag && p->planes.resource == t->resource && p->layer == d->target->layer)
         releasePending(p);
      if (p->tag < slot->tag)
         slot = p;
   }
   if (shown) {
      releasePending(slot);
      slot->tag = d->nextTag;
      slot->layer = d->target->layer;
      slot->planes.Format = DXGI_FORMAT_NV12;
      slot->planes.specialW = t->specialW;
      slot->planes.specialH = t->specialH;
      pipe_resource_reference(&slot->planes.resource, t->resource);
      pipe_resource_reference(&slot->planes.chroma, t->chroma);
   }

   if (!venusIoctl(d->dev, IOCTL_VENUS_DECODE_IN, d->in, size, NULL, 0, NULL)) {
      SpesWddmLogf("video: DECODE_IN of %u bytes failed, error %lu\n", size, GetLastError());
      if (shown)
         releasePending(slot);
      return;
   }
   if (!shown) {
      /* a VP9 frame that is only a reference never leaves the decoder; keep the last picture in its texture */
      if (d->haveFrame) {
         VENUS_DECODE_OUT_HDR *o = (VENUS_DECODE_OUT_HDR *)d->out;
         const uint8_t *luma = d->out + sizeof *o;
         SpesNv12Write(pDevice, t, d->target->layer, 0, 0, o->Width, o->Height, luma, o->YStride,
                       luma + (size_t)o->YStride * o->YScanlines, o->YStride);
      }
      return;
   }

   /* normally the picture is there within one frame time. After repeated misses do not hold the app up any longer:
    * late pictures still go into their textures through the pending list */
   const ULONGLONG start = GetTickCount64(), limit = d->misses > 3 ? 10 : d->frames < 4 ? 1000 : 200;
   for (;;) {
      int r = fetch(pDevice, d, slot->tag ? slot->tag : d->nextTag);
      if (r == 1) {
         d->misses = 0;
         break;
      }
      if (r < 0 && GetTickCount64() - start >= limit) {
         d->misses++;
         if (d->misses < 10 || !(d->misses % 100))
            SpesWddmLogf("video: picture %u did not come out within %u ms\n", d->frames, (unsigned)limit);
         break;
      }
      if (r < 0)
         Sleep(0);   /* DECODE_OUT itself waits a few milliseconds */
   }
   if (d->frames <= 5 || !(d->frames % 300))
      SpesWddmLogf("video: picture %u, %u bytes, %u ms\n", d->frames, size, (unsigned)(GetTickCount64() - start));
}

/* ---- decoder entry points ---- */

static const GUID *const profiles[] = { &D3D11_1DDI_DECODER_PROFILE_H264_VLD_NOFGT, &D3D11_1DDI_DECODER_PROFILE_VP9_VLD_PROFILE0 };

static ULONG
venusCodecs(void)   /* 0 when SpesVenus is not there or not ready */
{
   static ULONG codecs;
   if (!codecs) {
      HANDLE h = CreateFileW(SPES_VENUS_WIN32_NAME, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
      if (h == INVALID_HANDLE_VALUE) {
         SpesWddmLogf("video: SpesVenus does not open, error %lu\n", GetLastError());
         return 0;
      }
      VENUS_INFO info;
      memset(&info, 0, sizeof info);
      if (venusIoctl(h, IOCTL_VENUS_GET_INFO, NULL, 0, &info, sizeof info, NULL) && info.Ready)
         codecs = info.DecCodecs;
      CloseHandle(h);
   }
   return codecs;
}

static bool
profileKnown(const GUID *g)
{
   return (IsEqualGUID(*g, *profiles[0]) || IsEqualGUID(*g, *profiles[1])) && venusCodecs();
}

static bool
descOk(const D3D11_1DDI_VIDEO_DECODER_DESC *d)
{
   UINT mbs = DIV_ROUND_UP(d->SampleWidth, 16) * DIV_ROUND_UP(d->SampleHeight, 16);
   return profileKnown(&d->Guid) && d->OutputFormat == DXGI_FORMAT_NV12 && d->SampleWidth >= 128 && d->SampleHeight >= 128 &&
          d->SampleWidth <= 1920 + 16 && d->SampleHeight <= 1920 + 16 && mbs <= 8192;
}

static void APIENTRY
GetProfileCount(D3D10DDI_HDEVICE, UINT *n) { *n = venusCodecs() ? ARRAY_SIZE(profiles) : 0; }

static void APIENTRY
GetProfile(D3D10DDI_HDEVICE, UINT i, GUID *g)
{
   if (i < ARRAY_SIZE(profiles))
      *g = *profiles[i];
}

static void APIENTRY
CheckDecoderFormat(D3D10DDI_HDEVICE, const GUID *g, DXGI_FORMAT f, BOOL *ok) { *ok = profileKnown(g) && f == DXGI_FORMAT_NV12; }

static void APIENTRY
GetConfigCount(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT *n) { *n = descOk(d) ? 1 : 0; }

static void APIENTRY
GetConfig(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i, D3D11_1DDI_VIDEO_DECODER_CONFIG *c)
{
   memset(c, 0, sizeof *c);
   c->guidConfigBitstreamEncryption = SPES_NoEncrypt;
   c->guidConfigMBcontrolEncryption = SPES_NoEncrypt;
   c->guidConfigResidDiffEncryption = SPES_NoEncrypt;
   c->ConfigBitstreamRaw = IsEqualGUID(d->Guid, *profiles[0]) ? 2 : 1;   /* H.264: 2 = short slice structures */
}

static const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE bufferTypes[] = {
   D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
   D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
   D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM,
   D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,   /* H.264 only: keep it last */
};

static void APIENTRY
GetBufferTypeCount(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT *n)
{
   *n = IsEqualGUID(d->Guid, *profiles[0]) ? 4 : 3;
}

static void APIENTRY
GetBufferInfo(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *b)
{
   memset(b, 0, sizeof *b);
   if (i >= ARRAY_SIZE(bufferTypes))
      return;
   b->Type = bufferTypes[i];
   b->Usage = D3D10_DDI_USAGE_DYNAMIC;
   switch (b->Type) {
   case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS: b->Size = 4096; break;
   case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: b->Size = 64 * 1024; break;
   case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM: b->Size = MAX_BITSTREAM; break;
   default: b->Size = sizeof(DXVA_Qmatrix_H264); break;
   }
}

static SIZE_T APIENTRY
CalcDecoder(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER *) { return sizeof(Decoder); }

static HRESULT APIENTRY
CreateDecoder(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER *c, D3D11_1DDI_HDECODE h, D3D11_1DDI_HRTDECODE)
{
   Decoder *d = (Decoder *)h.pDrvPrivate;
   VENUS_OPEN_IN in;
   VENUS_OPEN_OUT out;

   memset(d, 0, sizeof *d);
   if (!descOk(&c->Desc))
      return E_INVALIDARG;
   d->h264 = IsEqualGUID(c->Desc.Guid, *profiles[0]);
   d->width = c->Desc.SampleWidth;
   d->height = c->Desc.SampleHeight;
   d->inCap = sizeof(VENUS_DECODE_IN_HDR) + 1024 * 1024;
   /* room for the firmware's own padding of rows and lines */
   d->outCap = sizeof(VENUS_DECODE_OUT_HDR) + align(d->width, 512) * align(d->height, 512) * 3 / 2 + 65536;
   d->in = (uint8_t *)malloc(d->inCap);
   d->out = (uint8_t *)malloc(d->outCap);
   d->dev = CreateFileW(SPES_VENUS_WIN32_NAME, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, 0, NULL);
   memset(&in, 0, sizeof in);
   memset(&out, 0, sizeof out);
   out.Status = 99;
   in.Codec = d->h264 ? VENUS_CODEC_H264 : VENUS_CODEC_VP9;
   in.Width = d->width;
   in.Height = d->height;
   in.Flags = VENUS_OPEN_DECODE_ORDER;
   if (!d->in || !d->out || d->dev == INVALID_HANDLE_VALUE ||
       !venusIoctl(d->dev, IOCTL_VENUS_OPEN, &in, sizeof in, &out, sizeof out, NULL) || out.Status) {
      SpesWddmLogf("video: decoder %ux%u does not open (Venus status %lu, 6 = used by another program)\n", d->width, d->height,
                   out.Status);
      decoderFree(d);
      return E_FAIL;
   }
   SpesWddmLogf("video: %s decoder %ux%u\n", d->h264 ? "H.264" : "VP9", d->width, d->height);
   return S_OK;
}

static void APIENTRY
DestroyDecoder(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE h) { decoderFree((Decoder *)h.pDrvPrivate); }

static HRESULT APIENTRY
DecoderExtension(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE, const D3D11_1DDIARG_VIDEODECODEREXTENSION *) { return E_NOTIMPL; }

static HRESULT APIENTRY
BeginFrame(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE h, const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *b)
{
   Decoder *d = (Decoder *)h.pDrvPrivate;
   d->target = (VideoView *)b->hOutputView.pDrvPrivate;
   d->picSize = d->qmSize = d->slicesSize = d->bitsSize = 0;
   return S_OK;
}

static HRESULT APIENTRY
SubmitBuffers(D3D10DDI_HDEVICE, D3D11_1DDI_HDECODE h, UINT n, const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *b)
{
   Decoder *d = (Decoder *)h.pDrvPrivate;
   for (UINT i = 0; i < n; i++) {
      Resource *r = CastResource(b[i].hResource);
      if (!r || !r->sysmem || b[i].DataOffset > r->sysSize || b[i].DataSize > r->sysSize - b[i].DataOffset)
         return E_INVALIDARG;
      if (b[i].pIV || b[i].PartialEncryption)
         return E_INVALIDARG;   /* no protected content */
      const uint8_t *data = r->sysmem + b[i].DataOffset;
      bool ok = true;
      switch (b[i].BufferType) {
      case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS: ok = keep(&d->pic, &d->picSize, data, b[i].DataSize); break;
      case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX: ok = keep(&d->qm, &d->qmSize, data, b[i].DataSize); break;
      case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: ok = keep(&d->slices, &d->slicesSize, data, b[i].DataSize); break;
      case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM: ok = keep(&d->bits, &d->bitsSize, data, b[i].DataSize); break;
      default: break;
      }
      if (!ok)
         return E_OUTOFMEMORY;
   }
   return S_OK;
}

static void APIENTRY
EndFrame(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE h)
{
   Decoder *d = (Decoder *)h.pDrvPrivate;
   decodeFrame(CastDevice(hDevice), d);
   d->target = NULL;
}

/* ---- views ---- */

static SIZE_T APIENTRY CalcView(void) { return sizeof(VideoView); }

static HRESULT
makeView(void *priv, D3D10DDI_HRESOURCE hResource, UINT mip, UINT layer)
{
   VideoView *v = (VideoView *)priv;
   v->resource = CastResource(hResource);
   v->level = mip;
   v->layer = layer;
   return v->resource ? S_OK : E_INVALIDARG;
}

static HRESULT APIENTRY
CreateDecoderView(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *c, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW v,
                  D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW)
{ return makeView(v.pDrvPrivate, c->hDrvResource, c->MipSlice, c->FirstArraySlice); }

static HRESULT APIENTRY
CreateInputView(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW *c, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW v,
                D3D11_1DDI_HRTVIDEOPROCESSORINPUTVIEW)
{ return makeView(v.pDrvPrivate, c->hDrvResource, c->MipSlice, c->FirstArraySlice); }

static HRESULT APIENTRY
CreateOutputView(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW *c, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW v,
                 D3D11_1DDI_HRTVIDEOPROCESSOROUTPUTVIEW)
{ return makeView(v.pDrvPrivate, c->hDrvResource, c->MipSlice, c->FirstArraySlice); }

bool
SpesVideoClearView(Device *pDevice, D3D11DDI_HANDLETYPE type, void *view, const FLOAT c[4])
{
   VideoView *v = (VideoView *)view;
   if ((type != D3D11_1DDI_HT_VIDEODECODEROUTPUTVIEW && type != D3D11_1DDI_HT_VIDEOPROCESSORINPUTVIEW &&
        type != D3D11_1DDI_HT_VIDEOPROCESSOROUTPUTVIEW) || !SpesIsNv12(v->resource))
      return false;
   Resource *r = v->resource;
   const UINT w = align(r->specialW, 2), h = align(r->specialH, 2);
   uint8_t *m = (uint8_t *)malloc((size_t)w * h * 3 / 2);
   if (!m)
      return true;
   memset(m, float_to_ubyte(c[0]), (size_t)w * h);
   for (size_t i = (size_t)w * h; i < (size_t)w * h * 3 / 2; i += 2) {
      m[i] = float_to_ubyte(c[1]);
      m[i + 1] = float_to_ubyte(c[2]);
   }
   SpesNv12Write(pDevice, r, v->layer, 0, 0, r->specialW, r->specialH, m, w, m + (size_t)w * h, w);
   free(m);
   return true;
}

/* ---- video processor ---- */

static bool
outputFormatOk(Device *pDevice, DXGI_FORMAT f)
{
   if (f != DXGI_FORMAT_B8G8R8A8_UNORM && f != DXGI_FORMAT_R8G8B8A8_UNORM && f != DXGI_FORMAT_B8G8R8X8_UNORM &&
       f != DXGI_FORMAT_R10G10B10A2_UNORM && f != DXGI_FORMAT_R16G16B16A16_FLOAT)
      return false;
   return pDevice->screen->is_format_supported(pDevice->screen, FormatTranslate(f, false), PIPE_TEXTURE_2D, 0, 0,
                                               PIPE_BIND_RENDER_TARGET);
}

static bool
inputFormatOk(Device *pDevice, DXGI_FORMAT f)
{
   if (f == DXGI_FORMAT_NV12)
      return true;
   if (f != DXGI_FORMAT_B8G8R8A8_UNORM && f != DXGI_FORMAT_R8G8B8A8_UNORM && f != DXGI_FORMAT_B8G8R8X8_UNORM)
      return false;
   return pDevice->screen->is_format_supported(pDevice->screen, FormatTranslate(f, false), PIPE_TEXTURE_2D, 0, 0,
                                               PIPE_BIND_SAMPLER_VIEW);
}

UINT
SpesVideoFormatCaps(Device *pDevice, DXGI_FORMAT f, UINT caps)
{
   if (f == DXGI_FORMAT_NV12)
      return D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE | D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET |
             D3D11_1DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT |
             (venusCodecs() ? D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT : 0);
   if (caps & D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED)
      return caps;
   if (outputFormatOk(pDevice, f))
      caps |= D3D11_1DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT;
   if (inputFormatOk(pDevice, f))
      caps |= D3D11_1DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT;
   return caps;
}

static SpesVideo *
videoGet(Device *pDevice)
{
   if (pDevice->spesVideo)
      return pDevice->spesVideo;
   SpesVideo *v = (SpesVideo *)calloc(1, sizeof *v);
   if (!v)
      return NULL;
   v->pipe = pDevice->screen->context_create(pDevice->screen, NULL, 0);
   v->cso = v->pipe ? cso_create_context(v->pipe, CSO_NO_VBUF) : NULL;
   if (!v->cso) {
      if (v->pipe)
         v->pipe->destroy(v->pipe);
      free(v);
      return NULL;
   }
   const enum tgsi_semantic names[] = { TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC };
   const unsigned indexes[] = { 0, 0 };
   v->vs = util_make_vertex_passthrough_shader(v->pipe, 2, names, indexes, false);

   static const char yuv[] =
      "FRAG\n"
      "DCL IN[0], GENERIC[0], LINEAR\n"
      "DCL OUT[0], COLOR\n"
      "DCL SAMP[0]\n"
      "DCL SAMP[1]\n"
      "DCL SVIEW[0], 2D, FLOAT\n"
      "DCL SVIEW[1], 2D, FLOAT\n"
      "DCL CONST[0][0..2]\n"
      "DCL TEMP[0..1]\n"
      "IMM[0] FLT32 { 1.0, 0.0, 0.0, 0.0 }\n"
      "  0: TEX TEMP[0].x, IN[0], SAMP[0], 2D\n"
      "  1: TEX TEMP[1].xy, IN[0], SAMP[1], 2D\n"
      "  2: MOV TEMP[0].yz, TEMP[1].xxyy\n"
      "  3: MOV TEMP[0].w, IMM[0].xxxx\n"
      "  4: DP4 OUT[0].x, CONST[0][0], TEMP[0]\n"
      "  5: DP4 OUT[0].y, CONST[0][1], TEMP[0]\n"
      "  6: DP4 OUT[0].z, CONST[0][2], TEMP[0]\n"
      "  7: MOV OUT[0].w, IMM[0].xxxx\n"
      "  8: END\n";
   static const char rgb[] =
      "FRAG\n"
      "DCL IN[0], GENERIC[0], LINEAR\n"
      "DCL OUT[0], COLOR\n"
      "DCL SAMP[0]\n"
      "DCL SVIEW[0], 2D, FLOAT\n"
      "DCL TEMP[0]\n"
      "IMM[0] FLT32 { 1.0, 0.0, 0.0, 0.0 }\n"
      "  0: TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "  1: MOV OUT[0].xyz, TEMP[0].xyzz\n"
      "  2: MOV OUT[0].w, IMM[0].xxxx\n"
      "  3: END\n";
   for (int i = 0; i < 2; i++) {
      struct tgsi_token tokens[256];
      struct pipe_shader_state s;
      if (!tgsi_text_translate(i ? rgb : yuv, tokens, ARRAY_SIZE(tokens))) {
         SpesWddmLogf("video: shader %d does not translate\n", i);
         continue;
      }
      pipe_shader_state_from_tgsi(&s, tokens);
      *(i ? &v->fsRgb : &v->fsYuv) = v->pipe->create_fs_state(v->pipe, &s);
   }
   pDevice->spesVideo = v;
   return v;
}

void
SpesVideoDestroy(Device *pDevice)
{
   SpesVideo *v = pDevice->spesVideo;
   if (!v)
      return;
   cso_destroy_context(v->cso);
   if (v->fsYuv)
      v->pipe->delete_fs_state(v->pipe, v->fsYuv);
   if (v->fsRgb)
      v->pipe->delete_fs_state(v->pipe, v->fsRgb);
   if (v->vs)
      v->pipe->delete_vs_state(v->pipe, v->vs);
   v->pipe->destroy(v->pipe);
   free(v);
   pDevice->spesVideo = NULL;
}

static struct pipe_sampler_view *
planeView(struct pipe_context *pipe, struct pipe_resource *r, unsigned level, unsigned layer)
{
   struct pipe_sampler_view t;
   u_sampler_view_default_template(&t, r, r->format);
   t.target = PIPE_TEXTURE_2D;
   t.u.tex.first_level = t.u.tex.last_level = level;
   t.u.tex.first_layer = t.u.tex.last_layer = layer;
   return pipe->create_sampler_view(pipe, r, &t);
}

static void
colorMatrix(D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE in, D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE out, float m[3][4])
{
   const bool full = in.Nominal_Range == D3D11_1DDI_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
   const float kr = in.YCbCr_Matrix ? 0.2126f : 0.299f, kb = in.YCbCr_Matrix ? 0.0722f : 0.114f, kg = 1 - kr - kb;
   const float ys = full ? 1.0f : 255.0f / 219, cs = full ? 1.0f : 255.0f / 224, y0 = full ? 0.0f : 16.0f / 255, c0 = 128.0f / 255;
   const float coef[3][3] = {   /* Y, U, V for R, G, B (ITU-R BT.601/709) */
      { ys, 0, cs * 2 * (1 - kr) },
      { ys, -cs * 2 * (1 - kb) * kb / kg, -cs * 2 * (1 - kr) * kr / kg },
      { ys, cs * 2 * (1 - kb), 0 },
   };
   for (int i = 0; i < 3; i++) {
      for (int k = 0; k < 3; k++)
         m[i][k] = coef[i][k];
      m[i][3] = -(coef[i][0] * y0 + (coef[i][1] + coef[i][2]) * c0);
      if (out.RGB_Range) {   /* studio range output */
         for (int k = 0; k < 4; k++)
            m[i][k] *= 219.0f / 255;
         m[i][3] += 16.0f / 255;
      }
   }
}

static HRESULT APIENTRY
ProcessorBlt(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSOR hProc, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hOut, UINT frame,
             UINT count, const D3D11_1DDI_VIDEO_PROCESSOR_STREAM *streams)
{
   Device *pDevice = CastDevice(hDevice);
   Processor *p = (Processor *)hProc.pDrvPrivate;
   VideoView *out = (VideoView *)hOut.pDrvPrivate;
   struct pipe_resource *target = out->resource->resource;
   SpesVideo *v;

   if (!target || SpesIsNv12(out->resource) || !(v = videoGet(pDevice)) || !v->vs || !v->fsYuv || !v->fsRgb)
      return E_FAIL;
   struct pipe_context *pipe = v->pipe;
   struct cso_context *cso = v->cso;
   const int W = u_minify(target->width0, out->level), H = u_minify(target->height0, out->level);
   RECT area = { 0, 0, W, H };
   if (p->targetSet) {
      area.left = CLAMP(p->target.left, 0, W);
      area.top = CLAMP(p->target.top, 0, H);
      area.right = CLAMP(p->target.right, area.left, W);
      area.bottom = CLAMP(p->target.bottom, area.top, H);
   }
   if (area.right <= area.left || area.bottom <= area.top)
      return S_OK;

   /* what the app drew into these textures must be on its way before the other context uses them */
   SpesStripsRestore(pDevice);
   pDevice->pipe->flush(pDevice->pipe, NULL, 0);

   struct pipe_surface st, *surf;
   memset(&st, 0, sizeof st);
   st.format = target->format;
   st.u.tex.level = out->level;
   st.u.tex.first_layer = st.u.tex.last_layer = out->layer;
   surf = pipe->create_surface(pipe, target, &st);
   if (!surf)
      return E_OUTOFMEMORY;
   union pipe_color_union bg;
   memcpy(bg.f, p->background, sizeof bg.f);
   pipe->clear_render_target(pipe, surf, &bg, area.left, area.top, area.right - area.left, area.bottom - area.top, false);

   struct pipe_framebuffer_state fb;
   memset(&fb, 0, sizeof fb);
   fb.width = W;
   fb.height = H;
   fb.nr_cbufs = 1;
   fb.cbufs[0] = surf;
   cso_set_framebuffer(cso, &fb);

   struct pipe_blend_state blend;
   memset(&blend, 0, sizeof blend);
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   cso_set_blend(cso, &blend);
   struct pipe_depth_stencil_alpha_state dsa;
   memset(&dsa, 0, sizeof dsa);
   cso_set_depth_stencil_alpha(cso, &dsa);
   struct pipe_rasterizer_state rs;
   memset(&rs, 0, sizeof rs);
   rs.half_pixel_center = 1;
   rs.bottom_edge_rule = 1;
   rs.clip_halfz = 1;
   rs.depth_clip_near = rs.depth_clip_far = 1;
   rs.scissor = 1;
   cso_set_rasterizer(cso, &rs);
   struct pipe_scissor_state sc;
   sc.minx = area.left;
   sc.miny = area.top;
   sc.maxx = area.right;
   sc.maxy = area.bottom;
   pipe->set_scissor_states(pipe, 0, 1, &sc);
   cso_set_viewport_dims(cso, (float)W, (float)H, false);
   cso_set_vertex_shader_handle(cso, v->vs);
   struct cso_velems_state ve;
   memset(&ve, 0, sizeof ve);
   ve.count = 2;
   for (int i = 0; i < 2; i++) {
      ve.velems[i].src_offset = i * 4 * sizeof(float);
      ve.velems[i].src_stride = 8 * sizeof(float);
      ve.velems[i].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
   }
   cso_set_vertex_elements(cso, &ve);
   struct pipe_sampler_state ss;
   memset(&ss, 0, sizeof ss);
   ss.wrap_s = ss.wrap_t = ss.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   ss.min_img_filter = ss.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
   ss.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
   const struct pipe_sampler_state *samplers[2] = { &ss, &ss };
   cso_set_samplers(cso, PIPE_SHADER_FRAGMENT, 2, samplers);

   HRESULT hr = S_OK;
   for (UINT i = 0; i < count && i < MAX_STREAMS; i++) {
      if (!streams[i].Enable || !streams[i].hInputSurface.pDrvPrivate)
         continue;
      VideoView *in = (VideoView *)streams[i].hInputSurface.pDrvPrivate;
      Resource *r = in->resource;
      const bool yuv = SpesIsNv12(r);
      if (!r->resource || r->buffer) {
         hr = E_INVALIDARG;
         continue;
      }
      const float sw = yuv ? r->specialW : u_minify(r->resource->width0, in->level);
      const float sh = yuv ? r->specialH : u_minify(r->resource->height0, in->level);
      const ProcessorStream *s = &p->stream[i];
      RECT src = { 0, 0, (LONG)sw, (LONG)sh }, dst = { 0, 0, W, H };
      if (s->srcSet)
         src = s->src;
      if (s->dstSet)
         dst = s->dst;

      struct pipe_sampler_view *views[2] = { NULL, NULL };
      views[0] = planeView(pipe, r->resource, in->level, in->layer);
      if (yuv)
         views[1] = planeView(pipe, r->chroma, 0, in->layer);
      if (!views[0] || (yuv && !views[1])) {
         pipe_sampler_view_reference(&views[0], NULL);
         pipe_sampler_view_reference(&views[1], NULL);
         hr = E_OUTOFMEMORY;
         continue;
      }
      pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, 0, yuv ? 2 : 1, yuv ? 0 : 1, false, views);
      cso_set_fragment_shader_handle(cso, yuv ? v->fsYuv : v->fsRgb);
      if (yuv) {
         float m[3][4];
         struct pipe_constant_buffer cb;
         colorMatrix(s->space, p->space, m);
         memset(&cb, 0, sizeof cb);
         cb.buffer_size = sizeof m;
         cb.user_buffer = m;
         pipe->set_constant_buffer(pipe, PIPE_SHADER_FRAGMENT, 0, false, &cb);
      }

      float quad[4][2][4];
      for (int k = 0; k < 4; k++) {
         const bool right = k & 1, bottom = k & 2;
         quad[k][0][0] = 2.0f * (right ? dst.right : dst.left) / W - 1;
         quad[k][0][1] = 2.0f * (bottom ? dst.bottom : dst.top) / H - 1;   /* the viewport is not flipped */
         quad[k][0][2] = 0;
         quad[k][0][3] = 1;
         quad[k][1][0] = (right ? src.right : src.left) / sw;
         quad[k][1][1] = (bottom ? src.bottom : src.top) / sh;
         quad[k][1][2] = 0;
         quad[k][1][3] = 1;
      }
      struct pipe_resource *vb = NULL;
      unsigned offset = 0;
      u_upload_data(pipe->stream_uploader, 0, sizeof quad, 16, quad, &offset, &vb);
      u_upload_unmap(pipe->stream_uploader);
      if (vb)
         util_draw_vertex_buffer(pipe, cso, vb, offset, false, MESA_PRIM_TRIANGLE_STRIP, 4, 2);
      pipe_resource_reference(&vb, NULL);
      pipe_sampler_view_reference(&views[0], NULL);
      pipe_sampler_view_reference(&views[1], NULL);
   }

   struct pipe_sampler_view *none[2] = { NULL, NULL };
   pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, 0, 0, 2, false, none);
   memset(&fb, 0, sizeof fb);
   cso_set_framebuffer(cso, &fb);
   pipe_surface_reference(&surf, NULL);
   pipe->flush(pipe, NULL, 0);
   return hr;
}

static SIZE_T APIENTRY CalcEnum(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *) { return sizeof(ProcessorEnum); }

static HRESULT APIENTRY
CreateEnum(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *c, D3D11_1DDI_HVIDEOPROCESSORENUM h,
           D3D11_1DDI_HRTVIDEOPROCESSORENUM)
{
   ((ProcessorEnum *)h.pDrvPrivate)->desc = c->Desc;
   return S_OK;
}

static void APIENTRY
CheckProcessorFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM, DXGI_FORMAT f, UINT *caps)
{
   Device *pDevice = CastDevice(h);
   *caps = (inputFormatOk(pDevice, f) ? D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT : 0) |
           (outputFormatOk(pDevice, f) ? D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT : 0);
}

static void APIENTRY
GetProcessorCaps(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSORENUM, D3D11_1DDI_VIDEO_PROCESSOR_CAPS *c)
{
   memset(c, 0, sizeof *c);
   c->DeviceCaps = D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_RGB_RANGE_CONVERSION |
                   D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_YCbCr_MATRIX_CONVERSION |
                   D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_NOMINAL_RANGE;
   c->RateConversionCapsCount = 1;
   c->MaxInputStreams = MAX_STREAMS;
   c->MaxStreamStates = MAX_STREAMS;
}

static void APIENTRY
GetRateCaps(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSORENUM, UINT, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *c)
{ memset(c, 0, sizeof *c); }

static void APIENTRY
GetCustomRate(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSORENUM, UINT, UINT, D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE *c)
{ memset(c, 0, sizeof *c); }

static void APIENTRY
GetFilterRange(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSORENUM, D3D11_1DDI_VIDEO_PROCESSOR_FILTER,
               D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE *c)
{ memset(c, 0, sizeof *c); }

static SIZE_T APIENTRY CalcProcessor(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *) { return sizeof(Processor); }

static HRESULT APIENTRY
CreateProcessor(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *, D3D11_1DDI_HVIDEOPROCESSOR h, D3D11_1DDI_HRTVIDEOPROCESSOR)
{
   Processor *p = (Processor *)h.pDrvPrivate;
   memset(p, 0, sizeof *p);
   p->background[3] = 1;
   return S_OK;
}

#define PROC(h) ((Processor *)(h).pDrvPrivate)

static void APIENTRY
SetTargetRect(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL on, const RECT *r)
{
   PROC(h)->targetSet = on && r;
   if (on && r)
      PROC(h)->target = *r;
}

static void APIENTRY
SetBackground(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL ycbcr, const D3D11_1DDI_VIDEO_COLOR *c)
{
   float *b = PROC(h)->background;
   if (ycbcr) {
      D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE in, out;
      float m[3][4];
      memset(&in, 0, sizeof in);
      memset(&out, 0, sizeof out);
      colorMatrix(in, out, m);
      for (int i = 0; i < 3; i++)
         b[i] = SATURATE(m[i][0] * c->YCbCr.Y + m[i][1] * c->YCbCr.Cb + m[i][2] * c->YCbCr.Cr + m[i][3]);
      b[3] = c->YCbCr.A;
   } else {
      b[0] = c->RGBA.R;
      b[1] = c->RGBA.G;
      b[2] = c->RGBA.B;
      b[3] = c->RGBA.A;
   }
}

static void APIENTRY
SetOutputSpace(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *c) { PROC(h)->space = *c; }

static void APIENTRY
SetStreamSpace(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, UINT i, const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *c)
{
   if (i < MAX_STREAMS)
      PROC(h)->stream[i].space = *c;
}

static void APIENTRY
SetStreamSource(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, UINT i, BOOL on, const RECT *r)
{
   if (i >= MAX_STREAMS)
      return;
   PROC(h)->stream[i].srcSet = on && r;
   if (on && r)
      PROC(h)->stream[i].src = *r;
}

static void APIENTRY
SetStreamDest(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR h, UINT i, BOOL on, const RECT *r)
{
   if (i >= MAX_STREAMS)
      return;
   PROC(h)->stream[i].dstSet = on && r;
   if (on && r)
      PROC(h)->stream[i].dst = *r;
}

/* ---- the table ---- */

static SIZE_T APIENTRY StubVoid(void) { return 0; }
static HRESULT APIENTRY StubFail(void) { return E_NOTIMPL; }
static SIZE_T APIENTRY StubSize(void) { return 16; }

static HRESULT APIENTRY
GetProtectionCaps(D3D10DDI_HDEVICE, const GUID *, const GUID *, D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *c)
{
   memset(c, 0, sizeof *c);
   return E_INVALIDARG;   /* no protected video */
}

static void APIENTRY
GetCertificateSize(D3D10DDI_HDEVICE, const D3D11_1DDI_CERTIFICATE_INFO *, UINT *n) { *n = 0; }

static void APIENTRY
GetCaptureHandle(D3D10DDI_HDEVICE, D3D11_1DDI_GETCAPTUREHANDLEDATA *d)
{
   d->hAllocation = 0;
   d->DataOffset = d->DataSize = 0;
}

void
SpesFillVideo(D3D11_1DDI_VIDEODEVICEFUNCS *f)
{
   for (unsigned i = 0; i < sizeof(*f) / sizeof(void *); i++)
      ((void **)f)[i] = (void *)StubVoid;

   f->pfnGetVideoDecoderProfileCount = GetProfileCount;
   f->pfnGetVideoDecoderProfile = GetProfile;
   f->pfnCheckVideoDecoderFormat = CheckDecoderFormat;
   f->pfnGetVideoDecoderConfigCount = GetConfigCount;
   f->pfnGetVideoDecoderConfig = GetConfig;
   f->pfnGetVideoDecoderBufferTypeCount = GetBufferTypeCount;
   f->pfnGetVideoDecoderBufferInfo = GetBufferInfo;
   f->pfnCalcPrivateVideoDecoderSize = CalcDecoder;
   f->pfnCreateVideoDecoder = CreateDecoder;
   f->pfnDestroyVideoDecoder = DestroyDecoder;
   f->pfnVideoDecoderExtension = DecoderExtension;
   f->pfnVideoDecoderBeginFrame = BeginFrame;
   f->pfnVideoDecoderEndFrame = EndFrame;
   f->pfnVideoDecoderSubmitBuffers = SubmitBuffers;
   f->pfnCalcPrivateVideoProcessorEnumSize = CalcEnum;
   f->pfnCreateVideoProcessorEnum = CreateEnum;
   f->pfnCheckVideoProcessorFormat = CheckProcessorFormat;
   f->pfnGetVideoProcessorCaps = GetProcessorCaps;
   f->pfnGetVideoProcessorRateConversionCaps = GetRateCaps;
   f->pfnGetVideoProcessorCustomRate = GetCustomRate;
   f->pfnGetVideoProcessorFilterRange = GetFilterRange;
   f->pfnCalcPrivateVideoProcessorSize = CalcProcessor;
   f->pfnCreateVideoProcessor = CreateProcessor;
   f->pfnVideoProcessorSetOutputTargetRect = SetTargetRect;
   f->pfnVideoProcessorSetOutputBackgroundColor = SetBackground;
   f->pfnVideoProcessorSetOutputColorSpace = SetOutputSpace;
   f->pfnVideoProcessorSetStreamColorSpace = SetStreamSpace;
   f->pfnVideoProcessorSetStreamSourceRect = SetStreamSource;
   f->pfnVideoProcessorSetStreamDestRect = SetStreamDest;
   f->pfnVideoProcessorBlt = ProcessorBlt;
   f->pfnCalcPrivateVideoDecoderOutputViewSize = (PFND3D11_1DDI_CALCPRIVATEVIDEODECODEROUTPUTVIEWSIZE)CalcView;
   f->pfnCreateVideoDecoderOutputView = CreateDecoderView;
   f->pfnCalcPrivateVideoProcessorInputViewSize = (PFND3D11_1DDI_CALCPRIVATEVIDEOPROCESSORINPUTVIEWSIZE)CalcView;
   f->pfnCreateVideoProcessorInputView = CreateInputView;
   f->pfnCalcPrivateVideoProcessorOutputViewSize = (PFND3D11_1DDI_CALCPRIVATEVIDEOPROCESSOROUTPUTVIEWSIZE)CalcView;
   f->pfnCreateVideoProcessorOutputView = CreateOutputView;
   f->pfnGetContentProtectionCaps = GetProtectionCaps;
   f->pfnGetCertificateSize = GetCertificateSize;
   f->pfnGetCaptureHandle = GetCaptureHandle;

#define FAIL(x) *(void **)&f->x = (void *)StubFail
   FAIL(pfnVideoProcessorSetOutputExtension);
   FAIL(pfnVideoProcessorGetOutputExtension);
   FAIL(pfnVideoProcessorSetStreamExtension);
   FAIL(pfnVideoProcessorGetStreamExtension);
   FAIL(pfnGetCryptoKeyExchangeType);
   FAIL(pfnCreateCryptoSession);
   FAIL(pfnNegotiateCryptoSessionKeyExchange);
   FAIL(pfnCreateAuthenticatedChannel);
   FAIL(pfnNegotiateAuthenticatedChannelKeyExchange);
   FAIL(pfnQueryAuthenticatedChannel);
   FAIL(pfnConfigureAuthenticatedChannel);
   FAIL(pfnVideoDecoderGetHandle);
   FAIL(pfnCryptoSessionGetHandle);
   *(void **)&f->pfnCalcPrivateCryptoSessionSize = (void *)StubSize;
   *(void **)&f->pfnCalcPrivateAuthenticatedChannelSize = (void *)StubSize;
}
