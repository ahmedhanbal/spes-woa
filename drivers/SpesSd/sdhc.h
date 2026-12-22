/*
 * SpesSd: microSD slot of the Redmi Note 11 (spes, SM6225 "khaje").
 * sdhc.c = controller and card (polled, called by one thread only), driver.c = StorPort miniport.
 */
#pragma once

#include <ntddk.h>
#include <storport.h>
#include <ntstrsafe.h>
#include "../spes_cfg.h"

#define SD_VERSION  "v0.3"
#define SD_PARAMS   SPES_SVC_PARAMS(L"SpesSd")
#define SD_BLOCK    512u

typedef struct _SD_CARD {
    BOOLEAN   Ready;
    BOOLEAN   HighCapacity;     /* addressed in blocks, not bytes */
    BOOLEAN   WriteProtected;   /* by the card's own CSD bits */
    USHORT    Rca;
    ULONGLONG Blocks;
    ULONG     Clock;
} SD_CARD;

VOID     SdLog(_In_z_ _Printf_format_string_ PCSTR Fmt, ...);
VOID     SdLogClose(VOID);
extern volatile LONG g_SdQuiet;             /* set when the system goes down: no log file any more */

extern BOOLEAN g_SdDmaWanted;               /* Parameters\Dma: 0 = the processor copies the data */

NTSTATUS SdhcMap(VOID);                     /* maps the registers, switches the clocks on */
VOID     SdhcUnmap(VOID);
BOOLEAN  SdhcCardDetect(VOID);              /* the switch in the tray */
NTSTATUS SdhcCardInit(SD_CARD *Card);
VOID     SdhcCardOff(SD_CARD *Card);
NTSTATUS SdhcTransfer(SD_CARD *Card, ULONGLONG Block, ULONG Count, UCHAR *Buf, BOOLEAN Write);
