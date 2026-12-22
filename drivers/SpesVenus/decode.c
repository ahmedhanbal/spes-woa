/*
 * SpesVenus HFI v4 (AR50_LITE) hardware video decode session engine.
 * Handles H.264 / HEVC / VP8 / VP9 -> linear NV12 via split DPB (NV12_UBWC) + OPB (NV12).
 */
#include "venus.h"

#define VENUS_MAX_IN_BUFS       4u
#define VENUS_IN_BUF_SIZE       (1024u * 1024u)
#define VENUS_MAX_DPB_BUFS      18u
#define VENUS_MAX_OPB_BUFS      18u
#define VENUS_MAX_INT_BUFS      16u
#define VENUS_READY_Q_CAP       24u
#define NUM_MBS_720P            (((1280u + 15u) >> 4) * ((736u + 15u) >> 4))

#define ALIGN_UP(x, a)          (((x) + ((a) - 1u)) & ~((a) - 1u))

typedef struct _DMA_BUF {
    PUCHAR    Va;
    ULONGLONG Pa;
    ULONG     Size;
    ULONG     Type;
    BOOLEAN   InFw;
    BOOLEAN   InReadyQ;
    BOOLEAN   Cached;     /* CPU-cached: SpesDcacheFlush before Venus writes and before the CPU reads */
} DMA_BUF;

typedef struct _READY_FRAME {
    ULONG     OpbIdx;
    ULONG     FilledLen;
    ULONG     Flags;
    ULONGLONG TimestampUs;
} READY_FRAME;

typedef struct _HFI_BUFREQ {
    ULONG Type;
    ULONG Size;
    ULONG RegionSize;
    ULONG HoldCount;     /* HFI 4XX: count_min */
    ULONG CountMin;      /* HFI 4XX: count_min_host */
    ULONG CountActual;
    ULONG Contiguous;
    ULONG Alignment;
} HFI_BUFREQ;

typedef struct _VENUS_SESSION {
    BOOLEAN       Active;
    WDFFILEOBJECT OwnerFile;
    ULONG         Sid;
    ULONG         Codec;
    ULONG         Width;
    ULONG         Height;
    ULONG         CropW;
    ULONG         CropH;
    ULONG         YStride;
    ULONG         YScanlines;
    ULONG         UbwcSize;
    ULONG         Nv12Size;
    ULONG         FwMinDpb;
    BOOLEAN       SeqConfigured;
    BOOLEAN       EosReached;
    BOOLEAN       Error;

    /* Deferred sequence change (handled outside PumpMessages to avoid re-entrancy) */
    BOOLEAN       PendingSeqChange;
    ULONG         PendingW;
    ULONG         PendingH;
    ULONG         PendingCropW;
    ULONG         PendingCropH;
    ULONG         PendingMinCnt;

    DMA_BUF       InBufs[VENUS_MAX_IN_BUFS];
    DMA_BUF       DpbBufs[VENUS_MAX_DPB_BUFS];
    ULONG         DpbCount;
    DMA_BUF       OpbBufs[VENUS_MAX_OPB_BUFS];
    ULONG         OpbCount;
    DMA_BUF       IntBufs[VENUS_MAX_INT_BUFS];
    ULONG         IntCount;

    READY_FRAME   ReadyQ[VENUS_READY_Q_CAP];
    ULONG         ReadyHead;
    ULONG         ReadyTail;

    /* Sync wait state */
    ULONG         WaitMsgType;
    BOOLEAN       WaitDone;
    ULONG         WaitErr;
    HFI_BUFREQ    LastBufReqs[12];
    ULONG         LastBufReqCount;

    ULONG         FramesIn;
    ULONG         FramesOut;
} VENUS_SESSION;

static VENUS_SESSION g_Sess;
static KMUTEX        g_SessLock;
static LONG          g_LockState; /* 0 = uninit, 1 = initing, 2 = ready */

static VOID AcquireLock(VOID)
{
    if (g_LockState != 2) {
        if (InterlockedCompareExchange(&g_LockState, 1, 0) == 0) {
            KeInitializeMutex(&g_SessLock, 0);
            InterlockedExchange(&g_LockState, 2);
        } else {
            while (g_LockState != 2) {
                DelayMs(1);
            }
        }
    }
    KeWaitForSingleObject(&g_SessLock, Executive, KernelMode, FALSE, NULL);
}

static VOID ReleaseLock(VOID)
{
    KeReleaseMutex(&g_SessLock, FALSE);
}

/* ---------------- Sizing formulas (exact match to Venus AR50_LITE) ---------------- */

static ULONG CalcNv12Size(ULONG W, ULONG H, PULONG OutStride, PULONG OutScanlines)
{
    ULONG yStride = ALIGN_UP(W, 128u);
    ULONG yScl    = ALIGN_UP(H, 32u);
    ULONG uvScl   = ALIGN_UP((H + 1u) >> 1, 16u);
    if (OutStride)    *OutStride    = yStride;
    if (OutScanlines) *OutScanlines = yScl;
    return ALIGN_UP(yStride * yScl + yStride * uvScl, 4096u);
}

static ULONG CalcNv12UbwcSize(ULONG W, ULONG H)
{
    ULONG yMetaStride  = ALIGN_UP((W + 31u) / 32u, 64u);
    ULONG yMetaPlane   = ALIGN_UP(yMetaStride * ALIGN_UP((H + 7u) / 8u, 16u), 4096u);
    ULONG yStride      = ALIGN_UP(W, 128u);
    ULONG yPlane       = ALIGN_UP(yStride * ALIGN_UP(H, 32u), 4096u);
    ULONG uvMetaStride = ALIGN_UP(((W / 2u) + 15u) / 16u, 64u);
    ULONG uvMetaPlane  = ALIGN_UP(uvMetaStride * ALIGN_UP(((H / 2u) + 7u) / 8u, 16u), 4096u);
    ULONG uvPlane      = ALIGN_UP(yStride * ALIGN_UP(H / 2u, 32u), 4096u);
    ULONG extra        = max(16384u, yStride * 48u);
    return ALIGN_UP(yMetaPlane + yPlane + uvMetaPlane + uvPlane + extra, 4096u);
}

/* ---------------- DMA pool helpers ---------------- */

VOID SpesDcacheFlush(PVOID Va, SIZE_T Size);    /* smc.asm: clean + invalidate to memory */

static BOOLEAN AllocDma(DMA_BUF *B, ULONG Size, ULONG Type)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    ULONG sz = ALIGN_UP(Size, 4096u);
    /* Only the linear pictures are read by the CPU. Uncached that ran at about 35 MB/s (1080p: 12 fps). */
    BOOLEAN cached = (BOOLEAN)(Type == HFI_BUFFER_OUTPUT2);

    RtlZeroMemory(B, sizeof(*B));
    lo.QuadPart    = (LONGLONG)VENUS_DMA_LO;
    hi.QuadPart    = (LONGLONG)VENUS_DMA_HI;
    bound.QuadPart = 0;
    B->Va = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(sz, lo, hi, bound,
                                                          cached ? MmCached : MmNonCached);
    if (B->Va == NULL) {
        VLog("  AllocDma(%u B, type %u) failed\r\n", sz, Type);
        return FALSE;
    }
    RtlZeroMemory(B->Va, sz);
    if (cached) SpesDcacheFlush(B->Va, sz);
    B->Pa   = (ULONGLONG)MmGetPhysicalAddress(B->Va).QuadPart;
    B->Size = sz;
    B->Type = Type;
    B->Cached = cached;
    return TRUE;
}

static VOID FreeDma(DMA_BUF *B)
{
    if (B->Va != NULL) {
        MmFreeContiguousMemorySpecifyCache(B->Va, B->Size, B->Cached ? MmCached : MmNonCached);
        RtlZeroMemory(B, sizeof(*B));
    }
}

/* ---------------- HFI command builders ---------------- */

static VOID SendSessCmdSimple(ULONG Sid, ULONG PktType)
{
    ULONG pkt[3] = { 12u, PktType, Sid };
    HfiWriteCmd(pkt);
}

static VOID SendSetPropU32(ULONG Sid, ULONG PropId, const ULONG *Vals, ULONG NumVals)
{
    ULONG pkt[16];
    ULONG i;
    pkt[0] = (5u + NumVals) * 4u;
    pkt[1] = HFI_CMD_SESSION_SET_PROPERTY;
    pkt[2] = Sid;
    pkt[3] = 1u; /* num_properties */
    pkt[4] = PropId;
    for (i = 0; i < NumVals && i < 10u; i++) {
        pkt[5u + i] = Vals[i];
    }
    HfiWriteCmd(pkt);
}

static VOID SendSetBuf(ULONG Sid, ULONG BufType, ULONG BufSize, ULONG BufPa)
{
    ULONG pkt[9];
    pkt[0] = 36u;
    pkt[1] = HFI_CMD_SESSION_SET_BUFFERS;
    pkt[2] = Sid;
    pkt[3] = BufType;
    pkt[4] = BufSize;
    pkt[5] = 0u; /* extradata_size */
    pkt[6] = BufSize;
    pkt[7] = 1u; /* num_buffers */
    pkt[8] = BufPa;
    HfiWriteCmd(pkt);
}

static VOID SendReleaseBuf(ULONG Sid, ULONG BufType, ULONG BufSize, ULONG BufPa)
{
    ULONG pkt[9];
    pkt[0] = 36u;
    pkt[1] = HFI_CMD_SESSION_RELEASE_BUFFERS;
    pkt[2] = Sid;
    pkt[3] = BufType;
    pkt[4] = BufSize;
    pkt[5] = 0u; /* extradata_size */
    pkt[6] = 1u; /* response_req */
    pkt[7] = 1u; /* num_buffers */
    pkt[8] = BufPa;
    HfiWriteCmd(pkt);
}

static VOID QueueFillBuf(ULONG Sid, ULONG StreamId, DMA_BUF *B, ULONG Tag)
{
    ULONG pkt[11];
    pkt[0]  = 44u;
    pkt[1]  = HFI_CMD_SESSION_FILL_BUFFER;
    pkt[2]  = Sid;
    pkt[3]  = StreamId;         /* 0 = OUTPUT (DPB UBWC), 1 = OUTPUT2 (OPB linear NV12) */
    pkt[4]  = 0u;               /* offset */
    pkt[5]  = B->Size;          /* alloc_len */
    pkt[6]  = 0u;               /* filled_len */
    pkt[7]  = Tag;              /* output_tag */
    pkt[8]  = (ULONG)B->Pa;     /* packet_buffer */
    pkt[9]  = 0u;               /* extradata_buffer */
    pkt[10] = 0u;               /* data (extradata_size) */
    if (B->Cached) SpesDcacheFlush(B->Va, B->Size);
    B->InFw = TRUE;
    HfiWriteCmd(pkt);
}

static VOID QueueEmptyBuf(ULONG Sid, DMA_BUF *B, ULONG FilledLen, ULONGLONG TsUs, ULONG Flags, ULONG Tag)
{
    ULONG pkt[15];
    pkt[0]  = 60u;
    pkt[1]  = HFI_CMD_SESSION_EMPTY_BUFFER;
    pkt[2]  = Sid;
    pkt[3]  = (ULONG)(TsUs >> 32);
    pkt[4]  = (ULONG)(TsUs & 0xFFFFFFFFu);
    pkt[5]  = Flags;
    pkt[6]  = 0u;               /* mark_target */
    pkt[7]  = 0u;               /* mark_data */
    pkt[8]  = 0u;               /* offset */
    pkt[9]  = B->Size;          /* alloc_len */
    pkt[10] = FilledLen;        /* filled_len */
    pkt[11] = Tag;              /* input_tag */
    pkt[12] = (ULONG)B->Pa;     /* packet_buffer */
    pkt[13] = 0u;               /* extradata_buffer */
    pkt[14] = 0u;               /* data */
    B->InFw = TRUE;
    HfiWriteCmd(pkt);
}

/* ---------------- Message pump (non-reentrant) ---------------- */

static UCHAR g_RxPkt[4096];

static VOID DelayHalfMs(VOID)
{
    PEX_TIMER t = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);

    if (t == NULL) {
        DelayMs(1);
        return;
    }
    ExSetTimer(t, -5000LL, 0, NULL);
    KeWaitForSingleObject(t, Executive, KernelMode, FALSE, NULL);
    ExDeleteTimer(t, TRUE, FALSE, NULL);
}

static VOID PumpMessages(ULONG MaxPollMs, BOOLEAN StopOnFrame)
{
    ULONG pktBytes = 0, elapsed = 0, shortWaits = 0;

    for (;;) {
        BOOLEAN gotAny = FALSE;
        HfiAckIntr();
        while (HfiReadQueue(IFACEQ_MSG_IDX, g_RxPkt, sizeof(g_RxPkt), &pktBytes)) {
            ULONG *dw = (ULONG *)g_RxPkt;
            ULONG sz = dw[0], type = dw[1];
            gotAny = TRUE;

            if (g_Sess.WaitMsgType != 0 && type == g_Sess.WaitMsgType &&
                type != HFI_MSG_SESSION_PROPERTY_INFO) {
                g_Sess.WaitDone = TRUE;
                g_Sess.WaitErr  = (sz >= 16) ? dw[3] : 0u;
            }

            if (type == HFI_MSG_SESSION_PROPERTY_INFO && sz >= 20) {
                ULONG prop = dw[4];
                if (prop == HFI_PROPERTY_CONFIG_BUFFER_REQS) {
                    ULONG n = (sz - 20u) / sizeof(HFI_BUFREQ);
                    if (n > 12u) n = 12u;
                    RtlCopyMemory(g_Sess.LastBufReqs, &dw[5], n * sizeof(HFI_BUFREQ));
                    g_Sess.LastBufReqCount = n;
                    if (g_Sess.WaitMsgType == HFI_MSG_SESSION_PROPERTY_INFO) {
                        g_Sess.WaitDone = TRUE;
                        g_Sess.WaitErr  = 0u;
                    }
                }
            } else if (type == HFI_MSG_SESSION_EMPTY_BUFFER && sz >= 32) {
                ULONG err = dw[3];
                ULONG tag = dw[6];
                if (err != 0) {
                    VLog("  ETB_DONE err=0x%x tag=%u\r\n", err, tag);
                }
                if (tag < VENUS_MAX_IN_BUFS) {
                    g_Sess.InBufs[tag].InFw = FALSE;
                }
            } else if (type == HFI_MSG_SESSION_FILL_BUFFER && sz >= 92) {
                ULONG streamId  = dw[3];
                ULONG err       = dw[5];
                ULONGLONG tsUs  = ((ULONGLONG)dw[6] << 32) | dw[7];
                ULONG flags     = dw[8];
                ULONG filledLen = dw[13];
                ULONG outTag    = dw[21];

                if (streamId == 0u) {
                    /* DPB (OUTPUT, UBWC) */
                    if (outTag < g_Sess.DpbCount) {
                        g_Sess.DpbBufs[outTag].InFw = FALSE;
                        if ((flags & HFI_BUFFERFLAG_READONLY) == 0 && !g_Sess.EosReached && g_Sess.Active) {
                            QueueFillBuf(g_Sess.Sid, 0u, &g_Sess.DpbBufs[outTag], outTag);
                        }
                    }
                } else if (streamId == 1u) {
                    /* OPB (OUTPUT2, linear NV12) */
                    if (outTag < g_Sess.OpbCount) {
                        g_Sess.OpbBufs[outTag].InFw = FALSE;
                        if (err == 0 && filledLen > 0) {
                            if (g_Sess.ReadyTail - g_Sess.ReadyHead < VENUS_READY_Q_CAP) {
                                READY_FRAME *rf = &g_Sess.ReadyQ[g_Sess.ReadyTail % VENUS_READY_Q_CAP];
                                rf->OpbIdx      = outTag;
                                rf->FilledLen   = filledLen;
                                rf->Flags       = flags;
                                rf->TimestampUs = tsUs;
                                g_Sess.OpbBufs[outTag].InReadyQ = TRUE;
                                g_Sess.ReadyTail++;
                                g_Sess.FramesOut++;
                            } else {
                                QueueFillBuf(g_Sess.Sid, 1u, &g_Sess.OpbBufs[outTag], outTag);
                            }
                        } else {
                            if (flags & HFI_BUFFERFLAG_EOS) {
                                g_Sess.EosReached = TRUE;
                            }
                            if (!g_Sess.EosReached && g_Sess.Active) {
                                QueueFillBuf(g_Sess.Sid, 1u, &g_Sess.OpbBufs[outTag], outTag);
                            }
                        }
                    }
                }
            } else if (type == HFI_MSG_EVENT_NOTIFY && sz >= 24) {
                ULONG evId = dw[3], d1 = dw[4], d2 = dw[5];
                if (evId == HFI_EVENT_SESSION_ERROR || evId == HFI_EVENT_SYS_ERROR) {
                    VLog("  EVENT ERROR: id=%u d1=0x%x d2=0x%x\r\n", evId, d1, d2);
                    g_Sess.Error = TRUE;
                } else if (evId == HFI_EVENT_RELEASE_BUFFER_REF && sz >= 36) {
                    ULONG outTag = dw[8];
                    if (outTag < g_Sess.DpbCount && !g_Sess.DpbBufs[outTag].InFw && g_Sess.Active) {
                        QueueFillBuf(g_Sess.Sid, 0u, &g_Sess.DpbBufs[outTag], outTag);
                    }
                } else if (evId == HFI_EVENT_SESSION_SEQUENCE_CHANGED &&
                           (d1 == HFI_EVENT_SEQ_CHANGED_INSUFFICIENT || d1 == HFI_EVENT_SEQ_CHANGED_SUFFICIENT)) {
                    ULONG nProps = d2;
                    ULONG newW = g_Sess.Width, newH = g_Sess.Height, cropW = 0, cropH = 0, minCnt = 8u;
                    const UCHAR *p = (const UCHAR *)&dw[6];
                    const UCHAR *end = g_RxPkt + sz;
                    while (nProps > 0 && p + 4 <= end) {
                        ULONG pt = *(const ULONG *)p;
                        p += 4;
                        nProps--;
                        if (pt == HFI_PROPERTY_PARAM_FRAME_SIZE && p + 12 <= end) {
                            newW = *(const ULONG *)(p + 4);
                            newH = *(const ULONG *)(p + 8);
                            p += 12;
                        } else if (pt == HFI_INDEX_EXTRADATA_INPUT_CROP && p + 28 <= end) {
                            cropW = *(const ULONG *)(p + 20);
                            cropH = *(const ULONG *)(p + 24);
                            p += 28;
                        } else if (pt == HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS && p + 20 <= end) {
                            minCnt = *(const ULONG *)(p + 16);
                            p += 20;
                        } else if (pt == HFI_PROPERTY_CONFIG_BUFFER_REQS && p + 32 <= end) {
                            minCnt = *(const ULONG *)(p + 12); /* hold_count = count_min on 4XX */
                            p += 32;
                        } else if (pt == HFI_PROPERTY_PARAM_PROFILE_LEVEL_CUR && p + 8 <= end) {
                            p += 8;
                        } else if (pt == HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH && p + 8 <= end) {
                            p += 8;
                        } else if (pt == HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT && p + 4 <= end) {
                            p += 4;
                        } else if (pt == HFI_PROPERTY_PARAM_VDEC_COLOUR_SPACE && p + 4 <= end) {
                            p += 4;
                        } else if (pt == HFI_PROPERTY_CONFIG_VDEC_ENTROPY && p + 4 <= end) {
                            p += 4;
                        } else {
                            VLog("  SEQ_CHANGED unknown prop=0x%x (rem=%u)\r\n", pt, (ULONG)(end - p));
                            break;
                        }
                    }
                    if (cropW == 0) cropW = newW;
                    if (cropH == 0) cropH = newH;
                    VLog("  EVENT SEQ_CHANGED (%s): %ux%u crop %ux%u fw_min_cnt=%u\r\n",
                         (d1 == HFI_EVENT_SEQ_CHANGED_INSUFFICIENT) ? "insuff" : "suff",
                         newW, newH, cropW, cropH, minCnt);
                    if (d1 == HFI_EVENT_SEQ_CHANGED_INSUFFICIENT || !g_Sess.SeqConfigured) {
                        g_Sess.PendingSeqChange = TRUE;
                        g_Sess.PendingW         = newW;
                        g_Sess.PendingH         = newH;
                        g_Sess.PendingCropW     = cropW;
                        g_Sess.PendingCropH     = cropH;
                        g_Sess.PendingMinCnt    = minCnt;
                    } else {
                        g_Sess.CropW = cropW;
                        g_Sess.CropH = cropH;
                    }
                } else {
                    VLog("  EVENT_NOTIFY: id=0x%x d1=0x%x d2=0x%x sz=%u\r\n", evId, d1, d2, sz);
                }
            } else if (g_Sess.WaitMsgType == 0 || type != g_Sess.WaitMsgType) {
                VLog("  MSGQ: type=0x%x sz=%u d2=0x%x d3=0x%x\r\n",
                     type, sz, sz >= 12 ? dw[2] : 0, sz >= 16 ? dw[3] : 0);
            }
        }
        while (HfiReadQueue(IFACEQ_DBG_IDX, g_RxPkt, sizeof(g_RxPkt), &pktBytes)) {
            if (pktBytes > 20) {
                CHAR s[160];
                ULONG slen = min(pktBytes - 20u, (ULONG)(sizeof(s) - 1));
                RtlCopyMemory(s, g_RxPkt + 20, slen);
                s[slen] = '\0';
                VLog("  FWDBG: %s\r\n", s);
            }
        }
        if (g_Sess.WaitMsgType != 0 && g_Sess.WaitDone) {
            break;
        }
        if (StopOnFrame && (g_Sess.ReadyHead != g_Sess.ReadyTail || g_Sess.EosReached || g_Sess.PendingSeqChange)) {
            break;
        }
        if (elapsed >= MaxPollMs && !gotAny) {
            break;
        }
        if (MaxPollMs == 0) {
            break;
        }
        if (StopOnFrame && g_Sess.SeqConfigured && g_Sess.WaitMsgType == 0) {
            /* a frame is due: DelayMs(1) takes a whole clock tick (15.6 ms), too coarse for 30 fps */
            DelayHalfMs();
            if (++shortWaits < 8u) continue;    /* 4 ms per step, as long in total as the coarse wait was at least */
            shortWaits = 0;
        } else {
            DelayMs(1);
        }
        elapsed += 1;
    }
}

static BOOLEAN WaitForMsg(ULONG MsgType, ULONG TimeoutMs)
{
    g_Sess.WaitMsgType = MsgType;
    g_Sess.WaitDone    = FALSE;
    g_Sess.WaitErr     = 0xFFFFFFFFu;
    PumpMessages(TimeoutMs, FALSE);
    g_Sess.WaitMsgType = 0;
    return g_Sess.WaitDone && (g_Sess.WaitErr == 0);
}

static VOID ReleaseScratchIntBufs(VOID)
{
    ULONG i, dst = 0;
    for (i = 0; i < g_Sess.IntCount; i++) {
        DMA_BUF *b = &g_Sess.IntBufs[i];
        BOOLEAN isPersist = (b->Type == HFI_BUFFER_INTERNAL_PERSIST ||
                             b->Type == HFI_BUFFER_INTERNAL_PERSIST_1);
        if (isPersist) {
            if (dst != i) {
                g_Sess.IntBufs[dst] = *b;
                RtlZeroMemory(b, sizeof(*b));
            }
            dst++;
        } else {
            SendReleaseBuf(g_Sess.Sid, b->Type, b->Size, (ULONG)b->Pa);
            WaitForMsg(HFI_MSG_SESSION_RELEASE_BUFFERS, 200);
            FreeDma(b);
        }
    }
    g_Sess.IntCount = dst;
}

static VOID QueryAndAllocIntBufs(BOOLEAN IncludePersist)
{
    ULONG cmd[5] = { 20u, HFI_CMD_SESSION_GET_PROPERTY, g_Sess.Sid, 1u, HFI_PROPERTY_CONFIG_BUFFER_REQS };
    ULONG i, k;

    g_Sess.LastBufReqCount = 0;
    HfiWriteCmd(cmd);
    if (!WaitForMsg(HFI_MSG_SESSION_PROPERTY_INFO, 500)) {
        VLog("  GET_PROPERTY(BUFFER_REQS) timeout\r\n");
        return;
    }
    VLog("  BUFFER_REQS: %u entries\r\n", g_Sess.LastBufReqCount);
    for (i = 0; i < g_Sess.LastBufReqCount; i++) {
        HFI_BUFREQ *r = &g_Sess.LastBufReqs[i];
        BOOLEAN isScratch = (r->Type == HFI_BUFFER_INTERNAL_SCRATCH ||
                             r->Type == HFI_BUFFER_INTERNAL_SCRATCH_1 ||
                             r->Type == HFI_BUFFER_INTERNAL_SCRATCH_2);
        BOOLEAN isPersist = (r->Type == HFI_BUFFER_INTERNAL_PERSIST ||
                             r->Type == HFI_BUFFER_INTERNAL_PERSIST_1);
        if (r->Size > 0) {
            VLog("    req type=%u sz=%u min=%u act=%u\r\n", r->Type, r->Size, r->HoldCount, r->CountActual);
        }
        if (r->Type == HFI_BUFFER_OUTPUT && r->HoldCount > 0) {
            g_Sess.FwMinDpb = r->HoldCount;
        }
        if ((!isScratch && !(IncludePersist && isPersist)) || r->Size == 0) {
            continue;
        }
        ULONG cnt = r->CountActual ? r->CountActual : 1u;
        for (k = 0; k < cnt && g_Sess.IntCount < VENUS_MAX_INT_BUFS; k++) {
            DMA_BUF *b = &g_Sess.IntBufs[g_Sess.IntCount];
            if (AllocDma(b, r->Size, r->Type)) {
                SendSetBuf(g_Sess.Sid, r->Type, b->Size, (ULONG)b->Pa);
                g_Sess.IntCount++;
                VLog("  intbuf type=%u size=%u @ 0x%llx\r\n", r->Type, b->Size, b->Pa);
            }
        }
    }
}

static VOID ConfigureOutputProps(ULONG W, ULONG H, ULONG DpbCnt, ULONG OpbCnt)
{
    ULONG fs[3], fmt[2], ms[2], cnt[3], sz[2], wm;
    ULONG numMbs;

    g_Sess.Width    = W;
    g_Sess.Height   = H;
    g_Sess.Nv12Size = CalcNv12Size(W, H, &g_Sess.YStride, &g_Sess.YScanlines);
    g_Sess.UbwcSize = CalcNv12UbwcSize(W, H);

    numMbs = (ALIGN_UP(H, 16u) * ALIGN_UP(W, 16u)) / 256u;
    wm = (numMbs <= NUM_MBS_720P) ? 1u : 2u;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_WORK_MODE, &wm, 1);

    fs[0] = HFI_BUFFER_INPUT;   fs[1] = W; fs[2] = H; SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_FRAME_SIZE, fs, 3);

    fmt[0] = HFI_BUFFER_OUTPUT2; fmt[1] = HFI_COLOR_FORMAT_NV12;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_UNCOMPRESSED_FMT_SEL, fmt, 2);

    ms[0] = HFI_BUFFER_OUTPUT;  ms[1] = 0u; SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM, ms, 2);
    ms[0] = HFI_BUFFER_OUTPUT2; ms[1] = 1u; SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM, ms, 2);

    fmt[0] = HFI_BUFFER_OUTPUT;  fmt[1] = HFI_COLOR_FORMAT_NV12_UBWC;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_UNCOMPRESSED_FMT_SEL, fmt, 2);

    fs[0] = HFI_BUFFER_OUTPUT2; fs[1] = W; fs[2] = H; SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_FRAME_SIZE, fs, 3);

    sz[0] = HFI_BUFFER_OUTPUT2; sz[1] = g_Sess.Nv12Size;   SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL, sz, 2);
    sz[0] = HFI_BUFFER_OUTPUT;  sz[1] = g_Sess.UbwcSize;   SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL, sz, 2);

    cnt[0] = HFI_BUFFER_INPUT;   cnt[1] = VENUS_MAX_IN_BUFS; cnt[2] = VENUS_MAX_IN_BUFS;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, cnt, 3);
    cnt[0] = HFI_BUFFER_OUTPUT;  cnt[1] = DpbCnt; cnt[2] = DpbCnt;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, cnt, 3);
    cnt[0] = HFI_BUFFER_OUTPUT2; cnt[1] = OpbCnt; cnt[2] = OpbCnt;
    SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, cnt, 3);
}

static VOID HandleSeqChanged(ULONG NewW, ULONG NewH, ULONG CropW, ULONG CropH, ULONG FwMinCnt)
{
    ULONG i, dpbCnt, opbCnt;

    /* Free previous DPB/OPB buffers if any */
    for (i = 0; i < g_Sess.DpbCount; i++) FreeDma(&g_Sess.DpbBufs[i]);
    for (i = 0; i < g_Sess.OpbCount; i++) FreeDma(&g_Sess.OpbBufs[i]);
    g_Sess.DpbCount = 0;
    g_Sess.OpbCount = 0;
    g_Sess.ReadyHead = g_Sess.ReadyTail = 0;

    g_Sess.CropW = CropW;
    g_Sess.CropH = CropH;
    dpbCnt = max(FwMinCnt + 2u, 10u);
    if (dpbCnt > VENUS_MAX_DPB_BUFS) dpbCnt = VENUS_MAX_DPB_BUFS;
    opbCnt = max(FwMinCnt, 8u);
    if (opbCnt > VENUS_MAX_OPB_BUFS) opbCnt = VENUS_MAX_OPB_BUFS;

    ConfigureOutputProps(NewW, NewH, dpbCnt, opbCnt);
    ReleaseScratchIntBufs();
    QueryAndAllocIntBufs(FALSE);

    if (g_Sess.FwMinDpb > dpbCnt && g_Sess.FwMinDpb <= VENUS_MAX_DPB_BUFS) {
        ULONG cnt[3];
        dpbCnt = g_Sess.FwMinDpb;
        if (opbCnt < g_Sess.FwMinDpb && g_Sess.FwMinDpb <= VENUS_MAX_OPB_BUFS) {
            opbCnt = g_Sess.FwMinDpb;
        }
        cnt[0] = HFI_BUFFER_OUTPUT;  cnt[1] = dpbCnt; cnt[2] = dpbCnt;
        SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, cnt, 3);
        cnt[0] = HFI_BUFFER_OUTPUT2; cnt[1] = opbCnt; cnt[2] = opbCnt;
        SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, cnt, 3);
    }

    for (i = 0; i < dpbCnt; i++) {
        if (!AllocDma(&g_Sess.DpbBufs[i], g_Sess.UbwcSize, HFI_BUFFER_OUTPUT)) break;
        g_Sess.DpbCount++;
    }
    for (i = 0; i < opbCnt; i++) {
        if (!AllocDma(&g_Sess.OpbBufs[i], g_Sess.Nv12Size, HFI_BUFFER_OUTPUT2)) break;
        g_Sess.OpbCount++;
    }
    VLog("  SEQ_RECONF: %ux%u (crop %ux%u) stride=%u scl=%u dpb=%u(%u B) opb=%u(%u B)\r\n",
         NewW, NewH, CropW, CropH, g_Sess.YStride, g_Sess.YScanlines,
         g_Sess.DpbCount, g_Sess.UbwcSize, g_Sess.OpbCount, g_Sess.Nv12Size);

    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SESSION_CONTINUE);
    for (i = 0; i < g_Sess.DpbCount; i++) {
        QueueFillBuf(g_Sess.Sid, 0u, &g_Sess.DpbBufs[i], i);
    }
    for (i = 0; i < g_Sess.OpbCount; i++) {
        QueueFillBuf(g_Sess.Sid, 1u, &g_Sess.OpbBufs[i], i);
    }
    g_Sess.SeqConfigured = TRUE;
    PumpMessages(10, TRUE);
}

static VOID ProcessPendingSeqChange(VOID)
{
    if (g_Sess.PendingSeqChange && g_Sess.Active) {
        ULONG w = g_Sess.PendingW, h = g_Sess.PendingH;
        ULONG cw = g_Sess.PendingCropW, ch = g_Sess.PendingCropH;
        ULONG mc = g_Sess.PendingMinCnt;
        g_Sess.PendingSeqChange = FALSE;
        HandleSeqChanged(w, h, cw, ch, mc);
    }
}

static VOID CloseSessionLocked(VOID)
{
    ULONG i;
    if (!g_Sess.Active) {
        return;
    }
    VLog("CloseSession sid=%u (in=%u out=%u)\r\n", g_Sess.Sid, g_Sess.FramesIn, g_Sess.FramesOut);
    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SESSION_STOP);
    WaitForMsg(HFI_MSG_SESSION_STOP, 300);
    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SESSION_RELEASE_RESOURCES);
    WaitForMsg(HFI_MSG_SESSION_RELEASE_RESOURCES, 300);
    for (i = 0; i < g_Sess.IntCount; i++) {
        SendReleaseBuf(g_Sess.Sid, g_Sess.IntBufs[i].Type, g_Sess.IntBufs[i].Size, (ULONG)g_Sess.IntBufs[i].Pa);
        WaitForMsg(HFI_MSG_SESSION_RELEASE_BUFFERS, 100);
    }
    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SYS_SESSION_END);
    WaitForMsg(HFI_MSG_SYS_SESSION_END, 300);

    for (i = 0; i < VENUS_MAX_IN_BUFS; i++) FreeDma(&g_Sess.InBufs[i]);
    for (i = 0; i < g_Sess.DpbCount; i++)   FreeDma(&g_Sess.DpbBufs[i]);
    for (i = 0; i < g_Sess.OpbCount; i++)   FreeDma(&g_Sess.OpbBufs[i]);
    for (i = 0; i < g_Sess.IntCount; i++)   FreeDma(&g_Sess.IntBufs[i]);
    RtlZeroMemory(&g_Sess, sizeof(g_Sess));
}

VOID VenusDecodeCleanup(WDFFILEOBJECT FileObj)
{
    AcquireLock();
    if (g_Sess.Active && (FileObj == NULL || g_Sess.OwnerFile == FileObj)) {
        CloseSessionLocked();
    }
    ReleaseLock();
}

static BOOLEAN OpenSessionLocked(WDFFILEOBJECT FileObj, const VENUS_OPEN_IN *In, ULONG Flags, VENUS_OPEN_OUT *Out)
{
    ULONG initPkt[5], i;
    /* Start at minimum AR50_LITE resolution (128x128) so first SPS always triggers SEQ_CHANGED_INSUFFICIENT */
    ULONG initW = 128u, initH = 128u;
    ULONG reqW = In->Width ? In->Width : 1280u;
    ULONG reqH = In->Height ? In->Height : 720u;

    RtlZeroMemory(Out, sizeof(*Out));
    if (!g_Ready) {
        Out->Status = 1;
        return FALSE;
    }
    if (g_Sess.Active && g_Sess.OwnerFile != FileObj) {
        VLog("  OpenSession rejected: busy by another handle\r\n");
        Out->Status = 6;
        return FALSE;
    }
    CloseSessionLocked();

    g_Sess.Sid       = 1u;
    g_Sess.OwnerFile = FileObj;
    g_Sess.Codec     = In->Codec ? In->Codec : VENUS_CODEC_H264;
    g_Sess.CropW     = reqW;
    g_Sess.CropH     = reqH;

    initPkt[0] = 20u;
    initPkt[1] = HFI_CMD_SYS_SESSION_INIT;
    initPkt[2] = g_Sess.Sid;
    initPkt[3] = VIDC_SESSION_TYPE_DEC;
    initPkt[4] = g_Sess.Codec;
    HfiWriteCmd(initPkt);
    if (!WaitForMsg(HFI_MSG_SYS_SESSION_INIT, 500)) {
        VLog("  SYS_SESSION_INIT failed (done=%u err=0x%x)\r\n", g_Sess.WaitDone ? 1 : 0, g_Sess.WaitErr);
        Out->Status = 2;
        return FALSE;
    }

    g_Sess.Active = TRUE;
    if (Flags & VENUS_OPEN_DECODE_ORDER) {
        ULONG order = HFI_OUTPUT_ORDER_DECODE;
        SendSetPropU32(g_Sess.Sid, HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER, &order, 1);
    }
    ConfigureOutputProps(initW, initH, 18u, 18u);
    QueryAndAllocIntBufs(TRUE);

    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SESSION_LOAD_RESOURCES);
    if (!WaitForMsg(HFI_MSG_SESSION_LOAD_RESOURCES, 500)) {
        VLog("  LOAD_RESOURCES failed (done=%u err=0x%x)\r\n", g_Sess.WaitDone ? 1 : 0, g_Sess.WaitErr);
        CloseSessionLocked();
        Out->Status = 3;
        return FALSE;
    }
    SendSessCmdSimple(g_Sess.Sid, HFI_CMD_SESSION_START);
    if (!WaitForMsg(HFI_MSG_SESSION_START, 500)) {
        VLog("  SESSION_START failed (done=%u err=0x%x)\r\n", g_Sess.WaitDone ? 1 : 0, g_Sess.WaitErr);
        CloseSessionLocked();
        Out->Status = 4;
        return FALSE;
    }

    for (i = 0; i < VENUS_MAX_IN_BUFS; i++) {
        if (!AllocDma(&g_Sess.InBufs[i], VENUS_IN_BUF_SIZE, HFI_BUFFER_INPUT)) {
            CloseSessionLocked();
            Out->Status = 5;
            return FALSE;
        }
    }

    VLog("OpenSession OK: codec=0x%x init=%ux%u req=%ux%u\r\n", g_Sess.Codec, initW, initH, reqW, reqH);
    Out->Status        = 0;
    Out->Width         = reqW;
    Out->Height        = reqH;
    Out->OutFrameBytes = CalcNv12Size(reqW, reqH, &Out->YStride, &Out->YScanlines);
    return TRUE;
}

/* ---------------- IOCTL dispatcher ---------------- */

NTSTATUS VenusHandleIoctl(WDFFILEOBJECT FileObj, ULONG Code, PVOID InBuf, SIZE_T InLen,
                          PVOID OutBuf, SIZE_T OutLen, SIZE_T *BytesOut)
{
    *BytesOut = 0;

    if (Code == IOCTL_VENUS_GET_INFO) {
        VENUS_INFO *info;
        if (OutLen < sizeof(VENUS_INFO) || OutBuf == NULL) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        info = (VENUS_INFO *)OutBuf;
        RtlZeroMemory(info, sizeof(*info));
        info->Ready     = g_Ready ? 1u : 0u;
        info->HwVersion = g_HwVersion;
        info->DecCodecs = g_DecCodecs;
        info->EncCodecs = g_EncCodecs;
        RtlCopyMemory(info->FwVersion, g_FwVersion, sizeof(info->FwVersion));
        *BytesOut = sizeof(VENUS_INFO);
        return STATUS_SUCCESS;
    }

    AcquireLock();

    if (Code == IOCTL_VENUS_OPEN) {
        VENUS_OPEN_IN in;
        if (InLen < FIELD_OFFSET(VENUS_OPEN_IN, Flags) || OutLen < sizeof(VENUS_OPEN_OUT) || !InBuf || !OutBuf) {
            ReleaseLock();
            return STATUS_INVALID_PARAMETER;
        }
        /* METHOD_BUFFERED: input and output are the same memory */
        RtlZeroMemory(&in, sizeof(in));
        RtlCopyMemory(&in, InBuf, min(InLen, sizeof(in)));
        OpenSessionLocked(FileObj, &in, in.Flags, (VENUS_OPEN_OUT *)OutBuf);
        *BytesOut = sizeof(VENUS_OPEN_OUT);
        ReleaseLock();
        return STATUS_SUCCESS;
    }

    /* everything below works on the session: only for the handle that opened it */
    if (g_Sess.Active && g_Sess.OwnerFile != FileObj) {
        ReleaseLock();
        return STATUS_ACCESS_DENIED;
    }

    if (Code == IOCTL_VENUS_CLOSE) {
        CloseSessionLocked();
        ReleaseLock();
        return STATUS_SUCCESS;
    }

    if (Code == IOCTL_VENUS_FLUSH) {
        if (g_Sess.Active) {
            ULONG fl[4] = { 16u, HFI_CMD_SESSION_FLUSH, g_Sess.Sid, HFI_FLUSH_ALL };
            HfiWriteCmd(fl);
            WaitForMsg(HFI_MSG_SESSION_FLUSH, 500);
            g_Sess.ReadyHead = g_Sess.ReadyTail = 0;
            g_Sess.EosReached = FALSE;
        }
        ReleaseLock();
        return STATUS_SUCCESS;
    }

    if (Code == IOCTL_VENUS_DECODE_IN) {
        const VENUS_DECODE_IN_HDR *ih;
        ULONG slot = MAXULONG, i, waitMs = 0;
        if (!g_Sess.Active || InLen < sizeof(VENUS_DECODE_IN_HDR) || !InBuf) {
            ReleaseLock();
            return STATUS_INVALID_DEVICE_STATE;
        }
        ih = (const VENUS_DECODE_IN_HDR *)InBuf;
        if (ih->DataLen > VENUS_IN_BUF_SIZE || sizeof(*ih) + ih->DataLen > InLen) {
            ReleaseLock();
            return STATUS_INVALID_PARAMETER;
        }
        /* Find a free input buffer (wait up to 200 ms pumping HFI) */
        while (waitMs <= 200u) {
            PumpMessages(0, FALSE);
            ProcessPendingSeqChange();
            for (i = 0; i < VENUS_MAX_IN_BUFS; i++) {
                if (!g_Sess.InBufs[i].InFw) { slot = i; break; }
            }
            if (slot != MAXULONG) break;
            DelayMs(1);
            waitMs += 1;
        }
        if (slot == MAXULONG) {
            ReleaseLock();
            return STATUS_DEVICE_BUSY;
        }
        if (ih->DataLen > 0) {
            RtlCopyMemory(g_Sess.InBufs[slot].Va, (const UCHAR *)InBuf + sizeof(*ih), ih->DataLen);
            KeMemoryBarrier();
        }
        QueueEmptyBuf(g_Sess.Sid, &g_Sess.InBufs[slot], ih->DataLen, ih->TimestampUs, ih->Flags, slot);
        g_Sess.FramesIn++;
        /* Give Venus a moment to emit SEQ_CHANGED on the very first SPS/PPS frame */
        PumpMessages(g_Sess.SeqConfigured ? 0u : 50u, TRUE);
        ProcessPendingSeqChange();
        ReleaseLock();
        return STATUS_SUCCESS;
    }

    if (Code == IOCTL_VENUS_DECODE_OUT) {
        VENUS_DECODE_OUT_HDR *oh;
        if (!g_Sess.Active || OutLen < sizeof(VENUS_DECODE_OUT_HDR) || !OutBuf) {
            ReleaseLock();
            return STATUS_INVALID_PARAMETER;
        }
        oh = (VENUS_DECODE_OUT_HDR *)OutBuf;
        RtlZeroMemory(oh, sizeof(*oh));
        PumpMessages(g_Sess.ReadyHead == g_Sess.ReadyTail ? 4u : 0u, TRUE);
        ProcessPendingSeqChange();
        if (g_Sess.ReadyHead != g_Sess.ReadyTail) {
            READY_FRAME rf = g_Sess.ReadyQ[g_Sess.ReadyHead % VENUS_READY_Q_CAP];
            DMA_BUF *opb = &g_Sess.OpbBufs[rf.OpbIdx];
            ULONG copyBytes = min(g_Sess.Nv12Size, (ULONG)(OutLen - sizeof(*oh)));
            g_Sess.ReadyHead++;
            KeMemoryBarrier();
            if (opb->Cached) SpesDcacheFlush(opb->Va, opb->Size);   /* drop lines read ahead while Venus wrote */
            RtlCopyMemory((UCHAR *)OutBuf + sizeof(*oh), opb->Va, copyBytes);
            opb->InReadyQ = FALSE;
            QueueFillBuf(g_Sess.Sid, 1u, opb, rf.OpbIdx);

            oh->Status      = 0u;
            oh->Width       = g_Sess.CropW;
            oh->Height      = g_Sess.CropH;
            oh->YStride     = g_Sess.YStride;
            oh->YScanlines  = g_Sess.YScanlines;
            oh->DataLen     = copyBytes;
            oh->TimestampUs = rf.TimestampUs;
            *BytesOut = sizeof(*oh) + copyBytes;
        } else if (g_Sess.EosReached) {
            oh->Status = 2u;
            *BytesOut  = sizeof(*oh);
        } else {
            oh->Status = 1u;
            *BytesOut  = sizeof(*oh);
        }
        ReleaseLock();
        return STATUS_SUCCESS;
    }

    ReleaseLock();
    return STATUS_INVALID_DEVICE_REQUEST;
}
