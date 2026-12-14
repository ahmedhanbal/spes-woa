/*
 * Capture circuit "Microphone0" (v1.4): bridge pin (KSNODETYPE_MICROPHONE) -> volume -> mute -> host pin, 48 kHz 16-bit mono.
 * The main microphone of the phone; the hardware side (HwMic*) is in hw.c. It is powered only while a stream is prepared.
 * Modeled on Windows-driver-samples audio/Acx/Samples/Common/CaptureCircuit.cpp, rewritten in C.
 *
 * Stream: the DSP writes a contiguous ring of MIC_SLOTS packets. A 5 ms timer follows its write index; every full packet is copied
 * into the next of the two engine buffers and announced with AcxRtStreamNotifyPacketComplete.
 */
#include "tspk.h"

#define MIC_PACKETS   2
#define MIC_SLOTS     16
#define MIC_TIMER_MS  5
#define NR_TAPS       48                        /* 1.0 ms FIR at 48 kHz; with 0.5 ms primary delay covers +/-17 cm (full 360 deg) */
#define NR_DELAY      24

/* {8A1E6D52-70C4-4B0B-A7E2-6225A0D1C4B8} */
static const GUID g_MicComponent = { 0x8a1e6d52, 0x70c4, 0x4b0b, { 0xa7, 0xe2, 0x62, 0x25, 0xa0, 0xd1, 0xc4, 0xb8 } };
/* {8A1E6D52-70C4-4B0B-A7E2-6225A0D1C4BA} */
static const GUID g_HsMicComponent = { 0x8a1e6d52, 0x70c4, 0x4b0b, { 0xa7, 0xe2, 0x62, 0x25, 0xa0, 0xd1, 0xc4, 0xba } };
/* {8A1E6D52-70C4-4B0B-A7E2-6225A0D1C4BB} — registered under HKR\MediaCategories in SpesSpeaker.inf */
static const GUID g_HsMicPinName = { 0x8a1e6d52, 0x70c4, 0x4b0b, { 0xa7, 0xe2, 0x62, 0x25, 0xa0, 0xd1, 0xc4, 0xbb } };
DECLARE_CONST_UNICODE_STRING(MicCircuitName, L"Microphone0");
DECLARE_CONST_UNICODE_STRING(HsMicCircuitName, L"HeadsetMic0");

typedef struct { WDFDEVICE Device; BOOLEAN Headset; } MIC_ELEM_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MIC_ELEM_CONTEXT, MicGetElem)

typedef struct {
    ACXSTREAM        Stream;
    WDFDEVICE        Device;
    WDFTIMER         Timer;
    KSPIN_LOCK       Lock;
    ULONG            PacketSize, DspPktSize, DspChannels, Chunk, Ring;
    PUCHAR           Va;                        /* DSP ring, contiguous, non-cached */
    PHYSICAL_ADDRESS Pa;
    SIZE_T           AllocBytes;
    PUCHAR           Pkt[MIC_PACKETS], PktData[MIC_PACKETS];
    PMDL             Mdl[MIC_PACKETS];
    BOOLEAN          Headset;
    BOOLEAN          Prepared, Running;
    ULONG            LastIndex;                 /* last DSP write index */
    ULONG            ReadAt;                    /* ring offset of the next packet to hand out */
    ULONG            Pending;                   /* bytes in the ring from ReadAt on */
    ULONG            PacketsDone;
    ULONGLONG        Linear;                    /* bytes captured since creation */
    ULONGLONG        LastStartQpc, PacketQpc;   /* start of the last finished packet, length of one packet */
    /* dual-mic adaptive noise canceller (primary AMIC1, reference AMIC3) */
    SHORT            NrD[NR_DELAY];
    SHORT            NrX[NR_TAPS];
    LONG             NrW[NR_TAPS];              /* Q14 weights, clamped to [-1.5, +1.5] */
    ULONG            NrDIdx, NrXIdx;
    ULONG            NrEnvD, NrEnvX;            /* smoothed |d|, |x| in Q8 (~21 ms tau) */
    ULONGLONG        NrSumD, NrSumX, NrSumE, NrSamples;
} MIC_STREAM_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MIC_STREAM_CONTEXT, MicGetStream)

static KSDATAFORMAT_WAVEFORMATEXTENSIBLE g_Fmt = {
    { sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE), 0, 0, 0,
      STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO), STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
      STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) },
    { { WAVE_FORMAT_EXTENSIBLE, 1, 48000, 96000, 2, 16, sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) },
      { 16 }, KSAUDIO_SPEAKER_MONO, STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM) }
};

/* ---------------- stream ---------------- */

/* Fixed-point dual-mic NLMS adaptive noise canceller: ch0 = AMIC1 (primary), ch1 = AMIC3 (top ambient reference). */
static VOID MicProcessDual(MIC_STREAM_CONTEXT *s, SHORT *Out, ULONG Samples)
{
    ULONG n, k, rd = s->ReadAt;

    for (n = 0; n < Samples; n++) {
        const SHORT *pair = (const SHORT *)(s->Va + rd);
        SHORT dIn = pair[0];
        SHORT xIn = pair[1];
        SHORT d;
        LONGLONG acc = 0;
        ULONGLONG xNorm = 524288ULL;            /* regularization floor (~rms 104) so silence does not amplify noise */
        ULONG pos, ad, ax;
        LONG y, err;

        rd += 4;
        if (rd >= s->Ring) {
            rd = 0;
        }
        d = s->NrD[s->NrDIdx];
        s->NrD[s->NrDIdx] = dIn;
        if (++s->NrDIdx >= NR_DELAY) {
            s->NrDIdx = 0;
        }
        s->NrX[s->NrXIdx] = xIn;

        pos = s->NrXIdx;
        for (k = 0; k < NR_TAPS; k++) {
            LONG xk = s->NrX[pos];
            acc += (LONGLONG)s->NrW[k] * xk;
            xNorm += (ULONGLONG)((LONGLONG)xk * xk);
            pos = (pos == 0) ? (NR_TAPS - 1) : (pos - 1);
        }
        y = (LONG)(acc >> 14);
        err = (LONG)d - y;
        if (err > 32767) {
            err = 32767;
        } else if (err < -32768) {
            err = -32768;
        }

        ad = (ULONG)(d < 0 ? -(LONG)d : (LONG)d) << 8;
        ax = (ULONG)(xIn < 0 ? -(LONG)xIn : (LONG)xIn) << 8;
        s->NrEnvD = (ULONG)((LONG)s->NrEnvD + (((LONG)ad - (LONG)s->NrEnvD) >> 10));
        s->NrEnvX = (ULONG)((LONG)s->NrEnvX + (((LONG)ax - (LONG)s->NrEnvX) >> 10));

        /* Double-talk guard: freeze adaptation when bottom mic is noticeably louder than top mic (near-field speech). */
        if (s->NrEnvX > (40u << 8) && s->NrEnvD <= (s->NrEnvX + (s->NrEnvX >> 2))) {
            LONGLONG scale = ((LONGLONG)err << 24) / (LONGLONG)xNorm;   /* mu = 1/16 in Q14, shifted <<14 */
            pos = s->NrXIdx;
            for (k = 0; k < NR_TAPS; k++) {
                LONG xk = s->NrX[pos];
                LONG w = s->NrW[k] - (s->NrW[k] >> 13) + (LONG)((scale * xk) >> 14);
                if (w > 24576) {
                    w = 24576;
                } else if (w < -24576) {
                    w = -24576;
                }
                s->NrW[k] = w;
                pos = (pos == 0) ? (NR_TAPS - 1) : (pos - 1);
            }
        }
        if (++s->NrXIdx >= NR_TAPS) {
            s->NrXIdx = 0;
        }
        if (Out != NULL) {
            Out[n] = (SHORT)err;
        }
        s->NrSumD += (ULONGLONG)(d < 0 ? -(LONG)d : (LONG)d);
        s->NrSumX += (ULONGLONG)(xIn < 0 ? -(LONG)xIn : (LONG)xIn);
        s->NrSumE += (ULONGLONG)(err < 0 ? -err : err);
        s->NrSamples++;
    }
}

static VOID MicUpdate(MIC_STREAM_CONTEXT *s, BOOLEAN Notify)
{
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    ULONG idx, delta, first;

    if (!s->Running || s->Ring == 0 || s->Va == NULL || !HwMicPosition(s, &idx) || idx >= s->Ring) {
        return;
    }
    delta = (idx + s->Ring - s->LastIndex) % s->Ring;
    s->LastIndex = idx;
    s->Linear += delta;
    s->Pending += delta;
    while (Notify && s->Pending >= s->DspPktSize) {
        ULONG pkt = s->PacketsDone;
        PUCHAR to = s->PktData[pkt % MIC_PACKETS];
        if (s->DspChannels == 2) {
            MicProcessDual(s, (SHORT *)to, s->PacketSize / 2);
        } else if (to != NULL) {
            first = min(s->PacketSize, s->Ring - s->ReadAt);
            RtlCopyMemory(to, s->Va + s->ReadAt, first);
            if (first < s->PacketSize) {
                RtlCopyMemory(to + first, s->Va, s->PacketSize - first);
            }
        }
        s->ReadAt = (s->ReadAt + s->DspPktSize) % s->Ring;
        s->Pending -= s->DspPktSize;
        s->LastStartQpc = (ULONGLONG)qpc.QuadPart - s->PacketQpc;
        s->PacketsDone++;
        (VOID)AcxRtStreamNotifyPacketComplete(s->Stream, pkt, (ULONGLONG)qpc.QuadPart);
    }
}

static EVT_WDF_TIMER MicTimer;
static VOID MicTimer(WDFTIMER Timer)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(WdfTimerGetParentObject(Timer));
    KIRQL irql;

    KeAcquireSpinLock(&s->Lock, &irql);
    MicUpdate(s, TRUE);
    KeReleaseSpinLock(&s->Lock, irql);
}

static VOID MicFreeBuffers(MIC_STREAM_CONTEXT *s)
{
    ULONG i;

    for (i = 0; i < MIC_PACKETS; i++) {
        if (s->Mdl[i] != NULL) {
            IoFreeMdl(s->Mdl[i]);
            s->Mdl[i] = NULL;
        }
        if (s->Pkt[i] != NULL) {
            ExFreePoolWithTag(s->Pkt[i], TSPK_TAG);
            s->Pkt[i] = NULL;
            s->PktData[i] = NULL;
        }
    }
    if (s->Va != NULL) {
        MmFreeContiguousMemorySpecifyCache(s->Va, s->AllocBytes, MmNonCached);
        s->Va = NULL;
    }
}

static EVT_ACX_STREAM_ALLOCATE_RTPACKETS MicAllocPackets;
static NTSTATUS MicAllocPackets(ACXSTREAM Stream, ULONG PacketCount, ULONG PacketSize, PACX_RTPACKET *Packets)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    PHYSICAL_ADDRESS lo, hi, bound;
    PACX_RTPACKET p;
    ULONG i;

    if (PacketCount != MIC_PACKETS || PacketSize == 0 || PacketSize > 0x100000) {
        LogPrint("mic alloc: %u packets x %u bytes not supported\r\n", PacketCount, PacketSize);
        return STATUS_NOT_SUPPORTED;
    }
    s->DspChannels = s->Headset ? 1u : 2u;
    s->DspPktSize = PacketSize * s->DspChannels;
    s->Chunk = (PacketSize + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    s->Ring = MIC_SLOTS * s->DspPktSize;
    s->AllocBytes = ((SIZE_T)s->Ring + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);
    lo.QuadPart = 0;
    hi.QuadPart = 0xEFFFFFFF;                   /* below 4 GiB for the DSP */
    bound.QuadPart = 0;
    s->Va = MmAllocateContiguousMemorySpecifyCache(s->AllocBytes, lo, hi, bound, MmNonCached);
    if (s->Va == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(s->Va, s->AllocBytes);
    s->Pa = MmGetPhysicalAddress(s->Va);
    p = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ACX_RTPACKET) * MIC_PACKETS, TSPK_TAG);
    if (p == NULL) {
        MicFreeBuffers(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (i = 0; i < MIC_PACKETS; i++) {
        s->Pkt[i] = ExAllocatePool2(POOL_FLAG_NON_PAGED, s->Chunk, TSPK_TAG);
        s->Mdl[i] = s->Pkt[i] != NULL ? IoAllocateMdl(s->Pkt[i], s->Chunk, FALSE, FALSE, NULL) : NULL;
        if (s->Mdl[i] == NULL) {
            MicFreeBuffers(s);
            ExFreePoolWithTag(p, TSPK_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(s->Mdl[i]);
        ACX_RTPACKET_INIT(&p[i]);
        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&p[i].RtPacketBuffer, s->Mdl[i], s->Chunk);
        p[i].RtPacketSize = PacketSize;
        p[i].RtPacketOffset = (i == 0) ? s->Chunk - PacketSize : 0;
        s->PktData[i] = s->Pkt[i] + p[i].RtPacketOffset;
    }
    s->PacketSize = PacketSize;
    *Packets = p;
    LogPrint("mic alloc: 2 x %u bytes, dsp ring pa %llx\r\n", PacketSize, (ULONGLONG)s->Pa.QuadPart);
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_FREE_RTPACKETS MicFreePackets;
static VOID MicFreePackets(ACXSTREAM Stream, PACX_RTPACKET Packets, ULONG PacketCount)
{
    UNREFERENCED_PARAMETER(PacketCount);
    MicFreeBuffers(MicGetStream(Stream));
    ExFreePoolWithTag(Packets, TSPK_TAG);
}

static EVT_ACX_STREAM_GET_HW_LATENCY MicGetLatency;
static NTSTATUS MicGetLatency(ACXSTREAM Stream, ULONG *FifoSize, ULONG *Delay)
{
    UNREFERENCED_PARAMETER(Stream);
    *FifoSize = 128;
    *Delay = 0;
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_GET_CURRENT_PACKET MicGetCurrentPacket;
static NTSTATUS MicGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    KIRQL irql;

    KeAcquireSpinLock(&s->Lock, &irql);
    *CurrentPacket = s->PacketsDone;
    KeReleaseSpinLock(&s->Lock, irql);
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_GET_CAPTURE_PACKET MicGetCapturePacket;
static NTSTATUS MicGetCapturePacket(ACXSTREAM Stream, ULONG *LastCapturePacket, ULONGLONG *QPCPacketStart, BOOLEAN *MoreData)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    KIRQL irql;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&s->Lock, &irql);
    if (s->PacketsDone == 0) {
        *LastCapturePacket = 0;
        *QPCPacketStart = 0;
        status = STATUS_DEVICE_NOT_READY;
    } else {
        *LastCapturePacket = s->PacketsDone - 1;
        *QPCPacketStart = s->LastStartQpc;
    }
    KeReleaseSpinLock(&s->Lock, irql);
    *MoreData = FALSE;
    return status;
}

static EVT_ACX_STREAM_GET_PRESENTATION_POSITION MicGetPresentation;
static NTSTATUS MicGetPresentation(ACXSTREAM Stream, PULONGLONG PositionInBlocks, PULONGLONG QPCPosition)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    KIRQL irql;

    KeAcquireSpinLock(&s->Lock, &irql);
    MicUpdate(s, FALSE);
    *PositionInBlocks = s->Linear / (s->DspChannels != 0 ? (s->DspChannels * 2u) : 2u);
    KeReleaseSpinLock(&s->Lock, irql);
    *QPCPosition = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_PREPARE_HARDWARE MicPrepare;
static NTSTATUS MicPrepare(ACXSTREAM Stream)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    NTSTATUS status;

    if (s->Va == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    status = HwMicPrepare(s, s->Headset, s->Pa, s->Ring);
    s->Prepared = NT_SUCCESS(status) ? TRUE : FALSE;
    return status;                              /* no silent fake recording when the hardware is not there */
}

static EVT_ACX_STREAM_RELEASE_HARDWARE MicRelease;
static NTSTATUS MicRelease(ACXSTREAM Stream)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);

    if (s->Prepared) {
        HwMicRelease(s);
        s->Prepared = FALSE;
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_RUN MicRun;
static NTSTATUS MicRun(ACXSTREAM Stream)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    LARGE_INTEGER freq;
    ULONG idx = 0;
    KIRQL irql;
    NTSTATUS status = HwMicRun(s);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    (VOID)KeQueryPerformanceCounter(&freq);
    (VOID)HwMicPosition(s, &idx);
    KeAcquireSpinLock(&s->Lock, &irql);
    s->PacketQpc = (ULONGLONG)freq.QuadPart * s->PacketSize / 96000;
    s->LastIndex = idx < s->Ring ? (idx & ~(s->DspChannels * 2u - 1u)) : 0;
    s->ReadAt = s->LastIndex;
    s->Pending = 0;
    RtlZeroMemory(s->NrD, sizeof(s->NrD));
    RtlZeroMemory(s->NrX, sizeof(s->NrX));
    RtlZeroMemory(s->NrW, sizeof(s->NrW));
    s->NrDIdx = 0;
    s->NrXIdx = 0;
    s->NrEnvD = 0;
    s->NrEnvX = 0;
    s->NrSumD = 0;
    s->NrSumX = 0;
    s->NrSumE = 0;
    s->NrSamples = 0;
    s->Running = TRUE;
    KeReleaseSpinLock(&s->Lock, irql);
    WdfTimerStart(s->Timer, WDF_REL_TIMEOUT_IN_MS(MIC_TIMER_MS));
    LogPrint("%s run: index %u, next packet %u\r\n", s->Headset ? "hsmic" : "mic", idx, s->PacketsDone);
    return STATUS_SUCCESS;
}

static EVT_ACX_STREAM_PAUSE MicPause;
static NTSTATUS MicPause(ACXSTREAM Stream)
{
    MIC_STREAM_CONTEXT *s = MicGetStream(Stream);
    KIRQL irql;

    WdfTimerStop(s->Timer, TRUE);
    KeAcquireSpinLock(&s->Lock, &irql);
    s->Running = FALSE;
    KeReleaseSpinLock(&s->Lock, irql);
    HwMicPause(s);
    if (s->DspChannels == 2 && s->NrSamples > 0) {
        LogPrint("mic pause: %llu bytes, %u packets (avg d=%llu x=%llu out=%llu)\r\n", s->Linear, s->PacketsDone,
                 s->NrSumD / s->NrSamples, s->NrSumX / s->NrSamples, s->NrSumE / s->NrSamples);
    } else {
        LogPrint("%s pause: %llu bytes, %u packets\r\n", s->Headset ? "hsmic" : "mic", s->Linear, s->PacketsDone);
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_CIRCUIT_CREATE_STREAM MicEvtCreateStream;
static NTSTATUS MicEvtCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit, ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                   ACXDATAFORMAT StreamFormat, const GUID *SignalProcessingMode, ACXOBJECTBAG VarArguments)
{
    ACX_STREAM_CALLBACKS cb;
    ACX_RT_STREAM_CALLBACKS rt;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_TIMER_CONFIG tcfg;
    MIC_STREAM_CONTEXT *s;
    ACXSTREAM stream;
    BOOLEAN hs = (Circuit == SpkGetDevice(Device)->HsMicCircuit);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);
    if (AcxDataFormatGetChannelsCount(StreamFormat) != 1 || AcxDataFormatGetSampleRate(StreamFormat) != 48000 ||
        AcxDataFormatGetBlockAlign(StreamFormat) != 2) {
        return STATUS_NOT_SUPPORTED;
    }
    ACX_STREAM_CALLBACKS_INIT(&cb);
    cb.EvtAcxStreamPrepareHardware = MicPrepare;
    cb.EvtAcxStreamReleaseHardware = MicRelease;
    cb.EvtAcxStreamRun = MicRun;
    cb.EvtAcxStreamPause = MicPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &cb);
    if (NT_SUCCESS(status)) {
        ACX_RT_STREAM_CALLBACKS_INIT(&rt);
        rt.EvtAcxStreamGetHwLatency = MicGetLatency;
        rt.EvtAcxStreamAllocateRtPackets = MicAllocPackets;
        rt.EvtAcxStreamFreeRtPackets = MicFreePackets;
        rt.EvtAcxStreamGetCapturePacket = MicGetCapturePacket;
        rt.EvtAcxStreamGetCurrentPacket = MicGetCurrentPacket;
        rt.EvtAcxStreamGetPresentationPosition = MicGetPresentation;
        status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rt);
    }
    if (!NT_SUCCESS(status)) {
        LogPrint("mic stream callbacks: %08x\r\n", status);
        return status;
    }
    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MIC_STREAM_CONTEXT);
    status = AcxRtStreamCreate(Device, Circuit, &attr, &StreamInit, &stream);
    if (!NT_SUCCESS(status)) {
        LogPrint("mic AcxRtStreamCreate: %08x\r\n", status);
        return status;
    }
    s = MicGetStream(stream);
    RtlZeroMemory(s, sizeof(*s));
    s->Stream = stream;
    s->Device = Device;
    s->Headset = hs;
    s->DspChannels = hs ? 1u : 2u;
    KeInitializeSpinLock(&s->Lock);
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tcfg, MicTimer, MIC_TIMER_MS);
    tcfg.TolerableDelay = 0;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = stream;
    status = WdfTimerCreate(&tcfg, &attr, &s->Timer);
    LogPrint("%s stream created: %08x\r\n", hs ? "hsmic" : "mic", status);
    return status;
}

/* ---------------- volume / mute ---------------- */

static EVT_ACX_RAMPED_VOLUME_ASSIGN_LEVEL MicVolumeAssign;
static NTSTATUS MicVolumeAssign(ACXVOLUME Volume, ULONG Channel, LONG VolumeLevel, ACX_VOLUME_CURVE_TYPE CurveType,
                                ULONGLONG CurveDuration)
{
    MIC_ELEM_CONTEXT *ec = MicGetElem(Volume);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);
    LONG clamped = max(MIC_VOL_MIN, min(MIC_VOL_MAX, VolumeLevel));

    UNREFERENCED_PARAMETER(Channel);
    UNREFERENCED_PARAMETER(CurveType);
    UNREFERENCED_PARAMETER(CurveDuration);
    if (ec->Headset) {
        ctx->HsMicLevel = clamped;
        HwMicSetVolume(TRUE, ctx->HsMicLevel, ctx->HsMicMute != 0);
    } else {
        ctx->MicLevel = clamped;
        HwMicSetVolume(FALSE, ctx->MicLevel, ctx->MicMute != 0);
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_VOLUME_RETRIEVE_LEVEL MicVolumeRetrieve;
static NTSTATUS MicVolumeRetrieve(ACXVOLUME Volume, ULONG Channel, LONG *VolumeLevel)
{
    MIC_ELEM_CONTEXT *ec = MicGetElem(Volume);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);

    UNREFERENCED_PARAMETER(Channel);
    *VolumeLevel = ec->Headset ? ctx->HsMicLevel : ctx->MicLevel;
    return STATUS_SUCCESS;
}

static EVT_ACX_MUTE_ASSIGN_STATE MicMuteAssign;
static NTSTATUS MicMuteAssign(ACXMUTE Mute, ULONG Channel, ULONG State)
{
    MIC_ELEM_CONTEXT *ec = MicGetElem(Mute);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);

    UNREFERENCED_PARAMETER(Channel);
    if (ec->Headset) {
        ctx->HsMicMute = State;
        HwMicSetVolume(TRUE, ctx->HsMicLevel, ctx->HsMicMute != 0);
    } else {
        ctx->MicMute = State;
        HwMicSetVolume(FALSE, ctx->MicLevel, ctx->MicMute != 0);
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_MUTE_RETRIEVE_STATE MicMuteRetrieve;
static NTSTATUS MicMuteRetrieve(ACXMUTE Mute, ULONG Channel, ULONG *State)
{
    MIC_ELEM_CONTEXT *ec = MicGetElem(Mute);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);

    UNREFERENCED_PARAMETER(Channel);
    *State = ec->Headset ? ctx->HsMicMute : ctx->MicMute;
    return STATUS_SUCCESS;
}

static EVT_ACX_JACK_RETRIEVE_PRESENCE_STATE HsMicJackPresence;
static NTSTATUS HsMicJackPresence(ACXJACK Jack, PBOOLEAN IsConnected)
{
    *IsConnected = SpkGetDevice(MicGetElem(Jack)->Device)->HphConnected;
    return STATUS_SUCCESS;
}

/* ---------------- circuit ---------------- */

static EVT_ACX_PIN_SET_DATAFORMAT MicPinSetFormat;
static NTSTATUS MicPinSetFormat(ACXPIN Pin, ACXDATAFORMAT DataFormat)
{
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(DataFormat);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS MicAddElements(WDFDEVICE Device, ACXCIRCUIT Circuit, BOOLEAN Headset)
{
    WDF_OBJECT_ATTRIBUTES attr;
    ACXELEMENT elements[2];
    ACX_VOLUME_CALLBACKS volCb;
    ACX_VOLUME_CONFIG volCfg;
    ACX_MUTE_CALLBACKS muteCb;
    ACX_MUTE_CONFIG muteCfg;
    NTSTATUS status;

    ACX_VOLUME_CALLBACKS_INIT(&volCb);
    volCb.EvtAcxRampedVolumeAssignLevel = MicVolumeAssign;
    volCb.EvtAcxVolumeRetrieveLevel = MicVolumeRetrieve;
    ACX_VOLUME_CONFIG_INIT(&volCfg);
    volCfg.ChannelsCount = 1;
    volCfg.Minimum = MIC_VOL_MIN;
    volCfg.Maximum = MIC_VOL_MAX;
    volCfg.SteppingDelta = SPK_VOL_STEP;
    volCfg.Name = &KSAUDFNAME_VOLUME_CONTROL;
    volCfg.Callbacks = &volCb;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MIC_ELEM_CONTEXT);
    attr.ParentObject = Circuit;
    status = AcxVolumeCreate(Circuit, &attr, &volCfg, (ACXVOLUME *)&elements[0]);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    MicGetElem(elements[0])->Device = Device;
    MicGetElem(elements[0])->Headset = Headset;

    ACX_MUTE_CALLBACKS_INIT(&muteCb);
    muteCb.EvtAcxMuteAssignState = MicMuteAssign;
    muteCb.EvtAcxMuteRetrieveState = MicMuteRetrieve;
    ACX_MUTE_CONFIG_INIT(&muteCfg);
    muteCfg.ChannelsCount = 1;
    muteCfg.Name = &KSAUDFNAME_WAVE_MUTE;
    muteCfg.Callbacks = &muteCb;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MIC_ELEM_CONTEXT);
    attr.ParentObject = Circuit;
    status = AcxMuteCreate(Circuit, &attr, &muteCfg, (ACXMUTE *)&elements[1]);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    MicGetElem(elements[1])->Device = Device;
    MicGetElem(elements[1])->Headset = Headset;
    return AcxCircuitAddElements(Circuit, elements, 2);
}

static NTSTATUS MicAddPins(WDFDEVICE Device, ACXCIRCUIT Circuit, BOOLEAN Headset, ACXJACK *Jack)
{
    WDF_OBJECT_ATTRIBUTES attr;
    ACXPIN pins[2];
    ACX_PIN_CALLBACKS pinCb;
    ACX_PIN_CONFIG pinCfg;
    ACX_JACK_CALLBACKS jackCb;
    ACX_JACK_CONFIG jackCfg;
    ACX_DATAFORMAT_CONFIG fmtCfg;
    ACXJACK jack = NULL;
    ACXDATAFORMAT fmt;
    ACXDATAFORMATLIST list;
    NTSTATUS status;

    ACX_PIN_CALLBACKS_INIT(&pinCb);
    pinCb.EvtAcxPinSetDataFormat = MicPinSetFormat;
    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.PinCallbacks = &pinCb;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Circuit;
    status = AcxPinCreate(Circuit, &attr, &pinCfg, &pins[0]);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = Headset ? &KSNODETYPE_HEADSET_MICROPHONE : &KSNODETYPE_MICROPHONE;
    if (Headset) {
        pinCfg.Name = &g_HsMicPinName;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Circuit;
    status = AcxPinCreate(Circuit, &attr, &pinCfg, &pins[1]);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ACX_JACK_CONFIG_INIT(&jackCfg);
    jackCfg.Description.ChannelMapping = SPEAKER_FRONT_CENTER;
    jackCfg.Description.Color = 0;
    if (Headset) {
        ACX_JACK_CALLBACKS_INIT(&jackCb);
        jackCb.EvtAcxJackRetrievePresenceState = HsMicJackPresence;
        jackCfg.Flags = AcxJackConfigJackDetection;
        jackCfg.Callbacks = &jackCb;
        jackCfg.Description.ConnectionType = AcxConnType3Point5mm;
        jackCfg.Description.GeoLocation = AcxGeoLocTop;
        jackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jackCfg.Description.PortConnection = AcxPortConnJack;
    } else {
        jackCfg.Description.ConnectionType = AcxConnTypeAtapiInternal;
        jackCfg.Description.GeoLocation = AcxGeoLocFront;
        jackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jackCfg.Description.PortConnection = AcxPortConnIntegratedDevice;
    }
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MIC_ELEM_CONTEXT);
    attr.ParentObject = pins[1];
    status = AcxJackCreate(pins[1], &attr, &jackCfg, &jack);
    if (NT_SUCCESS(status)) {
        MicGetElem(jack)->Device = Device;
        MicGetElem(jack)->Headset = Headset;
        status = AcxPinAddJacks(pins[1], &jack, 1);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    list = AcxPinGetRawDataFormatList(pins[0]);
    if (list == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ACX_DATAFORMAT_CONFIG_INIT_KS(&fmtCfg, &g_Fmt);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Circuit;
    status = AcxDataFormatCreate(Device, &attr, &fmtCfg, &fmt);
    if (NT_SUCCESS(status)) {
        status = AcxDataFormatListAddDataFormat(list, fmt);
    }
    if (NT_SUCCESS(status)) {
        status = AcxDataFormatListAssignDefaultDataFormat(list, fmt);
    }
    if (NT_SUCCESS(status)) {
        status = AcxCircuitAddPins(Circuit, pins, 2);
    }
    if (NT_SUCCESS(status) && Jack != NULL) {
        *Jack = jack;
    }
    return status;
}

NTSTATUS MicCreateCircuit(WDFDEVICE Device, BOOLEAN Headset, ACXCIRCUIT *Circuit, ACXJACK *Jack)
{
    PACXCIRCUIT_INIT init;
    ACXCIRCUIT circuit = NULL;
    WDF_OBJECT_ATTRIBUTES attr;
    PCSTR step = "elements";
    NTSTATUS status;

    *Circuit = NULL;
    if (Jack != NULL) {
        *Jack = NULL;
    }
    init = AcxCircuitInitAllocate(Device);
    if (init == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    AcxCircuitInitSetComponentId(init, Headset ? &g_HsMicComponent : &g_MicComponent);
    (VOID)AcxCircuitInitAssignName(init, Headset ? &HsMicCircuitName : &MicCircuitName);
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeCapture);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(init, MicEvtCreateStream);
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        status = AcxCircuitCreate(Device, &attr, &init, &circuit);
    }
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        LogPrint("mic circuit: %08x\r\n", status);
        return status;
    }
    status = MicAddElements(Device, circuit, Headset);
    if (NT_SUCCESS(status)) {
        step = "pins";
        status = MicAddPins(Device, circuit, Headset, Jack);
    }
    if (!NT_SUCCESS(status)) {
        LogPrint("mic %s: %08x\r\n", step, status);
        WdfObjectDelete(circuit);
        return status;
    }
    *Circuit = circuit;
    return STATUS_SUCCESS;
}
