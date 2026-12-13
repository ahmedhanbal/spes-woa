/*
 * FocalTech touch controller -> Windows multi-touch digitizer via VHF.
 * v0.2: polled (GPIO80 level + periodic poll), no ACPI, root-enumerated.
 * v0.6: Scan Time (Digitizer 0x56, 16-bit, 100 us units) in every report = when the frame was
 * read from the controller. Windows' touch stack smooths / predicts contacts by it; without it
 * only the report arrival time is known, which jitters with the ~1.1 ms I2C read. Finger drags
 * felt rougher than mouse drags at the same ~150 reports/s.
 * v0.7: diagnostics only - per second while touching: reads that returned the same frame as the
 * previous read (polling at ~149 Hz vs the controller's own frame rate = repeated frames + uneven
 * steps), reads with the IRQ line asserted, min/max interval between reads.
 * v0.8 (1 ms polling, 9-byte reads, only changed frames) broke touch - reverted to v0.7.
 * v0.9: raw dump of contact 0 for 3 s after every touch-down, to find the extra coordinate bits:
 * Android's DT says display-coords 10800 x 24000 = 8 x our 12-bit 1350 x 3000, and p[0] bits
 * 5:4 / p[4] bits 7:4 change from frame to frame.
 * v0.9 result (slow horizontal + vertical drags): p[4] bits 7:6 = 2 fraction bits of X, bits 5:4
 * = 2 fraction bits of Y (vertical path twice as smooth with them); the controller makes a new
 * frame only every ~21 ms (~48 Hz) - the main reason finger drags lag behind the mouse.
 * v0.10: X/Y with the fraction bits (x4: 0..5399 x 0..11999); registers 0x80..0x8F / 0xA0..0xAF
 * logged at start; C:\spes\touch.r12 writes 12 (= 120 Hz, units of 10 Hz) to the report-rate
 * register 0x88.
 * v0.11 result: with 0x88 = 12 (default 0x18) new frames arrive every ~7 ms (median) instead of
 * ~21 ms - the controller is at least 3x faster and our 5 ms + 1.1 ms polling is now the limit.
 * v0.12: 0x88 = 12 by default (C:\spes\touch.slow keeps the firmware default); while touching,
 * poll every 2 ms (full 63-byte reads, every read reported - the v0.8 short reads broke touch).
 * v0.13: touches sometimes stuck. A frame with point count 0 can still carry a stale "contact"
 * slot, which kept the finger down. Like Linux focaltech: count 0 (or a 0xff frame) releases
 * everything (the existing "vanished -> lift" report); otherwise all slots are parsed.
 * v0.13 result: still stuck - with 0x88 = 12 the controller sometimes stops updating after a
 * touch (every read returns the same "contact" frame, IRQ never asserted again). v0.14: firmware
 * default rate again; C:\spes\touch.fast opts into 0x88 = 12.
 * v0.14 result: still stuck at the default rate. Common to v0.12..v0.14: 2 ms polling (~290
 * reads/s, ~6x the controller frame rate); v0.6/v0.7 at 5 ms never froze. v0.15: 5 ms again, plus
 * a watchdog - even a still finger changes the frame bytes (fraction / weight noise); a contact
 * frame identical for 500 ms = frozen controller: report every contact lifted and reset it.
 * (The IRQ pulse is too short to be a reliable sign at 5 ms polling.)
 * v0.18: gestures. Swipe in from the left edge = Consumer "AC Back"; two-finger tap = right click between the fingers. No HID
 * keyboard on purpose: with one attached Windows may stop opening the touch keyboard by itself. C:\spes\gestures.off disables them.
 */
#include "driver.h"

#define REPORTID_TOUCH  0x01
#define REPORTID_MAXCNT 0x02
#define REPORTID_MOUSE  0x03
#define REPORTID_CONSUMER 0x04

#define FINGER_TIP      0x01
#define FINGER_CONF     0x02                /* Confidence: cleared = unintended contact, Windows cancels it */

/* gesture limits; 4 units = 1 pixel, 1080 x 2400 pixels, native portrait orientation */
#define EDGE_ZONE       (32 * 4)            /* a touch that starts here may be "back" */
#define EDGE_SWIPE      (80 * 4)            /* this far to the right = back, on release */
#define EDGE_RETURN     (40 * 4)            /* moved back to here = changed their mind */
#define EDGE_SLOP       (25 * 4)            /* more up/down than right = scrolling, hand it to Windows */
#define EDGE_HOLD       (350 * 10000ULL)    /* resting on the edge = normal touch */
#define TAP_SLOP        (25 * 4)
#define TAP_TIME        (350 * 10000ULL)

#define LE16(v) (UCHAR)((v) & 0xFF), (UCHAR)(((v) >> 8) & 0xFF)

/* Physical size of the 6.67" 1080x2400 panel in 0.01 cm units */
#define PHYS_X 690
#define PHYS_Y 1535

#define FINGER_COLLECTION(maxx, maxy)                                   \
    0x05, 0x0D,        /*   Usage Page (Digitizer)            */        \
    0x09, 0x22,        /*   Usage (Finger)                    */        \
    0xA1, 0x02,        /*   Collection (Logical)              */        \
    0x09, 0x42,        /*     Usage (Tip Switch)              */        \
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,         \
    0x09, 0x47, 0x81, 0x02, /*   Usage (Confidence)           */        \
    0x95, 0x06, 0x81, 0x03, /* 6 bit padding                  */        \
    0x09, 0x51,        /*     Usage (Contact Identifier)      */        \
    0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,                     \
    0x05, 0x01,        /*     Usage Page (Generic Desktop)    */        \
    0x75, 0x10, 0x55, 0x0E, 0x65, 0x11, 0x35, 0x00,                     \
    0x26, LE16(maxx), 0x46, LE16(PHYS_X), 0x09, 0x30, 0x81, 0x02,       \
    0x26, LE16(maxy), 0x46, LE16(PHYS_Y), 0x09, 0x31, 0x81, 0x02,       \
    0x55, 0x00, 0x65, 0x00, 0x45, 0x00,                                 \
    0xC0

#define MAXX (((TS_RAW_MAX_X) << 2) | 3)
#define MAXY (((TS_RAW_MAX_Y) << 2) | 3)

static const UCHAR g_ReportDescriptor[] = {
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x04,             /* Usage (Touch Screen)   */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, REPORTID_TOUCH,
    FINGER_COLLECTION(MAXX, MAXY), FINGER_COLLECTION(MAXX, MAXY),
    FINGER_COLLECTION(MAXX, MAXY), FINGER_COLLECTION(MAXX, MAXY),
    FINGER_COLLECTION(MAXX, MAXY), FINGER_COLLECTION(MAXX, MAXY),
    FINGER_COLLECTION(MAXX, MAXY), FINGER_COLLECTION(MAXX, MAXY),
    FINGER_COLLECTION(MAXX, MAXY), FINGER_COLLECTION(MAXX, MAXY),
    0x05, 0x0D,
    0x55, 0x0C, 0x66, 0x01, 0x10,       /* Unit Exponent -4, Unit (seconds) */
    0x47, 0xFF, 0xFF, 0x00, 0x00,       /* Physical Maximum 65535 */
    0x27, 0xFF, 0xFF, 0x00, 0x00,       /* Logical Maximum 65535 */
    0x75, 0x10, 0x95, 0x01,
    0x09, 0x56, 0x81, 0x02,             /* Usage (Scan Time), Input */
    0x55, 0x00, 0x65, 0x00, 0x45, 0x00, /* reset unit / physical */
    0x09, 0x54,             /* Usage (Contact Count) */
    0x15, 0x00, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x85, REPORTID_MAXCNT,
    0x09, 0x55,             /* Usage (Contact Count Maximum) */
    0x25, TS_MAX_CONTACTS, 0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
    0xC0,

    /* absolute mouse: mouse mode (Windows PE has no touch input stack to rely on) and the two-finger right click */
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x02,             /* Usage (Mouse) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, REPORTID_MOUSE,
    0x09, 0x01,             /*   Usage (Pointer) */
    0xA1, 0x00,             /*   Collection (Physical) */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x02,                     /* Buttons 1, 2 */
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x75, 0x06, 0x95, 0x01, 0x81, 0x03,                     /* padding */
    0x05, 0x01, 0x75, 0x10, 0x95, 0x01, 0x35, 0x00,
    0x26, LE16(MAXX), 0x46, LE16(MAXX), 0x09, 0x30, 0x81, 0x02,
    0x26, LE16(MAXY), 0x46, LE16(MAXY), 0x09, 0x31, 0x81, 0x02,
    0xC0,
    0xC0,

    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,
    0x85, REPORTID_CONSUMER,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01,
    0x0A, 0x24, 0x02,       /*   Usage (AC Back) */
    0x81, 0x02,
    0x95, 0x07, 0x81, 0x03,
    0xC0
};

#pragma pack(push, 1)
typedef struct _TOUCH_FINGER {
    UCHAR  Tip;
    UCHAR  Id;
    USHORT X;
    USHORT Y;
} TOUCH_FINGER;

typedef struct _TOUCH_REPORT {
    UCHAR        ReportId;
    TOUCH_FINGER Finger[TS_MAX_CONTACTS];
    USHORT       ScanTime;                  /* 100 us units, wraps */
    UCHAR        Count;
} TOUCH_REPORT;

typedef struct _MOUSE_REPORT {
    UCHAR  ReportId;
    UCHAR  Buttons;
    USHORT X;
    USHORT Y;
} MOUSE_REPORT;
#pragma pack(pop)

/* ---- VHF ------------------------------------------------------------------ */

static VOID EvtVhfGetFeature(PVOID ClientContext, VHFOPERATIONHANDLE Op, PVOID OpContext, PHID_XFER_PACKET Packet)
{
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(ClientContext);
    UNREFERENCED_PARAMETER(OpContext);

    if (Packet->reportId == REPORTID_MAXCNT && Packet->reportBufferLen >= 2) {
        Packet->reportBuffer[0] = REPORTID_MAXCNT;
        Packet->reportBuffer[1] = TS_MAX_CONTACTS;
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, status);
}

NTSTATUS TouchVhfCreate(PDEVICE_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS status;

    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device),
                    (USHORT)sizeof(g_ReportDescriptor), (PUCHAR)g_ReportDescriptor);
    cfg.VhfClientContext = Ctx;
    cfg.VendorID = 0x2808;   /* FocalTech */
    cfg.ProductID = 0x6225;  /* SM6225 */
    cfg.VersionNumber = 0x0001;
    cfg.EvtVhfAsyncOperationGetFeature = EvtVhfGetFeature;

    status = VhfCreate(&cfg, &Ctx->Vhf);
    LogPrint("VhfCreate: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = VhfStart(Ctx->Vhf);
    LogPrint("VhfStart: %08x\n", status);
    Ctx->VhfStarted = NT_SUCCESS(status);
    return status;
}

VOID TouchVhfDelete(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Vhf != NULL) {
        VhfDelete(Ctx->Vhf, TRUE);
        Ctx->Vhf = NULL;
        Ctx->VhfStarted = FALSE;
    }
}

/* ---- Hardware ------------------------------------------------------------- */

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000LL * Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

NTSTATUS TouchHwInit(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;
    UCHAR id1 = 0, id2 = 0, fw = 0, vendor = 0;

    status = TlmmPinMap(&Ctx->PinSda, TLMM_TILE_WEST, TS_PIN_I2C_SDA);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinScl, TLMM_TILE_WEST, TS_PIN_I2C_SCL);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinIrq, TLMM_TILE_WEST, TS_PIN_IRQ);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinReset, TLMM_TILE_WEST, TS_PIN_RESET);
    if (NT_SUCCESS(status)) status = TlmmPinMap(&Ctx->PinAvdd, TLMM_TILE_SOUTH, TS_PIN_AVDD);
    LogPrint("TLMM map: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    LogPrint("TLMM before: sda ctl=%08x scl ctl=%08x irq ctl=%08x io=%08x rst ctl=%08x io=%08x avdd ctl=%08x io=%08x\n",
             MmioRead32(&Ctx->PinSda.Regs, TLMM_CTL), MmioRead32(&Ctx->PinScl.Regs, TLMM_CTL),
             MmioRead32(&Ctx->PinIrq.Regs, TLMM_CTL), MmioRead32(&Ctx->PinIrq.Regs, TLMM_IO),
             MmioRead32(&Ctx->PinReset.Regs, TLMM_CTL), MmioRead32(&Ctx->PinReset.Regs, TLMM_IO),
             MmioRead32(&Ctx->PinAvdd.Regs, TLMM_CTL), MmioRead32(&Ctx->PinAvdd.Regs, TLMM_IO));

    /* qupv3_se2_i2c_active: gpio6/7 func qup2, 2 mA, internal pull-up since VCC_I2C is off */
    TlmmConfig(&Ctx->PinSda, TS_PIN_I2C_FUNC, TLMM_PULL_UP, 2, FALSE);
    TlmmConfig(&Ctx->PinScl, TS_PIN_I2C_FUNC, TLMM_PULL_UP, 2, FALSE);
    /* ts_int_active: gpio80 input, 8 mA, pull-up */
    TlmmConfig(&Ctx->PinIrq, 0, TLMM_PULL_UP, 8, FALSE);
    /* ts_avdd: gpio36 output high */
    TlmmSetOutput(&Ctx->PinAvdd, TRUE);
    TlmmConfig(&Ctx->PinAvdd, 0, TLMM_PULL_UP, 8, TRUE);

    status = GccEnableQup0Se2();
    if (!NT_SUCCESS(status)) {
        LogPrint("GCC enable failed: %08x (continuing)\n", status);
    }
    status = GeniI2cInit(&Ctx->Bus, QUP0_SE2_BASE);
    LogPrint("GeniI2cInit: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* First try without reset: the IC may still run the firmware Android loaded. */
    status = GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, FTS_REG_CHIP_ID, &id1, 1);
    LogPrint("probe (no reset): chip_id=%02x status=%08x irq=%08x\n", id1, status, Ctx->Bus.LastIrqStatus);

    /* Reset pulse (ts_reset_active: gpio86 output, pull-up) */
    TlmmSetOutput(&Ctx->PinReset, FALSE);
    TlmmConfig(&Ctx->PinReset, 0, TLMM_PULL_UP, 8, TRUE);
    SleepMs(30);
    TlmmSetOutput(&Ctx->PinReset, TRUE);
    SleepMs(300);

    status = GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, FTS_REG_CHIP_ID, &id1, 1);
    LogPrint("chip_id  (0xA3) = %02x status=%08x irq=%08x\n", id1, status, Ctx->Bus.LastIrqStatus);
    GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, FTS_REG_CHIP_ID2, &id2, 1);
    GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, FTS_REG_FW_VER, &fw, 1);
    GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, FTS_REG_VENDOR_ID, &vendor, 1);
    LogPrint("chip_id2 (0x9F) = %02x fw_ver (0xA6) = %02x vendor (0xA8) = %02x irq_line=%u\n",
             id2, fw, vendor, TlmmGetInput(&Ctx->PinIrq));

    {
        UCHAR r, base, i, v[16];
        for (base = 0x80; base != 0xC0; base = (UCHAR)(base + 0x20)) {
            for (i = 0; i < 16; i++) {
                v[i] = 0xEE;
                r = (UCHAR)(base + i);
                GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, r, &v[i], 1);
            }
            LogPrint("regs %02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n", base,
                     v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
        }
    }
    {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\C:\\spes\\touch.fast");
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE h;
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            UCHAR w[2] = { 0x88, 12 }, back = 0;
            NTSTATUS ws;
            ZwClose(h);
            ws = GeniI2cWrite(&Ctx->Bus, TS_I2C_ADDR, w, 2, TRUE);
            GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, 0x88, &back, 1);
            LogPrint("C:\\spes\\touch.fast: report rate reg 0x88 <- 12: %08x, reads back %02x (can freeze touches)\n", ws, back);
        } else {
            LogPrint("report rate: firmware default (C:\\spes\\touch.fast for 0x88 = 12)\n");
        }
    }

    {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\C:\\touch.mouse");
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE h;
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            ZwClose(h);
            Ctx->MouseMode = TRUE;
        }
        LogPrint("input mode: %s\n", Ctx->MouseMode ? "mouse (C:\\touch.mouse)" : "touch");
    }
    {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\C:\\spes\\gestures.off");
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE h;
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        Ctx->GesturesOn = TRUE;
        if (NT_SUCCESS(ZwCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            ZwClose(h);
            Ctx->GesturesOn = FALSE;
        }
        LogPrint("gestures: %s\n", Ctx->GesturesOn ? "on" : "off (C:\\spes\\gestures.off)");
    }

    Ctx->HwReady = TRUE;
    return STATUS_SUCCESS;
}

VOID TouchHwDeinit(PDEVICE_CONTEXT Ctx)
{
    Ctx->HwReady = FALSE;
    GeniI2cDeinit(&Ctx->Bus);
    TlmmPinUnmap(&Ctx->PinSda);
    TlmmPinUnmap(&Ctx->PinScl);
    TlmmPinUnmap(&Ctx->PinIrq);
    TlmmPinUnmap(&Ctx->PinReset);
    TlmmPinUnmap(&Ctx->PinAvdd);
}

/* ---- Polling thread -------------------------------------------------------- */

/* First finger down = left button; it keeps the mouse until it lifts. */
static VOID MouseReport(PDEVICE_CONTEXT Ctx)
{
    MOUSE_REPORT m;
    HID_XFER_PACKET pkt;
    NTSTATUS status;
    BOOLEAN change = FALSE;
    UCHAR i;

    if (Ctx->MouseDown && !(Ctx->ActiveMask & (1u << Ctx->MouseId))) {
        Ctx->MouseDown = FALSE;
        change = TRUE;
    } else if (!Ctx->MouseDown && Ctx->ActiveMask != 0) {
        for (i = 0; !(Ctx->ActiveMask & (1u << i)); i++) {
        }
        Ctx->MouseId = i;
        Ctx->MouseDown = TRUE;
        change = TRUE;
    } else if (!Ctx->MouseDown) {
        return;
    }
    m.ReportId = REPORTID_MOUSE;
    m.Buttons = Ctx->MouseDown ? 1 : 0;
    m.X = Ctx->LastX[Ctx->MouseId];
    m.Y = Ctx->LastY[Ctx->MouseId];
    pkt.reportBuffer = (PUCHAR)&m;
    pkt.reportBufferLen = sizeof(m);
    pkt.reportId = REPORTID_MOUSE;
    status = VhfReadReportSubmit(Ctx->Vhf, &pkt);
    if (change && Ctx->RawLogged < 2000) {
        LogPrint("mouse %s x=%u y=%u submit=%08x\n", m.Buttons ? "down" : "up  ", m.X, m.Y, status);
    }
}

/* ---- Gestures --------------------------------------------------------------- */

static VOID Submit(PDEVICE_CONTEXT Ctx, UCHAR Id, PVOID Report, ULONG Len)
{
    HID_XFER_PACKET pkt;

    pkt.reportBuffer = (PUCHAR)Report;
    pkt.reportBufferLen = Len;
    pkt.reportId = Id;
    VhfReadReportSubmit(Ctx->Vhf, &pkt);
}

static VOID SendBack(PDEVICE_CONTEXT Ctx)
{
    UCHAR r[2] = { REPORTID_CONSUMER, 1 };

    Submit(Ctx, REPORTID_CONSUMER, r, sizeof(r));
    SleepMs(15);
    r[1] = 0;
    Submit(Ctx, REPORTID_CONSUMER, r, sizeof(r));
    LogPrint("gesture: back\n");
}

static VOID SendRightClick(PDEVICE_CONTEXT Ctx, USHORT X, USHORT Y)
{
    MOUSE_REPORT m;

    m.ReportId = REPORTID_MOUSE;
    m.Buttons = 0;
    m.X = X;
    m.Y = Y;
    Submit(Ctx, REPORTID_MOUSE, &m, sizeof(m));
    SleepMs(15);
    m.Buttons = 2;
    Submit(Ctx, REPORTID_MOUSE, &m, sizeof(m));
    SleepMs(30);
    m.Buttons = 0;
    Submit(Ctx, REPORTID_MOUSE, &m, sizeof(m));
    LogPrint("gesture: right click x=%u y=%u\n", X, Y);
}

static VOID DropFinger(TOUCH_REPORT *Rpt, ULONG Index)
{
    Rpt->Count--;
    if (Index < Rpt->Count) {
        RtlMoveMemory(&Rpt->Finger[Index], &Rpt->Finger[Index + 1], (Rpt->Count - Index) * sizeof(Rpt->Finger[0]));
    }
    RtlZeroMemory(&Rpt->Finger[Rpt->Count], sizeof(Rpt->Finger[0]));
}

/*
 * Looks at one frame before Windows gets it; may take contacts out of it. Old / New = contacts down in the last / this frame.
 * Edge: the contact is held back until it is clear what it is, then swallowed (back), replayed (tap) or passed on (scrolling).
 * Two-finger tap: both contacts are passed on at once so that pinch and scroll do not lag; when the tap is recognized they are
 * cancelled with Confidence = 0, so no left click comes out of them.
 */
static VOID Gestures(PDEVICE_CONTEXT Ctx, TOUCH_REPORT *Rpt, USHORT Old, USHORT New, ULONGLONG Now)
{
    GESTURE *g = &Ctx->Gesture;
    ULONG i, dx, dy;

    if (g->Swallow) {                                   /* rest of a finished gesture, until every finger is up */
        Rpt->Count = 0;
        if (New == 0) {
            g->Swallow = FALSE;
        }
        return;
    }

    /* two-finger tap */
    if (Old == 0 && New != 0) {
        g->TapStart = Now;
        g->TapIds = 0;
        g->TapOk = TRUE;
    }
    for (i = 0; g->TapOk && i < Rpt->Count; i++) {
        TOUCH_FINGER *f = &Rpt->Finger[i];
        if (!(f->Tip & FINGER_TIP)) {
            continue;
        }
        if (!(g->TapIds & (1u << f->Id))) {
            g->TapIds |= (USHORT)(1u << f->Id);
            g->TapX[f->Id] = f->X;
            g->TapY[f->Id] = f->Y;
        }
        dx = f->X > g->TapX[f->Id] ? f->X - g->TapX[f->Id] : g->TapX[f->Id] - f->X;
        dy = f->Y > g->TapY[f->Id] ? f->Y - g->TapY[f->Id] : g->TapY[f->Id] - f->Y;
        if (dx > TAP_SLOP || dy > TAP_SLOP || Now - g->TapStart > TAP_TIME) {
            g->TapOk = FALSE;
        }
    }
    if (g->TapOk && (Old & ~New) != 0) {                /* the first finger lifts */
        ULONG n = 0, sx = 0, sy = 0;
        for (i = 0; i < TS_MAX_CONTACTS; i++) {
            if (g->TapIds & (1u << i)) {
                n++;
                sx += g->TapX[i];
                sy += g->TapY[i];
            }
        }
        g->TapOk = FALSE;
        if (n == 2 && Now - g->TapStart <= TAP_TIME) {
            TOUCH_REPORT c = *Rpt;
            for (i = 0; i < c.Count; i++) {
                c.Finger[i].Tip = FINGER_TIP;           /* still down, but not meant */
            }
            if (c.Count != 0 && g->EdgeState == EDGE_NONE) {
                Submit(Ctx, REPORTID_TOUCH, &c, sizeof(c));
                SleepMs(8);
                for (i = 0; i < c.Count; i++) {
                    c.Finger[i].Tip = 0;
                }
                c.ScanTime = (USHORT)(c.ScanTime + 80);
                Submit(Ctx, REPORTID_TOUCH, &c, sizeof(c));
                SleepMs(15);
            }
            Rpt->Count = 0;
            g->EdgeState = EDGE_NONE;
            g->Swallow = New != 0;
            SendRightClick(Ctx, (USHORT)(sx / 2), (USHORT)(sy / 2));
            return;
        }
    }

    /* back from the left edge: only a single finger */
    for (i = 0; i < Rpt->Count; i++) {
        TOUCH_FINGER *f = &Rpt->Finger[i];
        if (g->EdgeState == EDGE_NONE) {
            if (Old == 0 && New == (1u << f->Id) && (f->Tip & FINGER_TIP) && f->X < EDGE_ZONE) {
                g->EdgeState = EDGE_HELD;
                g->EdgeId = f->Id;
                g->EdgeX = f->X;
                g->EdgeY = f->Y;
                g->EdgeStart = Now;
                DropFinger(Rpt, i);
            }
            return;
        }
        if (f->Id != g->EdgeId) {
            continue;
        }
        dx = f->X > g->EdgeX ? f->X - g->EdgeX : 0;
        dy = f->Y > g->EdgeY ? f->Y - g->EdgeY : g->EdgeY - f->Y;
        if (f->Tip & FINGER_TIP) {
            if (dx > EDGE_SWIPE) {
                g->EdgeState = EDGE_BACK;
            } else if (g->EdgeState == EDGE_BACK && dx < EDGE_RETURN) {
                g->EdgeState = EDGE_CANCELLED;
            } else if (g->EdgeState == EDGE_HELD &&
                       ((dy > EDGE_SLOP && dy > dx) || Now - g->EdgeStart > EDGE_HOLD || New != (1u << f->Id))) {
                g->EdgeState = EDGE_NONE;               /* a normal touch: Windows sees it from here on */
                return;
            }
            DropFinger(Rpt, i);
            return;
        }
        if (g->EdgeState == EDGE_HELD) {                /* a tap: give Windows the touch-down it has not seen */
            TOUCH_REPORT d = *Rpt;
            d.Finger[i].Tip = FINGER_TIP | FINGER_CONF;
            Submit(Ctx, REPORTID_TOUCH, &d, sizeof(d));
            SleepMs(15);
            Rpt->ScanTime = (USHORT)(Rpt->ScanTime + 150);
        } else {
            BOOLEAN back = g->EdgeState == EDGE_BACK;
            DropFinger(Rpt, i);
            if (back) {
                SendBack(Ctx);
            }
        }
        g->EdgeState = EDGE_NONE;
        return;
    }
}

static VOID TouchProcess(PDEVICE_CONTEXT Ctx, const UCHAR *Buf, ULONGLONG ReadTime)
{
    TOUCH_REPORT rpt;
    HID_XFER_PACKET pkt;
    ULONG i, n = 0, slots;
    USHORT mask = 0, old = Ctx->ActiveMask;

    RtlZeroMemory(&rpt, sizeof(rpt));
    rpt.ReportId = REPORTID_TOUCH;

    {
        ULONG td = Buf[2] & 0x0F;
        /* like Linux focaltech: point count 0 (or a 0xff idle frame) = everything released;
           otherwise parse every slot (a remaining finger need not be in slot 0) */
        slots = (td == 0 || td > TS_MAX_CONTACTS) ? 0 : TS_MAX_CONTACTS;
    }
    for (i = 0; i < slots; i++) {
        const UCHAR *p = Buf + 3 + 6 * i;
        UCHAR event = p[0] >> 6;
        UCHAR id = p[2] >> 4;
        ULONG x = ((ULONG)(p[0] & 0x0F) << 8) | p[1];
        ULONG y = ((ULONG)(p[2] & 0x0F) << 8) | p[3];
        ULONG xf = (x << 2) | (p[4] >> 6);           /* + 2 fraction bits each (v0.9 analysis) */
        ULONG yf = (y << 2) | ((p[4] >> 4) & 3);
        BOOLEAN down = (event != 1);                /* 0 down, 1 up, 2 contact, 3 none */

        if (id >= TS_MAX_CONTACTS || event == 3) {
            continue;
        }
        /* the fw keeps an "up" slot for many frames: report the lift only once */
        if (!down && !(Ctx->ActiveMask & (1u << id))) {
            continue;
        }
        if (x > Ctx->MaxRawX || y > Ctx->MaxRawY) {
            Ctx->MaxRawX = max(Ctx->MaxRawX, x);
            Ctx->MaxRawY = max(Ctx->MaxRawY, y);
            if (Ctx->RawLogged < 2000) {
                Ctx->RawLogged++;
                LogPrint("max raw x=%u y=%u\n", Ctx->MaxRawX, Ctx->MaxRawY);
            }
        }
        /* log every touch-down / lift with raw bytes of that slot */
        if ((!down || !(Ctx->ActiveMask & (1u << id))) && Ctx->RawLogged < 2000) {
            Ctx->RawLogged++;
            LogPrint("%s id=%u x=%u y=%u raw=%02x %02x %02x %02x %02x %02x td=%02x\n",
                     event == 1 ? "up  " : "down", id, x, y, p[0], p[1], p[2], p[3], p[4], p[5], Buf[2]);
        }
        rpt.Finger[n].Tip = (UCHAR)(down ? FINGER_TIP | FINGER_CONF : FINGER_CONF);
        rpt.Finger[n].Id = id;
        rpt.Finger[n].X = (USHORT)min(xf, (ULONG)MAXX);
        rpt.Finger[n].Y = (USHORT)min(yf, (ULONG)MAXY);
        Ctx->LastX[id] = rpt.Finger[n].X;
        Ctx->LastY[id] = rpt.Finger[n].Y;
        if (down) {
            mask |= (USHORT)(1u << id);
        }
        n++;
    }
    /* contacts that vanished without an "up" event: report them lifted */
    for (i = 0; i < TS_MAX_CONTACTS && n < TS_MAX_CONTACTS; i++) {
        BOOLEAN inReport = FALSE;
        ULONG j;

        if (!(Ctx->ActiveMask & (1u << i)) || (mask & (1u << i))) {
            continue;
        }
        for (j = 0; j < n; j++) {
            inReport |= (rpt.Finger[j].Id == i);
        }
        if (!inReport) {
            rpt.Finger[n].Tip = FINGER_CONF;
            rpt.Finger[n].Id = (UCHAR)i;
            rpt.Finger[n].X = Ctx->LastX[i];
            rpt.Finger[n].Y = Ctx->LastY[i];
            n++;
        }
    }
    Ctx->ActiveMask = mask;
    rpt.Count = (UCHAR)n;
    rpt.ScanTime = (USHORT)(ReadTime / 1000);           /* interrupt time is in 100 ns */

    if (!Ctx->VhfStarted) {
        return;
    }
    if (Ctx->MouseMode) {
        MouseReport(Ctx);
        return;
    }
    if (Ctx->GesturesOn) {
        Gestures(Ctx, &rpt, old, mask, ReadTime);
    }
    if (rpt.Count == 0) {
        return;
    }
    pkt.reportBuffer = (PUCHAR)&rpt;
    pkt.reportBufferLen = sizeof(rpt);
    pkt.reportId = REPORTID_TOUCH;
    VhfReadReportSubmit(Ctx->Vhf, &pkt);
}

static KSTART_ROUTINE TouchThread;

static VOID TouchThread(PVOID Context)
{
    PDEVICE_CONTEXT Ctx = (PDEVICE_CONTEXT)Context;
    UCHAR buf[FTS_TOUCH_DATA_LEN];
    LARGE_INTEGER period;
    ULONG errors = 0, polls = 0, reads = 0, statPolls = 0;
    LONG64 rdSum = 0, rdMax = 0, statT0 = (LONG64)KeQueryInterruptTime();
    BOOLEAN wasTouching = FALSE;
    ULONGLONG readTime = 0, lastRead = 0, lastChange = KeQueryInterruptTime();
    UCHAR prev[FTS_TOUCH_DATA_LEN];
    ULONG dups = 0, irqAtRead = 0;
    LONG64 gapMin = MAXLONG64, gapMax = 0;

    period.QuadPart = -10000LL * 5; /* 5 ms idle, 2 ms while touching */
    ExSetTimerResolution(10000, TRUE);                  /* 1 ms, for the 2 ms touch period */
    LogPrint("thread started\n");

    while (KeWaitForSingleObject(&Ctx->StopEvent, Executive, KernelMode, FALSE, &period) == STATUS_TIMEOUT) {
        NTSTATUS status;
        BOOLEAN irqLow = !TlmmGetInput(&Ctx->PinIrq);

        polls++;
        if ((polls % 200) == 0 && !wasTouching) {
            LogImportFile();
        }
        /* Read on IRQ assertion, while fingers are down, and every ~100 ms as a fallback. */
        if (!irqLow && !wasTouching && (polls % 20) != 0) {
            continue;
        }
        if (irqLow) {
            irqAtRead++;
        }
        /* frozen controller: a contact frame unchanged for 500 ms -> release + reset (v0.15) */
        if (wasTouching && KeQueryInterruptTime() - lastChange > 5000000ULL) {
            UCHAR none[FTS_TOUCH_DATA_LEN];
            LogPrint("watchdog: contact frame unchanged for 500 ms - releasing, resetting the controller\n");
            RtlFillMemory(none, sizeof(none), 0xFF);
            none[2] = 0;                                /* point count 0 = release everything */
            TouchProcess(Ctx, none, KeQueryInterruptTime());
            wasTouching = FALSE;
            TlmmSetOutput(&Ctx->PinReset, FALSE);
            SleepMs(20);
            TlmmSetOutput(&Ctx->PinReset, TRUE);
            SleepMs(250);
            lastChange = KeQueryInterruptTime();
            RtlFillMemory(prev, sizeof(prev), 0);
            continue;
        }
        {
            LONG64 r0 = (LONG64)KeQueryInterruptTime();
            if (lastRead != 0 && wasTouching) {
                LONG64 gap = r0 - (LONG64)lastRead;
                gapMin = min(gapMin, gap);
                gapMax = max(gapMax, gap);
            }
            lastRead = (ULONGLONG)r0;
            readTime = (ULONGLONG)r0;
            status = GeniI2cReadReg(&Ctx->Bus, TS_I2C_ADDR, 0x00, buf, sizeof(buf));
            LONG64 dt = (LONG64)KeQueryInterruptTime() - r0;   /* 100 ns */
            rdSum += dt;
            if (dt > rdMax) {
                rdMax = dt;
            }
            reads++;
        }
        /* rate stats once per second while touching (diagnostics for slow touch drags) */
        {
            LONG64 now = (LONG64)KeQueryInterruptTime();
            if (now - statT0 >= 10000000LL) {
                if (wasTouching && reads) {
                    LogPrint("rate: %u polls, %u reads/s, read avg %lld us max %lld us, same-frame %u, irq low %u, gap %lld..%lld us\n",
                             polls - statPolls, reads, rdSum / reads / 10, rdMax / 10, dups, irqAtRead,
                             gapMin == MAXLONG64 ? 0 : gapMin / 10, gapMax / 10);
                }
                dups = 0;
                irqAtRead = 0;
                gapMin = MAXLONG64;
                gapMax = 0;
                statT0 = now;
                statPolls = polls;
                reads = 0;
                rdSum = 0;
                rdMax = 0;
            }
        }
        if (!NT_SUCCESS(status)) {
            if (errors++ < 20) {
                LogPrint("read error %08x irq=%08x\n", status, Ctx->Bus.LastIrqStatus);
            }
            continue;
        }
        if (wasTouching && RtlCompareMemory(buf, prev, sizeof(buf)) == sizeof(buf)) {
            dups++;
        }
        if (RtlCompareMemory(buf, prev, sizeof(buf)) != sizeof(buf)) {
            lastChange = KeQueryInterruptTime();
        }
        RtlCopyMemory(prev, buf, sizeof(buf));
        {
            static ULONGLONG dumpUntil;
            static ULONG dumpLines;
            ULONGLONG now = KeQueryInterruptTime();
            if (!wasTouching && (buf[2] & 0x0F) != 0 && (buf[2] & 0x0F) <= TS_MAX_CONTACTS) {
                dumpUntil = now + 30000000ULL;          /* 3 s */
                dumpLines = 0;                          /* every touch gets its dump */
            }
            if (now < dumpUntil && dumpLines < 200) {
                dumpLines++;
                LogPrint("raw %llu: %02x %02x %02x %02x %02x %02x\n", (now / 10000) % 100000,
                         buf[3], buf[4], buf[5], buf[6], buf[7], buf[8]);
            }
        }
        wasTouching = ((buf[2] & 0x0F) != 0 && (buf[2] & 0x0F) <= TS_MAX_CONTACTS) || Ctx->ActiveMask != 0;
        TouchProcess(Ctx, buf, readTime);
        period.QuadPart = -10000LL * 5;
    }
    ExSetTimerResolution(0, FALSE);
    LogPrint("thread exit (polls=%u errors=%u)\n", polls, errors);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS TouchThreadStart(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS status;

    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    status = PsCreateSystemThread(&Ctx->ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, TouchThread, Ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = ObReferenceObjectByHandle(Ctx->ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                       (PVOID *)&Ctx->Thread, NULL);
    ZwClose(Ctx->ThreadHandle);
    Ctx->ThreadHandle = NULL;
    return status;
}

VOID TouchThreadStop(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Thread != NULL) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->Thread);
        Ctx->Thread = NULL;
    }
}
