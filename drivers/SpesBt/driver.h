#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <bthxddi.h>
#include "../spes_cfg.h"
#include "hw.h"

#define BT_PARAMS                SPES_SVC_PARAMS(L"SpesBt")

#define SPESBT_POOL_TAG          'tBpS'
#define BT_MAX_ACL_SIZE          1024
#define BT_MAX_PKT_SIZE          (4 + BT_MAX_ACL_SIZE)
#define BT_RX_RING_SLOTS         64
#define BT_H4_BUF_SIZE           (BT_MAX_PKT_SIZE + 8)
#define BT_CMD_SLOTS             8       /* HCI commands waiting for their event */
#define BT_CMD_TIMEOUT_MS        3000
#define BT_CMD_LOST_DEAD         3       /* so many lost commands in a row: the chip is gone */

typedef struct _MMIO_RANGE {
    PHYSICAL_ADDRESS Pa;
    SIZE_T           Size;
    volatile UCHAR  *Va;
} MMIO_RANGE, *PMMIO_RANGE;

typedef struct _TLMM_PIN {
    ULONG      Pin;
    MMIO_RANGE Regs;
} TLMM_PIN, *PTLMM_PIN;

typedef struct _GENI_UART {
    MMIO_RANGE Se;
    MMIO_RANGE GccVote;
    MMIO_RANGE GccS3;
    TLMM_PIN   PinCts;
    TLMM_PIN   PinRts;
    TLMM_PIN   PinTx;
    TLMM_PIN   PinRx;
    TLMM_PIN   PinSwCtrl;
    ULONG      Proto;
    ULONG      TxDepth;
    ULONG      RxDepth;
    ULONG      Baud;
    BOOLEAN    DfsEnabled;
    BOOLEAN    FlowCtrl;
    BOOLEAN    Ready;
    UCHAR      RxStash[2048];
    ULONG      RxHead;
    ULONG      RxTail;
} GENI_UART, *PGENI_UART;

typedef struct _HCI_PACKET_SLOT {
    UCHAR  Type;
    ULONG  Len;
    UCHAR  Data[BT_MAX_PKT_SIZE];
} HCI_PACKET_SLOT, *PHCI_PACKET_SLOT;

typedef struct _HCI_PACKET_QUEUE {
    HCI_PACKET_SLOT *Slots;
    ULONG            Head;
    ULONG            Tail;
    ULONG            Count;
    ULONG            Dropped;
} HCI_PACKET_QUEUE, *PHCI_PACKET_QUEUE;

/* H4 RX stream parser */
typedef enum _H4_STATE {
    H4_WAIT_TYPE = 0,
    H4_READ_HDR,
    H4_READ_PAYLOAD
} H4_STATE;

typedef struct _H4_PARSER {
    H4_STATE State;
    UCHAR    Type;
    ULONG    HdrLen;
    ULONG    Expected;
    ULONG    Pos;
    UCHAR    Buf[BT_H4_BUF_SIZE];
} H4_PARSER, *PH4_PARSER;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE        Device;
    WDFDEVICE        ChildPdo;
    GENI_UART        Uart;

    /* Firmware/init info */
    BOOLEAN          BtReady;
    BOOLEAN          IsWcn3950;
    ULONG            SocId;
    ULONG            SocVersion;
    UCHAR            RomVer;
    ULONG            OperBaud;

    /* BTHX state */
    BTHX_CAPABILITIES BthxCaps;
    WDFQUEUE         ReadEventQueue;
    WDFQUEUE         ReadDataQueue;
    WDFSPINLOCK      RxLock;
    KSPIN_LOCK       TxSpinLock; /* unused; TX serialized by TxMutex */
    KMUTEX           TxMutex;
    HCI_PACKET_QUEUE EventQ;
    HCI_PACKET_QUEUE DataQ;
    H4_PARSER        H4;

    /* RX pump thread */
    HANDLE           RxThreadHandle;
    PETHREAD         RxThreadObj;
    KEVENT           StopEvent;
    KEVENT           RxKickEvent;
    volatile LONG    Stopping;

    /* HCI commands the controller has not answered yet (RxLock) */
    struct {
        USHORT       Opcode;         /* 0 = free */
        ULONGLONG    Sent;           /* KeQueryInterruptTime */
    }                Cmd[BT_CMD_SLOTS];
    ULONG            CmdLost;        /* in a row */
    ULONG            CntCmdLost;

    /* Stats */
    ULONG            CntCmdTx;
    ULONG            CntAclTx;
    ULONG            CntEvtRx;
    ULONG            CntAclRx;
    ULONG            CntIbs;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)

typedef struct _PDO_CONTEXT {
    WDFDEVICE ParentDevice;
} PDO_CONTEXT, *PPDO_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PDO_CONTEXT, PdoGetContext)

/* MMIO helpers */
static __inline ULONG MmioRead32(PMMIO_RANGE R, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(R->Va + Off));
}

static __inline VOID MmioWrite32(PMMIO_RANGE R, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(R->Va + Off), Val);
}

/* log.c */
VOID LogOpen(VOID);
VOID LogClose(VOID);
extern volatile LONG g_BtSystemDown;      /* the system shuts down: no log file, no chip access */
VOID LogPrint(PCSTR Fmt, ...);
BOOLEAN BtFileExists(PCWSTR NtPath);
NTSTATUS BtReadWholeFile(PCWSTR NtPath, PUCHAR *OutBuf, PULONG OutSize);

/* uart.c */
NTSTATUS UartInit(PGENI_UART U);
VOID     UartDeinit(PGENI_UART U);
NTSTATUS UartSetBaud(PGENI_UART U, ULONG Baud, BOOLEAN FlowCtrl);
VOID     UartSetFlowCtrl(PGENI_UART U, BOOLEAN Enable);
VOID     UartSetRts(PGENI_UART U, BOOLEAN Ready);
VOID     UartFlushRx(PGENI_UART U);
NTSTATUS UartWrite(PGENI_UART U, const UCHAR *Buf, ULONG Len, ULONG TimeoutMs);
ULONG    UartReadPoll(PGENI_UART U, PUCHAR Buf, ULONG MaxLen);
BOOLEAN  UartReadExact(PGENI_UART U, PUCHAR Buf, ULONG Len, ULONG TimeoutMs);
VOID     UartSleepMs(ULONG Ms);

/* qca.c */
NTSTATUS QcaWcn3990Init(PDEVICE_CONTEXT Ctx);

/* bthx.c */
NTSTATUS BthxInitQueues(PDEVICE_CONTEXT Ctx);
VOID     BthxFreeQueues(PDEVICE_CONTEXT Ctx);
NTSTATUS BthxCreateChildPdo(PDEVICE_CONTEXT Ctx);
NTSTATUS BthxStartRxThread(PDEVICE_CONTEXT Ctx);
VOID     BthxStopRxThread(PDEVICE_CONTEXT Ctx);
VOID     BthxEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                               SIZE_T OutputBufferLength, SIZE_T InputBufferLength,
                               ULONG IoControlCode);

/* driver.c */
EVT_WDF_DRIVER_DEVICE_ADD        SpesBtEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE  SpesBtEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE  SpesBtEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY          SpesBtEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT           SpesBtEvtD0Exit;
