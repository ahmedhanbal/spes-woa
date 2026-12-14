/*
 * Low-level SoC access for WCN3990 Bluetooth UART:
 *   - TLMM EAST GPIOs 8..11 (qup3 4-wire UART) + GPIO 87 (bt-sw-ctrl input)
 *   - GCC QUPv3 wrap0 S3 clock (supports both manual RCG2 M/N/D and DFS table)
 *   - QUPv3 GENI SE3 UART (0x04A8C000) in polled FIFO mode (4 bytes/word, LSB first)
 */
#include "driver.h"

/* ---- MMIO & Delay ------------------------------------------------------ */

static NTSTATUS MmioMap(PMMIO_RANGE R, ULONGLONG Pa, SIZE_T Size)
{
    R->Pa.QuadPart = (LONGLONG)Pa;
    R->Size = Size;
    R->Va = (volatile UCHAR *)MmMapIoSpaceEx(R->Pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
    return (R->Va != NULL) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID MmioUnmap(PMMIO_RANGE R)
{
    if (R->Va != NULL) {
        MmUnmapIoSpace((PVOID)R->Va, R->Size);
        R->Va = NULL;
    }
}

VOID UartSleepMs(ULONG Ms)
{
    LARGE_INTEGER due;
    if (Ms == 0) {
        return;
    }
    due.QuadPart = -10000LL * (LONGLONG)Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &due);
}

/* ---- TLMM -------------------------------------------------------------- */

static NTSTATUS TlmmMap(PTLMM_PIN P, ULONGLONG Tile, ULONG Pin)
{
    P->Pin = Pin;
    return MmioMap(&P->Regs, TLMM_PIN_PA(Tile, Pin), TLMM_PIN_STRIDE);
}

static VOID TlmmConfig(PTLMM_PIN P, ULONG Func, ULONG Pull, ULONG DriveMa, BOOLEAN Output)
{
    ULONG ctl = (Pull & 0x3u) | ((Func & 0xFu) << 2) | ((TLMM_DRV_MA(DriveMa) & 0x7u) << 6);
    if (Output) {
        ctl |= (1u << 9);
    }
    if (MmioRead32(&P->Regs, TLMM_CTL) & TLMM_EGPIO_PRESENT) {
        ctl |= TLMM_EGPIO_PRESENT | TLMM_EGPIO_ENABLE;
    }
    MmioWrite32(&P->Regs, TLMM_CTL, ctl);
}

static BOOLEAN TlmmReadIn(PTLMM_PIN P)
{
    return (MmioRead32(&P->Regs, TLMM_IO) & 1u) != 0;
}

/* ---- GCC QUP0 SE3 Clock ------------------------------------------------ */

typedef struct _RCG_RATE {
    ULONG RateHz;
    ULONG SrcSel;
    ULONG HidDiv;   /* 2*div - 1 (1 = /1, 3 = /2, 5 = /3, 7 = /4) */
    ULONG M;
    ULONG N;
} RCG_RATE;

/* Exact entries from gcc-khaje.c ftbl_gcc_qupv3_wrap0_s0_clk_src */
static const RCG_RATE g_RcgRates[] = {
    {  7372800, GCC_SRC_GPLL0_OUT_EVEN, 1,  384, 15625 },
    { 19200000, GCC_SRC_BI_TCXO,        1,    0,     0 },
    { 48000000, GCC_SRC_GPLL0_OUT_EVEN, 1,    4,    25 },
    { 64000000, GCC_SRC_GPLL0_OUT_EVEN, 1,   16,    75 },
    { 96000000, GCC_SRC_GPLL0_OUT_EVEN, 1,    8,    25 },
};

static ULONG CalcDfsSlotHz(ULONG Cfg, ULONG M, ULONG N)
{
    ULONG src = (Cfg >> 8) & 0x7u;
    ULONG hid = Cfg & 0x1Fu;
    ULONG mode = (Cfg >> 12) & 0x3u;
    ULONGLONG parent = 0;
    ULONGLONG rate;

    if (src == GCC_SRC_BI_TCXO) {
        parent = 19200000ULL;
    } else if (src == 1) {
        parent = 600000000ULL; /* GPLL0_OUT_MAIN */
    } else if (src == GCC_SRC_GPLL0_OUT_EVEN) {
        parent = 300000000ULL; /* GPLL0_OUT_EVEN */
    } else {
        return 0;
    }
    if (hid == 0) {
        hid = 1;
    }
    rate = (parent * 2ULL) / (ULONGLONG)(hid + 1u);
    if (mode != 0 && N != 0) {
        /* N register stores (~(n - m)) & 0xFFFF in clk-rcg2.c */
        ULONG nMinusM = (~N) & 0xFFFFu;
        ULONG nReal = nMinusM + (M & 0xFFFFu);
        if (nReal > 0 && M > 0) {
            rate = (rate * (ULONGLONG)(M & 0xFFFFu)) / (ULONGLONG)nReal;
        }
    }
    return (ULONG)rate;
}

static NTSTATUS GccSetSe3Clock(PGENI_UART U, ULONG TargetHz, PULONG ActualHz, PULONG OutClkSel)
{
    ULONG off = GCC_QUP0_S3_RCG_CMD & 0xFFFu;
    ULONG i;

    *OutClkSel = 0;

    if (U->DfsEnabled) {
        /* Pick best pre-populated DFS table entry in GCC */
        ULONG bestIdx = 0, bestRate = 0;
        for (i = 0; i < 8; i++) {
            ULONG cfg = MmioRead32(&U->GccS3, off + GCC_RCG_PERF_DFSR(i));
            ULONG m   = MmioRead32(&U->GccS3, off + GCC_RCG_PERF_M_DFSR(i));
            ULONG n   = MmioRead32(&U->GccS3, off + GCC_RCG_PERF_N_DFSR(i));
            ULONG hz  = CalcDfsSlotHz(cfg, m, n);
            if (hz == 0) {
                continue;
            }
            if (hz == TargetHz) {
                bestIdx = i;
                bestRate = hz;
                break;
            }
            if (hz >= TargetHz && (hz % TargetHz) == 0) {
                if (bestRate == 0 || hz < bestRate) {
                    bestIdx = i;
                    bestRate = hz;
                }
            }
        }
        if (bestRate == 0) {
            LogPrint("GCC DFS: no exact divider for %u Hz\n", TargetHz);
            return STATUS_NOT_SUPPORTED;
        }
        *ActualHz = bestRate;
        *OutClkSel = bestIdx;
        return STATUS_SUCCESS;
    }

    /* Manual RCG2 update (DFS not enabled) */
    for (i = 0; i < RTL_NUMBER_OF(g_RcgRates); i++) {
        const RCG_RATE *r = &g_RcgRates[i];
        if (r->RateHz >= TargetHz && (r->RateHz % TargetHz) == 0) {
            ULONG cfg = (r->SrcSel << 8) | (r->HidDiv & 0x1Fu);
            if (r->N != 0) {
                ULONG nMinusM = r->N - r->M;
                ULONG dVal = r->N;
                if (dVal < r->M) dVal = r->M;
                if (dVal > nMinusM) dVal = nMinusM;
                MmioWrite32(&U->GccS3, off + GCC_RCG_M_OFF, r->M & 0xFFFFu);
                MmioWrite32(&U->GccS3, off + GCC_RCG_N_OFF, (~nMinusM) & 0xFFFFu);
                MmioWrite32(&U->GccS3, off + GCC_RCG_D_OFF, (~dVal) & 0xFFFFu);
                cfg |= (GCC_RCG_MODE_DUAL_EDGE << 12);
            } else {
                MmioWrite32(&U->GccS3, off + GCC_RCG_M_OFF, 0);
                MmioWrite32(&U->GccS3, off + GCC_RCG_N_OFF, 0);
                MmioWrite32(&U->GccS3, off + GCC_RCG_D_OFF, 0);
            }
            MmioWrite32(&U->GccS3, off + GCC_RCG_CFG_OFF, cfg);
            MmioWrite32(&U->GccS3, off, MmioRead32(&U->GccS3, off) | GCC_RCG_CMD_UPDATE);
            for (ULONG t = 0; t < 2000; t++) {
                if ((MmioRead32(&U->GccS3, off) & GCC_RCG_CMD_UPDATE) == 0) {
                    *ActualHz = r->RateHz;
                    *OutClkSel = 0;
                    return STATUS_SUCCESS;
                }
                KeStallExecutionProcessor(1);
            }
            LogPrint("GCC RCG update timeout for %u Hz\n", r->RateHz);
            return STATUS_IO_TIMEOUT;
        }
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS GccEnableSe3(PGENI_UART U)
{
    NTSTATUS st;
    ULONG voteOff = GCC_APCS_VOTE_REG & 0xFFFu;
    ULONG cbcrOff = GCC_QUP0_S3_CBCR & 0xFFFu;
    ULONG rcgOff  = GCC_QUP0_S3_RCG_CMD & 0xFFFu;
    ULONG v, cbcr = 0, dfsr, i;

    st = MmioMap(&U->GccVote, GCC_BASE + (GCC_APCS_VOTE_REG & ~0xFFFull), 0x1000);
    if (!NT_SUCCESS(st)) return st;
    st = MmioMap(&U->GccS3, GCC_BASE + (GCC_QUP0_S3_CBCR & ~0xFFFull), 0x1000);
    if (!NT_SUCCESS(st)) return st;

    dfsr = MmioRead32(&U->GccS3, rcgOff + GCC_RCG_CMD_DFSR_OFF);
    U->DfsEnabled = (dfsr & GCC_RCG_DFS_EN) != 0;
    LogPrint("GCC SE3: dfsr=%08x (dfs=%u) cmd=%08x cfg=%08x cbcr=%08x\n",
             dfsr, U->DfsEnabled ? 1 : 0,
             MmioRead32(&U->GccS3, rcgOff),
             MmioRead32(&U->GccS3, rcgOff + GCC_RCG_CFG_OFF),
             MmioRead32(&U->GccS3, cbcrOff));

    if (U->DfsEnabled) {
        for (i = 0; i < 8; i++) {
            ULONG cfg = MmioRead32(&U->GccS3, rcgOff + GCC_RCG_PERF_DFSR(i));
            ULONG m   = MmioRead32(&U->GccS3, rcgOff + GCC_RCG_PERF_M_DFSR(i));
            ULONG n   = MmioRead32(&U->GccS3, rcgOff + GCC_RCG_PERF_N_DFSR(i));
            ULONG hz  = CalcDfsSlotHz(cfg, m, n);
            if (cfg != 0 || hz != 0) {
                LogPrint("  DFS[%u]: cfg=%08x m=%04x n=%04x -> %u Hz\n", i, cfg, m, n, hz);
            }
        }
    }

    /* Enable QUP0 wrapper + S3 branch vote */
    v = MmioRead32(&U->GccVote, voteOff);
    v |= (1u << GCC_QUP0_M_AHB_BIT) | (1u << GCC_QUP0_S_AHB_BIT) |
         (1u << GCC_QUP0_CORE_BIT) | (1u << GCC_QUP0_CORE2X_BIT) |
         (1u << GCC_QUP0_S3_BIT);
    MmioWrite32(&U->GccVote, voteOff, v);

    /* Ensure RCG has a valid root clock before checking CBCR */
    if (!U->DfsEnabled) {
        ULONG act = 0, sel = 0;
        st = GccSetSe3Clock(U, 7372800, &act, &sel);
        if (!NT_SUCCESS(st)) {
            LogPrint("GCC SE3 initial 7.3728MHz failed: %08x\n", st);
            return st;
        }
    }

    for (i = 0; i < 2000; i++) {
        cbcr = MmioRead32(&U->GccS3, cbcrOff);
        if ((cbcr & GCC_CBCR_CLK_OFF) == 0) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    LogPrint("GCC SE3: vote=%08x cbcr=%08x (%s)\n",
             MmioRead32(&U->GccVote, voteOff), cbcr,
             (cbcr & GCC_CBCR_CLK_OFF) ? "OFF" : "on");
    return (cbcr & GCC_CBCR_CLK_OFF) ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
}

/* ---- GENI UART Helpers ------------------------------------------------- */

static BOOLEAN GeniPollBit(PGENI_UART U, ULONG Off, ULONG Mask, BOOLEAN Set, ULONG TimeoutUs)
{
    ULONG i;
    for (i = 0; i < TimeoutUs; i += 10) {
        if (((MmioRead32(&U->Se, Off) & Mask) != 0) == Set) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

static VOID GeniStopTx(PGENI_UART U)
{
    if (!(MmioRead32(&U->Se, SE_GENI_STATUS) & M_GENI_CMD_ACTIVE)) {
        return;
    }
    MmioWrite32(&U->Se, SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_CANCEL);
    if (!GeniPollBit(U, SE_GENI_M_IRQ_STATUS, M_CMD_CANCEL_EN, TRUE, 10000)) {
        MmioWrite32(&U->Se, SE_GENI_M_CMD_CTRL_REG, M_GENI_CMD_ABORT);
        GeniPollBit(U, SE_GENI_M_IRQ_STATUS, M_CMD_ABORT_EN, TRUE, 10000);
        MmioWrite32(&U->Se, SE_GENI_M_IRQ_CLEAR, M_CMD_ABORT_EN);
    }
    MmioWrite32(&U->Se, SE_GENI_M_IRQ_CLEAR, M_CMD_CANCEL_EN | M_CMD_DONE_EN);
}

static VOID GeniStopRx(PGENI_UART U)
{
    ULONG st = MmioRead32(&U->Se, SE_GENI_STATUS);
    if (st & S_GENI_CMD_ACTIVE) {
        MmioWrite32(&U->Se, SE_GENI_S_CMD_CTRL_REG, S_GENI_CMD_CANCEL);
        GeniPollBit(U, SE_GENI_S_IRQ_STATUS, S_CMD_CANCEL_EN, TRUE, 10000);
        if (MmioRead32(&U->Se, SE_GENI_STATUS) & S_GENI_CMD_ACTIVE) {
            MmioWrite32(&U->Se, SE_GENI_S_CMD_CTRL_REG, S_GENI_CMD_ABORT);
            GeniPollBit(U, SE_GENI_S_CMD_CTRL_REG, S_GENI_CMD_ABORT, FALSE, 10000);
        }
    }
    /* Drain any residual RX FIFO words */
    for (ULONG i = 0; i < 64; i++) {
        if ((MmioRead32(&U->Se, SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MASK) == 0) {
            break;
        }
        (VOID)MmioRead32(&U->Se, SE_GENI_RX_FIFOn);
    }
    MmioWrite32(&U->Se, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
}

static VOID GeniStartRx(PGENI_UART U)
{
    if (MmioRead32(&U->Se, SE_GENI_STATUS) & S_GENI_CMD_ACTIVE) {
        GeniStopRx(U);
    }
    MmioWrite32(&U->Se, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
    MmioWrite32(&U->Se, SE_GENI_S_CMD0, (UART_START_READ << S_OPCODE_SHIFT));
}

static VOID GeniConfigPackingUart(PGENI_UART U)
{
    /*
     * geni_se_config_packing(se, bpw=8, pack_words=4, msb_to_lsb=false, tx=true, rx=true)
     * vec[0]=0x00E, vec[1]=0x10E, vec[2]=0x20E, vec[3]=0x30F (stop=1)
     * cfg0 = 0x0004380E, cfg1 = 0x000C3E0E, byte_gran = 0
     */
    const ULONG cfg0 = 0x0004380Eu;
    const ULONG cfg1 = 0x000C3E0Eu;

    MmioWrite32(&U->Se, SE_GENI_TX_PACKING_CFG0, cfg0);
    MmioWrite32(&U->Se, SE_GENI_TX_PACKING_CFG1, cfg1);
    MmioWrite32(&U->Se, SE_GENI_RX_PACKING_CFG0, cfg0);
    MmioWrite32(&U->Se, SE_GENI_RX_PACKING_CFG1, cfg1);
    MmioWrite32(&U->Se, SE_GENI_BYTE_GRAN, 0);
}

/* ---- Public UART API --------------------------------------------------- */

NTSTATUS UartInit(PGENI_UART U)
{
    NTSTATUS st;
    ULONG fwRev, hw0, hw1, ios;

    RtlZeroMemory(U, sizeof(*U));

    /* Map TLMM pins on EAST tile */
    if (!NT_SUCCESS(st = TlmmMap(&U->PinCts,    TLMM_TILE_EAST, BT_PIN_CTS)) ||
        !NT_SUCCESS(st = TlmmMap(&U->PinRts,    TLMM_TILE_EAST, BT_PIN_RTS)) ||
        !NT_SUCCESS(st = TlmmMap(&U->PinTx,     TLMM_TILE_EAST, BT_PIN_TX)) ||
        !NT_SUCCESS(st = TlmmMap(&U->PinRx,     TLMM_TILE_EAST, BT_PIN_RX)) ||
        !NT_SUCCESS(st = TlmmMap(&U->PinSwCtrl, TLMM_TILE_EAST, BT_PIN_SW_CTRL))) {
        LogPrint("TLMM map failed: %08x\n", st);
        UartDeinit(U);
        return st;
    }

    /* Configure GPIO 87 (bt-sw-ctrl) as input and log its state */
    TlmmConfig(&U->PinSwCtrl, 0, TLMM_PULL_DOWN, 2, FALSE);
    LogPrint("TLMM: bt-sw-ctrl (GPIO 87) = %u\n", TlmmReadIn(&U->PinSwCtrl) ? 1 : 0);

    /* Configure QUP0 SE3 4-wire UART pins (spes.dts qupv3_se3_ctsrx/rts/tx) */
    TlmmConfig(&U->PinCts, BT_PIN_QUP3_FUNC, TLMM_PULL_NONE, 2, FALSE);
    TlmmConfig(&U->PinRts, BT_PIN_QUP3_FUNC, TLMM_PULL_DOWN, 2, FALSE);
    TlmmConfig(&U->PinTx,  BT_PIN_QUP3_FUNC, TLMM_PULL_UP,   2, FALSE);
    TlmmConfig(&U->PinRx,  BT_PIN_QUP3_FUNC, TLMM_PULL_NONE, 2, FALSE);

    /* Enable GCC QUP0 SE3 clock */
    st = GccEnableSe3(U);
    if (!NT_SUCCESS(st)) {
        UartDeinit(U);
        return st;
    }

    /* Map QUP0 SE3 */
    st = MmioMap(&U->Se, QUP0_SE3_BASE, GENI_SE_SIZE);
    if (!NT_SUCCESS(st)) {
        UartDeinit(U);
        return st;
    }

    fwRev = MmioRead32(&U->Se, GENI_FW_REVISION_RO);
    hw0   = MmioRead32(&U->Se, SE_HW_PARAM_0);
    hw1   = MmioRead32(&U->Se, SE_HW_PARAM_1);
    ios   = MmioRead32(&U->Se, SE_GENI_IOS);
    U->Proto   = (fwRev >> 8) & 0xFFu;
    U->TxDepth = (hw0 >> 16) & 0x3Fu;
    U->RxDepth = (hw1 >> 16) & 0x3Fu;
    if (U->TxDepth == 0) U->TxDepth = 16;
    if (U->RxDepth == 0) U->RxDepth = 16;

    LogPrint("GENI SE3 %llx: fw_rev=%08x proto=%u tx_depth=%u rx_depth=%u ios=%08x status=%08x\n",
             QUP0_SE3_BASE, fwRev, U->Proto, U->TxDepth, U->RxDepth, ios,
             MmioRead32(&U->Se, SE_GENI_STATUS));
    if (U->Proto != GENI_PROTO_UART) {
        LogPrint("GENI SE3 unexpected proto %u (expected %u UART)\n", U->Proto, GENI_PROTO_UART);
        UartDeinit(U);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Reset/init SE in FIFO mode (qcom_geni_serial_port_setup) */
    GeniStopTx(U);
    GeniStopRx(U);
    MmioWrite32(&U->Se, SE_GSI_EVENT_EN, 0);
    MmioWrite32(&U->Se, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    MmioWrite32(&U->Se, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFFu);
    MmioWrite32(&U->Se, SE_DMA_TX_IRQ_CLR, 0xFFFFFFFFu);
    MmioWrite32(&U->Se, SE_DMA_RX_IRQ_CLR, 0xFFFFFFFFu);

    MmioWrite32(&U->Se, GENI_CGC_CTRL, MmioRead32(&U->Se, GENI_CGC_CTRL) | 0x7Fu);
    MmioWrite32(&U->Se, GENI_OUTPUT_CTRL, 0x7Fu);
    MmioWrite32(&U->Se, GENI_FORCE_DEFAULT_REG, 1u);
    MmioWrite32(&U->Se, SE_IRQ_EN, 0); /* pure polling; no GIC IRQ needed */
    MmioWrite32(&U->Se, SE_GENI_DMA_MODE_EN, MmioRead32(&U->Se, SE_GENI_DMA_MODE_EN) & ~1u);
    MmioWrite32(&U->Se, SE_GENI_TX_WATERMARK_REG, 2);
    MmioWrite32(&U->Se, SE_GENI_RX_WATERMARK_REG, 2);
    MmioWrite32(&U->Se, SE_GENI_RX_RFR_WATERMARK_REG, (U->RxDepth > 4) ? (U->RxDepth - 4) : 4);
    MmioWrite32(&U->Se, SE_GENI_M_IRQ_EN, M_CMD_DONE_EN | M_CMD_CANCEL_EN | M_CMD_ABORT_EN);
    MmioWrite32(&U->Se, SE_GENI_S_IRQ_EN, S_CMD_CANCEL_EN | S_CMD_ABORT_EN | S_RX_FIFO_WATERMARK_EN | S_RX_FIFO_LAST_EN);

    GeniConfigPackingUart(U);

    /* 8N1, stale timeout = 160 bit-times (16 chars), loopback off */
    MmioWrite32(&U->Se, SE_UART_LOOPBACK_CFG, 0);
    MmioWrite32(&U->Se, SE_UART_TX_PARITY_CFG, 0);
    MmioWrite32(&U->Se, SE_UART_RX_PARITY_CFG, 0);
    MmioWrite32(&U->Se, SE_UART_RX_TRANS_CFG, 0);
    MmioWrite32(&U->Se, SE_UART_TX_WORD_LEN, 8);
    MmioWrite32(&U->Se, SE_UART_RX_WORD_LEN, 8);
    MmioWrite32(&U->Se, SE_UART_TX_STOP_BIT_LEN, 0); /* 1 stop bit */
    MmioWrite32(&U->Se, SE_UART_RX_STALE_CNT, 160);
    MmioWrite32(&U->Se, SE_UART_MANUAL_RFR, 0);      /* hardware RFR/RTS ready */

    U->Ready = TRUE;
    return UartSetBaud(U, 115200, FALSE);
}

VOID UartDeinit(PGENI_UART U)
{
    if (U->Se.Va != NULL) {
        GeniStopTx(U);
        GeniStopRx(U);
    }
    MmioUnmap(&U->Se);
    MmioUnmap(&U->GccS3);
    MmioUnmap(&U->GccVote);
    MmioUnmap(&U->PinCts.Regs);
    MmioUnmap(&U->PinRts.Regs);
    MmioUnmap(&U->PinTx.Regs);
    MmioUnmap(&U->PinRx.Regs);
    MmioUnmap(&U->PinSwCtrl.Regs);
    U->Ready = FALSE;
}

VOID UartSetRts(PGENI_UART U, BOOLEAN Ready)
{
    if (!U->Ready) return;
    /* 0 = hardware automatic RFR (asserted ready when RX FIFO has room);
       MANUAL_RFR_EN | RFR_NOT_READY = force RTS deasserted */
    MmioWrite32(&U->Se, SE_UART_MANUAL_RFR, Ready ? 0u : (UART_MANUAL_RFR_EN | UART_RFR_NOT_READY));
}

VOID UartSetFlowCtrl(PGENI_UART U, BOOLEAN Enable)
{
    ULONG cfg;
    if (!U->Ready) return;
    U->FlowCtrl = Enable;
    cfg = MmioRead32(&U->Se, SE_UART_TX_TRANS_CFG);
    if (Enable) {
        cfg &= ~UART_CTS_MASK; /* honor CTS */
        MmioWrite32(&U->Se, SE_UART_MANUAL_RFR, 0);
    } else {
        cfg |= UART_CTS_MASK;  /* ignore CTS */
        MmioWrite32(&U->Se, SE_UART_MANUAL_RFR, UART_MANUAL_RFR_EN | UART_RFR_NOT_READY);
    }
    MmioWrite32(&U->Se, SE_UART_TX_TRANS_CFG, cfg);
}

NTSTATUS UartSetBaud(PGENI_UART U, ULONG Baud, BOOLEAN FlowCtrl)
{
    NTSTATUS st;
    ULONG desiredClk = Baud * UART_OVERSAMPLING;
    ULONG actualClk = 0, clkSel = 0, div, clkCfg;

    if (!U->Ready) {
        return STATUS_DEVICE_NOT_READY;
    }

    GeniStopTx(U);
    GeniStopRx(U);

    st = GccSetSe3Clock(U, desiredClk, &actualClk, &clkSel);
    if (!NT_SUCCESS(st)) {
        LogPrint("UartSetBaud(%u): failed to set clock for %u Hz: %08x\n", Baud, desiredClk, st);
        return st;
    }

    div = actualClk / desiredClk;
    if (div == 0) div = 1;
    clkCfg = (div << 4) | 1u; /* SER_CLK_EN | (div << 4) */

    MmioWrite32(&U->Se, SE_GENI_CLK_SEL, clkSel & 0x7u);
    MmioWrite32(&U->Se, GENI_SER_M_CLK_CFG, clkCfg);
    MmioWrite32(&U->Se, GENI_SER_S_CLK_CFG, clkCfg);
    (VOID)MmioRead32(&U->Se, GENI_SER_M_CLK_CFG);
    UartSetFlowCtrl(U, FlowCtrl);
    U->Baud = Baud;
    U->RxHead = U->RxTail = 0;

    GeniStartRx(U);

    LogPrint("UART baud=%u flow=%u: src_clk=%u sel=%u div=%u ios=%08x\n",
             Baud, FlowCtrl ? 1 : 0, actualClk, clkSel, div,
             MmioRead32(&U->Se, SE_GENI_IOS));
    return STATUS_SUCCESS;
}

static VOID UartDrainHwToStash(PGENI_UART U)
{
    ULONG sirq, st, wc, last, lastBytes, freeBytes, wordsToRead, i;

    if (!U->Ready) return;

    for (;;) {
        sirq = MmioRead32(&U->Se, SE_GENI_S_IRQ_STATUS);
        if (sirq & (1u << 25)) {
            LogPrint("UART RX FIFO overrun (sirq=%08x)\n", sirq);
            MmioWrite32(&U->Se, SE_GENI_S_IRQ_CLEAR, (1u << 25));
        }
        freeBytes = (ULONG)sizeof(U->RxStash) - (U->RxTail - U->RxHead);
        if (freeBytes < 64) {
            break;
        }
        /* Match Linux qcom_geni_serial.c: only read RX FIFO on WATERMARK or LAST,
           clearing S_IRQ BEFORE reading RX_FIFO_STATUS so RX_LAST_BYTE_VALID is latched. */
        if (!(sirq & (S_RX_FIFO_WATERMARK_EN | S_RX_FIFO_LAST_EN))) {
            break;
        }
        MmioWrite32(&U->Se, SE_GENI_S_IRQ_CLEAR, sirq & (S_RX_FIFO_WATERMARK_EN | S_RX_FIFO_LAST_EN));

        st = MmioRead32(&U->Se, SE_GENI_RX_FIFO_STATUS);
        wc = st & RX_FIFO_WC_MASK;
        if (wc == 0) {
            break;
        }
        last = (st & RX_LAST) != 0;
        lastBytes = (st & RX_LAST_BYTE_VALID_MASK) >> RX_LAST_BYTE_VALID_SHIFT;
        wordsToRead = wc;
        if (wordsToRead * 4 > freeBytes) {
            wordsToRead = freeBytes / 4;
            last = 0;
        }
        for (i = 0; i < wordsToRead; i++) {
            ULONG w = MmioRead32(&U->Se, SE_GENI_RX_FIFOn);
            ULONG n = 4;
            if (i == wordsToRead - 1 && last && lastBytes != 0) {
                n = lastBytes;
            }
            for (ULONG b = 0; b < n; b++) {
                U->RxStash[U->RxTail % sizeof(U->RxStash)] = (UCHAR)((w >> (b * 8)) & 0xFFu);
                U->RxTail++;
            }
        }
    }
}

VOID UartFlushRx(PGENI_UART U)
{
    if (!U->Ready) return;
    UartDrainHwToStash(U);
    U->RxHead = U->RxTail = 0;
}

NTSTATUS UartWrite(PGENI_UART U, const UCHAR *Buf, ULONG Len, ULONG TimeoutMs)
{
    ULONG pos = 0;
    LARGE_INTEGER t0, now, freq;
    ULONGLONG limit;

    if (!U->Ready || Len == 0) {
        return STATUS_SUCCESS;
    }

    /* Ensure no previous TX is still active */
    if (MmioRead32(&U->Se, SE_GENI_STATUS) & M_GENI_CMD_ACTIVE) {
        if (!GeniPollBit(U, SE_GENI_M_IRQ_STATUS, M_CMD_DONE_EN, TRUE, 50000)) {
            GeniStopTx(U);
        }
    }

    MmioWrite32(&U->Se, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFFu);
    MmioWrite32(&U->Se, SE_UART_TX_TRANS_LEN, Len);
    MmioWrite32(&U->Se, SE_GENI_M_CMD0, (UART_START_TX << M_OPCODE_SHIFT));

    t0 = KeQueryPerformanceCounter(&freq);
    limit = (ULONGLONG)TimeoutMs * ((ULONGLONG)freq.QuadPart / 1000ULL);

    while (pos < Len) {
        ULONG fifoWords = MmioRead32(&U->Se, SE_GENI_TX_FIFO_STATUS) & TX_FIFO_WC_MASK;
        if (fifoWords < U->TxDepth) {
            ULONG w = 0;
            ULONG chunk = Len - pos;
            if (chunk > 4) chunk = 4;
            for (ULONG i = 0; i < chunk; i++) {
                w |= ((ULONG)Buf[pos + i]) << (i * 8);
            }
            MmioWrite32(&U->Se, SE_GENI_TX_FIFOn, w);
            pos += chunk;
            continue;
        }
        now = KeQueryPerformanceCounter(NULL);
        if ((ULONGLONG)(now.QuadPart - t0.QuadPart) > limit) {
            LogPrint("UART TX FIFO timeout at %u/%u (ios=%08x st=%08x)\n",
                     pos, Len, MmioRead32(&U->Se, SE_GENI_IOS), MmioRead32(&U->Se, SE_GENI_STATUS));
            GeniStopTx(U);
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(5);
    }

    /* Wait for M_CMD_DONE */
    for (;;) {
        ULONG mirq = MmioRead32(&U->Se, SE_GENI_M_IRQ_STATUS);
        if (mirq & M_CMD_DONE_EN) {
            MmioWrite32(&U->Se, SE_GENI_M_IRQ_CLEAR, mirq);
            return STATUS_SUCCESS;
        }
        now = KeQueryPerformanceCounter(NULL);
        if ((ULONGLONG)(now.QuadPart - t0.QuadPart) > limit) {
            LogPrint("UART TX DONE timeout len=%u (ios=%08x mirq=%08x st=%08x)\n",
                     Len, MmioRead32(&U->Se, SE_GENI_IOS), mirq, MmioRead32(&U->Se, SE_GENI_STATUS));
            GeniStopTx(U);
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(10);
    }
}

ULONG UartReadPoll(PGENI_UART U, PUCHAR Buf, ULONG MaxLen)
{
    ULONG n = 0;

    if (!U->Ready || MaxLen == 0) {
        return 0;
    }
    UartDrainHwToStash(U);
    while (n < MaxLen && U->RxHead != U->RxTail) {
        Buf[n++] = U->RxStash[U->RxHead % sizeof(U->RxStash)];
        U->RxHead++;
    }
    return n;
}

BOOLEAN UartReadExact(PGENI_UART U, PUCHAR Buf, ULONG Len, ULONG TimeoutMs)
{
    ULONG got = 0;
    LARGE_INTEGER t0, now, freq;
    ULONGLONG limit;

    t0 = KeQueryPerformanceCounter(&freq);
    limit = (ULONGLONG)TimeoutMs * ((ULONGLONG)freq.QuadPart / 1000ULL);

    while (got < Len) {
        ULONG n = UartReadPoll(U, Buf + got, Len - got);
        if (n > 0) {
            got += n;
            continue;
        }
        now = KeQueryPerformanceCounter(NULL);
        if ((ULONGLONG)(now.QuadPart - t0.QuadPart) > limit) {
            return FALSE;
        }
        UartSleepMs(1);
    }
    return TRUE;
}
