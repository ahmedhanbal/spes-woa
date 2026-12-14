/*
 * Qualcomm WCN3990 (Cherokee) Bluetooth bring-up & TLV/NVM firmware loader.
 * Protocol verified from:
 *   - drivers/bluetooth/hci_qca.c (qca_wcn3990_init, qca_send_power_pulse, qca_set_baudrate)
 *   - drivers/bluetooth/btqca.c (qca_read_soc_version, qca_tlv_check_data, qca_download_firmware)
 *   - crbtfw21.tlv / crnv21.bin extracted from spes bluetooth_a partition
 */
#include "driver.h"

static ULONG ReadLe32(const UCHAR *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static USHORT ReadLe16(const UCHAR *p)
{
    return (USHORT)((USHORT)p[0] | ((USHORT)p[1] << 8));
}

/* Send an H4 HCI command packet: [0x01, op_lo, op_hi, plen, params...] */
static NTSTATUS QcaSendHciCmd(PGENI_UART U, USHORT Opcode, const UCHAR *Params, UCHAR ParamLen)
{
    UCHAR pkt[4 + 255];

    pkt[0] = HCI_PKT_CMD;
    pkt[1] = (UCHAR)(Opcode & 0xFFu);
    pkt[2] = (UCHAR)((Opcode >> 8) & 0xFFu);
    pkt[3] = ParamLen;
    if (ParamLen > 0 && Params != NULL) {
        RtlCopyMemory(pkt + 4, Params, ParamLen);
    }
    return UartWrite(U, pkt, 4u + ParamLen, 2000);
}

/* Read one H4 HCI Event packet (0x04, evtCode, plen, payload[plen]), skipping stray IBS bytes */
static BOOLEAN QcaReadHciEvent(PGENI_UART U, PUCHAR EvtCode, PUCHAR Payload, PUCHAR PayloadLen, ULONG TimeoutMs)
{
    LARGE_INTEGER t0, now, freq;
    ULONGLONG limit;

    t0 = KeQueryPerformanceCounter(&freq);
    limit = (ULONGLONG)TimeoutMs * ((ULONGLONG)freq.QuadPart / 1000ULL);

    for (;;) {
        UCHAR b = 0;
        ULONG got = UartReadPoll(U, &b, 1);
        if (got == 0) {
            now = KeQueryPerformanceCounter(NULL);
            if ((ULONGLONG)(now.QuadPart - t0.QuadPart) > limit) {
                return FALSE;
            }
            UartSleepMs(1);
            continue;
        }
        if (b == QCA_IBS_WAKE_IND) {
            UCHAR ack = QCA_IBS_WAKE_ACK;
            (VOID)UartWrite(U, &ack, 1, 100);
            continue;
        }
        if (b == QCA_IBS_SLEEP_IND || b == QCA_IBS_WAKE_ACK) {
            continue;
        }
        if (b != HCI_PKT_EVT) {
            LogPrint("QCA: unexpected H4 byte 0x%02x while waiting for event\n", b);
            continue;
        }
        {
            UCHAR hdr[2];
            if (!UartReadExact(U, hdr, 2, 1000)) {
                return FALSE;
            }
            *EvtCode = hdr[0];
            *PayloadLen = hdr[1];
            if (hdr[1] > 0) {
                if (!UartReadExact(U, Payload, hdr[1], 1000)) {
                    return FALSE;
                }
            }
            return TRUE;
        }
    }
}

/* Wait for a Vendor Specific Event (0xFF) matching EDL response, consuming Command Complete (0x0E) */
static BOOLEAN QcaWaitEdlVse(PGENI_UART U, UCHAR ExpectedRtype, PUCHAR OutData, PUCHAR OutLen, ULONG TimeoutMs)
{
    UCHAR evt, plen;
    UCHAR buf[260];

    for (ULONG tries = 0; tries < 8; tries++) {
        if (!QcaReadHciEvent(U, &evt, buf, &plen, TimeoutMs)) {
            LogPrint("QCA: timeout waiting for VSE rtype=0x%02x (ios=%08x)\n",
                     ExpectedRtype, MmioRead32(&U->Se, SE_GENI_IOS));
            return FALSE;
        }
        if (evt == 0xFF && plen >= 2) {
            UCHAR cresp = buf[0];
            UCHAR rtype = buf[1];
            if (cresp == EDL_CMD_REQ_RES_EVT && rtype == ExpectedRtype) {
                UCHAR dlen = (UCHAR)(plen - 2);
                if (OutData != NULL && dlen > 0) {
                    RtlCopyMemory(OutData, buf + 2, dlen);
                }
                if (OutLen != NULL) {
                    *OutLen = dlen;
                }
                return TRUE;
            }
            LogPrint("QCA: VSE mismatch cresp=0x%02x rtype=0x%02x len=%u\n", cresp, rtype, plen);
            return FALSE;
        }
        if (evt == 0x0E) {
            /* Command Complete often accompanies EDL VSE; keep reading for VSE */
            continue;
        }
        LogPrint("QCA: ignoring evt=0x%02x len=%u\n", evt, plen);
    }
    return FALSE;
}

static NTSTATUS QcaSendPowerPulse(PGENI_UART U, UCHAR PulseByte)
{
    NTSTATUS st;
    UartSetFlowCtrl(U, FALSE);
    st = UartWrite(U, &PulseByte, 1, 500);
    KeStallExecutionProcessor(200);
    UartSetFlowCtrl(U, TRUE);
    return st;
}

static NTSTATUS QcaReadSocVersion(PGENI_UART U, PULONG OutSocId, PULONG OutSocVer, PUCHAR OutRomVer)
{
    UCHAR cmd = EDL_PATCH_VER_REQ_CMD;
    UCHAR data[32];
    UCHAR dlen = 0;
    NTSTATUS st;

    st = QcaSendHciCmd(U, EDL_PATCH_CMD_OPCODE, &cmd, 1);
    if (!NT_SUCCESS(st)) {
        LogPrint("QCA: EDL_PATCH_VER_REQ send failed: %08x\n", st);
        return st;
    }
    if (!QcaWaitEdlVse(U, EDL_APP_VER_RES_EVT, data, &dlen, 2000) || dlen < 12) {
        LogPrint("QCA: failed to read SoC version (dlen=%u)\n", dlen);
        return STATUS_IO_TIMEOUT;
    }

    {
        ULONG prodId  = ReadLe32(data + 0);
        USHORT patchV = ReadLe16(data + 4);
        USHORT romV   = ReadLe16(data + 6);
        ULONG socId   = ReadLe32(data + 8);
        ULONG socVer  = (socId << 16) | (ULONG)romV;
        UCHAR romByte = (UCHAR)(((socVer & 0x00000F00u) >> 4) | (socVer & 0x0000000Fu));

        LogPrint("QCA %s: Product=0x%08x Patch=0x%04x ROM=0x%04x SoC=0x%08x -> soc_ver=0x%08x rom_ver=0x%02x\n",
                 ((socId >> 16) == 0x4007u) ? "WCN3950" : "WCN3990",
                 prodId, patchV, romV, socId, socVer, romByte);

        *OutSocId  = socId;
        *OutSocVer = socVer;
        *OutRomVer = romByte;
    }

    /* Drain any trailing Command Complete (0x0E) */
    UartSleepMs(10);
    UartFlushRx(U);
    return STATUS_SUCCESS;
}

static NTSTATUS QcaChangeBaud(PGENI_UART U, ULONG Baud, UCHAR QcaBaudCode)
{
    UCHAR pkt[5] = { HCI_PKT_CMD, 0x48, 0xFC, 0x01, QcaBaudCode };
    NTSTATUS st;

    LogPrint("QCA: switching baudrate to %u (code %u)\n", Baud, QcaBaudCode);
    UartSetFlowCtrl(U, FALSE);
    st = UartWrite(U, pkt, sizeof(pkt), 1000);
    if (!NT_SUCCESS(st)) {
        UartSetFlowCtrl(U, TRUE);
        return st;
    }
    /* Wait 300 ms for WCN3990 to switch its UART clock (hci_qca.c BAUDRATE_SETTLE_TIMEOUT_MS) */
    UartSleepMs(300);

    st = UartSetBaud(U, Baud, TRUE);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    UartSleepMs(20);
    UartFlushRx(U);
    return STATUS_SUCCESS;
}

/* Patch NVM tags in place (handles both raw type=2 and enclosing type=4 merged NVM files) */
static VOID QcaPatchNvm(PUCHAR Data, ULONG Size, UCHAR BaudCode, BOOLEAN IsWcn3950)
{
    ULONG off = 0, tl, type, length, idx;
    /* Locally administered BT MAC matching SpesWifi 02:53:50:45:53:11 -> 02:53:50:45:53:12 (LSB first) */
    static const UCHAR bdaddr[6] = { 0x12, 0x53, 0x45, 0x50, 0x53, 0x02 };

    if (Size < 8) return;

    tl = ReadLe32(Data + off);
    type = tl & 0xFFu;
    length = (tl >> 8) & 0x00FFFFFFu;

    if (type == 4) {
        off += 4;
        if (off + 4 > Size) return;
        tl = ReadLe32(Data + off);
        type = tl & 0xFFu;
        length = (tl >> 8) & 0x00FFFFFFu;
    }

    if (type != 2 || off + 4 + length > Size) {
        LogPrint("QCA NVM: unexpected TLV type=%u len=%u (file=%u)\n", type, length, Size);
        return;
    }

    idx = off + 4;
    while (idx + 12 <= off + 4 + length) {
        USHORT tagId  = ReadLe16(Data + idx);
        USHORT tagLen = ReadLe16(Data + idx + 2);
        PUCHAR tdata  = Data + idx + 12;

        if (idx + 12 + tagLen > off + 4 + length) {
            break;
        }
        if (tagId == EDL_TAG_ID_BD_ADDR && tagLen == 6) {
            RtlCopyMemory(tdata, bdaddr, 6);
            LogPrint("QCA NVM: patched BD_ADDR -> 02:53:50:45:53:12\n");
        } else if (tagId == EDL_TAG_ID_HCI && tagLen >= 3) {
            /* Disable IBS (bit 7 = 0x80) so pure H4 runs without sleep tokens, and set operating baud.
               Mainline btqca.c: WCN3950 uses data[1] for baud, WCN3990 uses data[2]. */
            ULONG baudIdx = IsWcn3950 ? 1u : 2u;
            UCHAR old0 = tdata[0], oldB = tdata[baudIdx];
            tdata[0] &= 0x7Fu;
            tdata[baudIdx] = BaudCode;
            LogPrint("QCA NVM: patched TAG 17 HCI [0]: %02x->%02x, [%u] baud: %u->%u\n",
                     old0, tdata[0], baudIdx, oldB, tdata[baudIdx]);
        } else if (tagId == EDL_TAG_ID_DEEP_SLEEP && tagLen >= 1) {
            /* Disable deep sleep (bit 0) so controller stays responsive without IBS wake pulses */
            UCHAR old0 = tdata[0];
            tdata[0] &= 0xFEu;
            LogPrint("QCA NVM: patched TAG 27 DEEP_SLEEP: %02x->%02x\n", old0, tdata[0]);
        }
        idx += 12u + (ULONG)tagLen;
    }
}

static NTSTATUS QcaDownloadTlvFile(PGENI_UART U, PCWSTR Path, BOOLEAN IsPatch, UCHAR BaudCode, BOOLEAN IsWcn3950)
{
    PUCHAR data = NULL;
    ULONG size = 0;
    UCHAR dnldMode = QCA_SKIP_EVT_NONE;
    ULONG pos = 0, segs = 0;
    NTSTATUS st;

    st = BtReadWholeFile(Path, &data, &size);
    if (!NT_SUCCESS(st)) {
        LogPrint("QCA: failed to read %ws: %08x\n", Path, st);
        return st;
    }

    if (IsPatch && size >= 4 + 24) {
        /* tlv_type_patch.download_mode is at offset 4 + 10 = 14 */
        dnldMode = data[4 + 10];
        LogPrint("QCA: downloading patch %ws (%u bytes, dnld_mode=%u)\n", Path, size, dnldMode);
    } else {
        QcaPatchNvm(data, size, BaudCode, IsWcn3950);
        dnldMode = QCA_SKIP_EVT_NONE;
        LogPrint("QCA: downloading NVM %ws (%u bytes)\n", Path, size);
    }

    while (pos < size) {
        ULONG remain = size - pos;
        UCHAR segSize = (UCHAR)((remain > MAX_SIZE_PER_TLV_SEGMENT) ? MAX_SIZE_PER_TLV_SEGMENT : remain);
        BOOLEAN isLast = (pos + segSize >= size) || (segSize < MAX_SIZE_PER_TLV_SEGMENT);
        UCHAR cmdBuf[2 + MAX_SIZE_PER_TLV_SEGMENT];

        cmdBuf[0] = EDL_PATCH_TLV_REQ_CMD;
        cmdBuf[1] = segSize;
        RtlCopyMemory(cmdBuf + 2, data + pos, segSize);

        st = QcaSendHciCmd(U, EDL_PATCH_CMD_OPCODE, cmdBuf, (UCHAR)(2u + segSize));
        if (!NT_SUCCESS(st)) {
            LogPrint("QCA: segment %u write failed: %08x\n", segs, st);
            goto out;
        }

        if (isLast || (dnldMode != QCA_SKIP_EVT_VSE_CC && dnldMode != QCA_SKIP_EVT_VSE)) {
            UCHAR resp[16];
            UCHAR rlen = 0;
            if (!QcaWaitEdlVse(U, EDL_TLV_DNLD_RES_EVT, resp, &rlen, 3000) || rlen < 1 || resp[0] != 0) {
                LogPrint("QCA: segment %u ack failed (rlen=%u err=0x%02x)\n",
                         segs, rlen, rlen > 0 ? resp[0] : 0xFF);
                st = STATUS_IO_DEVICE_ERROR;
                goto out;
            }
        }

        pos += segSize;
        segs++;
    }

    LogPrint("QCA: %ws downloaded OK (%u segments)\n", Path, segs);
    UartSleepMs(15);
    UartFlushRx(U);
    st = STATUS_SUCCESS;

out:
    ExFreePoolWithTag(data, SPESBT_POOL_TAG);
    return st;
}

static NTSTATUS QcaSendHciReset(PGENI_UART U)
{
    NTSTATUS st;
    UCHAR evt, plen;
    UCHAR buf[260];

    st = QcaSendHciCmd(U, HCI_OP_RESET, NULL, 0);
    if (!NT_SUCCESS(st)) {
        LogPrint("QCA: HCI_RESET send failed: %08x\n", st);
        return st;
    }

    for (ULONG tries = 0; tries < 8; tries++) {
        if (!QcaReadHciEvent(U, &evt, buf, &plen, 2000)) {
            LogPrint("QCA: HCI_RESET timeout\n");
            return STATUS_IO_TIMEOUT;
        }
        if (evt == 0x0E && plen >= 4 && buf[1] == 0x03 && buf[2] == 0x0C) {
            LogPrint("QCA: HCI_RESET complete status=0x%02x\n", buf[3]);
            return (buf[3] == 0) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
        }
        LogPrint("QCA: pre-reset evt=0x%02x len=%u\n", evt, plen);
    }
    return STATUS_IO_TIMEOUT;
}

NTSTATUS QcaWcn3990Init(PDEVICE_CONTEXT Ctx)
{
    PGENI_UART u = &Ctx->Uart;
    NTSTATUS st;
    WCHAR patchPath[128];
    WCHAR nvmPath[128];
    ULONG operBaud = 3000000;
    UCHAR operCode = QCA_BAUDRATE_3000000;

    if (BtFileExists(L"\\??\\C:\\spes\\bt.slow")) {
        operBaud = 115200;
        operCode = QCA_BAUDRATE_115200;
    }

    /* Step 1: Power-off pulse 0xC0 at 2400 baud (forces WCN3990 into boot mode cleanly) */
    st = UartSetBaud(u, 2400, FALSE);
    if (NT_SUCCESS(st)) {
        (VOID)QcaSendPowerPulse(u, QCA_WCN3990_POWEROFF_PULSE);
        UartSleepMs(20);
    } else {
        LogPrint("QCA: 2400 baud unavailable (%08x), proceeding directly to 115200 power-on pulse\n", st);
    }

    /* Step 2: Power-on pulse 0xFC at 115200 baud, wait 100 ms for WCN3990 boot */
    st = UartSetBaud(u, 115200, FALSE);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = QcaSendPowerPulse(u, QCA_WCN3990_POWERON_PULSE);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    UartSleepMs(100);
    UartFlushRx(u);
    UartSetFlowCtrl(u, TRUE);

    /* Step 3: Read SoC/ROM version at 115200 */
    st = QcaReadSocVersion(u, &Ctx->SocId, &Ctx->SocVersion, &Ctx->RomVer);
    if (!NT_SUCCESS(st)) {
        /* Retry once with a fresh 0xFC pulse in case chip was mid-transition */
        LogPrint("QCA: retrying power-on pulse + version read...\n");
        (VOID)QcaSendPowerPulse(u, QCA_WCN3990_POWERON_PULSE);
        UartSleepMs(150);
        UartFlushRx(u);
        UartSetFlowCtrl(u, TRUE);
        st = QcaReadSocVersion(u, &Ctx->SocId, &Ctx->SocVersion, &Ctx->RomVer);
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }
    Ctx->IsWcn3950 = ((Ctx->SocId >> 16) == 0x4007u);

    /* Step 4: Bump baud rate to 3 Mbps before downloading firmware */
    if (operBaud != 115200) {
        st = QcaChangeBaud(u, operBaud, operCode);
        if (!NT_SUCCESS(st)) {
            LogPrint("QCA: baud switch to %u failed (%08x), staying at 115200\n", operBaud, st);
            operBaud = 115200;
            operCode = QCA_BAUDRATE_115200;
            (VOID)UartSetBaud(u, 115200, TRUE);
        }
    }
    Ctx->OperBaud = operBaud;

    /* Step 5: Download rampatch + NVM (WCN3950 uses cmbtfw/cmnv, WCN3990 uses crbtfw/crnv) */
    if (Ctx->IsWcn3950) {
        RtlStringCbPrintfW(patchPath, sizeof(patchPath), L"\\??\\C:\\spes\\fw\\bt\\cmbtfw%02x.tlv", Ctx->RomVer);
        RtlStringCbPrintfW(nvmPath,   sizeof(nvmPath),   L"\\??\\C:\\spes\\fw\\bt\\cmnv%02x.bin",   Ctx->RomVer);
    } else {
        RtlStringCbPrintfW(patchPath, sizeof(patchPath), L"\\??\\C:\\spes\\fw\\bt\\crbtfw%02x.tlv", Ctx->RomVer);
        RtlStringCbPrintfW(nvmPath,   sizeof(nvmPath),   L"\\??\\C:\\spes\\fw\\bt\\crnv%02x.bin",   Ctx->RomVer);
    }

    st = QcaDownloadTlvFile(u, patchPath, TRUE, operCode, Ctx->IsWcn3950);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    UartSleepMs(15);

    st = QcaDownloadTlvFile(u, nvmPath, FALSE, operCode, Ctx->IsWcn3950);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    /* WCN3950: disable SoC debug logging (btqca.c qca_disable_soc_logging: 0xFC17 {0x14, 0x00}) */
    if (Ctx->IsWcn3950) {
        UCHAR logCmd[2] = { 0x14, 0x00 };
        UCHAR evt, plen, buf[32];
        if (NT_SUCCESS(QcaSendHciCmd(u, 0xFC17, logCmd, sizeof(logCmd)))) {
            if (QcaReadHciEvent(u, &evt, buf, &plen, 1000)) {
                LogPrint("QCA: disable_soc_logging evt=0x%02x len=%u st=0x%02x\n",
                         evt, plen, (plen >= 4) ? buf[3] : 0xFF);
            }
        }
    }

    /* Step 6: HCI_RESET to activate downloaded firmware + NVM */
    st = QcaSendHciReset(u);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    /* Read local BD_ADDR (0x1009) as a final sanity check */
    if (NT_SUCCESS(QcaSendHciCmd(u, 0x1009, NULL, 0))) {
        UCHAR evt, plen, buf[32];
        if (QcaReadHciEvent(u, &evt, buf, &plen, 1000) && evt == 0x0E && plen >= 10 && buf[3] == 0) {
            LogPrint("QCA: BD_ADDR = %02X:%02X:%02X:%02X:%02X:%02X\n",
                     buf[9], buf[8], buf[7], buf[6], buf[5], buf[4]);
        }
    }

    UartFlushRx(u);
    Ctx->BtReady = TRUE;
    return STATUS_SUCCESS;
}
