/*
 * Diagnostics for the spes UEFI: log mirror in Android's ramoops and a register dump.
 *
 * Every LOG() line is also appended to the ramoops "console" zone, in the format fs/pstore/ram_core.c
 * expects, so after a warm reset Android shows it as /sys/fs/pstore/console-ramoops-0 (or
 * /proc/last_kmsg). Addresses from the spes DT [measured]: ramoops@5D000000 size 0x400000,
 * record-size 0x80000, console-size 0x100000, pmsg-size 0x200000, no ftrace, no ECC. The dump zone
 * comes first (size - console - pmsg = 0x100000), then console, then pmsg.
 */
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/PeCoffGetEntryPointLib.h>
#include <Library/PrintLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/Cpu.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PciIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/Usb2HostController.h>
#include <Protocol/UsbIo.h>
#include "SpesOtg.h"

#define RAMOOPS_CONSOLE       0x5D100000UL
#define RAMOOPS_PMSG          0x5D200000UL       /* second place for the final copies: own header */
#define PERSISTENT_RAM_SIG    0x43474244U          /* "DBGC" */

typedef struct {
  UINT32  Sig;
  UINT32  Start;                                   /* next write offset */
  UINT32  Size;                                    /* bytes valid */
  UINT8   Data[];
} PERSISTENT_RAM_BUFFER;

/*
 * DRAM is not refreshed during a reset and some bits decay, so every line goes into 16 copies in two zones
 * (each zone has its own header) as it is logged; tools/android/ramlog.py takes a bitwise majority vote.
 */
#define LOG_COPIES       16
#define LOG_COPY_STRIDE  0x8000

STATIC PERSISTENT_RAM_BUFFER  *mZones[] = {
  (PERSISTENT_RAM_BUFFER *)RAMOOPS_CONSOLE, (PERSISTENT_RAM_BUFFER *)RAMOOPS_PMSG
};
STATIC BOOLEAN  mRamReady;
STATIC UINTN    mRamPos;

VOID RamLogAppend(CONST CHAR8 *Str, UINTN Len)
{
  UINTN  z, c;
  UINT8  *d;

  if (!mRamReady) {
    for (z = 0; z < ARRAY_SIZE (mZones); z++) {
      ZeroMem (mZones[z]->Data, LOG_COPIES * LOG_COPY_STRIDE);
      mZones[z]->Sig   = PERSISTENT_RAM_SIG;
      mZones[z]->Size  = LOG_COPIES * LOG_COPY_STRIDE;
      mZones[z]->Start = mZones[z]->Size;
      WriteBackDataCacheRange (mZones[z], sizeof (PERSISTENT_RAM_BUFFER) + LOG_COPIES * LOG_COPY_STRIDE);
    }
    mRamReady = TRUE;
  }
  if (mRamPos + Len > LOG_COPY_STRIDE) {
    return;                                        /* full: keep the start of the log */
  }
  for (z = 0; z < ARRAY_SIZE (mZones); z++) {
    for (c = 0; c < LOG_COPIES; c++) {
      d = mZones[z]->Data + c * LOG_COPY_STRIDE + mRamPos;
      CopyMem (d, Str, Len);
      WriteBackDataCacheRange (d, Len);
    }
  }
  mRamPos += Len;
}

/*
 * Save the log as \spes-uefi.log on the test SD card (tools/winpe/mkcard.sh): unlike ramoops it survives any
 * reset. Only a volume that has \sources\boot.wim is written, which no internal partition of the phone has.
 * Call at TPL_APPLICATION.
 */
VOID CardLogSave(CONST CHAR8 *Log, UINTN Len)
{
  STATIC EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *card;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL         *fs;
  EFI_FILE_PROTOCOL                       *root, *f;
  EFI_HANDLE                              *h = NULL;
  UINTN                                   n = 0, i;

  if (card == NULL) {
    STATIC BOOLEAN         tried;
    EFI_BLOCK_IO_PROTOCOL  *bio;

    if (tried) {
      return;                                       /* no card: do not search on every log line */
    }
    tried = TRUE;
    /* BDS connects file systems only when it boots: bind FAT to the SD card (512-byte blocks, UFS has 4096) */
    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &n, &h))) {
      for (i = 0; i < n; i++) {
        if (!EFI_ERROR (gBS->HandleProtocol (h[i], &gEfiBlockIoProtocolGuid, (VOID **)&bio)) &&
            bio->Media->BlockSize == 512 && bio->Media->MediaPresent) {
          gBS->ConnectController (h[i], NULL, NULL, TRUE);
        }
      }
      FreePool (h);
      h = NULL;
      n = 0;
    }
    if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &n, &h))) {
      return;
    }
    for (i = 0; i < n && card == NULL; i++) {
      if (EFI_ERROR (gBS->HandleProtocol (h[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&fs)) ||
          EFI_ERROR (fs->OpenVolume (fs, &root))) {
        continue;
      }
      if (!EFI_ERROR (root->Open (root, &f, L"\\sources\\boot.wim", EFI_FILE_MODE_READ, 0))) {
        f->Close (f);
        card = fs;
      }
      root->Close (root);
    }
    FreePool (h);
    LOG ("card log: %u file systems, card %a\n", (UINT32)n, card != NULL ? "found" : "NOT found");
    if (card == NULL) {
      return;
    }
  }
  if (EFI_ERROR (card->OpenVolume (card, &root))) {
    return;
  }
  /* the log only grows, so rewriting from the start never leaves a stale tail within one boot */
  if (!EFI_ERROR (root->Open (root, &f, L"\\spes-uefi.log", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    STATIC BOOLEAN fresh = TRUE;
    if (fresh) {
      f->Delete (f);                                /* from an earlier boot */
      f = NULL;
    }
    fresh = FALSE;
    if (f != NULL) {
      f->Close (f);
    }
  }
  if (!EFI_ERROR (root->Open (root, &f, L"\\spes-uefi.log",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0))) {
    f->Write (f, &Len, (VOID *)Log);
    f->Flush (f);
    f->Close (f);
  }
  root->Close (root);
}

/* ---- self-test watchdog -------------------------------------------------------- */

#define APSS_WDT        0x0F017000UL               /* qcom,msm-watchdog, 32765 Hz */
#define WDT_RST         0x04
#define WDT_EN          0x08
#define WDT_BARK_TIME   0x10
#define WDT_BITE_TIME   0x14
#define WDT_HZ          32765U

STATIC UINTN  mPetsLeft;

STATIC VOID EFIAPI WdtPet(IN EFI_EVENT Event, IN VOID *Context)
{
  if (mPetsLeft > 0) {
    mPetsLeft--;
    MmioWrite32 (APSS_WDT + WDT_RST, 1);
  }
}

/* Reset the SoC if the self-test hangs: 25 s without a pet, at most Seconds in total */
VOID DiagWatchdogStart(UINTN Seconds)
{
  EFI_EVENT  ev;

  mPetsLeft = Seconds / 5;
  MmioWrite32 (APSS_WDT + WDT_EN, 0);
  MmioWrite32 (APSS_WDT + WDT_BARK_TIME, 24 * WDT_HZ);
  MmioWrite32 (APSS_WDT + WDT_BITE_TIME, 25 * WDT_HZ);
  MmioWrite32 (APSS_WDT + WDT_RST, 1);
  MmioWrite32 (APSS_WDT + WDT_EN, 1);
  LOG ("wdt: en=%x bark=%x bite=%x\n", MmioRead32 (APSS_WDT + WDT_EN),
       MmioRead32 (APSS_WDT + WDT_BARK_TIME), MmioRead32 (APSS_WDT + WDT_BITE_TIME));
  if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_NOTIFY, WdtPet, NULL, &ev))) {
    gBS->SetTimer (ev, TimerPeriodic, EFI_TIMER_PERIOD_SECONDS (5));
  }
}

/* ---- dumps --------------------------------------------------------------------- */

#define GCC             0x01400000UL
#define DWC3            0x04E00000UL
#define QSCRATCH        (DWC3 + 0xF8800)
#define HSPHY           0x01613000UL

STATIC VOID DumpMmio(CONST CHAR8 *Name, UINTN Base, CONST UINT32 *Off, UINTN Count)
{
  UINTN  i;

  for (i = 0; i < Count; i++) {
    LOG ("%a+%05x=%08x\n", Name, Off[i], MmioRead32 (Base + Off[i]));
  }
}

VOID DiagGpio(CONST CHAR8 *When)
{
  STATIC CONST struct { UINT16 Pin; UINT32 Tile; } Pins[] = {
    { 4, 0x100000 }, { 5, 0x100000 }, { 6, 0x100000 }, { 7, 0x100000 }, { 66, 0x100000 },
    { 80, 0x100000 }, { 86, 0x100000 }, { 98, 0x500000 }, { 105, 0x500000 }
  };
  UINTN  i, a;

  for (i = 0; i < ARRAY_SIZE (Pins); i++) {
    a = 0x00400000UL + Pins[i].Tile + Pins[i].Pin * 0x1000UL;
    LOG ("%a gpio%u ctl=%08x io=%x\n", When, Pins[i].Pin, MmioRead32 (a), MmioRead32 (a + 4));
  }
}

STATIC BOOLEAN UsbCoreOn(VOID)
{
  /* a read with the GDSC or a clock off hangs the bus */
  return (MmioRead32 (GCC + 0x1A004) & BIT31) != 0 && (MmioRead32 (GCC + 0x1A010) & BIT31) == 0 &&
         (MmioRead32 (GCC + 0x1A084) & BIT31) == 0;
}

/* log the XHCI root ports whenever they change (PORTSC: 1 = connected, 2 = enabled, speed in bits 13:10) */
UINT32 DiagUsbPorts(UINT32 *Port2)
{
  STATIC UINT32  last[2];
  UINT32         p0, p1;

  *Port2 = 0;
  if (!UsbCoreOn ()) {
    return 0;
  }
  p0 = MmioRead32 (DWC3 + 0x420);
  p1 = MmioRead32 (DWC3 + 0x430);
  if (p0 != last[0] || p1 != last[1]) {
    LOG ("usb ports: %08x %08x usbcmd=%x usbsts=%x gctl=%08x\n", p0, p1, MmioRead32 (DWC3 + 0x20),
         MmioRead32 (DWC3 + 0x24), MmioRead32 (DWC3 + 0xC110));
    last[0] = p0;
    last[1] = p1;
  }
  *Port2 = p1;
  return p0;
}

STATIC VOID DumpHandles(CONST CHAR8 *Name, EFI_GUID *Guid)
{
  EFI_HANDLE  *h = NULL;
  UINTN       n = 0, i;
  CHAR16      *t;

  gBS->LocateHandleBuffer (ByProtocol, Guid, NULL, &n, &h);
  LOG ("%a: %u handles\n", Name, (UINT32)n);
  for (i = 0; i < n && i < 48; i++) {
    t = ConvertDevicePathToText (DevicePathFromHandle (h[i]), TRUE, TRUE);
    LOG ("  %s\n", t != NULL ? t : L"(no path)");
    if (t != NULL) {
      FreePool (t);
    }
  }
  if (h != NULL) {
    FreePool (h);
  }
}

VOID DiagUsb(VOID)
{
  STATIC CONST UINT32  Gcc[] = { 0x1A004, 0x1A010, 0x1A014, 0x1A018, 0x1A054, 0x1A058, 0x1A080, 0x1A084, 0x1D008, 0x9F000 };
  STATIC CONST UINT32  Core[] = {
    0x0000, 0x0004, 0x0020, 0x0024, 0x0038, 0x0058,       /* CAPLENGTH HCSPARAMS1 USBCMD USBSTS CRCR CONFIG */
    0x0420, 0x0430,                                       /* PORTSC 1, 2 */
    0xC100, 0xC110, 0xC118, 0xC120, 0xC12C, 0xC200, 0xC2C0, 0xC700, 0xC704, 0xC70C
  };                                                      /* GSBUSCFG0 GCTL GSTS GSNPSID GUCTL GUSB2PHYCFG GUSB3PIPECTL DCFG DCTL DSTS */
  STATIC CONST UINT32  Qs[] = { 0x08, 0x10, 0x28, 0x30, 0x58 };
  STATIC CONST UINT32  Phy[] = { 0x3C, 0x50, 0x54, 0x58, 0x5C, 0x60, 0x64, 0x6C, 0x70, 0x74, 0x94, 0xA0 };

  DumpMmio ("gcc", GCC, Gcc, ARRAY_SIZE (Gcc));
  if (!UsbCoreOn ()) {
    LOG ("usb: core is off\n");
  } else {
    DumpMmio ("dwc3", DWC3, Core, ARRAY_SIZE (Core));
    DumpMmio ("qscr", QSCRATCH, Qs, ARRAY_SIZE (Qs));
  }
  if ((MmioRead32 (GCC + 0x1D008) & BIT31) == 0) {
    DumpMmio ("hsphy", HSPHY, Phy, ARRAY_SIZE (Phy));
  }
  DumpHandles ("PciIo", &gEfiPciIoProtocolGuid);
  DumpHandles ("Usb2Hc", &gEfiUsb2HcProtocolGuid);
  DumpHandles ("UsbIo", &gEfiUsbIoProtocolGuid);
  DumpHandles ("BlockIo", &gEfiBlockIoProtocolGuid);
}

/* which layer shows the boot picture, and the panel timing: SpesGpuW (drivers/SpesGpuW/disp.c) relies on both */
VOID DiagMdp(VOID)
{
  STATIC CONST UINT32  Ctl[]  = { 0x2000, 0x2004, 0x2008, 0x200C, 0x2010, 0x2014, 0x2018, 0x2024, 0x2040, 0x20F0, 0x20F4 };
  STATIC CONST struct { CONST CHAR8 *Name; UINT32 Base; } Pipe[] = { { "VIG0", 0x5000 }, { "DMA0", 0x25000 }, { "DMA1", 0x27000 } };
  STATIC CONST UINT32  Intf[] = { 0x6B800, 0x6B804, 0x6B808, 0x6B80C, 0x6B810, 0x6B814, 0x6B818, 0x6B81C, 0x6B820, 0x6B83C };
  CONST UINTN          Mdp = 0x05E00000UL;
  UINTN                i, b;

  for (i = 0; i < ARRAY_SIZE (Ctl); i++) {
    LOG ("mdp+%05x=%08x\n", Ctl[i], MmioRead32 (Mdp + Ctl[i]));
  }
  for (i = 0; i < ARRAY_SIZE (Pipe); i++) {
    b = Mdp + Pipe[i].Base;
    LOG ("mdp %a size=%08x out=%08x addr0=%08x stride=%08x fmt=%08x unpack=%08x op=%08x\n", Pipe[i].Name, MmioRead32 (b),
         MmioRead32 (b + 0x0C), MmioRead32 (b + 0x14), MmioRead32 (b + 0x24), MmioRead32 (b + 0x30), MmioRead32 (b + 0x34), MmioRead32 (b + 0x38));
  }
  for (i = 0; i < ARRAY_SIZE (Intf); i++) {
    LOG ("mdp intf+%05x=%08x\n", Intf[i], MmioRead32 (Mdp + Intf[i]));
  }
}

/* whole disks behind a USB device path */
UINTN DiagUsbDisks(VOID)
{
  EFI_HANDLE                *h = NULL;
  EFI_BLOCK_IO_PROTOCOL     *bio;
  EFI_DEVICE_PATH_PROTOCOL  *dp;
  UINTN                     n = 0, i, disks = 0;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &n, &h))) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (EFI_ERROR (gBS->HandleProtocol (h[i], &gEfiBlockIoProtocolGuid, (VOID **)&bio)) ||
        bio->Media->LogicalPartition || !bio->Media->MediaPresent) {
      continue;
    }
    for (dp = DevicePathFromHandle (h[i]); dp != NULL && !IsDevicePathEnd (dp); dp = NextDevicePathNode (dp)) {
      if (DevicePathType (dp) == MESSAGING_DEVICE_PATH && DevicePathSubType (dp) == MSG_USB_DP) {
        disks++;
        break;
      }
    }
  }
  FreePool (h);
  return disks;
}

/*
 * Whole disks in total (spes UFS alone = 6 LUNs) and the size in MB of the first one that is neither USB nor
 * one of those LUNs, judged by 512-byte blocks: UFS LUNs use 4096, an SD card 512. 0 = no SD card.
 */
UINTN DiagDisks(UINT32 *SdMb)
{
  EFI_HANDLE             *h = NULL;
  EFI_BLOCK_IO_PROTOCOL  *bio;
  UINTN                  n = 0, i, disks = 0;

  *SdMb = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &n, &h))) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    if (EFI_ERROR (gBS->HandleProtocol (h[i], &gEfiBlockIoProtocolGuid, (VOID **)&bio)) || bio->Media->LogicalPartition) {
      continue;
    }
    disks++;
    if (bio->Media->BlockSize == 512 && bio->Media->MediaPresent && *SdMb == 0 && DiagUsbDisks () == 0) {
      *SdMb = (UINT32)RShiftU64 (MultU64x32 (bio->Media->LastBlock + 1, 512), 20);
    }
  }
  FreePool (h);
  return disks;
}

/* ---- crash catcher -------------------------------------------------------------- */

/*
 * A crash in some driver normally leaves one small line on the screen. The handler names the driver from a
 * table made in advance (no boot services while the system is in an unknown state), puts it on the screen and
 * in the log, then resumes in CrashSave(), which runs as ordinary code and writes the log to the SD card.
 */
typedef struct {
  UINT64  Base, Size;
  CHAR8   Name[36];
} MODULE;

STATIC MODULE  mModules[220];
STATIC UINTN   mModuleCount, mCrashes;

STATIC VOID ModuleName(EFI_LOADED_IMAGE_PROTOCOL *Li, CHAR8 *Out, UINTN Size)
{
  CHAR8   *pdb = PeCoffLoaderGetPdbPointer (Li->ImageBase), *p;
  CHAR16  *t;

  if (pdb != NULL) {
    for (p = pdb; *p != 0; p++) {
      if (*p == '/' || *p == '\\') {
        pdb = p + 1;
      }
    }
    AsciiStrnCpyS (Out, Size, pdb, Size - 1);
    return;
  }
  t = Li->FilePath != NULL ? ConvertDevicePathToText (Li->FilePath, TRUE, TRUE) : NULL;
  AsciiSPrint (Out, Size, "%s", t != NULL ? t : L"?");
  if (t != NULL) {
    FreePool (t);
  }
}

STATIC CONST CHAR8 *FindModule(UINT64 Addr, UINT64 *Offset)
{
  UINTN  i;

  for (i = 0; i < mModuleCount; i++) {
    if (Addr >= mModules[i].Base && Addr < mModules[i].Base + mModules[i].Size) {
      *Offset = Addr - mModules[i].Base;
      return mModules[i].Name;
    }
  }
  *Offset = Addr;
  return "NO MODULE";
}

STATIC VOID CrashSave(VOID)
{
  EFI_TPL  tpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);

  /* file access needs TPL_CALLBACK; not lower, or the timer that crashed would run again */
  gBS->RestoreTPL (MIN (tpl, TPL_CALLBACK));
  LogToCard ();
  ShowCrash (4, "LOG SAVED ON SD CARD", "HOLD POWER AND VOL UP FOR RECOVERY");
  CpuDeadLoop ();
}

STATIC VOID EFIAPI CrashHandler(IN CONST EFI_EXCEPTION_TYPE Type, IN CONST EFI_SYSTEM_CONTEXT Ctx)
{
  EFI_SYSTEM_CONTEXT_AARCH64  *c = Ctx.SystemContextAArch64;
  UINT64                      *x = &c->X0, fp = c->FP, off, lrOff;
  CONST CHAR8                 *pc = FindModule (c->ELR, &off), *lr = FindModule (c->LR, &lrOff);
  CHAR8                       a[64], b[64];
  UINTN                       i;

  mCrashes++;
  LOG ("crash %u: pc=%lx %a+%lx lr=%lx %a+%lx esr=%lx far=%lx spsr=%lx sp=%lx\n", (UINT32)mCrashes,
       c->ELR, pc, off, c->LR, lr, lrOff, c->ESR, c->FAR, c->SPSR, c->SP);
  AsciiSPrint (a, sizeof (a), "%a %lX", pc, off);
  AsciiSPrint (b, sizeof (b), "LR %a %lX  ESR %lX  FAR %lX", lr, lrOff, c->ESR, c->FAR);
  ShowCrash (mCrashes == 1 ? 0 : 2, a, b);
  if (mCrashes == 1) {
    for (i = 0; i + 3 < 29; i += 4) {
      LOG ("crash: x%u=%lx %lx %lx %lx\n", (UINT32)i, x[i], x[i + 1], x[i + 2], x[i + 3]);
    }
    for (i = 0; i < 14 && fp > 0x40000000ULL && fp < 0x140000000ULL && (fp & 7) == 0; i++) {
      pc = FindModule (((UINT64 *)(UINTN)fp)[1], &off);
      LOG ("crash: caller %a+%lx\n", pc, off);
      fp = ((UINT64 *)(UINTN)fp)[0];
    }
  }
  c->ELR = mCrashes == 1 ? (UINTN)CrashSave : (UINTN)CpuDeadLoop;
}

VOID CrashCatcherInstall(VOID)
{
  EFI_CPU_ARCH_PROTOCOL      *cpu;
  EFI_LOADED_IMAGE_PROTOCOL  *li;
  EFI_HANDLE                 *h = NULL;
  UINTN                      n = 0, i;
  EFI_STATUS                 s = gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &n, &h);

  for (i = 0; !EFI_ERROR (s) && i < n && mModuleCount < ARRAY_SIZE (mModules); i++) {
    if (!EFI_ERROR (gBS->HandleProtocol (h[i], &gEfiLoadedImageProtocolGuid, (VOID **)&li)) && li->ImageBase != NULL) {
      mModules[mModuleCount].Base = (UINTN)li->ImageBase;
      mModules[mModuleCount].Size = li->ImageSize;
      ModuleName (li, mModules[mModuleCount].Name, sizeof (mModules[0].Name));
      mModuleCount++;
    }
  }
  if (h != NULL) {
    FreePool (h);
  }
  s = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&cpu);
  if (!EFI_ERROR (s)) {
    s = cpu->RegisterInterruptHandler (cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, CrashHandler);
  }
  LOG ("crash catcher: %r, %u modules\n", s, (UINT32)mModuleCount);
}
