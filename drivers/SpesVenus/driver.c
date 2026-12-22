/*
 * SpesVenus: Qualcomm Venus VPU (AR50_LITE / HFI v4) hardware video decoder driver
 * for Redmi Note 11 (spes, SM6225 / khaje).
 *
 * v0.1 (Milestone 1): GPLL11 + Venus GDSCs/GCC clocks, apps_smmu pass-through CBs for
 * venus_ns SIDs 0x860 & 0x880, TrustZone PAS 9 firmware load (venus.mdt/b* -> 0x51400000),
 * SCM_MP_VIDEO_VAR + SET_REMOTE_STATE, AR50_LITE HFI queue init, SYS_INIT + IMAGE_VERSION + PING.
 */
#include "venus.h"

#define SPES_VENUS_VERSION      "v0.7"
#define VENUS_LOG_PATH          SPES_LOG_PATH(L"SpesVenus.log")

/* Hardware bases from spes.dts */
#define GCC_PA                  0x01400000ULL
#define GCC_SIZE                0x1F0000u
#define VENUS_PA                0x05A00000ULL
#define VENUS_SIZE              0x200000u
#define APPS_SMMU_PA            0x0C600000ULL
#define APPS_SMMU_SIZE          0x80000u

#define VENUS_FW_PA             0x51400000ULL
#define VENUS_FW_SIZE           0x500000u
#define VENUS_PAS_ID            9u
#define VENUS_SID_0             0x860u
#define VENUS_SID_1             0x880u

/* Non-secure DMA pool window defined in venus.h */

/* GCC registers from gcc-khaje.c */
#define GCC_GPLL11_OFF          0x0B000u
#define GCC_APCS_GPLL_VOTE      0x79000u        /* BIT(11) = GPLL11 */
#define GCC_APCS_CBCR_VOTE      0x79004u        /* BIT(25) qmip_video_vcodec_ahb, BIT(28) throttle */
#define GCC_VIDEO_RCG_CMD       0x58060u        /* gcc_video_venus_clk_src */
#define GCC_VIDEO_RCG_CFG       0x58064u
#define GCC_VENUS_GDSC          0x5807Cu        /* gcc_venus_gdsc */
#define GCC_VCODEC0_GDSC        0x58098u        /* gcc_vcodec0_gdsc */

#define GCC_VIDEO_AHB_CBCR      0x17004u
#define GCC_QMIP_VIDEO_HALT     0x17010u
#define GCC_VIDEO_AXI0_CBCR     0x1701Cu
#define GCC_VIDEO_XO_CBCR       0x17024u
#define GCC_VIDEO_THROT_HALT    0x17068u
#define GCC_VENUS_CTL_CBCR      0x5808Cu
#define GCC_VCODEC0_SYS_CBCR    0x580A4u
#define GCC_VENUS_CTL_AXI_CBCR  0x6E004u
#define GCC_VCODEC0_AXI_CBCR    0x6E008u
#define GCC_VENUS_AHB_CBCR      0x6E010u

/* AR50_LITE Venus register offsets (relative to VENUS_PA 0x5A00000) */
#define CPU_CS_BASE             0xA0000u
#define CPU_CS_A2HSOFTINTCLR    (CPU_CS_BASE + 0x01Cu)
#define CPU_CS_VCICMD           (CPU_CS_BASE + 0x020u)
#define CPU_CS_VIDC_CTRL_INIT   (CPU_CS_BASE + 0x048u)
#define CPU_CS_SCIACMDARG0      (CPU_CS_BASE + 0x04Cu)
#define CPU_CS_SCIACMDARG1      (CPU_CS_BASE + 0x050u)
#define CPU_CS_SCIACMDARG2      (CPU_CS_BASE + 0x054u)
#define CPU_CS_SFR_ADDR         (CPU_CS_BASE + 0x05Cu)
#define CPU_CS_UC_REGION_ADDR   (CPU_CS_BASE + 0x064u)
#define CPU_CS_UC_REGION_SIZE   (CPU_CS_BASE + 0x068u)
#define CPU_CS_H2XSOFTINTEN     (CPU_CS_BASE + 0x148u)
#define CPU_IC_SOFTINT          (CPU_CS_BASE + 0x150u)

#define WRAPPER_BASE            0xB0000u
#define WRAPPER_HW_VERSION      (WRAPPER_BASE + 0x000u)
#define WRAPPER_INTR_STATUS     (WRAPPER_BASE + 0x00Cu)
#define WRAPPER_INTR_MASK       (WRAPPER_BASE + 0x010u)

/* TrustZone SMCCC definitions */
#define SCM_FN(svc, cmd)        (0x42000000u | ((ULONG)(svc) << 8) | (ULONG)(cmd))
#define SCM_SVC_BOOT            0x01u
#define SCM_BOOT_SET_REM_STATE  0x0Au
#define SCM_SVC_PIL             0x02u
#define PIL_INIT_IMAGE          0x01u
#define PIL_MEM_SETUP           0x02u
#define PIL_AUTH_RESET          0x05u
#define PIL_SHUTDOWN            0x06u
#define SCM_SVC_MP              0x0Cu
#define SCM_MP_VIDEO_VAR        0x08u
#define SCM_ARG_RW              2u

/* HFI queue layout */
#define IFACEQ_NUM              3u
#define IFACEQ_DFLT_QHDR        0x01010000u
#define IFACEQ_QUEUE_SIZE       (1024u * 50u * 16u)     /* 819200 B = 0xC8000 per queue */
#define HFI_SHARED_MEM_SIZE     0x300000u               /* 3 MiB contiguous block */
#define HFI_SFR_OFFSET          0x260000u
#define HFI_SFR_SIZE            0x1000u

typedef struct _ARM_SMC_ARGS {
    ULONG_PTR Arg0, Arg1, Arg2, Arg3, Arg4, Arg5, Arg6, Arg7;
} ARM_SMC_ARGS;

VOID SpesArmCallSmc(ARM_SMC_ARGS *Args);

#pragma pack(push, 1)
typedef struct _HFI_QTABLE_HDR {
    ULONG Version;
    ULONG Size;
    ULONG Qhdr0Offset;
    ULONG QhdrSize;
    ULONG NumQ;
    ULONG NumActiveQ;
} HFI_QTABLE_HDR;

typedef struct _HFI_QHDR {
    ULONG Status;
    ULONG StartAddr;
    ULONG Type;
    ULONG QSize;
    ULONG PktSize;
    ULONG PktDropCnt;
    ULONG RxWm;
    ULONG TxWm;
    ULONG RxReq;
    ULONG TxReq;
    ULONG RxIrqStatus;
    ULONG TxIrqStatus;
    ULONG ReadIdx;
    ULONG WriteIdx;
} HFI_QHDR;
#pragma pack(pop)

/* ---------------- Global state ---------------- */

static HANDLE          g_LogFile;
static volatile UCHAR *g_Gcc;
static volatile UCHAR *g_Venus;
static PUCHAR          g_HfiMem;
static ULONGLONG       g_HfiPa;
BOOLEAN                g_Ready;
ULONG                  g_HwVersion;
ULONG                  g_DecCodecs;
ULONG                  g_EncCodecs;
CHAR                   g_FwVersion[128];
static PKTHREAD        g_InitThread;

/* ---------------- Logging ---------------- */

static VOID LogOpen(VOID)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    SpesEnsureLogDir();
    RtlInitUnicodeString(&path, VENUS_LOG_PATH);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    ZwCreateFile(&g_LogFile, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                 FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
}

static VOID LogClose(VOID)
{
    if (g_LogFile != NULL) {
        ZwClose(g_LogFile);
        g_LogFile = NULL;
    }
}

VOID VLog(PCSTR Fmt, ...)
{
    CHAR buf[384];
    va_list ap;
    IO_STATUS_BLOCK iosb;
    size_t len = 0;

    if (g_LogFile == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    va_start(ap, Fmt);
    RtlStringCbVPrintfA(buf, sizeof(buf), Fmt, ap);
    va_end(ap);
    if (NT_SUCCESS(RtlStringCbLengthA(buf, sizeof(buf), &len)) && len > 0) {
        ZwWriteFile(g_LogFile, NULL, NULL, NULL, &iosb, buf, (ULONG)len, NULL, NULL);
    }
}

/* ---------------- MMIO & delay helpers ---------------- */

static __inline ULONG Rd(volatile UCHAR *Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __inline VOID Wr(volatile UCHAR *Base, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

VOID DelayMs(ULONG Ms)
{
    LARGE_INTEGER dt;
    dt.QuadPart = -(LONGLONG)Ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &dt);
}

/* ---------------- TrustZone SCM helpers ---------------- */

static ULONG_PTR Scm3(ULONG Fn, ULONG_PTR ArgInfo, ULONG_PTR A, ULONG_PTR B, ULONG_PTR C, ULONG_PTR *Res1)
{
    ARM_SMC_ARGS args;
    ULONG n;

    RtlZeroMemory(&args, sizeof(args));
    args.Arg0 = Fn;
    args.Arg1 = ArgInfo;
    args.Arg2 = A;
    args.Arg3 = B;
    args.Arg4 = C;
    SpesArmCallSmc(&args);
    for (n = 0; args.Arg0 == 1 && n < 100000; n++) {
        ULONG_PTR a6 = args.Arg6;
        RtlZeroMemory(&args, sizeof(args));
        args.Arg0 = 1;
        args.Arg1 = ArgInfo;
        args.Arg2 = A;
        args.Arg3 = B;
        args.Arg4 = C;
        args.Arg6 = a6;
        SpesArmCallSmc(&args);
    }
    if (Res1 != NULL) {
        *Res1 = args.Arg1;
    }
    return args.Arg0;
}

static ULONG_PTR Scm4(ULONG Fn, ULONG_PTR ArgInfo, ULONG_PTR A, ULONG_PTR B, ULONG_PTR C, ULONG_PTR D, ULONG_PTR *Res1)
{
    ARM_SMC_ARGS args;
    ULONG n;

    /* QCOM SMCCC has 4 register args (x2..x5 = args[0..3]); ext buffer is only for >4 args */
    RtlZeroMemory(&args, sizeof(args));
    args.Arg0 = Fn;
    args.Arg1 = ArgInfo;
    args.Arg2 = A;
    args.Arg3 = B;
    args.Arg4 = C;
    args.Arg5 = D;
    SpesArmCallSmc(&args);
    for (n = 0; args.Arg0 == 1 && n < 100000; n++) {
        ULONG_PTR a6 = args.Arg6;
        RtlZeroMemory(&args, sizeof(args));
        args.Arg0 = 1;
        args.Arg1 = ArgInfo;
        args.Arg2 = A;
        args.Arg3 = B;
        args.Arg4 = C;
        args.Arg5 = D;
        args.Arg6 = a6;
        SpesArmCallSmc(&args);
    }
    if (Res1 != NULL) {
        *Res1 = args.Arg1;
    }
    return args.Arg0;
}

/* ---------------- Clocks & GDSCs ---------------- */

static BOOLEAN EnableGpll11(VOID)
{
    ULONG mode, i;
    ULONG b = GCC_GPLL11_OFF;

    mode = Rd(g_Gcc, b + 0x00);
    VLog("GPLL11 initial: mode=%08x l=%08x alpha=%08x opmode=%08x vote=%08x\r\n",
         mode, Rd(g_Gcc, b + 0x04), Rd(g_Gcc, b + 0x40), Rd(g_Gcc, b + 0x38), Rd(g_Gcc, GCC_APCS_GPLL_VOTE));

    /* Configure Lucid Alpha PLL for 600 MHz (L=0x1F, alpha=0x4000) if not already locked */
    if ((mode & (1u << 31)) == 0) {
        Wr(g_Gcc, b + 0x04, 0x1Fu);          /* L_VAL */
        Wr(g_Gcc, b + 0x08, 0x44u);          /* CAL_L_VAL */
        Wr(g_Gcc, b + 0x40, 0x4000u);        /* ALPHA_VAL */
        Wr(g_Gcc, b + 0x18, 0x20485699u);    /* CONFIG_CTL */
        Wr(g_Gcc, b + 0x1C, 0x00002261u);    /* CONFIG_CTL_U */
        Wr(g_Gcc, b + 0x20, 0x329A299Cu);    /* CONFIG_CTL_U1 */
        Wr(g_Gcc, b + 0x0C, 0x00000001u);    /* USER_CTL (OUT_MAIN) */
        Wr(g_Gcc, b + 0x10, 0x00000805u);    /* USER_CTL_U */
        Wr(g_Gcc, b + 0x14, 0x00000000u);    /* USER_CTL_U1 */
        KeMemoryBarrier();
    }

    if ((mode & (1u << 20)) != 0) {
        /* FSM vote mode */
        Wr(g_Gcc, GCC_APCS_GPLL_VOTE, Rd(g_Gcc, GCC_APCS_GPLL_VOTE) | (1u << 11));
        for (i = 0; i < 200; i++) {
            mode = Rd(g_Gcc, b + 0x00);
            if ((mode & (1u << 31)) != 0) {
                break;
            }
            KeStallExecutionProcessor(50);
        }
    } else {
        /* Direct Lucid enable: RUN opmode + OUTCTRL + BYPASSNL + RESET_N */
        Wr(g_Gcc, b + 0x38, 1u);             /* OPMODE = RUN */
        Wr(g_Gcc, b + 0x00, mode | 0x6u);    /* BYPASSNL | RESET_N */
        for (i = 0; i < 200; i++) {
            mode = Rd(g_Gcc, b + 0x00);
            if ((mode & (1u << 31)) != 0) {
                break;
            }
            KeStallExecutionProcessor(50);
        }
        Wr(g_Gcc, b + 0x00, Rd(g_Gcc, b + 0x00) | 1u); /* OUTCTRL */
    }

    mode = Rd(g_Gcc, b + 0x00);
    VLog("GPLL11 after: mode=%08x vote=%08x (locked=%u)\r\n",
         mode, Rd(g_Gcc, GCC_APCS_GPLL_VOTE), (mode >> 31) & 1);
    return (mode & (1u << 31)) != 0;
}

static VOID BranchOn(ULONG Off, PCSTR Name)
{
    ULONG i, v;
    v = Rd(g_Gcc, Off);
    Wr(g_Gcc, Off, v | 1u);
    for (i = 0; i < 500; i++) {
        v = Rd(g_Gcc, Off);
        if ((v & 0x80000000u) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    VLog("  clk %-24s (%05x): %08x (%s)\r\n", Name, Off, v, (v & 0x80000000u) ? "OFF" : "ON");
}

static VOID VotedBranchOn(ULONG VoteOff, ULONG Bit, ULONG HaltOff, PCSTR Name)
{
    ULONG i, v;
    Wr(g_Gcc, VoteOff, Rd(g_Gcc, VoteOff) | (1u << Bit));
    for (i = 0; i < 500; i++) {
        v = Rd(g_Gcc, HaltOff);
        if ((v & 0x80000000u) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    VLog("  vclk %-23s (%05x): %08x (%s)\r\n", Name, HaltOff, v, (v & 0x80000000u) ? "OFF" : "ON");
}

static VOID GdscOff(ULONG Off, PCSTR Name)
{
    ULONG i, v;
    v = Rd(g_Gcc, Off);
    Wr(g_Gcc, Off, v | 1u);         /* set SW_COLLAPSE */
    for (i = 0; i < 1000; i++) {
        v = Rd(g_Gcc, Off);
        if ((v & 0x80000000u) == 0) {
            break;
        }
        KeStallExecutionProcessor(20);
    }
    VLog("  gdsc off %-19s (%05x): %08x\r\n", Name, Off, v);
}

static VOID GdscOn(ULONG Off, PCSTR Name)
{
    ULONG i, v;
    v = Rd(g_Gcc, Off);
    Wr(g_Gcc, Off, v & ~1u);        /* clear SW_COLLAPSE */
    for (i = 0; i < 1000; i++) {
        v = Rd(g_Gcc, Off);
        if ((v & 0x80000000u) != 0) {
            break;
        }
        KeStallExecutionProcessor(20);
    }
    VLog("  gdsc %-23s (%05x): %08x (%s)\r\n", Name, Off, v, (v & 0x80000000u) ? "PWR_ON" : "OFF");
}

static BOOLEAN EnableVenusClocks(VOID)
{
    ULONG i, cmd;

    VLog("--- enabling Venus clocks & GDSCs ---\r\n");
    EnableGpll11();

    /* Configure gcc_video_venus_clk_src: src=1 (GPLL11_OUT_MAIN 600 MHz), hid_div=4 (div 2.5 -> 240 MHz) */
    Wr(g_Gcc, GCC_VIDEO_RCG_CFG, (1u << 8) | 4u);
    KeMemoryBarrier();
    Wr(g_Gcc, GCC_VIDEO_RCG_CMD, 1u);   /* UPDATE */
    for (i = 0; i < 500; i++) {
        cmd = Rd(g_Gcc, GCC_VIDEO_RCG_CMD);
        if ((cmd & 1u) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    VLog("  rcg gcc_video_venus_clk_src: cmd=%08x cfg=%08x\r\n", cmd, Rd(g_Gcc, GCC_VIDEO_RCG_CFG));

    /* Power-cycle domains so Venus starts completely cold on driver reload */
    GdscOff(GCC_VCODEC0_GDSC, "gcc_vcodec0_gdsc");
    GdscOff(GCC_VENUS_GDSC, "gcc_venus_gdsc");
    DelayMs(5);
    GdscOn(GCC_VENUS_GDSC, "gcc_venus_gdsc");
    GdscOn(GCC_VCODEC0_GDSC, "gcc_vcodec0_gdsc");

    /* Clocks */
    BranchOn(GCC_VIDEO_XO_CBCR, "gcc_video_xo");
    BranchOn(GCC_VIDEO_AHB_CBCR, "gcc_video_ahb");
    BranchOn(GCC_VIDEO_AXI0_CBCR, "gcc_video_axi0");
    VotedBranchOn(GCC_APCS_CBCR_VOTE, 25, GCC_QMIP_VIDEO_HALT, "gcc_qmip_vcodec_ahb");
    VotedBranchOn(GCC_APCS_CBCR_VOTE, 28, GCC_VIDEO_THROT_HALT, "gcc_video_throttle");
    BranchOn(GCC_VENUS_AHB_CBCR, "gcc_venus_ahb");
    BranchOn(GCC_VENUS_CTL_AXI_CBCR, "gcc_venus_ctl_axi");
    BranchOn(GCC_VCODEC0_AXI_CBCR, "gcc_vcodec0_axi");
    BranchOn(GCC_VENUS_CTL_CBCR, "gcc_video_venus_ctl");
    BranchOn(GCC_VCODEC0_SYS_CBCR, "gcc_video_vcodec0_sys");
    return TRUE;
}

/* ---------------- apps_smmu pass-through identity CB (same pattern as SpesModem) ---------------- */

static BOOLEAN SidMatchOf(ULONG Smr, ULONG Sid, ULONG Mask)
{
    ULONG id = Smr & 0xFFFFu;
    ULONG mask = (Smr >> 16) & 0x7FFFu;
    return (((id ^ Sid) & ~(mask | Mask) & 0x7FFFu) == 0);
}

static BOOLEAN SmmuIdentityMap(ULONG Sid, ULONG Mask, PCSTR Name)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *s, *gr1, *cbp;
    ULONG id0, id1, nsmr, ncb, npage, psize, i, slot = MAXULONG, cb = MAXULONG, smr, s2cr, n;
    ULONGLONG used = 0;

    pa.QuadPart = (LONGLONG)APPS_SMMU_PA;
    s = (volatile UCHAR *)MmMapIoSpaceEx(pa, APPS_SMMU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (s == NULL) {
        VLog("  smmu: map failed\r\n");
        return FALSE;
    }

    id0   = Rd(s, 0x20);
    id1   = Rd(s, 0x24);
    nsmr  = id0 & 0xFFu;
    ncb   = id1 & 0xFFu;
    psize = (id1 & (1u << 31)) ? 0x10000u : 0x1000u;
    npage = 1u << (((id1 >> 28) & 7u) + 1u);
    gr1   = s + psize;

    for (i = 0; i < nsmr && i < 128; i++) {
        smr  = Rd(s, 0x800 + 4 * i);
        s2cr = Rd(s, 0xC00 + 4 * i);
        if ((smr >> 31) != 0 && SidMatchOf(smr, Sid, Mask)) {
            slot = i;
            if (((s2cr >> 16) & 3u) == 0) {
                cb = s2cr & 0x3Fu;
            }
        } else if ((smr >> 31) == 0 && slot == MAXULONG) {
            slot = i;
        }
        if ((smr >> 31) != 0 && ((s2cr >> 16) & 3u) == 0) {
            used |= (1ULL << (s2cr & 0x3Fu));
        }
    }
    if (cb == MAXULONG) {
        for (i = 4; i < ncb && i < 64; i++) {
            if ((used & (1ULL << i)) == 0) {
                cb = i;
                break;
            }
        }
    }
    if (slot == MAXULONG || cb == MAXULONG || (SIZE_T)(npage + cb + 1) * psize > APPS_SMMU_SIZE) {
        VLog("  smmu: %s no free SMR/CB (slot=%u cb=%u)\r\n", Name, slot, cb);
        MmUnmapIoSpace((PVOID)s, APPS_SMMU_SIZE);
        return FALSE;
    }

    cbp = s + (SIZE_T)npage * psize + (SIZE_T)cb * psize;
    Wr(cbp, 0x58, 0xFFFFFFFFu);     /* FSR clear */
    Wr(cbp, 0x20, 0);               /* TTBR0 lo */
    Wr(cbp, 0x24, 0);               /* TTBR0 hi */
    Wr(cbp, 0x30, 0);               /* TCR */
    Wr(cbp, 0x10, 0);               /* TCR2 */
    Wr(cbp, 0x38, 0);               /* MAIR0 */
    Wr(cbp, 0x3C, 0);               /* MAIR1 */
    Wr(gr1, 0x800 + 4 * cb, 1u);    /* CBA2R: VA64 */
    Wr(gr1, 0x000 + 4 * cb, 0x0001F000u); /* CBAR: S1_TRANS_S2_FAULT, WB */
    KeMemoryBarrier();
    Wr(cbp, 0x00, 0x000000E0u);     /* SCTLR: M=0 pass-through */
    KeMemoryBarrier();

    Wr(s, 0xC00 + 4 * slot, cb);    /* S2CR: type 0 translate -> CB */
    Wr(s, 0x800 + 4 * slot, (1u << 31) | (Mask << 16) | Sid);
    KeMemoryBarrier();
    Wr(s, 0x70, 0);                 /* sTLBGSYNC */
    for (n = 0; n < 100000 && (Rd(s, 0x74) & 1u) != 0; n++) {
        KeStallExecutionProcessor(1);
    }

    smr  = Rd(s, 0x800 + 4 * slot);
    s2cr = Rd(s, 0xC00 + 4 * slot);
    VLog("  smmu: %s sid=0x%x CB%u SMR%u -> SMR=%08x S2CR=%08x SCTLR=%08x GFSR=%08x\r\n",
         Name, Sid, cb, slot, smr, s2cr, Rd(cbp, 0x00), Rd(s, 0x48));
    MmUnmapIoSpace((PVOID)s, APPS_SMMU_SIZE);
    return ((smr >> 31) != 0 && ((s2cr >> 16) & 3u) == 0);
}

/* ---------------- File loader + PAS 9 Venus firmware load ---------------- */

static PUCHAR ReadWholeFile(PCWSTR Path, PULONG Size)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION info;
    HANDLE h;
    PUCHAR buf = NULL;

    *Size = 0;
    RtlInitUnicodeString(&name, Path);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                 FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                                 NULL, 0))) {
        return NULL;
    }
    if (NT_SUCCESS(ZwQueryInformationFile(h, &iosb, &info, sizeof(info), FileStandardInformation)) &&
        info.EndOfFile.QuadPart > 0 && info.EndOfFile.QuadPart <= 0x400000) {
        *Size = info.EndOfFile.LowPart;
        buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, *Size, SPES_VENUS_TAG);
        if (buf != NULL && !NT_SUCCESS(ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, *Size, NULL, NULL))) {
            ExFreePoolWithTag(buf, SPES_VENUS_TAG);
            buf = NULL;
        }
    }
    ZwClose(h);
    return buf;
}

static BOOLEAN LoadVenusFirmware(VOID)
{
    PUCHAR mdt = NULL, meta = NULL;
    ULONG mdtSize = 0, phoff, phnum, i, minAddr = MAXULONG, maxAddr = 0, loaded = 0;
    PHYSICAL_ADDRESS lo, hi, bound, pa;
    volatile UCHAR *dst = NULL;
    ULONG_PTR st, res = 0;
    BOOLEAN ok = FALSE;

    VLog("--- loading Venus firmware (PAS %u -> %llx+%x) ---\r\n", VENUS_PAS_ID, VENUS_FW_PA, VENUS_FW_SIZE);
    mdt = ReadWholeFile(SPES_FW_ROOT L"\\image\\venus.mdt", &mdtSize);
    if (mdt == NULL || mdtSize < 52) {
        VLog("  venus.mdt missing or unreadable\r\n");
        goto out;
    }

    phoff = *(ULONG *)(mdt + 28);
    phnum = *(USHORT *)(mdt + 44);
    for (i = 0; i < phnum && phoff + 32u * (i + 1u) <= mdtSize; i++) {
        ULONG ptype  = *(ULONG *)(mdt + phoff + 32u * i + 0);
        ULONG paddr  = *(ULONG *)(mdt + phoff + 32u * i + 12);
        ULONG memsz  = *(ULONG *)(mdt + phoff + 32u * i + 20);
        ULONG flags  = *(ULONG *)(mdt + phoff + 32u * i + 24);
        if (ptype == 1u && memsz != 0 && ((flags >> 24) & 7u) != 2u) {
            if (paddr < minAddr) minAddr = paddr;
            if (((paddr + memsz + 0xFFFu) & ~0xFFFu) > maxAddr) {
                maxAddr = (paddr + memsz + 0xFFFu) & ~0xFFFu;
            }
        }
    }
    VLog("  ELF32 phnum=%u span=%08x..%08x (size 0x%x)\r\n", phnum, minAddr, maxAddr, maxAddr - minAddr);
    if (minAddr >= maxAddr || (maxAddr - minAddr) > VENUS_FW_SIZE) {
        VLog("  invalid ELF span\r\n");
        goto out;
    }

    lo.QuadPart = 0;
    hi.QuadPart = 0xEFFFFFFF;
    bound.QuadPart = 0;
    meta = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(ROUND_TO_PAGES(mdtSize), lo, hi, bound, MmWriteCombined);
    if (meta == NULL) {
        VLog("  metadata alloc failed\r\n");
        goto out;
    }
    RtlCopyMemory(meta, mdt, mdtSize);
    KeMemoryBarrier();
    pa = MmGetPhysicalAddress(meta);

    st = Scm3(SCM_FN(SCM_SVC_PIL, PIL_SHUTDOWN), 1, VENUS_PAS_ID, 0, 0, &res);
    VLog("  PAS shutdown: ret=%llx res=%llx\r\n", (ULONGLONG)st, (ULONGLONG)res);

    st = Scm3(SCM_FN(SCM_SVC_PIL, PIL_INIT_IMAGE), 2 | (SCM_ARG_RW << 6), VENUS_PAS_ID, (ULONG_PTR)pa.QuadPart, 0, &res);
    VLog("  PAS init_image: ret=%llx res=%llx (mdt %u B @ %llx)\r\n",
         (ULONGLONG)st, (ULONGLONG)res, mdtSize, pa.QuadPart);
    if (st != 0 || res != 0) {
        goto out;
    }

    st = Scm3(SCM_FN(SCM_SVC_PIL, PIL_MEM_SETUP), 3, VENUS_PAS_ID, (ULONG_PTR)VENUS_FW_PA, maxAddr - minAddr, &res);
    VLog("  PAS mem_setup: ret=%llx res=%llx\r\n", (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        goto out;
    }

    pa.QuadPart = (LONGLONG)VENUS_FW_PA;
    dst = (volatile UCHAR *)MmMapIoSpaceEx(pa, VENUS_FW_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (dst == NULL) {
        VLog("  map pil_video_region failed\r\n");
        goto out;
    }
    RtlZeroMemory((PVOID)dst, maxAddr - minAddr);

    for (i = 0; i < phnum && phoff + 32u * (i + 1u) <= mdtSize; i++) {
        ULONG ptype  = *(ULONG *)(mdt + phoff + 32u * i + 0);
        ULONG paddr  = *(ULONG *)(mdt + phoff + 32u * i + 12);
        ULONG filesz = *(ULONG *)(mdt + phoff + 32u * i + 16);
        ULONG memsz  = *(ULONG *)(mdt + phoff + 32u * i + 20);
        ULONG flags  = *(ULONG *)(mdt + phoff + 32u * i + 24);
        if (ptype != 1u || memsz == 0 || ((flags >> 24) & 7u) == 2u) {
            continue;
        }
        if (filesz != 0) {
            WCHAR segPath[160];
            PUCHAR seg;
            ULONG segSz = 0;
            RtlStringCbPrintfW(segPath, sizeof(segPath), SPES_FW_ROOT L"\\image\\venus.b%02u", i);
            seg = ReadWholeFile(segPath, &segSz);
            if (seg == NULL) {
                VLog("  missing segment b%02u\r\n", i);
                goto out;
            }
            RtlCopyMemory((PVOID)(dst + (paddr - minAddr)), seg, min(segSz, filesz));
            ExFreePoolWithTag(seg, SPES_VENUS_TAG);
            loaded++;
        }
    }
    KeMemoryBarrier();
    MmUnmapIoSpace((PVOID)dst, VENUS_FW_SIZE);
    dst = NULL;
    VLog("  copied %u firmware segments\r\n", loaded);

    st = Scm3(SCM_FN(SCM_SVC_PIL, PIL_AUTH_RESET), 1, VENUS_PAS_ID, 0, 0, &res);
    VLog("  PAS auth_and_reset: ret=%llx res=%llx\r\n", (ULONGLONG)st, (ULONGLONG)res);
    if (st != 0 || res != 0) {
        goto out;
    }

    st = Scm4(SCM_FN(SCM_SVC_MP, SCM_MP_VIDEO_VAR), 4, 0, 0x70800000u, 0x01000000u, 0x24800000u, &res);
    VLog("  SCM mem_protect_video_var: ret=%llx res=%llx\r\n", (ULONGLONG)st, (ULONGLONG)res);

    /* AR50_LITE firmware cfg (ARP_OFF) BEFORE resuming Venus core (matches core.c) */
    Wr(g_Venus, CPU_CS_VCICMD, 1u);
    Wr(g_Venus, CPU_CS_SCIACMDARG0, 0u);
    Wr(g_Venus, CPU_CS_VIDC_CTRL_INIT, 0u);
    KeMemoryBarrier();

    st = Scm3(SCM_FN(SCM_SVC_BOOT, SCM_BOOT_SET_REM_STATE), 2, 1, 0, 0, &res);
    VLog("  SCM set_remote_state(resume): ret=%llx res=%llx\r\n", (ULONGLONG)st, (ULONGLONG)res);
    ok = TRUE;

out:
    if (dst != NULL) {
        MmUnmapIoSpace((PVOID)dst, VENUS_FW_SIZE);
    }
    if (meta != NULL) {
        MmFreeContiguousMemorySpecifyCache(meta, ROUND_TO_PAGES(mdtSize), MmWriteCombined);
    }
    if (mdt != NULL) {
        ExFreePoolWithTag(mdt, SPES_VENUS_TAG);
    }
    return ok;
}

/* ---------------- HFI v4 / AR50_LITE queues ---------------- */

static HFI_QHDR *GetQhdr(ULONG Idx)
{
    return (HFI_QHDR *)(g_HfiMem + sizeof(HFI_QTABLE_HDR) + Idx * sizeof(HFI_QHDR));
}

static PUCHAR GetQBuf(ULONG Idx)
{
    ULONG tblSize = sizeof(HFI_QTABLE_HDR) + IFACEQ_NUM * sizeof(HFI_QHDR);
    return g_HfiMem + tblSize + Idx * IFACEQ_QUEUE_SIZE;
}

static VOID HfiSoftInt(VOID)
{
    KeMemoryBarrier();
    Wr(g_Venus, CPU_IC_SOFTINT, 1u);
}

VOID HfiAckIntr(VOID)
{
    if (g_Venus != NULL && Rd(g_Venus, WRAPPER_INTR_STATUS) != 0) {
        Wr(g_Venus, CPU_CS_A2HSOFTINTCLR, 1u);
    }
}

BOOLEAN HfiWriteCmd(const VOID *Pkt)
{
    HFI_QHDR *q = GetQhdr(IFACEQ_CMD_IDX);
    PUCHAR base = GetQBuf(IFACEQ_CMD_IDX);
    ULONG dwords = (*(const ULONG *)Pkt) >> 2;
    ULONG rd = q->ReadIdx, wr = q->WriteIdx, qsize = q->QSize, nwr;

    KeMemoryBarrier();
    if (dwords == 0 || qsize == 0 || qsize > IFACEQ_QUEUE_SIZE / 4u) {
        return FALSE;
    }
    nwr = wr + dwords;
    if (nwr < qsize) {
        RtlCopyMemory(base + wr * 4u, Pkt, dwords * 4u);
    } else {
        ULONG first = (qsize - wr) * 4u;
        nwr -= qsize;
        RtlCopyMemory(base + wr * 4u, Pkt, first);
        RtlCopyMemory(base, (const UCHAR *)Pkt + first, nwr * 4u);
    }
    KeMemoryBarrier();
    q->WriteIdx = nwr;
    KeMemoryBarrier();
    if (q->RxReq) {
        HfiSoftInt();
    }
    return TRUE;
}

BOOLEAN HfiReadQueue(ULONG Idx, UCHAR *OutBuf, ULONG OutCap, PULONG OutBytes)
{
    HFI_QHDR *q = GetQhdr(Idx);
    PUCHAR base = GetQBuf(Idx);
    ULONG rd = q->ReadIdx, wr = q->WriteIdx, qsize = q->QSize, dwords, nrd;

    KeMemoryBarrier();
    if (rd == wr || qsize == 0 || qsize > IFACEQ_QUEUE_SIZE / 4u) {
        return FALSE;
    }
    dwords = (*(ULONG *)(base + rd * 4u)) >> 2;
    if (dwords == 0 || dwords * 4u > OutCap) {
        q->ReadIdx = wr;
        KeMemoryBarrier();
        return FALSE;
    }
    nrd = rd + dwords;
    if (nrd < qsize) {
        RtlCopyMemory(OutBuf, base + rd * 4u, dwords * 4u);
    } else {
        ULONG first = (qsize - rd) * 4u;
        nrd -= qsize;
        RtlCopyMemory(OutBuf, base + rd * 4u, first);
        RtlCopyMemory(OutBuf + first, base, nrd * 4u);
    }
    KeMemoryBarrier();
    q->ReadIdx = nrd;
    KeMemoryBarrier();
    if (q->TxReq) {
        HfiSoftInt();
    }
    *OutBytes = dwords * 4u;
    return TRUE;
}

static BOOLEAN InitVenusHfi(VOID)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    HFI_QTABLE_HDR *tbl;
    ULONG i, tblSize, status = 0, ver;
    static UCHAR pkt[4096];
    ULONG pktBytes = 0;

    VLog("--- initializing AR50_LITE HFI queues ---\r\n");
    lo.QuadPart = (LONGLONG)VENUS_DMA_LO;
    hi.QuadPart = (LONGLONG)VENUS_DMA_HI;
    bound.QuadPart = 0;
    g_HfiMem = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(HFI_SHARED_MEM_SIZE, lo, hi, bound, MmNonCached);
    if (g_HfiMem == NULL) {
        VLog("  HFI DMA alloc (3 MiB in %llx..%llx) failed\r\n", VENUS_DMA_LO, VENUS_DMA_HI);
        return FALSE;
    }
    RtlZeroMemory(g_HfiMem, HFI_SHARED_MEM_SIZE);
    g_HfiPa = (ULONGLONG)MmGetPhysicalAddress(g_HfiMem).QuadPart;
    VLog("  HFI DMA block: va=%p pa=0x%llx size=0x%x\r\n", g_HfiMem, g_HfiPa, HFI_SHARED_MEM_SIZE);

    tblSize = sizeof(HFI_QTABLE_HDR) + IFACEQ_NUM * sizeof(HFI_QHDR);
    tbl = (HFI_QTABLE_HDR *)g_HfiMem;
    tbl->Version     = 0;
    tbl->Size        = tblSize;
    tbl->Qhdr0Offset = sizeof(HFI_QTABLE_HDR);
    tbl->QhdrSize    = sizeof(HFI_QHDR);
    tbl->NumQ        = IFACEQ_NUM;
    tbl->NumActiveQ  = IFACEQ_NUM;

    for (i = 0; i < IFACEQ_NUM; i++) {
        HFI_QHDR *q = GetQhdr(i);
        q->Status    = 1;
        q->StartAddr = (ULONG)(g_HfiPa + tblSize + i * IFACEQ_QUEUE_SIZE);
        q->Type      = IFACEQ_DFLT_QHDR | i;
        q->QSize     = IFACEQ_QUEUE_SIZE / 4u;
        q->PktSize   = 0;
        q->RxWm      = 1;
        q->TxWm      = 1;
        q->RxReq     = (i == IFACEQ_DBG_IDX) ? 0u : 1u;
        q->TxReq     = 0;
    }
    *(ULONG *)(g_HfiMem + HFI_SFR_OFFSET) = HFI_SFR_SIZE;
    KeMemoryBarrier();

    /* Queue table setup & boot Venus core */
    VLog("  pre-boot SCIACMDARG0=%08x VIDC_CTRL_INIT=%08x\r\n",
         Rd(g_Venus, CPU_CS_SCIACMDARG0), Rd(g_Venus, CPU_CS_VIDC_CTRL_INIT));
    Wr(g_Venus, CPU_CS_UC_REGION_ADDR, (ULONG)g_HfiPa);
    Wr(g_Venus, CPU_CS_UC_REGION_SIZE, HFI_SHARED_MEM_SIZE);
    Wr(g_Venus, CPU_CS_SCIACMDARG2, (ULONG)g_HfiPa);
    Wr(g_Venus, CPU_CS_SCIACMDARG1, 1u);
    Wr(g_Venus, CPU_CS_SFR_ADDR, (ULONG)(g_HfiPa + HFI_SFR_OFFSET));
    Wr(g_Venus, WRAPPER_INTR_MASK, 0x8u);                   /* A2HVCODEC_MASK */
    KeMemoryBarrier();

    Wr(g_Venus, CPU_CS_VIDC_CTRL_INIT, 1u);
    for (i = 0; i < 200; i++) {
        status = Rd(g_Venus, CPU_CS_SCIACMDARG0);
        if (status != 0) {
            break;
        }
        DelayMs(2);
    }
    ver = Rd(g_Venus, WRAPPER_HW_VERSION);
    g_HwVersion = ver;
    VLog("  VENUS BOOT: SCIACMDARG0=%08x (iter %u) HW_VERSION=%08x (%u.%u.%u)\r\n",
         status, i, ver, (ver >> 28) & 0xFu, (ver >> 16) & 0xFFFu, ver & 0xFFFFu);
    if ((status & 1u) == 0 || (status & 0xFEu) != 0) {
        VLog("  VENUS BOOT FAILED (intr_status=%08x)\r\n", Rd(g_Venus, WRAPPER_INTR_STATUS));
        return FALSE;
    }

    Wr(g_Venus, CPU_CS_H2XSOFTINTEN, 1u);
    KeMemoryBarrier();

    /* Send HFI_CMD_SYS_INIT, IMAGE_VERSION, and enable FW ERROR|FATAL debug queue */
    {
        ULONG cmdInit[3] = { 12u, HFI_CMD_SYS_INIT, 1u };
        ULONG cmdVer[4]  = { 16u, HFI_CMD_SYS_GET_PROPERTY, 1u, HFI_PROPERTY_SYS_IMAGE_VERSION };
        ULONG cmdDbg[6]  = { 24u, HFI_CMD_SYS_SET_PROPERTY, 1u, HFI_PROPERTY_SYS_DEBUG_CONFIG, 0x18u, 1u };
        HfiWriteCmd(cmdInit);
        HfiWriteCmd(cmdVer);
        HfiWriteCmd(cmdDbg);
    }

    /* Poll MSGQ and DBGQ for up to 2 seconds */
    for (i = 0; i < 200; i++) {
        ULONG intr = Rd(g_Venus, WRAPPER_INTR_STATUS);
        if (intr != 0) {
            Wr(g_Venus, CPU_CS_A2HSOFTINTCLR, 1u);
        }
        while (HfiReadQueue(IFACEQ_MSG_IDX, pkt, sizeof(pkt), &pktBytes)) {
            ULONG *dw = (ULONG *)pkt;
            ULONG sz = dw[0], type = dw[1];
            VLog("  MSGQ pkt: type=0x%08x size=%u", type, sz);
            if (type == HFI_MSG_SYS_INIT && sz >= 16) {
                ULONG n = min((sz - 16u) / 4u, 24u), k;
                VLog(" err=%u nprop=%u\r\n    data:", dw[2], dw[3]);
                for (k = 0; k < n; k++) {
                    VLog(" %08x", dw[4 + k]);
                }
                VLog("\r\n");
                if (n >= 3 && dw[4] == 0x1009u) {
                    g_DecCodecs = dw[5];
                    g_EncCodecs = dw[6];
                }
                g_Ready = (dw[2] == 0);
            } else if (type == HFI_MSG_SYS_PROPERTY_INFO && sz >= 16) {
                ULONG prop = dw[3];
                if (prop == HFI_PROPERTY_SYS_IMAGE_VERSION && sz > 16) {
                    ULONG slen = min(sz - 16u, (ULONG)(sizeof(g_FwVersion) - 1));
                    RtlCopyMemory(g_FwVersion, pkt + 16, slen);
                    g_FwVersion[slen] = '\0';
                    VLog(" prop=IMAGE_VERSION -> \"%s\"\r\n", g_FwVersion);
                } else {
                    VLog(" prop=0x%x\r\n", prop);
                }
            } else if (type == HFI_MSG_SYS_PING_ACK && sz >= 12) {
                VLog(" cookie=0x%08x (PING OK!)\r\n", dw[2]);
            } else {
                VLog(" d2=%08x d3=%08x\r\n", sz >= 12 ? dw[2] : 0, sz >= 16 ? dw[3] : 0);
            }
        }
        while (HfiReadQueue(IFACEQ_DBG_IDX, pkt, sizeof(pkt), &pktBytes)) {
            if (pktBytes > 20) {
                CHAR s[160];
                ULONG slen = min(pktBytes - 20u, (ULONG)(sizeof(s) - 1));
                RtlCopyMemory(s, pkt + 20, slen);
                s[slen] = '\0';
                VLog("  FWDBG: %s\r\n", s);
            }
        }
        if (g_Ready && i > 20) {
            break;
        }
        DelayMs(10);
    }

    VLog("  HFI init complete: ready=%u intr=%08x\r\n", g_Ready ? 1 : 0, Rd(g_Venus, WRAPPER_INTR_STATUS));
    return g_Ready;
}

static VOID VenusInitThread(PVOID Ctx)
{
    PHYSICAL_ADDRESS pa;

    UNREFERENCED_PARAMETER(Ctx);
    KeSetSystemAffinityThreadEx((KAFFINITY)1);

    pa.QuadPart = (LONGLONG)GCC_PA;
    g_Gcc = (volatile UCHAR *)MmMapIoSpaceEx(pa, GCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)VENUS_PA;
    g_Venus = (volatile UCHAR *)MmMapIoSpaceEx(pa, VENUS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (g_Gcc == NULL || g_Venus == NULL) {
        VLog("MMIO map failed (gcc=%p venus=%p)\r\n", g_Gcc, g_Venus);
        PsTerminateSystemThread(STATUS_UNSUCCESSFUL);
    }

    EnableVenusClocks();
    SmmuIdentityMap(VENUS_SID_0, 0, "venus_ns_0");
    SmmuIdentityMap(VENUS_SID_1, 0, "venus_ns_1");
    if (LoadVenusFirmware()) {
        InitVenusHfi();
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---------------- KMDF lifecycle ---------------- */

static NTSTATUS EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    HANDLE h;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, VenusInitThread, NULL);
    if (NT_SUCCESS(st)) {
        ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&g_InitThread, NULL);
        ZwClose(h);
    }
    VLog("EvtPrepareHardware: thread=%08x\r\n", st);
    return STATUS_SUCCESS;
}

static VOID EvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                               SIZE_T OutLen, SIZE_T InLen, ULONG Code)
{
    PVOID inBuf = NULL, outBuf = NULL;
    SIZE_T bytesOut = 0;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Queue);
    if (InLen > 0) {
        WdfRequestRetrieveInputBuffer(Request, InLen, &inBuf, NULL);
    }
    if (OutLen > 0) {
        WdfRequestRetrieveOutputBuffer(Request, OutLen, &outBuf, NULL);
    }
    st = VenusHandleIoctl(WdfRequestGetFileObject(Request), Code, inBuf, InLen, outBuf, OutLen, &bytesOut);
    WdfRequestCompleteWithInformation(Request, st, bytesOut);
}

static VOID EvtFileClose(WDFFILEOBJECT FileObj)
{
    VenusDecodeCleanup(FileObj);
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Translated);

    VenusDecodeCleanup(NULL);
    if (g_InitThread != NULL) {
        KeWaitForSingleObject(g_InitThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_InitThread);
        g_InitThread = NULL;
    }
    if (g_HfiMem != NULL) {
        MmFreeContiguousMemorySpecifyCache(g_HfiMem, HFI_SHARED_MEM_SIZE, MmNonCached);
        g_HfiMem = NULL;
    }
    if (g_Venus != NULL) {
        MmUnmapIoSpace((PVOID)g_Venus, VENUS_SIZE);
        g_Venus = NULL;
    }
    if (g_Gcc != NULL) {
        MmUnmapIoSpace((PVOID)g_Gcc, GCC_SIZE);
        g_Gcc = NULL;
    }
    VLog("EvtReleaseHardware ok\r\n");
    return STATUS_SUCCESS;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_IO_QUEUE_CONFIG qCfg;
    UNICODE_STRING devName, symLink, sddl;
    WDFDEVICE device;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);
    RtlInitUnicodeString(&devName, L"\\Device\\SpesVenus");
    st = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(st)) {
        VLog("WdfDeviceInitAssignName: %08x\r\n", st);
        return st;
    }
    /* Allow SYSTEM, Admins, Users, and AppContainer (Edge / UWP Media Player) to open \\.\SpesVenus */
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;WD)(A;;GA;;;AC)");
    WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, NULL, EvtFileClose, NULL);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, WDF_NO_OBJECT_ATTRIBUTES);

    st = WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
    VLog("WdfDeviceCreate: %08x\r\n", st);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = EvtIoDeviceControl;
    st = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    VLog("WdfIoQueueCreate: %08x\r\n", st);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    RtlInitUnicodeString(&symLink, L"\\DosDevices\\SpesVenus");
    WdfDeviceCreateSymbolicLink(device, &symLink);
    return STATUS_SUCCESS;
}

static VOID EvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    VLog("Unload\r\n");
    LogClose();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS st;

    LogOpen();
    VLog("\r\n==== SpesVenus " SPES_VENUS_VERSION " ====\r\n");
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    cfg.EvtDriverUnload = EvtDriverUnload;
    cfg.DriverPoolTag   = SPES_VENUS_TAG;
    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    VLog("WdfDriverCreate: %08x\r\n", st);
    if (!NT_SUCCESS(st)) {
        LogClose();
    }
    return st;
}
