#pragma once
#include <ntddk.h>
#include <ntstrsafe.h>
#include <wdf.h>
#include "../spes_cfg.h"
#include "../spes_venus_if.h"

#define SPES_VENUS_TAG          'nVpS'
#define VENUS_DMA_LO            0x70800000ULL
#define VENUS_DMA_HI            0xD7FFFFFFULL

#define IFACEQ_CMD_IDX          0u
#define IFACEQ_MSG_IDX          1u
#define IFACEQ_DBG_IDX          2u

/* HFI commands */
#define HFI_CMD_SYS_INIT                        0x10001u
#define HFI_CMD_SYS_SET_PROPERTY                0x10005u
#define HFI_CMD_SYS_GET_PROPERTY                0x10006u
#define HFI_CMD_SYS_SESSION_INIT                0x10007u
#define HFI_CMD_SYS_SESSION_END                 0x10008u
#define HFI_CMD_SESSION_SET_PROPERTY            0x11001u
#define HFI_CMD_SESSION_SET_BUFFERS             0x11002u
#define HFI_CMD_SYS_PING                        0x210002u
#define HFI_CMD_SESSION_LOAD_RESOURCES          0x211001u
#define HFI_CMD_SESSION_START                   0x211002u
#define HFI_CMD_SESSION_STOP                    0x211003u
#define HFI_CMD_SESSION_EMPTY_BUFFER            0x211004u
#define HFI_CMD_SESSION_FILL_BUFFER             0x211005u
#define HFI_CMD_SESSION_FLUSH                   0x211008u
#define HFI_CMD_SESSION_GET_PROPERTY            0x211009u
#define HFI_CMD_SESSION_RELEASE_BUFFERS         0x21100bu
#define HFI_CMD_SESSION_RELEASE_RESOURCES       0x21100cu
#define HFI_CMD_SESSION_CONTINUE                0x21100du

/* HFI messages */
#define HFI_MSG_SYS_INIT                        0x20001u
#define HFI_MSG_SYS_DEBUG                       0x20004u
#define HFI_MSG_SYS_SESSION_INIT                0x20006u
#define HFI_MSG_SYS_SESSION_END                 0x20007u
#define HFI_MSG_SYS_PROPERTY_INFO               0x2000Au
#define HFI_MSG_EVENT_NOTIFY                    0x21001u
#define HFI_MSG_SYS_PING_ACK                    0x220002u
#define HFI_MSG_SESSION_LOAD_RESOURCES          0x221001u
#define HFI_MSG_SESSION_START                   0x221002u
#define HFI_MSG_SESSION_STOP                    0x221003u
#define HFI_MSG_SESSION_FLUSH                   0x221006u
#define HFI_MSG_SESSION_EMPTY_BUFFER            0x221007u
#define HFI_MSG_SESSION_FILL_BUFFER             0x221008u
#define HFI_MSG_SESSION_PROPERTY_INFO           0x221009u
#define HFI_MSG_SESSION_RELEASE_RESOURCES       0x22100au
#define HFI_MSG_SESSION_RELEASE_BUFFERS         0x22100cu

/* HFI properties & constants (HFI 4XX) */
#define VIDC_SESSION_TYPE_ENC                   1u
#define VIDC_SESSION_TYPE_DEC                   2u
#define HFI_PROPERTY_SYS_DEBUG_CONFIG           0x1u
#define HFI_PROPERTY_SYS_IMAGE_VERSION          0x6u
#define HFI_PROPERTY_PARAM_FRAME_SIZE           0x1001u
#define HFI_PROPERTY_PARAM_UNCOMPRESSED_FMT_SEL 0x1003u
#define HFI_PROPERTY_PARAM_PROFILE_LEVEL_CUR    0x1005u
#define HFI_PROPERTY_PARAM_WORK_MODE            0x1015u
#define HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL  0x201001u
#define HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL   0x20100Cu
#define HFI_PROPERTY_CONFIG_BUFFER_REQS         0x202001u
#define HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM    0x1003001u
#define HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH  0x1003007u
#define HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT      0x1003009u
#define HFI_PROPERTY_PARAM_VDEC_COLOUR_SPACE    0x100300Au
#define HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER    0x1203005u
#define HFI_OUTPUT_ORDER_DECODE                 0x1000002u
#define HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS      0x120300Eu
#define HFI_PROPERTY_CONFIG_VDEC_ENTROPY        0x1204004u
#define HFI_INDEX_EXTRADATA_INPUT_CROP          0x0700000Eu

#define HFI_BUFFER_INPUT                        0x1u
#define HFI_BUFFER_OUTPUT                       0x2u
#define HFI_BUFFER_OUTPUT2                      0x3u
#define HFI_BUFFER_INTERNAL_PERSIST             0x4u
#define HFI_BUFFER_INTERNAL_PERSIST_1           0x5u
#define HFI_BUFFER_INTERNAL_SCRATCH             0x6u
#define HFI_BUFFER_INTERNAL_SCRATCH_1           0x7u
#define HFI_BUFFER_INTERNAL_SCRATCH_2           0x8u
#define HFI_BUFFER_MODE_DYNAMIC                 0x1000003u

#define HFI_COLOR_FORMAT_NV12                   0x02u
#define HFI_COLOR_FORMAT_NV12_UBWC              0x8002u

#define HFI_EVENT_SYS_ERROR                     0x1u
#define HFI_EVENT_SESSION_ERROR                 0x2u
#define HFI_EVENT_SEQ_CHANGED_SUFFICIENT        0x1000001u
#define HFI_EVENT_SEQ_CHANGED_INSUFFICIENT      0x1000002u
#define HFI_EVENT_SESSION_SEQUENCE_CHANGED      0x1000003u
#define HFI_EVENT_RELEASE_BUFFER_REF            0x1000006u

#define HFI_BUFFERFLAG_EOS                      0x00000001u
#define HFI_BUFFERFLAG_READONLY                 0x00000200u
#define HFI_FLUSH_ALL                           0x1000004u

extern BOOLEAN g_Ready;
extern ULONG   g_HwVersion;
extern ULONG   g_DecCodecs;
extern ULONG   g_EncCodecs;
extern CHAR    g_FwVersion[128];

VOID    VLog(PCSTR Fmt, ...);
VOID    DelayMs(ULONG Ms);
BOOLEAN HfiWriteCmd(const VOID *Pkt);
BOOLEAN HfiReadQueue(ULONG Idx, UCHAR *OutBuf, ULONG OutCap, PULONG OutBytes);
VOID    HfiAckIntr(VOID);

NTSTATUS VenusHandleIoctl(WDFFILEOBJECT FileObj, ULONG Code, PVOID InBuf, SIZE_T InLen, PVOID OutBuf, SIZE_T OutLen, SIZE_T *BytesOut);
VOID     VenusDecodeCleanup(WDFFILEOBJECT FileObj);
