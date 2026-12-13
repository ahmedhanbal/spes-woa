/*
 * MAX77729 on spes (QUP0 SE1 I2C): fuel gauge at 0x36, charger block at 0x69. Replaces gauge.c, ln8000.c and pd.c, which are
 * for the chips of topaz (sm5602, bq2589x, rt1711h, ln8000) and are not compiled here.
 *
 * READ ONLY: no register of the MAX77729 is written. Android set the gauge up (model, capacity), UEFI (SpesOtgDxe) decides
 * between charging and the OTG boost.
 *
 * Gauge: 16-bit little-endian registers, formulas of the stock kernel (max77729_fuelgauge.c). The sense resistor is 2 mOhm
 * (fg_resistor = 5 there, the DT value is overridden): 0.78125 mA and 2.5 mAh per LSB; DESIGNCAP 0x7C5 = 4972 mAh fits the
 * 5000 mAh battery.
 */
#include "driver.h"

#define FG77_ADDR           0x36
#define FG77_STATUS         0x00
#define FG77_SOCREP         0x06    /* 1/256 % */
#define FG77_TEMP           0x08    /* signed, 1/256 degC */
#define FG77_VCELL          0x09    /* 78.125 uV */
#define FG77_CURRENT        0x0A    /* signed, + = charging */
#define FG77_AVGCURRENT     0x0B
#define FG77_CYCLES         0x17    /* 1 % */
#define FG77_DESIGNCAP      0x18    /* 2.5 mAh */
#define FG77_FULLCAPREP     0x35    /* 2.5 mAh */

#define CH77_ADDR           0x69
#define CH77_INT_OK         0xB2    /* bit 6 CHGIN_OK */
#define CH77_DETAILS_00     0xB3    /* [6:5] CHGIN_DTLS, 3 = valid */
#define CH77_DETAILS_01     0xB4    /* [3:0] CHG_DTLS: 0..3 charging, 4 done, 5..7 off/fault, 8 charger off */
#define CH77_CNFG_00        0xB7    /* [3:0] mode, 0xA = OTG boost */
#define CH77_MODE_OTG       0xA

#define POLL_SECONDS        5
#define LOG_EVERY           12      /* polls */

/*
 * QUP0 SE1 is shared with SpesAudio (speaker amps). Named synchronization event = lock: signaled = free. The wait is limited
 * so that a driver that died with it cannot stop the battery readings.
 */
static PKEVENT g_Bus;
static HANDLE  g_BusHandle;

static VOID BusLock(VOID)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\BaseNamedObjects\\SpesI2cSe1");
    LARGE_INTEGER t;

    if (g_Bus == NULL) {
        g_Bus = IoCreateSynchronizationEvent(&name, &g_BusHandle);
    }
    t.QuadPart = -10000LL * 1000;
    if (g_Bus != NULL && KeWaitForSingleObject(g_Bus, Executive, KernelMode, FALSE, &t) == STATUS_TIMEOUT) {
        LogPrint("i2c: bus lock not released for 1 s, going on\n");
    }
}

static VOID BusUnlock(VOID)
{
    if (g_Bus != NULL) {
        KeSetEvent(g_Bus, IO_NO_INCREMENT, FALSE);
    }
}

static BOOLEAN PinIsI2c(PTLMM_PIN P)
{
    return ((MmioRead32(&P->Regs, TLMM_CTL) >> 2) & 0xF) == QUP1_FUNC;
}

NTSTATUS BattHwInit(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status, s;
    ULONG clkSel = 0;
    USHORT st = 0, design = 0, full = 0;
    UCHAR ok = 0, d0 = 0, d1 = 0, cnfg = 0;

    status = TlmmPinMap(&Ctx->PinSda, TLMM_TILE_WEST, QUP1_PIN_SDA);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinScl, TLMM_TILE_WEST, QUP1_PIN_SCL);
    if (!NT_SUCCESS(status)) {
        BattHwDeinit(Ctx);
        return status;
    }
    LogPrint("TLMM: sda ctl=%08x scl ctl=%08x\n", MmioRead32(&Ctx->PinSda.Regs, TLMM_CTL), MmioRead32(&Ctx->PinScl.Regs, TLMM_CTL));
    /* UEFI already uses this bus; only touch the pins if something changed them */
    if (!PinIsI2c(&Ctx->PinSda) || !PinIsI2c(&Ctx->PinScl)) {
        TlmmConfig(&Ctx->PinSda, QUP1_FUNC, TLMM_PULL_NONE, 2, FALSE);
        TlmmConfig(&Ctx->PinScl, QUP1_FUNC, TLMM_PULL_NONE, 2, FALSE);
    }
    s = GccEnableQup0Se1(&clkSel);
    if (!NT_SUCCESS(s)) {
        LogPrint("GCC enable failed: %08x (continuing)\n", s);
    }
    BusLock();
    status = GeniI2cInit(&Ctx->Bus, QUP0_SE1_BASE, clkSel);
    LogPrint("GeniI2cInit: %08x\n", status);
    if (NT_SUCCESS(status)) {
        status = I2cReadWord(&Ctx->Bus, FG77_ADDR, FG77_DESIGNCAP, &design);
    }
    if (!NT_SUCCESS(status)) {
        BusUnlock();
        LogPrint("max77729 gauge does not answer: %08x\n", status);
        BattHwDeinit(Ctx);
        return status;
    }
    I2cReadWord(&Ctx->Bus, FG77_ADDR, FG77_STATUS, &st);
    I2cReadWord(&Ctx->Bus, FG77_ADDR, FG77_FULLCAPREP, &full);
    I2cReadByte(&Ctx->Bus, CH77_ADDR, CH77_INT_OK, &ok);
    I2cReadByte(&Ctx->Bus, CH77_ADDR, CH77_DETAILS_00, &d0);
    I2cReadByte(&Ctx->Bus, CH77_ADDR, CH77_DETAILS_01, &d1);
    I2cReadByte(&Ctx->Bus, CH77_ADDR, CH77_CNFG_00, &cnfg);
    BusUnlock();
    LogPrint("max77729: status=%04x design=%04x (%u mAh) full=%04x (%u mAh) int_ok=%02x dtls=%02x %02x cnfg00=%02x\n", st,
             design, design * 5u / 2, full, full * 5u / 2, ok, d0, d1, cnfg);
    Ctx->HwReady = TRUE;
    return STATUS_SUCCESS;
}

VOID BattHwDeinit(PDEVICE_CONTEXT Ctx)
{
    Ctx->HwReady = FALSE;
    if (g_BusHandle != NULL) {
        ZwClose(g_BusHandle);
        g_BusHandle = NULL;
        g_Bus = NULL;
    }
    GeniI2cDeinit(&Ctx->Bus);
    TlmmPinUnmap(&Ctx->PinSda);
    TlmmPinUnmap(&Ctx->PinScl);
}

VOID BattPoll(PDEVICE_CONTEXT Ctx)
{
    BATT_SNAPSHOT s;
    USHORT soc = 0, volt = 0, curr = 0, temp = 0, full = 0, cyc = 0;
    UCHAR ok = 0, d0 = 0, d1 = 0, cnfg = 0, dtls;
    BOOLEAN allOk = TRUE, notify;
    ULONG state, notifySoc;
    KIRQL irql;

    if (!Ctx->HwReady) {
        return;
    }
    RtlZeroMemory(&s, sizeof(s));
    BusLock();
#define RD(f, a, r, v) do { if (!NT_SUCCESS(f(&Ctx->Bus, a, r, v))) allOk = FALSE; } while (0)
    RD(I2cReadWord, FG77_ADDR, FG77_SOCREP, &soc);
    RD(I2cReadWord, FG77_ADDR, FG77_VCELL, &volt);
    RD(I2cReadWord, FG77_ADDR, FG77_AVGCURRENT, &curr);
    RD(I2cReadWord, FG77_ADDR, FG77_TEMP, &temp);
    RD(I2cReadWord, FG77_ADDR, FG77_FULLCAPREP, &full);
    RD(I2cReadWord, FG77_ADDR, FG77_CYCLES, &cyc);
    RD(I2cReadByte, CH77_ADDR, CH77_INT_OK, &ok);
    RD(I2cReadByte, CH77_ADDR, CH77_DETAILS_00, &d0);
    RD(I2cReadByte, CH77_ADDR, CH77_DETAILS_01, &d1);
    RD(I2cReadByte, CH77_ADDR, CH77_CNFG_00, &cnfg);
#undef RD
    BusUnlock();

    s.Present = TRUE;                           /* built in */
    s.SocTenths = min((ULONG)soc * 10 / 256, 1000);
    s.VoltageMv = (ULONG)volt * 5 / 64;
    s.CurrentMa = (LONG)(SHORT)curr * 25 / 32;
    s.TempTenthsC = (LONG)(SHORT)temp * 10 / 256;
    s.FullMah = (ULONG)full * 5 / 2;
    if (s.FullMah < 2000 || s.FullMah > 6000) {
        s.FullMah = BATT_DESIGN_MAH;
    }
    s.Cycles = cyc / 100;
    dtls = d1 & 0x0F;
    s.OnLine = (ok & 0x40) != 0 && ((d0 >> 5) & 3) == 3 && (cnfg & 0x0F) != CH77_MODE_OTG;
    s.Charging = s.OnLine && dtls <= 3;
    s.ChargeDone = s.OnLine && dtls == 4;

    /* Windows shuts down at a critical level: never act on a failed or impossible reading, keep the last good one */
    s.Valid = allOk && s.VoltageMv >= 2800 && s.VoltageMv <= 4700 && (s.SocTenths != 0 || s.VoltageMv < 3500);
    state = (s.OnLine ? 1 : 0) | (s.Charging ? 2 : 0) | (s.ChargeDone ? 4 : 0);
    notifySoc = s.SocTenths / 10;
    notify = s.Valid && (state != Ctx->LastNotifiedState || notifySoc != Ctx->LastNotifiedSoc || !Ctx->Snap.Valid);
    if (s.Valid) {
        KeAcquireSpinLock(&Ctx->SnapLock, &irql);
        Ctx->Snap = s;
        KeReleaseSpinLock(&Ctx->SnapLock, irql);
    }
    if ((Ctx->Polls++ % LOG_EVERY) == 0 || notify || !s.Valid) {
        LogPrint("poll: %s soc=%04x (%u.%u%%) v=%04x (%u mV) i=%04x (%d mA) t=%04x (%d/10 C) full=%u mAh cycles=%u int_ok=%02x "
                 "dtls=%02x %02x cnfg00=%02x online=%u charging=%u done=%u\n", s.Valid ? "ok" : "IGNORED", soc, s.SocTenths / 10,
                 s.SocTenths % 10, volt, s.VoltageMv, curr, s.CurrentMa, temp, s.TempTenthsC, s.FullMah, s.Cycles, ok, d0, d1,
                 cnfg, s.OnLine, s.Charging, s.ChargeDone);
    }
    if (notify) {
        Ctx->LastNotifiedState = state;
        Ctx->LastNotifiedSoc = notifySoc;
        if (Ctx->ClassHandle != NULL) {
            BatteryClassStatusNotify(Ctx->ClassHandle);
        }
    }
}

/* Type-C roles and the OTG boost belong to UEFI on spes */
VOID BattOtgOff(PDEVICE_CONTEXT Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
}

VOID BattTcSinkOnly(PDEVICE_CONTEXT Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
}

/* ---- Poll thread ---------------------------------------------------------- */

static KSTART_ROUTINE BattThread;

static VOID BattThread(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER period;

    period.QuadPart = -10000LL * 1000 * POLL_SECONDS;
    while (KeWaitForSingleObject(&Ctx->StopEvent, Executive, KernelMode, FALSE, &period) == STATUS_TIMEOUT) {
        BattPoll(Ctx);
    }
    LogPrint("thread exit (polls=%u)\n", Ctx->Polls);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS BattThreadStart(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;

    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    status = PsCreateSystemThread(&Ctx->ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, BattThread, Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = ObReferenceObjectByHandle(Ctx->ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->Thread, NULL);
    ZwClose(Ctx->ThreadHandle);
    Ctx->ThreadHandle = NULL;
    return status;
}

VOID BattThreadStop(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Thread != NULL) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->Thread);
        Ctx->Thread = NULL;
    }
}
