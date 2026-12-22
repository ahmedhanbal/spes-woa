/*
 * Shared kernel <-> user-mode IOCTL interface for SpesVenus (\\.\SpesVenus).
 * Used by tvenus.exe (CLI decoder test) and SpesVenusMft.dll (Windows Media Foundation Transform).
 */
#pragma once

#define SPES_VENUS_WIN32_NAME   L"\\\\.\\SpesVenus"

#define FILE_DEVICE_SPES_VENUS  0x8002u

#define IOCTL_VENUS_GET_INFO    CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VENUS_OPEN        CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VENUS_CLOSE       CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VENUS_DECODE_IN   CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VENUS_DECODE_OUT  CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VENUS_FLUSH       CTL_CODE(FILE_DEVICE_SPES_VENUS, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* Codec values matching HFI_VIDEO_CODEC_* */
#define VENUS_CODEC_H264        0x00000002u
#define VENUS_CODEC_VP8         0x00001000u
#define VENUS_CODEC_HEVC        0x00002000u
#define VENUS_CODEC_VP9         0x00004000u

/* Input flags */
#define VENUS_IN_FLAG_EOS       0x00000001u
#define VENUS_IN_FLAG_CONFIG    0x00000080u

typedef struct _VENUS_INFO {
    ULONG Ready;
    ULONG HwVersion;
    ULONG DecCodecs;
    ULONG EncCodecs;
    CHAR  FwVersion[128];
} VENUS_INFO;

typedef struct _VENUS_OPEN_IN {
    ULONG Codec;
    ULONG Width;
    ULONG Height;
    ULONG Flags;            /* VENUS_OPEN_*; may be left out (12 byte input) */
} VENUS_OPEN_IN;

#define VENUS_OPEN_DECODE_ORDER 0x00000001u     /* frames come out in decode order, without waiting for reordering */

typedef struct _VENUS_OPEN_OUT {
    ULONG Status;
    ULONG Width;
    ULONG Height;
    ULONG YStride;
    ULONG YScanlines;
    ULONG OutFrameBytes;
} VENUS_OPEN_OUT;

typedef struct _VENUS_DECODE_IN_HDR {
    ULONGLONG TimestampUs;
    ULONG     Flags;
    ULONG     DataLen;
    /* followed immediately by DataLen bytes of compressed Annex-B / IVF bitstream */
} VENUS_DECODE_IN_HDR;

typedef struct _VENUS_DECODE_OUT_HDR {
    ULONG     Status;         /* 0 = frame ready, 1 = need more input / try again, 2 = EOS, >2 = error */
    ULONG     Width;          /* display crop width */
    ULONG     Height;         /* display crop height */
    ULONG     YStride;        /* NV12 Y & UV row stride (bytes) */
    ULONG     YScanlines;     /* NV12 Y plane height (UV starts at YStride * YScanlines) */
    ULONG     DataLen;        /* total bytes copied after this header */
    ULONGLONG TimestampUs;
    /* followed immediately by DataLen bytes of linear NV12 frame */
} VENUS_DECODE_OUT_HDR;
