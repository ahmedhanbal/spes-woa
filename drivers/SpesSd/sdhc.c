/*
 * SDHC2 (0x04784000, Qualcomm sdhci-msm v5: standard SDHCI registers + vendor registers from 0x200) and the card behind it.
 * Sources: spes.dts sdhci@4784000, gcc-khaje.c, pinctrl-khaje.c, sdhci-msm.c of the stock kernel; SD Physical Layer spec.
 *
 * High Speed, 4 bit, 50 MHz, 3 V signals: no tuning and no voltage switch. Data goes by ADMA2 through one buffer of our own, or
 * through the buffer register (3.5 MB/s) when a comparison of both ways at the start, or a later transfer, fails. The rails (L22 card, L5 pads, L7 pad bias) are voted by SpesRpm, which also
 * power-cycles the card: the UEFI may have left it at 1.8 V signalling, and only that brings it back to 3 V.
 */
#include "sdhc.h"

#define SDHC_PA       0x04784000ULL
#define GCC_SDCC2_PA  0x0141E000ULL         /* GCC 0x01400000 + 0x1E000 */
#define TLMM_SDC2_PA  0x00973000ULL         /* TLMM 0x00400000 + 0x573000 */
#define TLMM_CD_PA    0x00D58000ULL         /* GPIO 88, east tile */

#define APPS_CBCR     0x04
#define AHB_CBCR      0x08
#define RCG_CMD       0x0C
#define RCG_CFG       0x10
#define RCG_M         0x14
#define RCG_N         0x18
#define RCG_D         0x1C

/* SDHCI */
#define R_ADMA        0x58                  /* descriptor table, 64 bit */
#define R_BLOCK       0x04                  /* size | count << 16 */
#define R_ARG         0x08
#define R_CMD         0x0C                  /* transfer mode | command << 16 */
#define R_RESP        0x10
#define R_DATA        0x20
#define R_STATE       0x24
#define R_HOST        0x28                  /* host control, power, gap, wake */
#define R_CLOCK       0x2C                  /* clock control, timeout, reset */
#define R_INT         0x30
#define R_INT_EN      0x34
#define R_SIG_EN      0x38
#define R_HOST2       0x3C
#define R_CAPS        0x40
#define ST_CMD_BUSY   0x00000001u
#define ST_DAT_BUSY   0x00000002u
#define ST_WR_READY   0x00000400u
#define ST_RD_READY   0x00000800u
#define ST_DAT0       0x00100000u
#define INT_CMD       0x00000001u
#define INT_XFER      0x00000002u
#define INT_ERR       0x00008000u
#define CLK_INT_EN    0x0001u
#define CLK_STABLE    0x0002u
#define CLK_CARD_EN   0x0004u
#define TIMEOUT_MAX   (0x0Eu << 16)
#define RST_ALL       (1u << 24)
#define RST_CMD       (1u << 25)
#define RST_DATA      (1u << 26)
#define HOST_4BIT     0x02u
#define HOST_HISPD    0x04u
#define HOST_ADMA32   0x10u
#define XM_DMA        0x0001u
#define DMA_BYTES     (256u * 1024u)
#define DMA_PIECE     (32u * 1024u)
#define HOST_PWR_33   (0x0Fu << 8)
#define HOST_PWR_30   (0x0Du << 8)

/* vendor */
#define V_DLL_CONFIG  0x200
#define V_SPEC        0x20C
#define V_PWR_STATUS  0x240
#define V_PWR_MASK    0x244
#define V_PWR_CLEAR   0x248
#define V_PWR_CTL     0x24C
#define V_SPEC_POR    0xA1Cu
#define V_PAD_SW_EN   (1u << 15)
#define V_PAD_SW_18   (1u << 16)

/* command flags: SDHCI command register bits 0..5 */
#define RESP_NONE     0x00u
#define RESP_R2       0x09u
#define RESP_R3       0x02u
#define RESP_R1       0x1Au
#define RESP_R1B      0x1Bu
#define HAS_DATA      0x20u
#define XM_COUNT      0x0002u
#define XM_AUTO12     0x0004u
#define XM_READ       0x0010u
#define XM_MULTI      0x0020u

#define R1_ERRORS     0xFDF98008u           /* error bits of the card status */
#define R1_STATE(r)   (((r) >> 9) & 0xFu)
#define STATE_TRAN    4u

static volatile UCHAR *g_Hc, *g_Gcc, *g_Pads, *g_Cd;
static UCHAR *g_Dma;                        /* data, then one page with the descriptors; uncached, below 4 GB */
static ULONG  g_DmaPa, g_DmaErrors;
static BOOLEAN g_DmaOn;
BOOLEAN g_SdDmaWanted;

static ULONG Rd(volatile UCHAR *B, ULONG O) { return READ_REGISTER_ULONG((volatile ULONG *)(B + O)); }
static VOID Wr(volatile UCHAR *B, ULONG O, ULONG V) { WRITE_REGISTER_ULONG((volatile ULONG *)(B + O), V); }

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000LL * Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PEX_TIMER g_Timer;

/* 0.25 ms: KeDelayExecutionThread would take up to 15.6 ms, longer than a whole transfer */
static VOID Nap(VOID)
{
    if (g_Timer == NULL) {
        KeStallExecutionProcessor(50);
        return;
    }
    ExSetTimer(g_Timer, -2500LL, 0, NULL);
    KeWaitForSingleObject(g_Timer, Executive, KernelMode, FALSE, NULL);
}

static ULONGLONG NowMs(VOID) { return KeQueryInterruptTime() / 10000ULL; }

static VOID Reset(ULONG What);

static volatile UCHAR *Map(ULONGLONG Pa)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Pa;
    return (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
}

/* Waits until (register & Mask) == Want: busy for 2 ms, then with sleeps */
static BOOLEAN WaitReg(volatile UCHAR *B, ULONG Off, ULONG Mask, ULONG Want, ULONG Ms)
{
    ULONGLONG end;
    ULONG i;

    for (i = 0; i < 200; i++) {
        if ((Rd(B, Off) & Mask) == Want) {
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    end = NowMs() + Ms;
    while (NowMs() <= end) {
        if ((Rd(B, Off) & Mask) == Want) {
            return TRUE;
        }
        Nap();
    }
    return (Rd(B, Off) & Mask) == Want;
}

NTSTATUS SdhcMap(VOID)
{
    ULONG v;

    if (g_Timer == NULL) {
        g_Timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);
    }
    g_Gcc = Map(GCC_SDCC2_PA);
    g_Pads = Map(TLMM_SDC2_PA);
    g_Cd = Map(TLMM_CD_PA);
    if (g_Gcc == NULL || g_Pads == NULL || g_Cd == NULL) {
        SdhcUnmap();
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    SdLog("clocks before: ahb %08x apps %08x rcg cmd %08x cfg %08x; pads %08x; card detect %08x/%08x\n", Rd(g_Gcc, AHB_CBCR),
          Rd(g_Gcc, APPS_CBCR), Rd(g_Gcc, RCG_CMD), Rd(g_Gcc, RCG_CFG), Rd(g_Pads, 0), Rd(g_Cd, 0), Rd(g_Cd, 4));
    /* the controller must not be touched before both clocks run: the access would never finish */
    Wr(g_Gcc, AHB_CBCR, Rd(g_Gcc, AHB_CBCR) | 1u);
    Wr(g_Gcc, APPS_CBCR, Rd(g_Gcc, APPS_CBCR) | 1u);
    if (!WaitReg(g_Gcc, AHB_CBCR, 0x80000000u, 0, 20) || !WaitReg(g_Gcc, APPS_CBCR, 0x80000000u, 0, 20)) {
        SdLog("clocks do not start: ahb %08x apps %08x\n", Rd(g_Gcc, AHB_CBCR), Rd(g_Gcc, APPS_CBCR));
        SdhcUnmap();
        return STATUS_DEVICE_NOT_READY;
    }
    /* DT sdc2_*_on: clk 16 mA without pull (drive 8:6, pull 15:14), cmd 10 mA pull-up (5:3, 12:11), data 10 mA pull-up (2:0, 10:9) */
    v = Rd(g_Pads, 0) & ~((7u << 6) | (3u << 14) | (7u << 3) | (3u << 11) | 7u | (3u << 9));
    Wr(g_Pads, 0, v | (7u << 6) | (4u << 3) | (3u << 11) | 4u | (3u << 9));
    /* card detect: GPIO function, input, pull-up (DT) */
    Wr(g_Cd, 0, (Rd(g_Cd, 0) & ~((3u << 0) | (0xFu << 2) | (1u << 9))) | 3u);
    if (g_Dma == NULL) {
        PHYSICAL_ADDRESS lo = { 0 }, hi, none = { 0 };
        hi.QuadPart = 0xFFFFFFFFLL;
        g_Dma = (UCHAR *)MmAllocateContiguousMemorySpecifyCache(DMA_BYTES + PAGE_SIZE, lo, hi, none, MmNonCached);
        g_DmaPa = g_Dma != NULL ? (ULONG)MmGetPhysicalAddress(g_Dma).QuadPart : 0;
    }
    g_Hc = Map(SDHC_PA);
    if (g_Hc == NULL) {
        SdhcUnmap();
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    SleepMs(2);
    SdLog("controller: caps %08x host %08x clock %08x host2 %08x vendor %08x pwr %08x; pads %08x; card detect %u\n", Rd(g_Hc, R_CAPS),
          Rd(g_Hc, R_HOST), Rd(g_Hc, R_CLOCK), Rd(g_Hc, R_HOST2), Rd(g_Hc, V_SPEC), Rd(g_Hc, V_PWR_STATUS), Rd(g_Pads, 0),
          SdhcCardDetect());
    return STATUS_SUCCESS;
}

VOID SdhcUnmap(VOID)
{
    if (g_Hc != NULL) {
        Reset(RST_CMD | RST_DATA);          /* no transfer into the buffer that is freed below */
        MmUnmapIoSpace((PVOID)g_Hc, PAGE_SIZE);
        g_Hc = NULL;
    }
    if (g_Dma != NULL) {
        MmFreeContiguousMemorySpecifyCache(g_Dma, DMA_BYTES + PAGE_SIZE, MmNonCached);
        g_Dma = NULL;
    }
    if (g_Timer != NULL) {
        ExDeleteTimer(g_Timer, TRUE, TRUE, NULL);
        g_Timer = NULL;
    }
    if (g_Gcc != NULL)  { MmUnmapIoSpace((PVOID)g_Gcc, PAGE_SIZE);  g_Gcc = NULL; }
    if (g_Pads != NULL) { MmUnmapIoSpace((PVOID)g_Pads, PAGE_SIZE); g_Pads = NULL; }
    if (g_Cd != NULL)   { MmUnmapIoSpace((PVOID)g_Cd, PAGE_SIZE);   g_Cd = NULL; }
}

BOOLEAN SdhcCardDetect(VOID)
{
    return g_Cd != NULL && (Rd(g_Cd, 4) & 1u) != 0;     /* cd-gpios flag 0: high = card */
}

/* The core asks for power changes and waits for the answer (sdhci_msm_pwr_irq); the rails are always on here */
static ULONG PowerAck(VOID)
{
    ULONG st = Rd(g_Hc, V_PWR_STATUS) & 0xFu, ack = 0, i;

    if (st == 0) {
        return 0;
    }
    for (i = 0; i < 10; i++) {
        Wr(g_Hc, V_PWR_CLEAR, st);
        KeStallExecutionProcessor(10);
        if ((Rd(g_Hc, V_PWR_STATUS) & st) == 0) {
            break;
        }
    }
    if (st & 0x3u) { ack |= 1u; }           /* bus on or off: done */
    if (st & 0xCu) { ack |= 4u; }           /* pad voltage: done */
    Wr(g_Hc, V_PWR_CTL, ack);
    KeStallExecutionProcessor(10);
    return st;
}

/* Answers the core until it has asked for one of Want */
static BOOLEAN PowerWait(ULONG Want, ULONG Ms)
{
    ULONGLONG end = NowMs() + Ms;

    do {
        if (PowerAck() & Want) {
            return TRUE;
        }
        Nap();
    } while (NowMs() < end);
    return FALSE;
}

/* The status bits clear slowly at 400 kHz (SDHCI_QUIRK2_SLOW_INT_CLR): an old bit must not end the next command */
static VOID ClearInt(ULONG Bits)
{
    ULONG i;

    for (i = 0; i < 200; i++) {
        Wr(g_Hc, R_INT, Bits);
        KeStallExecutionProcessor(2);
        if ((Rd(g_Hc, R_INT) & Bits & ~0x100u) == 0) {
            return;
        }
    }
}

static VOID Reset(ULONG What)
{
    ULONG i;

    Wr(g_Hc, R_CLOCK, (Rd(g_Hc, R_CLOCK) & 0x00FFFFFFu) | What);
    for (i = 0; i < 2000; i++) {
        if ((Rd(g_Hc, R_CLOCK) & What) == 0) {
            return;
        }
        if (What == RST_ALL) {
            (VOID)PowerAck();               /* a full reset waits for the answer to "bus off" */
        }
        KeStallExecutionProcessor(10);
    }
    SdLog("reset %08x does not finish\n", What);
}

/* Source clock from the GCC, divider in the controller off (as sdhci-msm does) */
static VOID SetClock(ULONG Hz)
{
    ULONG clk = (Rd(g_Hc, R_CLOCK) & 0x00FF0000u);

    Wr(g_Hc, R_CLOCK, clk);                                 /* card clock off */
    if (Hz <= 400000) {                                     /* 19.2 MHz / 12 * 1/4 */
        Wr(g_Gcc, RCG_M, 1u);
        Wr(g_Gcc, RCG_N, 0xFCu);
        Wr(g_Gcc, RCG_D, 0xFBu);
        Wr(g_Gcc, RCG_CFG, (2u << 12) | 23u);
    } else {                                                /* GPLL0 even 300 MHz / 12 or / 6 */
        Wr(g_Gcc, RCG_CFG, (2u << 8) | (Hz >= 50000000 ? 11u : 23u));
    }
    Wr(g_Gcc, RCG_CMD, Rd(g_Gcc, RCG_CMD) | 1u);
    if (!WaitReg(g_Gcc, RCG_CMD, 1u, 0, 20)) {
        SdLog("clock source does not switch: %08x\n", Rd(g_Gcc, RCG_CMD));
    }
    Wr(g_Hc, R_CLOCK, TIMEOUT_MAX | CLK_INT_EN);
    if (!WaitReg(g_Hc, R_CLOCK, CLK_STABLE, CLK_STABLE, 50)) {
        SdLog("controller clock not stable: %08x\n", Rd(g_Hc, R_CLOCK));
    }
    Wr(g_Hc, R_CLOCK, TIMEOUT_MAX | CLK_INT_EN | CLK_CARD_EN);
    SleepMs(1);
}

static NTSTATUS Command(ULONG Op, ULONG Arg, ULONG Flags, ULONG Mode, ULONG *Resp)
{
    ULONG wait = ST_CMD_BUSY | (((Flags & HAS_DATA) || (Flags & 3u) == 3u) ? ST_DAT_BUSY : 0), st;

    if (!WaitReg(g_Hc, R_STATE, wait, 0, 1000)) {
        return STATUS_DEVICE_BUSY;
    }
    ClearInt(0xFFFFFFFFu);
    Wr(g_Hc, R_ARG, Arg);
    Wr(g_Hc, R_CMD, Mode | (((Op << 8) | Flags) << 16));
    {
        ULONGLONG end = NowMs() + 200;
        ULONG n = 0;
        while (((st = Rd(g_Hc, R_INT)) & (INT_CMD | INT_ERR)) == 0) {
            if (NowMs() > end) {
                break;
            }
            if (++n < 200) {
                KeStallExecutionProcessor(1);
            } else {
                Nap();
            }
        }
    }
    if ((st & INT_ERR) != 0 || (st & INT_CMD) == 0) {
        static ULONG logged;
        if (++logged <= 40) {
            SdLog("CMD%u arg %08x: status %08x state %08x resp %08x\n", Op, Arg, st, Rd(g_Hc, R_STATE), Rd(g_Hc, R_RESP));
        }
        Reset(RST_CMD | RST_DATA);
        return (st & 0x00010000u) || st == 0 ? STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
    }
    ClearInt(INT_CMD);
    if (Resp != NULL) {
        Resp[0] = Rd(g_Hc, R_RESP);
        if ((Flags & 3u) == 1u) {
            Resp[1] = Rd(g_Hc, R_RESP + 4);
            Resp[2] = Rd(g_Hc, R_RESP + 8);
            Resp[3] = Rd(g_Hc, R_RESP + 12);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppCommand(SD_CARD *Card, ULONG Op, ULONG Arg, ULONG Flags, ULONG *Resp)
{
    NTSTATUS st = Command(55, (ULONG)Card->Rca << 16, RESP_R1, 0, NULL);
    return NT_SUCCESS(st) ? Command(Op, Arg, Flags, 0, Resp) : st;
}

/* TRUE when the buffer is ready for one more block, FALSE on an error or after Ms */
static BOOLEAN WaitBuffer(ULONG Bit, ULONG Ms)
{
    ULONGLONG end = NowMs() + Ms;
    ULONG n = 0;

    for (;;) {
        if (Rd(g_Hc, R_INT) & INT_ERR) {
            return FALSE;
        }
        if (Rd(g_Hc, R_STATE) & Bit) {
            return TRUE;
        }
        if (++n < 60) {
            KeStallExecutionProcessor(1);
        } else {
            if (NowMs() > end) {
                return FALSE;
            }
            Nap();
        }
    }
}

static NTSTATUS Data(ULONG Op, ULONG Arg, ULONG BlockSize, ULONG Count, UCHAR *Buf, BOOLEAN Write, BOOLEAN Dma)
{
    ULONG mode = Write ? 0 : XM_READ, b, i, v, resp = 0, bytes = BlockSize * Count;
    NTSTATUS st;

    if (Count > 1) {
        mode |= XM_COUNT | XM_MULTI | XM_AUTO12;
    }
    if (!WaitReg(g_Hc, R_STATE, ST_CMD_BUSY | ST_DAT_BUSY, 0, 1000)) {
        return STATUS_DEVICE_BUSY;
    }
    if (Dma) {
        ULONG *d = (ULONG *)(g_Dma + DMA_BYTES), off;

        if (Write) {
            RtlCopyMemory(g_Dma, Buf, bytes);
        }
        for (off = 0; off < bytes; off += DMA_PIECE) {
            ULONG n = min(DMA_PIECE, bytes - off);
            *d++ = (n << 16) | 0x21u | (off + n == bytes ? 2u : 0);     /* valid, transfer, end */
            *d++ = g_DmaPa + off;
        }
        KeMemoryBarrier();
        Wr(g_Hc, R_ADMA, g_DmaPa + DMA_BYTES);
        Wr(g_Hc, R_ADMA + 4, 0);
        Wr(g_Hc, R_HOST, (Rd(g_Hc, R_HOST) & ~0x18u) | HOST_ADMA32);
        mode |= XM_DMA;
    }
    Wr(g_Hc, R_BLOCK, BlockSize | (7u << 12) | (Count << 16));
    st = Command(Op, Arg, RESP_R1 | HAS_DATA, mode, &resp);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (resp & R1_ERRORS) {
        Reset(RST_CMD | RST_DATA);
        return STATUS_IO_DEVICE_ERROR;
    }
    for (b = 0; !Dma && b < Count; b++) {
        if (!WaitBuffer(Write ? ST_WR_READY : ST_RD_READY, 1000)) {
            goto fail;
        }
        for (i = 0; i < BlockSize; i += 4) {
            if (Write) {
                RtlCopyMemory(&v, Buf, 4);
                Wr(g_Hc, R_DATA, v);
            } else {
                v = Rd(g_Hc, R_DATA);
                RtlCopyMemory(Buf, &v, 4);
            }
            Buf += 4;
        }
    }
    {
        /* for a write this includes the time the card is busy */
        ULONGLONG end = NowMs() + 2000;
        ULONG n = 0;
        while (((v = Rd(g_Hc, R_INT)) & (INT_XFER | INT_ERR)) == 0) {
            if (++n < 60) {
                KeStallExecutionProcessor(1);
            } else if (NowMs() > end) {
                goto fail;
            } else {
                Nap();
            }
        }
        if (v & INT_ERR) {
            goto fail;
        }
    }
    Wr(g_Hc, R_INT, 0xFFFFFFFFu);
    if (Dma && !Write) {
        KeMemoryBarrier();
        RtlCopyMemory(Buf, g_Dma, bytes);
    }
    return STATUS_SUCCESS;

fail:
    v = Rd(g_Hc, R_INT);
    Reset(RST_CMD | RST_DATA);
    if (Count > 1) {
        (VOID)Command(12, 0, RESP_R1B, 0, NULL);
    }
    return (v & INT_ERR) ? STATUS_IO_DEVICE_ERROR : STATUS_IO_TIMEOUT;
}

/* Card status until it is back in "transfer" and ready; also returns the errors of the last write */
static NTSTATUS CardReady(SD_CARD *Card, ULONG Ms)
{
    ULONGLONG end = NowMs() + Ms;
    ULONG r = 0, err = 0;
    NTSTATUS st;

    for (;;) {
        st = Command(13, (ULONG)Card->Rca << 16, RESP_R1, 0, &r);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        err |= r & R1_ERRORS;
        if ((r & (1u << 8)) != 0 && R1_STATE(r) == STATE_TRAN) {
            return err ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
        }
        if (NowMs() > end) {
            return STATUS_IO_TIMEOUT;
        }
        Nap();
    }
}

NTSTATUS SdhcTransfer(SD_CARD *Card, ULONGLONG Block, ULONG Count, UCHAR *Buf, BOOLEAN Write)
{
    static ULONG errors;
    ULONG arg = Card->HighCapacity ? (ULONG)Block : (ULONG)(Block * SD_BLOCK), tries;
    NTSTATUS st = STATUS_IO_DEVICE_ERROR;

    for (tries = 0; tries < 3; tries++) {
        BOOLEAN dma = g_DmaOn && Count * SD_BLOCK <= DMA_BYTES;
        st = Data(Write ? (Count > 1 ? 25u : 24u) : (Count > 1 ? 18u : 17u), arg, SD_BLOCK, Count, Buf, Write, dma);
        if (dma && !NT_SUCCESS(st) && SdhcCardDetect() && ++g_DmaErrors >= 5) {
            g_DmaOn = FALSE;
            SdLog("DMA failed too often: off\n");
        }
        if (Write || !NT_SUCCESS(st)) {
            NTSTATUS rs = CardReady(Card, 2000);
            if (NT_SUCCESS(st)) {
                st = rs;
            }
        }
        if (NT_SUCCESS(st)) {
            return st;
        }
        if (++errors <= 30) {
            SdLog("%s block %llu count %u: %08x (try %u)\n", Write ? "write" : "read", Block, Count, st, tries + 1);
        }
        if (!SdhcCardDetect()) {
            break;
        }
    }
    return st;
}

VOID SdhcCardOff(SD_CARD *Card)
{
    RtlZeroMemory(Card, sizeof(*Card));
    if (g_Hc != NULL) {
        Wr(g_Hc, R_CLOCK, Rd(g_Hc, R_CLOCK) & 0x00FF0000u);
    }
}

/* The same 64 KB from three places, once by the processor and once by DMA */
static VOID CheckDma(SD_CARD *Card)
{
    const ULONG n = 128, len = 128 * SD_BLOCK;
    UCHAR *a = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, len * 2, 'dSpS');
    ULONGLONG at[3], t, q;
    ULONG i, us[2] = { 0, 0 };
    NTSTATUS st = STATUS_SUCCESS;
    BOOLEAN same = TRUE;

    g_DmaOn = FALSE;
    g_DmaErrors = 0;
    if (a == NULL || g_Dma == NULL || !g_SdDmaWanted || Card->Blocks < 3 * n) {
        SdLog("DMA: not used\n");
        goto out;
    }
    at[0] = 0; at[1] = Card->Blocks / 2; at[2] = Card->Blocks - n;
    for (i = 0; i < 3 && same && NT_SUCCESS(st); i++) {
        ULONG arg = Card->HighCapacity ? (ULONG)at[i] : (ULONG)(at[i] * SD_BLOCK);
        t = KeQueryInterruptTimePrecise(&q);
        st = Data(18, arg, SD_BLOCK, n, a, FALSE, FALSE);
        us[0] += (ULONG)((KeQueryInterruptTimePrecise(&q) - t) / 10);
        if (NT_SUCCESS(st)) {
            RtlFillMemory(g_Dma, len, 0xA5);
            t = KeQueryInterruptTimePrecise(&q);
            st = Data(18, arg, SD_BLOCK, n, a + len, FALSE, TRUE);
            us[1] += (ULONG)((KeQueryInterruptTimePrecise(&q) - t) / 10);
            same = NT_SUCCESS(st) && RtlEqualMemory(a, a + len, len);
        }
    }
    g_DmaOn = same && NT_SUCCESS(st);
    SdLog("DMA: %s (%08x), 192 KB in %u us, without DMA %u us\n", g_DmaOn ? "same data, used" : "NOT used", st, us[1], us[0]);
    if (!NT_SUCCESS(st)) {
        (VOID)CardReady(Card, 500);
    }
out:
    if (a != NULL) {
        ExFreePoolWithTag(a, 'dSpS');
    }
}

NTSTATUS SdhcCardInit(SD_CARD *Card)
{
    ULONG r[4], ocr = 0, power;
    ULONGLONG end;
    UCHAR sw[64];
    BOOLEAN v2;
    NTSTATUS st;

    RtlZeroMemory(Card, sizeof(*Card));
    Reset(RST_ALL);
    Wr(g_Hc, V_SPEC, V_SPEC_POR | V_PAD_SW_EN);             /* pads at 3 V */
    Wr(g_Hc, V_DLL_CONFIG, Rd(g_Hc, V_DLL_CONFIG) | (3u << 29));   /* DLL reset and off: only for more than 100 MHz */
    Wr(g_Hc, V_PWR_MASK, 0xFu);
    (VOID)PowerAck();
    Wr(g_Hc, R_SIG_EN, 0);                                  /* no interrupts, polled */
    Wr(g_Hc, R_INT_EN, 0x07FF003Fu);
    Wr(g_Hc, R_HOST2, 0);
    power = (Rd(g_Hc, R_CAPS) & (1u << 24)) ? HOST_PWR_33 : HOST_PWR_30;
    Wr(g_Hc, R_HOST, power);
    if (!PowerWait(2u, 50)) {
        SdLog("no power request from the controller: pwr %08x host %08x\n", Rd(g_Hc, V_PWR_STATUS), Rd(g_Hc, R_HOST));
    }
    SleepMs(5);
    SetClock(400000);
    SleepMs(5);

    (VOID)Command(0, 0, RESP_NONE, 0, NULL);
    SleepMs(2);
    st = Command(8, 0x1AA, RESP_R1, 0, r);
    v2 = NT_SUCCESS(st) && (r[0] & 0xFFFu) == 0x1AAu;
    end = NowMs() + 1200;
    do {
        st = AppCommand(Card, 41, 0x00FF8000u | (v2 ? 0x40000000u : 0), RESP_R3, r);
        if (!NT_SUCCESS(st)) {
            SdLog("no SD card answers: CMD8 %s, ACMD41 %08x, state %08x\n", v2 ? "ok" : "no", st, Rd(g_Hc, R_STATE));
            return STATUS_NO_MEDIA_IN_DEVICE;
        }
        ocr = r[0];
        if (ocr & 0x80000000u) {
            break;
        }
        SleepMs(10);
    } while (NowMs() < end);
    if (!(ocr & 0x80000000u)) {
        SdLog("card does not get ready, OCR %08x\n", ocr);
        return STATUS_IO_TIMEOUT;
    }
    Card->HighCapacity = (ocr & 0x40000000u) != 0;

    if (!NT_SUCCESS(st = Command(2, 0, RESP_R2, 0, r)) || !NT_SUCCESS(st = Command(3, 0, RESP_R1, 0, r))) {
        SdLog("identification failed: %08x\n", st);
        return st;
    }
    Card->Rca = (USHORT)(r[0] >> 16);
    if (!NT_SUCCESS(st = Command(9, (ULONG)Card->Rca << 16, RESP_R2, 0, r))) {
        SdLog("CSD failed: %08x\n", st);
        return st;
    }
    /* the controller drops the CRC byte: CSD bit n is bit n - 8 of the response registers */
    if (((r[3] >> 22) & 3u) == 0) {
        ULONG size = ((r[2] & 3u) << 10) | (r[1] >> 22), mult = (r[1] >> 7) & 7u, len = (r[2] >> 8) & 0xFu;
        Card->Blocks = (((ULONGLONG)size + 1) << (mult + 2 + len)) / SD_BLOCK;
    } else {
        Card->Blocks = ((ULONGLONG)((r[1] >> 8) & 0x3FFFFFu) + 1) * 1024;
    }
    Card->WriteProtected = (r[0] & 0x30u) != 0;             /* CSD 13:12, permanent or temporary */

    if (!NT_SUCCESS(st = Command(7, (ULONG)Card->Rca << 16, RESP_R1B, 0, NULL)) || !NT_SUCCESS(st = CardReady(Card, 500)) ||
        !NT_SUCCESS(st = Command(16, SD_BLOCK, RESP_R1, 0, NULL)) || !NT_SUCCESS(st = AppCommand(Card, 6, 2, RESP_R1, NULL))) {
        SdLog("selection or 4-bit mode failed: %08x\n", st);
        return st;
    }
    Wr(g_Hc, R_HOST, power | HOST_4BIT);
    Card->Clock = 25000000;
    SetClock(Card->Clock);
    RtlZeroMemory(sw, sizeof(sw));
    st = Data(6, 0x80FFFFF1u, 64, 1, sw, FALSE, FALSE);
    if (NT_SUCCESS(st) && (sw[16] & 0xFu) == 1) {
        Wr(g_Hc, R_HOST, power | HOST_4BIT | HOST_HISPD);
        Card->Clock = 50000000;
        SetClock(Card->Clock);
    }
    if (!NT_SUCCESS(st = CardReady(Card, 500))) {
        SdLog("card lost after the speed change: %08x\n", st);
        return st;
    }
    {
        SdLog("card: %llu MB, %s, 4 bit, %u MHz%s, OCR %08x\n", Card->Blocks / 2048, Card->HighCapacity ? "SDHC/SDXC" : "SDSC",
              Card->Clock / 1000000, Card->WriteProtected ? ", write protected" : "", ocr);
    }
    CheckDma(Card);
    Card->Ready = TRUE;
    return STATUS_SUCCESS;
}
