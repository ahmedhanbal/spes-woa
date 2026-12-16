/*
 * SpesSpeaker: Windows audio endpoint (ACX 1.0 render circuit) for the Redmi Note 11 speaker.
 *
 * The ADSP is booted and kept alive by SpesAudio; this driver talks to it through SpesAudio's
 * \\.\SpesAudio interface (APR packets, MMIO in known LPASS blocks, I2C on QUP0 SE1). The audio path
 * is: ASM pull-mode stream reads the ACX packets (one physically contiguous ring) -> ADM -> AFE port
 * RX_CODEC_DMA_RX_1 -> RX macro RX2/INT2 -> SoundWire -> WCD937x AUX -> aw87559 amp 0x58. Volume = RX2 digital gain.
 */
#pragma once

#include <ntddk.h>
#include <windef.h>
#include <mmsystem.h>
#include <ks.h>
#include <ksmedia.h>
#include <ntstrsafe.h>
#include <wdf.h>
#include <acx.h>
#include "../spes_cfg.h"

#define TSPK_VERSION   "v1.8.2 (spes: APR, aw87559, dual-mic NR, headphones, headset mic)"
#define TSPK_TAG       'kpsT'

/* ---- log.c ---- */
VOID LogOpen(VOID);
VOID LogClose(VOID);
VOID LogPrint(_In_z_ _Printf_format_string_ PCSTR Fmt, ...);

/* ---- circuit.c ---- */
NTSTATUS SpkCreateRenderCircuit(_In_ WDFDEVICE Device, _In_ BOOLEAN Headphones, _Out_ ACXCIRCUIT *Circuit,
                                _Out_opt_ ACXJACK *Jack);

/* volume in 1/65536 dB as ACX wants it; the hardware takes whole dB */
#define SPK_VOL_MIN    (-84L * 65536)
#define SPK_VOL_MAX    (0L)
#define SPK_VOL_STEP   (65536L)
#define SPK_VOL_DEF    (-30L * 65536)
#define HPH_VOL_DEF    (-30L * 65536)

typedef struct {
    ACXCIRCUIT  Circuit;
    LONG        VolumeLevel;           /* 1/65536 dB */
    ULONG       Mute;
    ACXCIRCUIT  HphCircuit;            /* Headphone0 (KSNODETYPE_HEADPHONES, 3.5 mm jack) */
    ACXJACK     HphJack;               /* presence notified by MBHC poller in hw.c */
    LONG        HphLevel;
    ULONG       HphMute;
    BOOLEAN     HphConnected;
    BOOLEAN     CodecUp;               /* codec bring-up done once (hw.c) */
    ACXCIRCUIT  MicCircuit;            /* NULL when it could not be created: the speakers work without it */
    LONG        MicLevel;
    ULONG       MicMute;
    ACXCIRCUIT  HsMicCircuit;          /* HeadsetMic0 (wired 3.5 mm inline mic, AMIC2) */
    ACXJACK     HsMicJack;             /* dynamic presence tied to 3.5 mm jack */
    LONG        HsMicLevel;
    ULONG       HsMicMute;
} SPK_DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPK_DEVICE_CONTEXT, SpkGetDevice)

/* ---- mic.c ---- */
NTSTATUS MicCreateCircuit(_In_ WDFDEVICE Device, _In_ BOOLEAN Headset, _Out_ ACXCIRCUIT *Circuit, _Out_opt_ ACXJACK *Jack);

/* digital gain after the 30 dB analog gain of the ADC: the raw signal of a voice is only about 2 % of full scale */
#define MIC_VOL_MIN    (-30L * 65536)
#define MIC_VOL_MAX    (24L * 65536)
#define MIC_VOL_DEF    (12L * 65536)

/* ---- stream.c ---- */
NTSTATUS SpkCreateStream(_In_ WDFDEVICE Device, _In_ ACXCIRCUIT Circuit, _In_ ACXPIN Pin,
                         _In_ PACXSTREAM_INIT StreamInit, _In_ ACXDATAFORMAT StreamFormat,
                         _In_ BOOLEAN Headphones);

/* ---- hw.c: everything that touches the ADSP / codec ---- */
NTSTATUS HwStreamPrepare(_In_ WDFDEVICE Device, _In_ PVOID Owner, _In_ BOOLEAN Headphones,
                         _In_ PHYSICAL_ADDRESS RingPa, _In_ ULONG RingBytes,
                         _In_ ULONG Channels, _In_ ULONG Rate);
NTSTATUS HwStreamRun(_In_ WDFDEVICE Device, _In_ PVOID Owner);
NTSTATUS HwStreamPause(_In_ WDFDEVICE Device, _In_ PVOID Owner);
VOID     HwStreamRelease(_In_ WDFDEVICE Device, _In_ PVOID Owner);
BOOLEAN  HwReadPosition(_In_ PVOID Owner, _Out_ ULONG *ByteIndex);   /* read index in the ring, FALSE if unknown */
VOID     HwInit(VOID);
VOID     HwJackStart(_In_ WDFDEVICE Device);
VOID     HwJackStop(VOID);
NTSTATUS HwMicPrepare(_In_ PVOID Owner, _In_ BOOLEAN Headset, _In_ PHYSICAL_ADDRESS RingPa, _In_ ULONG RingBytes);
NTSTATUS HwMicRun(_In_ PVOID Owner);
VOID     HwMicPause(_In_ PVOID Owner);
VOID     HwMicRelease(_In_ PVOID Owner);
BOOLEAN  HwMicPosition(_In_ PVOID Owner, _Out_ ULONG *ByteIndex);    /* write index in the ring */
VOID     HwMicSetVolume(_In_ BOOLEAN Headset, _In_ LONG Level, _In_ BOOLEAN Mute);
VOID     HwSetVolume(_In_ WDFDEVICE Device, _In_ BOOLEAN Headphones, _In_ LONG Level, _In_ BOOLEAN Mute);
