/*
 * Hardware side for the Elite audio firmware of spes (APR: AFE, ADM, ASM services). Codec, SoundWire and SMMU steps are the
 * ones proven on topaz (docs/reference-topaz/P9_audio.md); the DSP commands follow the stock kernel of spes
 * (techpack/audio/dsp/q6afe.c, q6adm.c, q6asm.c: q6asm_open_shared_io = "pull mode", the DSP reads our ring by itself).
 *   first Prepare: clocks and codec bring-up once
 *   Prepare: AFE port RX_CODEC_DMA_RX_1 config + start, ASM pull-mode stream, ADM device, routing
 *   Run:     first time SoundWire ports + AUX PA; stream run, amp on, unmute
 *   Pause:   amp off, mute, stream pause;  Release: close everything, port stop
 * Output as in the phone's mixer_paths.xml "speaker": left -> INT0 -> EAR output -> amp 0x5B (top speaker), right -> INT2 ->
 * AUX output -> amp 0x58 (bottom). A mono stream goes to both. The EAR PA must be switched on while its SoundWire port already
 * carries data (wcd937x_codec_enable_ear_pa runs last in the kernel): switched on over an idle port it stays silent although all
 * registers read back right. So it goes on after every Run and off at every Pause.
 * Position: the DSP writes {frame counter, read index, ts} into the pos buffer (read at DISPATCH).
 */
#include "tspk.h"
#include "ta.h"
#include "rxtab.h"

#define RX_MACRO   0x0A600000ULL
#define VA_MACRO   0x0A730000ULL
#define TX_MACRO   0x0A620000ULL
#define RX_SWR     0x0A610000ULL
#define VA_SWR     0x0A740000ULL
#define LPI_TLMM   0x0A7C0000ULL
#define SMMU       0x0C600000ULL

#define SVC_AFE   4
#define SVC_ASM   7
#define SVC_ADM   8

#define AFE_VOTE_LPASS_HW       0x000100F4
#define AFE_SVC_SET_PARAM_V1    0x000100F3
#define AFE_SVC_SET_PARAM_V2    0x000100FC
#define AFE_PORT_SET_PARAM_V2   0x000100EF
#define AFE_PORT_SET_PARAM_V3   0x000100FA
#define AFE_PORT_START          0x000100E5
#define AFE_PORT_STOP           0x000100E6
#define ASM_OPEN_PULL_WRITE     0x00010DD9
#define ASM_RUN_V2              0x00010DAA
#define ASM_PAUSE               0x00010BD3
#define ASM_CLOSE               0x00010BCD
#define ADM_OPEN_V8             0x0001036A
#define ADM_OPEN_V8_RSP         0x0001036B
#define ADM_CLOSE_V5            0x00010327
#define ADM_MATRIX_MAP_V5       0x00010325

#define AFE_PORT_RX1            0xB032          /* RX_CODEC_DMA_RX_1 */
#define ASM_PORT                0x0101          /* session 1, stream 1 */
#define AMP_SPK                 0x58            /* AUX output, bottom */
#define AMP_TOP                 0x5B            /* EAR output, top */

/* stock "RX_RX2 Digital Volume" for the speaker is 79 = -5 dB: Windows' 0 dB is that level, never more */
#define VOL_STOCK_DB            5

static BOOLEAN  g_CodecUp, g_PortsUp, g_EarUp, g_HphUp, g_Stopped, g_Running;
static BOOLEAN  g_TargetHph;
static ULONG    g_Channels = 2;
static PVOID    g_Owner;                       /* stream context that currently owns the render DSP */
static PULONG   g_PosVa;                       /* 4 KiB DSP position buffer */
static PHYSICAL_ADDRESS g_PosPa;
static BOOLEAN  g_PortOn, g_AsmOpen;
static LONG     g_Copp = -1;                   /* ADM device id */
static ULONG    g_SwrId;
static LONG     g_VolDb = -30, g_HphDb = -30;
static BOOLEAN  g_Mute, g_HphMute;
static KMUTEX   g_HwLock;                      /* speaker, headphone, mic, and jack poller share the codec */
static UCHAR    g_DigClk, g_AnaClk;            /* WCD937x 0x3409 / 0x3408, shared by both directions */
static KEVENT   g_JackStop;
static PVOID    g_JackThread;

/* microphone: AMIC1 -> ADC1 -> VA/TX SoundWire port 1 -> TX macro DEC0 -> AFE TX_CODEC_DMA_TX_3 (docs/spes/HANDOFF.md 13) */
#define AFE_PORT_TX3            0xB037
#define ASM_PORT_MIC            0x0201          /* session 2, stream 1 */
#define ASM_OPEN_PUSH_READ      0x00010DDA
static PULONG   g_MicPosVa;
static PHYSICAL_ADDRESS g_MicPosPa;
static PVOID    g_MicOwner;
static BOOLEAN  g_MicPortOn, g_MicAsmOpen, g_MicCodecOn, g_MicRunning, g_MicHeadset;
static BOOLEAN  g_MicMute, g_HsMicMute;
static LONG     g_MicCopp = -1, g_MicDb, g_HsMicDb;

/* ---------------- small helpers ---------------- */

static VOID SwrWr(ULONGLONG Master, ULONG Dev, ULONG Reg, ULONG Val)
{
    g_SwrId = (g_SwrId % 14) + 1;               /* SWR_REG_VAL_PACK: reg | id << 16 | dev << 20 | data << 24 */
    TaWr(Master + 0x300, (Val << 24) | (Dev << 20) | (g_SwrId << 16) | Reg);
    TaSleep(1);
}

static BOOLEAN SwrRd(ULONGLONG Master, ULONG Dev, ULONG Reg, UCHAR *Out)
{
    ULONG i, v;

    for (i = 0; i < 32 && ((TaRd(Master + 0x30C) >> 16) & 0x1F) != 0; i++) {
        (VOID)TaRd(Master + 0x318);
    }
    g_SwrId = (g_SwrId % 14) + 1;
    TaWr(Master + 0x304, (1u << 24) | (Dev << 20) | (g_SwrId << 16) | Reg);
    for (i = 0; i < 10; i++) {
        TaSleep(1);
        if (((TaRd(Master + 0x30C) >> 16) & 0x1F) != 0) {
            v = TaRd(Master + 0x318);
            if (((v >> 8) & 0xF) == g_SwrId) {
                *Out = (UCHAR)(v & 0xFF);
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* One AFE parameter (in band). The newer packet with instance ids first, the older one if the firmware refuses it. */
static NTSTATUS AfeParam(USHORT Port, ULONG Module, ULONG Param, const ULONG *Data, ULONG N)
{
    static BOOLEAN old;
    ULONG dw[20], k = 0, i;
    NTSTATUS status = STATUS_UNSUCCESSFUL;

    if (!old) {
        if (Port) {
            dw[k++] = Port;
        }
        dw[k++] = 0; dw[k++] = 0; dw[k++] = 0;                  /* no shared memory */
        dw[k++] = 16 + 4 * N;
        dw[k++] = Module; dw[k++] = 0; dw[k++] = Param; dw[k++] = 4 * N;
        for (i = 0; i < N; i++) {
            dw[k++] = Data[i];
        }
        status = TaApr(SVC_AFE, 0, 0, Port ? AFE_PORT_SET_PARAM_V3 : AFE_SVC_SET_PARAM_V2, dw, k, NULL, NULL, 0, 1000);
        if (status != STATUS_UNSUCCESSFUL) {
            return status;
        }
    }
    k = 0;
    dw[k++] = Port ? (Port | ((12 + 4 * N) << 16)) : 12 + 4 * N;
    dw[k++] = 0; dw[k++] = 0; dw[k++] = 0;
    dw[k++] = Module; dw[k++] = Param; dw[k++] = 4 * N;
    for (i = 0; i < N; i++) {
        dw[k++] = Data[i];
    }
    status = TaApr(SVC_AFE, 0, 0, Port ? AFE_PORT_SET_PARAM_V2 : AFE_SVC_SET_PARAM_V1, dw, k, NULL, NULL, 0, 1000);
    if (NT_SUCCESS(status)) {
        old = TRUE;
    }
    return status;
}

static VOID InitMaster(ULONGLONG M)
{
    ULONG cfg;

    TaWr(M + 0x008, 1); TaWr(M + 0x008, 1); TaWr(M + 0x1044, 1); TaSleep(2);
    TaWr(M + 0x101C, 0x2F0008); TaWr(M + 0x500, 1);
    cfg = TaRd(M + 0x1048);
    TaWr(M + 0x1048, (cfg & ~0x3E0000u) | (0x1Fu << 17));
    TaWr(M + 0x314, 3); TaWr(M + 0x1044, 2);
    TaWr(M + 0x04, 2); TaWr(M + 0x208, 0xFFFFFFFF); TaWr(M + 0x204, 0x1FDFD); TaWr(M + 0x210, 0x1FDFD);
    TaWr(M + 0x04, 3); TaWr(M + 0x314, 0x80000003);
}

/* identity context bank for the audio DMA stream 0x1C1 (smmu_audio.ps1) */
static NTSTATUS SmmuAudio(VOID)
{
    ULONG id1 = TaRd(SMMU + 0x24), nsmr = TaRd(SMMU + 0x20) & 0xFF, ncb = id1 & 0xFF;
    ULONG psize = (id1 & 0x80000000u) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
    ULONG i, slot = MAXULONG, cb = MAXULONG, smr, s2;
    ULONGLONG used = 0, cbp, gr1 = SMMU + psize;

    for (i = 0; i < nsmr && i < 128; i++) {
        smr = TaRd(SMMU + 0x800 + 4 * i);
        s2 = TaRd(SMMU + 0xC00 + 4 * i);
        if ((smr >> 31) && (smr & 0xFFFF) == 0x1C1) {
            LogPrint("smmu: sid 1c1 already in SMR%u\r\n", i);
            return STATUS_SUCCESS;
        }
        if (!(smr >> 31) && slot == MAXULONG) {
            slot = i;
        }
        if ((smr >> 31) && ((s2 >> 16) & 3) == 0) {
            used |= 1ull << (s2 & 0x3F);
        }
    }
    for (i = 4; i < ncb && i < 64; i++) {
        if (!(used & (1ull << i))) {
            cb = i;
            break;
        }
    }
    if (slot == MAXULONG || cb == MAXULONG) {
        LogPrint("smmu: no free SMR/CB\r\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    cbp = SMMU + (ULONGLONG)(npage + cb) * psize;
    TaWr(cbp + 0x58, 0xFFFFFFFF); TaWr(cbp + 0x20, 0); TaWr(cbp + 0x24, 0); TaWr(cbp + 0x30, 0);
    TaWr(cbp + 0x10, 0); TaWr(cbp + 0x38, 0); TaWr(cbp + 0x3C, 0);
    TaWr(gr1 + 0x800 + 4 * cb, 1); TaWr(gr1 + 4 * cb, 0x1F000); TaWr(cbp, 0xE0);
    TaWr(SMMU + 0xC00 + 4 * slot, cb); TaWr(SMMU + 0x800 + 4 * slot, 0x80000000u | 0x1C1);
    TaWr(SMMU + 0x70, 0);
    LogPrint("smmu: sid 1c1 -> SMR%u CB%u, SMR %08x\r\n", slot, cb, TaRd(SMMU + 0x800 + 4 * slot));
    return STATUS_SUCCESS;
}

static VOID ApplyVolume(VOID)
{
    if (!g_CodecUp) {
        return;
    }
    if (g_TargetHph) {
        LONG db = g_HphMute ? -84 : max(g_HphDb, -84);
        TaWr(RX_MACRO + 0x414, (ULONG)db & 0xFF);   /* RX_RX0_RX_VOL_CTL, HPHL */
        TaWr(RX_MACRO + 0x494, (ULONG)db & 0xFF);   /* RX_RX1_RX_VOL_CTL, HPHR */
    } else {
        LONG db = g_Mute ? -84 : max(g_VolDb - VOL_STOCK_DB, -84);
        TaWr(RX_MACRO + 0x414, (ULONG)db & 0xFF);   /* RX_RX0_RX_VOL_CTL, EAR/top */
        TaWr(RX_MACRO + 0x514, (ULONG)db & 0xFF);   /* RX_RX2_RX_VOL_CTL, AUX/bottom */
    }
}

static VOID Lock(VOID)
{
    KeWaitForSingleObject(&g_HwLock, Executive, KernelMode, FALSE, NULL);
}

static VOID Unlock(VOID)
{
    KeReleaseMutex(&g_HwLock, FALSE);
}

VOID HwInit(VOID)
{
    KeInitializeMutex(&g_HwLock, 0);
    KeInitializeEvent(&g_JackStop, NotificationEvent, FALSE);
}

/* ---------------- codec bring-up (once per boot) ---------------- */

static NTSTATUS CodecBringUp(VOID)
{
    static const ULONG pins[6] = { 0xD04, 0xD06, 0xD06, 0xD04, 0xD06, 0xD06 };
    ULONG dw[5], op = 0, rsp[2] = { 0 }, i;
    NTSTATUS status;

    if (!TaAdspReady()) {
        LogPrint("bring-up: ADSP / APM not ready (C:\\spes\\audio.arm + reboot?)\r\n");
        return STATUS_DEVICE_NOT_READY;
    }
    /* 1. power vote for the digital codec block, then TX core + TX NPL clocks only (stock: RX and VA run on them) */
    dw[0] = 4;                                                  /* AFE_LPASS_CORE_HW_DCODEC_BLOCK */
    RtlCopyMemory(&dw[1], "LPASS_H", 8);                        /* client name, 8 bytes */
    status = TaApr(SVC_AFE, 0, 0, AFE_VOTE_LPASS_HW, dw, 3, &op, rsp, 2, 1000);
    LogPrint("bring-up: codec power vote %08x, reply %08x handle %x\r\n", status, op, rsp[0]);
    for (i = 0; i < 2 && NT_SUCCESS(status); i++) {
        dw[0] = 1; dw[1] = 0x30C + i; dw[2] = 19200000; dw[3] = 1; dw[4] = 1;   /* version, id, Hz, attr 1 | root 0, on */
        status = AfeParam(0, 0x0001028F, 0x00010290, dw, 5);
    }
    LogPrint("bring-up: votes/clocks %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* 2. LPI pins + slew */
    for (i = 0; i < 6; i++) {
        TaWr(LPI_TLMM + 0x1000 * i, pins[i]);
    }
    TaWr(0x0A95A000, 0x3F3F);
    /* 3. VA macro fs-gen + SWR clock */
    TaWr(VA_MACRO, 1); TaWr(VA_MACRO + 4, 3); TaWr(VA_MACRO + 4, 1); TaWr(VA_MACRO + 0x80, 2);
    TaWr(VA_MACRO + 8, 2); TaWr(VA_MACRO + 8, 3); TaWr(VA_MACRO + 8, 1);
    /* 4. RX macro MCLK, FS, SWR clock; RX CGCR */
    TaWr(RX_MACRO + 0x100, 3); TaWr(RX_MACRO + 0x104, 3); TaWr(RX_MACRO + 0x104, 1);
    TaWr(RX_MACRO + 0x108, 2); TaWr(RX_MACRO + 0x108, 3); TaWr(RX_MACRO + 0x108, 1);
    TaWr(0x0A6A9098, 3); TaSleep(1); TaWr(0x0A6A9098, 1);
    /* 5. TX macro MCLK, FS, SWR clock; VA/TX CGCR */
    TaWr(TX_MACRO, 1); TaWr(TX_MACRO + 4, 3); TaWr(TX_MACRO + 4, 1);
    TaWr(TX_MACRO + 8, 2); TaWr(TX_MACRO + 8, 3); TaWr(TX_MACRO + 8, 1);
    TaWr(0x0A7EC100, 3); TaSleep(1); TaWr(0x0A7EC100, 1);
    /* 6. WCD937x reset (TLMM gpio92) low while both masters start, then high */
    TaWr(0x0055C004, 0); TaWr(0x0055C000, 0x200);
    InitMaster(RX_SWR);
    InitMaster(VA_SWR);
    TaSleep(20);
    TaWr(0x0055C004, 2);
    TaSleep(300);
    LogPrint("bring-up: swr slaves rx %x va %x, ids %08x %08x\r\n", TaRd(RX_SWR + 0x1090), TaRd(VA_SWR + 0x1090),
             TaRd(RX_SWR + 0x538), TaRd(VA_SWR + 0x538));
    /* 7. audio DMA SMMU identity */
    status = SmmuAudio();
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* 8. RX macro registers as on stock (RX2 path stays muted until Run) */
    for (i = 0; i < ARRAYSIZE(g_RxStock); i++) {
        TaWr(RX_MACRO + g_RxStock[i][0], g_RxStock[i][1]);
    }
    TaWr(RX_MACRO + 0x400, 4); TaWr(RX_MACRO + 0x480, 4); TaWr(RX_MACRO + 0x500, 4);
    /* RX0 in ear mode (rx-macro.c: enable_interp_clk, config_classh, hphdelay_lutbypass; DEM = CLSH_DSM_OUT) */
    TaWr(RX_MACRO + 0x404, 0x40); TaWr(RX_MACRO + 0x408, 0x67); TaWr(RX_MACRO + 0x40C, 0x8F); TaWr(RX_MACRO + 0x410, 3);
    TaWr(RX_MACRO + 0x418, 4); TaWr(RX_MACRO + 0x440, 9); TaWr(RX_MACRO + 0x20C, 0x39); TaWr(RX_MACRO + 0x208, 0);
    /* 9. WCD937x init + RX clocks + AUX DAC (TX slave on the VA bus, dev 1) - wcd_aux.ps1 */
    SwrWr(VA_SWR, 1, 0x3103, 0xD6); TaSleep(2);
    SwrWr(VA_SWR, 1, 0x312A, 0x00);
    SwrWr(VA_SWR, 1, 0x3029, 0x85);
    SwrWr(VA_SWR, 1, 0x3001, 0xC0); TaSleep(10); SwrWr(VA_SWR, 1, 0x3001, 0x80);
    SwrWr(VA_SWR, 1, 0x30E2, 0xD9);
    SwrWr(VA_SWR, 1, 0x30A5, 0xEB);
    SwrWr(VA_SWR, 1, 0x3409, 0x08); SwrWr(VA_SWR, 1, 0x3408, 0x01); SwrWr(VA_SWR, 1, 0x3008, 0x01);
    SwrWr(VA_SWR, 1, 0x340D, 0xBC); SwrWr(VA_SWR, 1, 0x340E, 0xBC); SwrWr(VA_SWR, 1, 0x340F, 0xBC);
    SwrWr(VA_SWR, 1, 0x3408, 0x03);
    SwrWr(VA_SWR, 1, 0x3408, 0x07); SwrWr(VA_SWR, 1, 0x3409, 0x0C); SwrWr(VA_SWR, 1, 0x344F, 0x01);
    SwrWr(VA_SWR, 1, 0x3009, 0x0C); SwrWr(VA_SWR, 1, 0x300A, 0x40); SwrWr(VA_SWR, 1, 0x300B, 0x12);
    SwrWr(VA_SWR, 1, 0x3008, 0x41); SwrWr(VA_SWR, 1, 0x3008, 0xC1);
    g_AnaClk = 0x07;
    g_DigClk = 0x0C;
    /* bolero 2.1 (va_macro_init, tx_macro_init): without the 0xCC the TX macro gets only zeros from the SoundWire microphones */
    for (i = 0; i < 3; i++) {
        TaWr(VA_MACRO + 0xD0 + 4 * i, 0xCC);
    }
    TaWr(VA_MACRO + 0xDC, 0x0A);
    /* MBHC mechanical plug detection (wcd-mbhc-v2.c wcd_mbhc_initialise; spes.dts hphl-swh=1, gnd-swh=1) */
    SwrWr(VA_SWR, 1, 0x31B1, 0x08);             /* HS_PULLUP_I_2P0_UA */
    SwrWr(VA_SWR, 1, 0x3121, 0x01);             /* moisture detect off */
    SwrWr(VA_SWR, 1, 0x3014, 0xBD);             /* L_DET_EN | MECH_DET_INS | HPHL_SWH | GND_SWH | PULLUP_COMP | 100K_GND */
    SwrWr(VA_SWR, 1, 0x3122, 0xE6);             /* 96 ms insertion/removal debounce */
    SwrWr(VA_SWR, 1, 0x3015, 0x09);             /* MBHC bias enable */
    SwrWr(VA_SWR, 1, 0x3120, 0x82);             /* MBHC clock enable */
    g_CodecUp = TRUE;
    g_EarUp = FALSE;
    g_HphUp = FALSE;
    ApplyVolume();
    LogPrint("bring-up: codec ready\r\n");
    /* the speaker works this boot: arm the ADSP for the next one too (SpesAudio consumes C:\spes\audio.arm at
       each boot, so a boot that dies before this point comes back without the ADSP) */
    {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\C:\\spes\\audio.arm");
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE h;
        static const CHAR on[] = "on";
        NTSTATUS st;

        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        st = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
        if (NT_SUCCESS(st)) {
            ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)on, 2, NULL, NULL);
            ZwClose(h);
        }
        LogPrint("audio.arm re-armed: %08x\r\n", st);
    }
    return STATUS_SUCCESS;
}

/* SoundWire data ports (ports.ps1) + AUX PA (wcd_auxpa.ps1): after the first graph start */
static VOID PortsAndPa(VOID)
{
    /* slave ports: 0 = HPH (ch0 = HPH_L/EAR, ch1 = HPH_R, second data lane), 1 = CLSH, 3 = LO (AUX) */
    static const ULONG slv[][2] = { { 0x103, 1 }, { 0x130, 3 }, { 0x132, 3 }, { 0x134, 0 }, { 0x135, 0 }, { 0x138, 1 },
                                    { 0x203, 7 }, { 0x230, 1 }, { 0x232, 0x1F }, { 0x233, 0 }, { 0x234, 0 },
                                    { 0x236, 0x36 }, { 0x430, 1 }, { 0x432, 7 }, { 0x433, 0 }, { 0x434, 1 } };
    ULONG i;

    /* bengal-port-config.h rx_frame_params_default; the khaje table is only for boards with wcd-datalane-mismatch */
    TaWr(RX_SWR + 0x1164, 0x03000003); TaWr(RX_SWR + 0x1168, 1); TaWr(RX_SWR + 0x112C, 1); TaWr(RX_SWR + 0x1174, 0);
    TaWr(RX_SWR + 0x1264, 0x0100001F); TaWr(RX_SWR + 0x127C, 0); TaWr(RX_SWR + 0x122C, 7); TaWr(RX_SWR + 0x1274, 0x63);
    TaWr(RX_SWR + 0x1464, 0x01000107); TaWr(RX_SWR + 0x147C, 0); TaWr(RX_SWR + 0x1474, 0);
    for (i = 0; i < ARRAYSIZE(slv); i++) {
        SwrWr(RX_SWR, 1, slv[i][0], slv[i][1]);
    }
    TaWr(RX_SWR + 0x105C, 0x5000F);
    TaWr(RX_SWR + 0x300, (0x0Fu << 24) | (15u << 20) | (15u << 16) | 0x70);   /* broadcast bank switch */
    TaSleep(5);
    SwrWr(VA_SWR, 1, 0x3467, 0x05);
    SwrWr(VA_SWR, 1, 0x3128, 0x80);
    SwrWr(VA_SWR, 1, 0x346B, 0x4C);
    SwrWr(VA_SWR, 1, 0x346C, 0x7F);
    SwrWr(VA_SWR, 1, 0x346D, 0x0F);
    LogPrint("ports: rx frame b1 %08x, irq %08x\r\n", TaRd(RX_SWR + 0x105C), TaRd(RX_SWR + 0x200));
}

/* Headphone HPHL/HPHR output (wcd937x.c & wcd-clsh.c, CLS_AB, manual 0 dB analog gain). Data must flow first. */
static VOID HphPa(BOOLEAN On)
{
    if (!On) {
        if (g_HphUp) {
            SwrWr(VA_SWR, 1, 0x3009, 0x3C);     /* HPHL/R PAs off */
            TaSleep(22);                        /* 20 ms without compander */
            SwrWr(VA_SWR, 1, 0x3009, 0x0C);     /* HPHL/R RDACs off, keep CLS_AB */
            g_HphUp = FALSE;
        }
        return;
    }
    g_EarUp = FALSE;                            /* switching back to EAR will re-program EAR registers */
    SwrWr(VA_SWR, 1, 0x300A, 0x40);             /* EAR PA off */
    SwrWr(VA_SWR, 1, 0x300B, 0x12);             /* EAR compander ctl off */
    SwrWr(VA_SWR, 1, 0x30A4, 0x4E);             /* FLYBACK_EN bit 2 restored */
    g_DigClk |= 0x03;
    SwrWr(VA_SWR, 1, 0x3409, g_DigClk);
    SwrWr(VA_SWR, 1, 0x3465, 0x00);             /* HPHL/HPHR PDM watchdogs off */
    SwrWr(VA_SWR, 1, 0x3466, 0x00);
    SwrWr(VA_SWR, 1, 0x344E, 0x0C);             /* HPHL + HPHR gain ctl */
    SwrWr(VA_SWR, 1, 0x30D9, 0x19);             /* HPH_RDAC_CLK_CTL1 bit 7 clear */
    SwrWr(VA_SWR, 1, 0x3414, 0x00);             /* COMP_CTL_0 off */
    SwrWr(VA_SWR, 1, 0x30D3, 0xA0);             /* HPH_L_EN manual 0 dB */
    SwrWr(VA_SWR, 1, 0x30D6, 0xA0);             /* HPH_R_EN manual 0 dB */
    SwrWr(VA_SWR, 1, 0x313A, 0xFC);             /* HPH_NEW_INT_HPH_TIMER1 bit 1 clear */
    SwrWr(VA_SWR, 1, 0x3008, 0xC1);             /* ANA_RX_SUPPLIES bit 1 clear before PA */
    SwrWr(VA_SWR, 1, 0x3009, 0x3C);             /* HPHL + HPHR RDAC on */
    TaSleep(2);
    SwrWr(VA_SWR, 1, 0x3009, 0xFC);             /* HPHL + HPHR PA on */
    TaSleep(22);
    SwrWr(VA_SWR, 1, 0x313A, 0xFE);
    SwrWr(VA_SWR, 1, 0x3008, 0xC3);             /* CLS_AB buck regulator mode */
    g_HphUp = TRUE;
}

/* EAR output. On: only while RX0 runs (muted is fine), see the top of the file. Class AB like "RX HPH Mode" on the phone. */
static VOID EarPa(BOOLEAN On)
{
    static const ULONG dac[][2] = { { 0x3465, 0x00 }, { 0x3450, 0x00 }, { 0x344E, 0x04 }, { 0x30D3, 0x80 },
                                    { 0x30D6, 0x80 }, { 0x30D9, 0x99 }, { 0x30A4, 0x4A }, { 0x30A8, 0x7F },
                                    { 0x3099, 0x02 }, { 0x30C7, 0xAA }, { 0x3098, 0x3A }, { 0x300B, 0x92 } };
    ULONG i;

    SwrWr(VA_SWR, 1, 0x300A, 0x40);
    if (!On) {
        return;
    }
    HphPa(FALSE);
    if (!g_EarUp) {
        g_DigClk |= 0x01;
        SwrWr(VA_SWR, 1, 0x3409, g_DigClk);
        for (i = 0; i < ARRAYSIZE(dac); i++) {
            SwrWr(VA_SWR, 1, dac[i][0], dac[i][1]);
        }
        TaSleep(5);
        g_EarUp = TRUE;
    }
    SwrWr(VA_SWR, 1, 0x300A, 0xC0);
    TaSleep(7);
    SwrWr(VA_SWR, 1, 0x3008, 0xC3);
}

/* Configure RX_MACRO interpolators for headphones (INT0=L, INT1=R) or stereo speakers (INT0=top, INT2=bottom) */
static VOID ConfigRxMacro(BOOLEAN Hph, ULONG Channels)
{
    if (Hph) {
        TaWr(RX_MACRO + 0x500, 0x04);           /* INT2 off */
        TaWr(RX_MACRO + 0x180, 7);              /* INT0 <- RX2 (left) */
        TaWr(RX_MACRO + 0x188, Channels == 2 ? 8 : 7);  /* INT1 <- RX3 (right, or left for mono) */
        TaWr(RX_MACRO + 0x190, 0);              /* INT2 <- ZERO */
        TaWr(RX_MACRO + 0x028, 0x80);           /* TOP_HPHL_COMP_LUT bypass */
        TaWr(RX_MACRO + 0x03C, 0x80);           /* TOP_HPHR_COMP_LUT bypass */
        TaWr(RX_MACRO + 0x220, 0xC0);           /* CLSH_K1_LSB */
        TaWr(RX_MACRO + 0x21C, 0x00);           /* CLSH_K1_MSB */
        TaWr(RX_MACRO + 0x20C, 0x1C);           /* CLSH_HPH_V_PA (HPH mode) */
        TaWr(RX_MACRO + 0x208, 0x00);
        TaWr(RX_MACRO + 0x200, 0x01);
        TaWr(RX_MACRO + 0x400, 0x14); TaWr(RX_MACRO + 0x440, 0x09); TaWr(RX_MACRO + 0x40C, 0x8F);
        TaWr(RX_MACRO + 0x410, 0x03); TaWr(RX_MACRO + 0x408, 0x65); TaWr(RX_MACRO + 0x404, 0x48);
        TaWr(RX_MACRO + 0x418, 0x04);
        TaWr(RX_MACRO + 0x480, 0x14); TaWr(RX_MACRO + 0x4C0, 0x09); TaWr(RX_MACRO + 0x48C, 0x8F);
        TaWr(RX_MACRO + 0x490, 0x03); TaWr(RX_MACRO + 0x488, 0x65); TaWr(RX_MACRO + 0x484, 0x48);
        TaWr(RX_MACRO + 0x498, 0x04);
    } else {
        TaWr(RX_MACRO + 0x480, 0x04);           /* INT1 off */
        TaWr(RX_MACRO + 0x180, 7);              /* INT0 <- RX2 (top) */
        TaWr(RX_MACRO + 0x188, 0);              /* INT1 <- ZERO */
        TaWr(RX_MACRO + 0x190, Channels == 2 ? 8 : 7);  /* INT2 <- RX3 (bottom) */
        TaWr(RX_MACRO + 0x028, 0x00);
        TaWr(RX_MACRO + 0x03C, 0x00);
        TaWr(RX_MACRO + 0x21C, 0x01);
        TaWr(RX_MACRO + 0x220, 0x00);
        TaWr(RX_MACRO + 0x20C, 0x39);           /* CLSH_HPH_V_PA (EAR mode) */
        TaWr(RX_MACRO + 0x208, 0x00);
        TaWr(RX_MACRO + 0x404, 0x40); TaWr(RX_MACRO + 0x408, 0x67); TaWr(RX_MACRO + 0x40C, 0x8F);
        TaWr(RX_MACRO + 0x410, 0x03); TaWr(RX_MACRO + 0x418, 0x04); TaWr(RX_MACRO + 0x440, 0x09);
        TaWr(RX_MACRO + 0x484, 0x00); TaWr(RX_MACRO + 0x488, 0x64); TaWr(RX_MACRO + 0x490, 0x02);
        TaWr(RX_MACRO + 0x4C0, 0x08);
    }
}

/* Profile "Music" for device 1 (aw87xxx_spk_switch) from the phone's own /vendor/firmware/aw87xxx_acf.bin */
static const UCHAR g_AmpMusic[][2] = {
    { 0x62, 0xb5 }, { 0x78, 0x39 }, { 0x79, 0xe5 }, { 0x77, 0xc1 }, { 0x77, 0xc1 }, { 0x78, 0x7a }, { 0x79, 0x6c }, { 0x77, 0x81 },
    { 0x66, 0x69 }, { 0x58, 0xbc }, { 0x02, 0x49 }, { 0x03, 0x0a }, { 0x04, 0x80 }, { 0x05, 0x08 }, { 0x06, 0x0a }, { 0x07, 0x8b },
    { 0x08, 0x4e }, { 0x09, 0x0b }, { 0x0a, 0x08 }, { 0x0b, 0x4b }, { 0x0c, 0x03 }, { 0x0d, 0x77 }, { 0x0e, 0x7a }, { 0x0f, 0x51 },
    { 0x10, 0x58 }, { 0x60, 0x26 }, { 0x61, 0x15 }, { 0x63, 0x5a }, { 0x64, 0xd5 }, { 0x65, 0x57 }, { 0x67, 0x28 }, { 0x68, 0x35 },
    { 0x69, 0x98 }, { 0x70, 0x1c }, { 0x71, 0x9c }, { 0x72, 0x33 }, { 0x73, 0x40 }, { 0x74, 0x6c }, { 0x01, 0x78 }, { 0xff, 0x40 }
};
static const UCHAR g_AmpOff[][2] = { { 0x01, 0x00 } };

static VOID AmpOne(UCHAR Addr, BOOLEAN On)
{
    UCHAR list[ARRAYSIZE(g_AmpMusic)][2];
    ULONG done = 0, i, n;
    NTSTATUS status;

    if (On) {
        RtlCopyMemory(list, g_AmpMusic, sizeof(list));
        for (i = 0; Addr == AMP_TOP && i < ARRAYSIZE(list); i++) {
            if (list[i][0] == 0x07) {
                list[i][1] = 0x83;              /* the only difference in the profile for device 0 (aw87xxx_rcv_switch) */
            }
        }
        status = TaI2cList(Addr, (const UCHAR (*)[2])list, ARRAYSIZE(list), &done);
        if (!NT_SUCCESS(status)) {              /* half set up: leave it off */
            (VOID)TaI2cList(Addr, g_AmpOff, 1, &n);
        }
    } else {
        status = TaI2cList(Addr, g_AmpOff, ARRAYSIZE(g_AmpOff), &done);
    }
    LogPrint("amp %02x %s: %08x, %u writes\r\n", Addr, On ? "on" : "off", status, done);
}

static VOID AmpOn(BOOLEAN On)
{
    AmpOne(AMP_SPK, On);
    AmpOne(AMP_TOP, On);
}

/* ---------------- DSP stream ---------------- */

static VOID DspClose(VOID)
{
    ULONG port = AFE_PORT_RX1;

    if (g_AsmOpen) {
        (VOID)TaApr(SVC_ASM, ASM_PORT, ASM_PORT, ASM_CLOSE, NULL, 0, NULL, NULL, 0, 1000);
        g_AsmOpen = FALSE;
    }
    if (g_Copp >= 0) {
        (VOID)TaApr(SVC_ADM, AFE_PORT_RX1, (USHORT)g_Copp, ADM_CLOSE_V5, NULL, 0, NULL, NULL, 0, 1000);
        g_Copp = -1;
    }
    if (g_PortOn) {
        (VOID)TaApr(SVC_AFE, 0, 0, AFE_PORT_STOP, &port, 1, NULL, NULL, 0, 1000);
        g_PortOn = FALSE;
    }
}

/* struct asm_stream_cmd_open_shared_io, 16-bit PCM, no post processing */
static NTSTATUS AsmOpen(USHORT Asm, ULONG Opcode, PHYSICAL_ADDRESS PosPa, PHYSICAL_ADDRESS RingPa, ULONG RingBytes, ULONG Channels,
                        ULONG Rate)
{
    ULONG dw[25], k = 0, ring = (ULONG)RingPa.QuadPart, pos = (ULONG)PosPa.QuadPart;
    const ULONG pool = 3 | (1u << 16);          /* SHMEM8_4K pool, one region */

    dw[k++] = 1u << 29;                         /* low latency */
    dw[k++] = 0 | (16u << 16);                  /* device matrix, 16-bit topology */
    dw[k++] = 0x00010C68;                       /* NULL_POPP_TOPOLOGY */
    dw[k++] = 0x00010DDC;                       /* MULTI_CHANNEL_PCM_V3 */
    dw[k++] = pos;  dw[k++] = 1;  dw[k++] = pool;  dw[k++] = 0;      /* upper half 1 = SMMU stream id offset */
    dw[k++] = ring; dw[k++] = 1;  dw[k++] = RingBytes;  dw[k++] = pool;  dw[k++] = 0;
    dw[k++] = 0;                                /* no watermarks */
    dw[k++] = Channels | (16u << 16);
    dw[k++] = Rate;
    dw[k++] = 1 | (16u << 16);                  /* signed, 16-bit words */
    dw[k++] = Channels == 2 ? (1 | (2u << 8)) : 3;   /* FL FR, or FC */
    dw[k++] = 0;
    dw[k++] = pos;  dw[k++] = 1;  dw[k++] = PAGE_SIZE;
    dw[k++] = ring; dw[k++] = 1;  dw[k++] = (RingBytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    return TaApr(SVC_ASM, Asm, Asm, Opcode, dw, k, NULL, NULL, 0, 2000);
}

/* ADM device (copp) on the port and the route session -> device */
static NTSTATUS AdmOpen(USHORT Port, USHORT Asm, BOOLEAN Record, ULONG Channels, ULONG Rate, LONG *Copp)
{
    ULONG dw[7], op = 0, rsp[2] = { 0 };
    NTSTATUS status;

    dw[0] = 0x2000 | ((Record ? 2u : 1u) << 16);   /* low latency; 1 playback, 2 live record */
    dw[1] = 0x00010312;                         /* NULL_COPP_TOPOLOGY */
    dw[2] = Port | (0xFFFFu << 16);     /* endpoint 1, no endpoint 2 */
    dw[3] = 0xFFFF;                             /* no endpoint 3, uncompressed */
    dw[4] = Channels | (16u << 16);
    dw[5] = Rate;
    dw[6] = Channels == 2 ? (1 | (2u << 8)) : 3;
    status = TaApr(SVC_ADM, Port, Port, ADM_OPEN_V8, dw, 7, &op, rsp, 2, 2000);
    if (NT_SUCCESS(status) && (op != ADM_OPEN_V8_RSP || rsp[0] != 0)) {
        LogPrint("adm open: reply %08x status %u\r\n", op, rsp[0]);
        status = STATUS_UNSUCCESSFUL;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *Copp = (LONG)(rsp[1] & 0xFFFF);
    dw[0] = Record ? 1 : 0;                     /* audio TX / RX matrix */
    dw[1] = 1;                                  /* sessions */
    dw[2] = (Asm >> 8) | (1u << 16);       /* session id, one device */
    dw[3] = (ULONG)*Copp;
    return TaApr(SVC_ADM, 0, 0, ADM_MATRIX_MAP_V5, dw, 4, NULL, NULL, 0, 1000);
}

static NTSTATUS StreamPauseLocked(VOID);

static NTSTATUS StreamPrepare(WDFDEVICE Device, PVOID Owner, BOOLEAN Headphones, PHYSICAL_ADDRESS RingPa, ULONG RingBytes,
                              ULONG Channels, ULONG Rate)
{
    ULONG dw[4], port = AFE_PORT_RX1;
    PHYSICAL_ADDRESS lo, hi, bound;
    PCSTR step = "codec";
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Device);
    if (Rate != 48000 || (Channels != 1 && Channels != 2) || RingPa.HighPart != 0 || (RingPa.LowPart & (PAGE_SIZE - 1)) != 0) {
        return STATUS_NOT_SUPPORTED;
    }
    if (!g_CodecUp) {
        status = CodecBringUp();
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    if (g_PosVa == NULL) {
        lo.QuadPart = 0; hi.QuadPart = 0xEFFFFFFF; bound.QuadPart = 0;
        g_PosVa = MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, lo, hi, bound, MmNonCached);
        if (g_PosVa == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        g_PosPa = MmGetPhysicalAddress(g_PosVa);
    }
    if (g_Running) {
        (VOID)StreamPauseLocked();
    }
    RtlZeroMemory(g_PosVa, PAGE_SIZE);
    DspClose();
    g_Owner = Owner;
    g_TargetHph = Headphones;
    g_Channels = Channels;
    ConfigRxMacro(Headphones, Channels);
    dw[0] = 1; dw[1] = Rate; dw[2] = 16; dw[3] = Channels | ((Channels == 2 ? 3u : 1u) << 16);   /* 16-bit linear */
    step = "port config";
    status = AfeParam(AFE_PORT_RX1, 0x0001020C, 0x000102B8, dw, 4);
    if (NT_SUCCESS(status)) {
        step = "port start";
        status = TaApr(SVC_AFE, 0, 0, AFE_PORT_START, &port, 1, NULL, NULL, 0, 1000);
        g_PortOn = NT_SUCCESS(status);
    }
    if (NT_SUCCESS(status)) {
        step = "stream open";
        status = AsmOpen(ASM_PORT, ASM_OPEN_PULL_WRITE, g_PosPa, RingPa, RingBytes, Channels, Rate);
        g_AsmOpen = NT_SUCCESS(status);
    }
    if (NT_SUCCESS(status)) {
        step = "device open / routing";
        status = AdmOpen(AFE_PORT_RX1, ASM_PORT, FALSE, Channels, Rate, &g_Copp);
    }
    g_Stopped = FALSE;
    LogPrint("hw prepare %s: ring %llx + %x, %u ch: %08x at %s (copp %d)\r\n", Headphones ? "hph" : "spk",
             (ULONGLONG)RingPa.QuadPart, RingBytes, Channels, status, NT_SUCCESS(status) ? "end" : step, g_Copp);
    if (!NT_SUCCESS(status)) {
        DspClose();
        g_Owner = NULL;
    }
    return status;
}

static NTSTATUS StreamRun(WDFDEVICE Device, PVOID Owner)
{
    static const ULONG now[3] = { 0, 0, 0 };
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Device);
    if (g_Owner != Owner || !g_AsmOpen || g_Copp < 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    status = TaApr(SVC_ASM, ASM_PORT, ASM_PORT, ASM_RUN_V2, now, 3, NULL, NULL, 0, 1000);
    if (NT_SUCCESS(status)) {
        if (!g_PortsUp) {
            PortsAndPa();
            g_PortsUp = TRUE;
        }
        ConfigRxMacro(g_TargetHph, g_Channels);
        ApplyVolume();                                  /* before the output stage: never expose an old, louder level */
        if (g_TargetHph) {
            AmpOn(FALSE);
            TaWr(RX_MACRO + 0x400, 0x34);               /* INT0 + INT1 clocked but muted: data first */
            TaWr(RX_MACRO + 0x480, 0x34);
            HphPa(TRUE);
            TaWr(RX_MACRO + 0x400, 0x24);
            TaWr(RX_MACRO + 0x480, 0x24);
        } else {
            TaWr(RX_MACRO + 0x400, 0x34);               /* RX0 path clocked but muted: data for the EAR PA */
            EarPa(TRUE);
            AmpOn(TRUE);
            TaWr(RX_MACRO + 0x400, 0x24);
            TaWr(RX_MACRO + 0x518, 0x04);
            TaWr(RX_MACRO + 0x500, 0x24);               /* RX2 path on */
        }
        g_Running = TRUE;
        TaSleep(20);
        LogPrint("position after 20 ms (%s): frames %u index %u\r\n", g_TargetHph ? "hph" : "spk",
                 g_PosVa[0], g_PosVa[1]);
    }
    LogPrint("hw run %s: %08x\r\n", g_TargetHph ? "hph" : "spk", status);
    return status;
}

static NTSTATUS StreamPauseLocked(VOID)
{
    if (!g_Running) {
        return STATUS_SUCCESS;
    }
    g_Running = FALSE;
    if (g_TargetHph) {
        TaWr(RX_MACRO + 0x400, 0x34);
        TaWr(RX_MACRO + 0x480, 0x34);
        HphPa(FALSE);
        TaWr(RX_MACRO + 0x400, 0x04);
        TaWr(RX_MACRO + 0x480, 0x04);
    } else {
        AmpOn(FALSE);
        EarPa(FALSE);
        TaWr(RX_MACRO + 0x400, 0x04);
        TaWr(RX_MACRO + 0x500, 0x04);
    }
    (VOID)TaApr(SVC_ASM, ASM_PORT, ASM_PORT, ASM_PAUSE, NULL, 0, NULL, NULL, 0, 1000);
    g_Stopped = TRUE;
    LogPrint("hw pause %s, index %u\r\n", g_TargetHph ? "hph" : "spk", g_PosVa != NULL ? g_PosVa[1] : 0);
    return STATUS_SUCCESS;
}

NTSTATUS HwStreamPrepare(WDFDEVICE Device, PVOID Owner, BOOLEAN Headphones, PHYSICAL_ADDRESS RingPa, ULONG RingBytes,
                         ULONG Channels, ULONG Rate)
{
    NTSTATUS status;

    Lock();
    status = StreamPrepare(Device, Owner, Headphones, RingPa, RingBytes, Channels, Rate);
    Unlock();
    return status;
}

NTSTATUS HwStreamRun(WDFDEVICE Device, PVOID Owner)
{
    NTSTATUS status;

    Lock();
    status = StreamRun(Device, Owner);
    Unlock();
    return status;
}

NTSTATUS HwStreamPause(WDFDEVICE Device, PVOID Owner)
{
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Device);
    Lock();
    if (g_Owner == Owner) {
        status = StreamPauseLocked();
    }
    Unlock();
    return status;
}

VOID HwStreamRelease(WDFDEVICE Device, PVOID Owner)
{
    UNREFERENCED_PARAMETER(Device);
    Lock();
    if (g_Owner == Owner) {
        if (g_Running) {
            (VOID)StreamPauseLocked();
        }
        DspClose();
        g_Owner = NULL;
        LogPrint("hw release %s\r\n", g_TargetHph ? "hph" : "spk");
    }
    Unlock();
}

/* ---------------- microphone (built-in dual-mic AMIC1+AMIC3, or wired headset AMIC2) ---------------- */

static VOID MicPath(BOOLEAN Unmuted)                        /* decimator 0 (+ decimator 1 for dual-mic) at 48 kHz; bit 4 = mute */
{
    BOOLEAN mute = g_MicHeadset ? g_HsMicMute : g_MicMute;
    ULONG ctl = Unmuted && !mute ? 0x24 : 0x34;
    TaWr(TX_MACRO + 0x400, ctl);
    if (!g_MicHeadset) {
        TaWr(TX_MACRO + 0x480, ctl);
    }
}

VOID HwMicSetVolume(BOOLEAN Headset, LONG Level, BOOLEAN Mute)
{
    Lock();
    if (Headset) {
        g_HsMicDb = Level / 65536;
        g_HsMicMute = Mute;
    } else {
        g_MicDb = Level / 65536;
        g_MicMute = Mute;
    }
    if (g_MicCodecOn && Headset == g_MicHeadset) {
        ULONG vol = (ULONG)(Headset ? g_HsMicDb : g_MicDb) & 0xFF;
        TaWr(TX_MACRO + 0x40C, vol);
        if (!Headset) {
            TaWr(TX_MACRO + 0x48C, vol);
        }
        MicPath(g_MicRunning);
    }
    Unlock();
}

static VOID MicCodec(BOOLEAN On, BOOLEAN Headset)
{
    /* built-in dual-mic: AMIC1 (MICBIAS1 2.7 V, ADC1 30 dB) + AMIC3 (MICBIAS3 2.7 V, ADC2 MUX INP3, ADC2 30 dB)
       wired headset: AMIC2 (MICBIAS2 2.7 V, ADC2 MUX INP2, ADC2 30 dB) */
    static const ULONG onBuiltIn[][2] = { { 0x3023, 0x22 }, { 0x306B, 0xFA }, { 0x306C, 0x01 }, { 0x3022, 0x62 },
                                          { 0x3071, 0xFA }, { 0x3072, 0x01 }, { 0x3025, 0x62 }, { 0x3127, 0x80 },
                                          { 0x3457, 0x02 }, { 0x300F, 0x60 }, { 0x3011, 0x40 }, { 0x300E, 0xB4 },
                                          { 0x300F, 0x00 }, { 0x300F, 0x94 }, { 0x3010, 0xA0 } };
    static const ULONG onHeadset[][2] = { { 0x3022, 0x22 }, { 0x3025, 0x22 }, { 0x306E, 0xFA }, { 0x306F, 0x00 },
                                          { 0x3023, 0x62 }, { 0x3127, 0x00 }, { 0x3457, 0x02 }, { 0x300F, 0x60 },
                                          { 0x3011, 0x40 }, { 0x300E, 0xA0 }, { 0x300F, 0x00 }, { 0x300F, 0x94 },
                                          { 0x3010, 0xA0 } };
    static const ULONG off[][2] = { { 0x300E, 0x34 }, { 0x300F, 0x00 }, { 0x3010, 0x20 },
                                    { 0x3022, 0x22 }, { 0x3023, 0x22 }, { 0x3025, 0x22 } };
    ULONG bank, mo, so, i, vol;

    if (On) {
        g_MicCodecOn = TRUE;
        g_MicHeadset = Headset;
        g_DigClk |= 0xF0;
        g_AnaClk |= 0x18;
        SwrWr(VA_SWR, 1, 0x3409, g_DigClk);
        SwrWr(VA_SWR, 1, 0x3408, g_AnaClk);
        if (Headset) {
            for (i = 0; i < ARRAYSIZE(onHeadset); i++) {
                SwrWr(VA_SWR, 1, onHeadset[i][0], onHeadset[i][1]);
            }
        } else {
            for (i = 0; i < ARRAYSIZE(onBuiltIn); i++) {
                SwrWr(VA_SWR, 1, onBuiltIn[i][0], onBuiltIn[i][1]);
            }
        }
        /* program VA SoundWire in the inactive bank:
           built-in: port 1 / slv 0 (SWR_MIC0 = AMIC1) AND port 2 / slv 1 (SWR_MIC4 = AMIC3)
           headset:  port 2 / slv 1 (SWR_MIC4 = AMIC2) only */
        bank = (TaRd(VA_SWR + 0x104C) & 1u) ^ 1u;
        mo = 0x40 * bank;
        so = 0x10 * bank;
        if (Headset) {
            TaWr(VA_SWR + 0x1124 + mo, 0);
            SwrWr(VA_SWR, 1, 0x120 + so, 0);
        } else {
            TaWr(VA_SWR + 0x1124 + mo, 0x01000103); TaWr(VA_SWR + 0x1128 + mo, 0); TaWr(VA_SWR + 0x1134 + mo, 0);
            SwrWr(VA_SWR, 1, 0x122 + so, 3);
            SwrWr(VA_SWR, 1, 0x124 + so, 1);
            SwrWr(VA_SWR, 1, 0x125 + so, 0);
            SwrWr(VA_SWR, 1, 0x128 + so, 0);
            SwrWr(VA_SWR, 1, 0x120 + so, 1);
        }
        TaWr(VA_SWR + 0x1224 + mo, 0x01000203); TaWr(VA_SWR + 0x1228 + mo, 0); TaWr(VA_SWR + 0x1234 + mo, 0);
        SwrWr(VA_SWR, 1, 0x222 + so, 3);
        SwrWr(VA_SWR, 1, 0x224 + so, 2);
        SwrWr(VA_SWR, 1, 0x225 + so, 0);
        SwrWr(VA_SWR, 1, 0x228 + so, 0);
        SwrWr(VA_SWR, 1, 0x220 + so, 1);
        TaWr(VA_SWR + 0x101C + mo, 0x5000F);
        TaWr(VA_SWR + 0x300, (0x0Fu << 24) | (15u << 20) | (15u << 16) | (0x60u + so));
        TaSleep(5);
        TaWr(TX_MACRO + 0x104, 1);
        TaWr(TX_MACRO + 0x100, Headset ? 5 : 1);                    /* DEC0 <- SWR_MIC4 (5) or SWR_MIC0 (1) */
        if (!Headset) {
            TaWr(TX_MACRO + 0x10C, 1);
            TaWr(TX_MACRO + 0x108, 5);                              /* DEC1 <- SWR_MIC4 (5 = AMIC3) */
        } else {
            TaWr(TX_MACRO + 0x108, 0); TaWr(TX_MACRO + 0x10C, 0);
        }
        TaWr(TX_MACRO + 0x42C, 0x0A);
        TaWr(TX_MACRO + 0x400, 0x14);
        if (!Headset) {
            TaWr(TX_MACRO + 0x480, 0x14);
        }
        MicPath(FALSE);
        TaWr(TX_MACRO + 0x404, 0x30);                               /* high pass 75 Hz */
        TaWr(TX_MACRO + 0x418, 2); TaWr(TX_MACRO + 0x418, 1);       /* bit 0 must stay set, else the output is held at 0 */
        if (!Headset) {
            TaWr(TX_MACRO + 0x484, 0x30);
            TaWr(TX_MACRO + 0x498, 2); TaWr(TX_MACRO + 0x498, 1);
        }
        TaSleep(6);
        vol = (ULONG)(Headset ? g_HsMicDb : g_MicDb) & 0xFF;
        TaWr(TX_MACRO + 0x40C, vol);
        if (!Headset) {
            TaWr(TX_MACRO + 0x48C, vol);
        }
        return;
    }
    if (!g_MicCodecOn) {
        return;
    }
    g_MicCodecOn = FALSE;
    TaWr(TX_MACRO + 0x400, 0x04);
    TaWr(TX_MACRO + 0x480, 0x04);
    TaWr(TX_MACRO + 0x100, 0); TaWr(TX_MACRO + 0x104, 0);
    TaWr(TX_MACRO + 0x108, 0); TaWr(TX_MACRO + 0x10C, 0);
    bank = (TaRd(VA_SWR + 0x104C) & 1u) ^ 1u;
    mo = 0x40 * bank;
    so = 0x10 * bank;
    TaWr(VA_SWR + 0x1124 + mo, 0);
    TaWr(VA_SWR + 0x1224 + mo, 0);
    SwrWr(VA_SWR, 1, 0x120 + so, 0);
    SwrWr(VA_SWR, 1, 0x220 + so, 0);
    TaWr(VA_SWR + 0x101C + mo, 0x5000F);
    TaWr(VA_SWR + 0x300, (0x0Fu << 24) | (15u << 20) | (15u << 16) | (0x60u + so));
    TaSleep(5);
    for (i = 0; i < ARRAYSIZE(off); i++) {
        SwrWr(VA_SWR, 1, off[i][0], off[i][1]);
    }
    g_DigClk &= 0x0F;
    g_AnaClk &= 0x07;
    SwrWr(VA_SWR, 1, 0x3408, g_AnaClk);
    SwrWr(VA_SWR, 1, 0x3409, g_DigClk);
}

static VOID MicClose(VOID)
{
    ULONG port = AFE_PORT_TX3;

    g_MicRunning = FALSE;
    if (g_MicAsmOpen) {
        (VOID)TaApr(SVC_ASM, ASM_PORT_MIC, ASM_PORT_MIC, ASM_CLOSE, NULL, 0, NULL, NULL, 0, 1000);
        g_MicAsmOpen = FALSE;
    }
    if (g_MicCopp >= 0) {
        (VOID)TaApr(SVC_ADM, AFE_PORT_TX3, (USHORT)g_MicCopp, ADM_CLOSE_V5, NULL, 0, NULL, NULL, 0, 1000);
        g_MicCopp = -1;
    }
    if (g_MicPortOn) {
        (VOID)TaApr(SVC_AFE, 0, 0, AFE_PORT_STOP, &port, 1, NULL, NULL, 0, 1000);
        g_MicPortOn = FALSE;
    }
    MicCodec(FALSE, FALSE);
}

NTSTATUS HwMicPrepare(PVOID Owner, BOOLEAN Headset, PHYSICAL_ADDRESS RingPa, ULONG RingBytes)
{
    ULONG dw[4], port = AFE_PORT_TX3;
    PHYSICAL_ADDRESS lo, hi, bound;
    PCSTR step = "codec";
    NTSTATUS status = STATUS_SUCCESS;

    Lock();
    if (!g_CodecUp) {
        status = CodecBringUp();
    }
    if (NT_SUCCESS(status) && g_MicPosVa == NULL) {
        lo.QuadPart = 0; hi.QuadPart = 0xEFFFFFFF; bound.QuadPart = 0;
        g_MicPosVa = MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, lo, hi, bound, MmNonCached);
        if (g_MicPosVa == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            g_MicPosPa = MmGetPhysicalAddress(g_MicPosVa);
        }
    }
    if (NT_SUCCESS(status)) {
        ULONG ch = Headset ? 1u : 2u;
        MicClose();
        g_MicOwner = Owner;
        RtlZeroMemory(g_MicPosVa, PAGE_SIZE);
        MicCodec(TRUE, Headset);
        step = "port config";
        dw[0] = ch; dw[1] = 48000; dw[2] = 16; dw[3] = (ch == 2 ? 3u : 1u) | (1u << 16);   /* DEC0 (+ DEC1 for dual-mic) */
        status = AfeParam(AFE_PORT_TX3, 0x0001020C, 0x000102B8, dw, 4);
    }
    if (NT_SUCCESS(status)) {
        step = "port start";
        status = TaApr(SVC_AFE, 0, 0, AFE_PORT_START, &port, 1, NULL, NULL, 0, 1000);
        g_MicPortOn = NT_SUCCESS(status);
    }
    if (NT_SUCCESS(status)) {
        ULONG ch = Headset ? 1u : 2u;
        step = "stream open";
        status = AsmOpen(ASM_PORT_MIC, ASM_OPEN_PUSH_READ, g_MicPosPa, RingPa, RingBytes, ch, 48000);
        g_MicAsmOpen = NT_SUCCESS(status);
    }
    if (NT_SUCCESS(status)) {
        ULONG ch = Headset ? 1u : 2u;
        step = "device open / routing";
        status = AdmOpen(AFE_PORT_TX3, ASM_PORT_MIC, TRUE, ch, 48000, &g_MicCopp);
    }
    LogPrint("%s prepare: ring %llx + %x: %08x at %s\r\n", Headset ? "hsmic" : "mic",
             (ULONGLONG)RingPa.QuadPart, RingBytes, status, NT_SUCCESS(status) ? "end" : step);
    if (!NT_SUCCESS(status)) {
        MicClose();
        g_MicOwner = NULL;
    }
    Unlock();
    return status;
}

NTSTATUS HwMicRun(PVOID Owner)
{
    static const ULONG now[3] = { 0, 0, 0 };
    NTSTATUS status = STATUS_DEVICE_NOT_READY;

    Lock();
    if (g_MicOwner == Owner && g_MicAsmOpen && g_MicCopp >= 0) {
        status = TaApr(SVC_ASM, ASM_PORT_MIC, ASM_PORT_MIC, ASM_RUN_V2, now, 3, NULL, NULL, 0, 1000);
        if (NT_SUCCESS(status)) {
            TaSleep(60);                        /* the filter settles while muted, else recordings start with a thump */
            g_MicRunning = TRUE;
            MicPath(TRUE);
        }
    }
    LogPrint("%s hw run: %08x, gain %d dB%s\r\n", g_MicHeadset ? "hsmic" : "mic", status,
             g_MicHeadset ? g_HsMicDb : g_MicDb, (g_MicHeadset ? g_HsMicMute : g_MicMute) ? " (muted)" : "");
    Unlock();
    return status;
}

VOID HwMicPause(PVOID Owner)
{
    Lock();
    if (g_MicOwner == Owner && g_MicRunning) {
        g_MicRunning = FALSE;
        MicPath(FALSE);
        (VOID)TaApr(SVC_ASM, ASM_PORT_MIC, ASM_PORT_MIC, ASM_PAUSE, NULL, 0, NULL, NULL, 0, 1000);
    }
    Unlock();
}

VOID HwMicRelease(PVOID Owner)
{
    Lock();
    if (g_MicOwner == Owner) {
        MicClose();
        g_MicOwner = NULL;
        LogPrint("%s off\r\n", g_MicHeadset ? "hsmic" : "mic");
    }
    Unlock();
}

BOOLEAN HwMicPosition(PVOID Owner, ULONG *ByteIndex)
{
    if (!g_MicRunning || g_MicOwner != Owner || g_MicPosVa == NULL) {
        *ByteIndex = 0;
        return FALSE;
    }
    *ByteIndex = ((volatile ULONG *)g_MicPosVa)[1];
    return TRUE;
}

BOOLEAN HwReadPosition(PVOID Owner, ULONG *ByteIndex)
{
    if (!g_Running || g_Owner != Owner || g_PosVa == NULL) {
        *ByteIndex = 0;
        return FALSE;
    }
    *ByteIndex = ((volatile ULONG *)g_PosVa)[1];     /* {frame_counter, index, ts lo, ts hi} */
    return TRUE;
}

VOID HwSetVolume(WDFDEVICE Device, BOOLEAN Headphones, LONG Level, BOOLEAN Mute)
{
    UNREFERENCED_PARAMETER(Device);
    Lock();
    if (Headphones) {
        g_HphDb = Level / 65536;
        g_HphMute = Mute;
    } else {
        g_VolDb = Level / 65536;
        g_Mute = Mute;
    }
    if (Headphones == g_TargetHph) {
        ApplyVolume();
    }
    Unlock();
    LogPrint("%s volume %d dB%s\r\n", Headphones ? "hph" : "spk", Level / 65536, Mute ? " (muted)" : "");
}

/* ---------------- MBHC 3.5 mm jack plug detection ---------------- */

static KSTART_ROUTINE JackThread;
static VOID JackThread(PVOID Context)
{
    WDFDEVICE device = (WDFDEVICE)Context;
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(device);
    LARGE_INTEGER delay;
    BOOLEAN first = TRUE, lastSample = FALSE;
    ULONG sameCount = 0;

    delay.QuadPart = -1000LL * 10000LL;         /* give ADSP/Audiosrv a moment on startup */
    while (KeWaitForSingleObject(&g_JackStop, Executive, KernelMode, FALSE, &delay) == STATUS_TIMEOUT) {
        if (!g_CodecUp) {
            Lock();
            if (!g_CodecUp && TaAdspReady()) {
                (VOID)CodecBringUp();
            }
            Unlock();
            delay.QuadPart = g_CodecUp ? (-200LL * 10000LL) : (-500LL * 10000LL);
            continue;
        }
        {
            UCHAR val = 0x10;
            BOOLEAN ok;

            Lock();
            ok = SwrRd(VA_SWR, 1, 0x3019, &val);    /* WCD937X_ANA_MBHC_RESULT_3, bit 4 = SWCH_LEVEL_REMOVE */
            Unlock();
            if (ok) {
                BOOLEAN plugged = ((val & 0x10) == 0);
                if (first) {
                    first = FALSE;
                    lastSample = plugged;
                    sameCount = 2;
                } else if (plugged == lastSample) {
                    if (sameCount < 2) {
                        sameCount++;
                    }
                } else {
                    lastSample = plugged;
                    sameCount = 1;
                }
                if (sameCount >= 2 && plugged != ctx->HphConnected) {
                    ctx->HphConnected = plugged;
                    LogPrint("jack: headphones %s (3019=%02x)\r\n", plugged ? "plugged" : "unplugged", val);
                    if (ctx->HphJack != NULL) {
                        AcxJackChangeStateNotification(ctx->HphJack);
                    }
                    if (ctx->HsMicJack != NULL) {
                        AcxJackChangeStateNotification(ctx->HsMicJack);
                    }
                }
            }
        }
        delay.QuadPart = -250LL * 10000LL;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID HwJackStart(WDFDEVICE Device)
{
    HANDLE h = NULL;
    NTSTATUS status;

    if (g_JackThread != NULL) {
        return;
    }
    KeClearEvent(&g_JackStop);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, JackThread, Device);
    if (NT_SUCCESS(status)) {
        status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &g_JackThread, NULL);
        ZwClose(h);
        if (!NT_SUCCESS(status)) {
            g_JackThread = NULL;
        }
    }
    LogPrint("jack poller start: %08x\r\n", status);
}

VOID HwJackStop(VOID)
{
    if (g_JackThread != NULL) {
        KeSetEvent(&g_JackStop, 0, FALSE);
        KeWaitForSingleObject(g_JackThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_JackThread);
        g_JackThread = NULL;
        LogPrint("jack poller stopped\r\n");
    }
}
