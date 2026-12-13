/* Shared between SpesOtgDxe.c (I2C, menu) and WinRe.c (WinRE-look menu, touch). */
#ifndef SPES_OTG_H_
#define SPES_OTG_H_

#include <Uefi.h>

#define SPES_SE1_BASE  0x04A84000UL   /* QUP0 SE1: bq2589x@6a, rt1711h@4e */
#define SPES_SE2_BASE  0x04A88000UL   /* QUP0 SE2: focaltech@38 */

typedef struct {
  UINTN   Base;
  UINT32  CbcrOff;     /* GCC offsets of the SE clock branch / RCG */
  UINT32  RcgOff;
  UINT32  VoteBit;     /* bit in GCC_APCS_CLOCK_BRANCH_ENA_VOTE */
} SPES_SE;

extern CONST SPES_SE  gSpesSe1;
extern CONST SPES_SE  gSpesSe2;

VOID       LogAdd (CONST CHAR8 *Fmt, ...);
#define LOG(...)  LogAdd (__VA_ARGS__)

/* MAX77729 Type-C: 1 = we are sink (PC / charger), 2 = source (OTG device), 0 = nothing, 0xFF = no answer */
#define TYPEC_NONE    0
#define TYPEC_SINK    1
#define TYPEC_SOURCE  2
UINT8      TypecPoll (VOID);
CONST CHAR8 *TypecName (UINT8 Cc);
VOID       TypecRegs (UINT8 *Boost, UINT8 *Switch);   /* CNFG_00 (0A = boost on), D+/D- switch (09 = SoC) */

/* Diag.c */
VOID       RamLogAppend (CONST CHAR8 *Str, UINTN Len);
VOID       CardLogSave (CONST CHAR8 *Log, UINTN Len);
VOID       LogToCard (VOID);                  /* SpesOtgDxe.c: CardLogSave if the log grew */
VOID       DiagWatchdogStart (UINTN Seconds);
VOID       DiagGpio (CONST CHAR8 *When);
VOID       DiagUsb (VOID);
VOID       DiagMdp (VOID);
UINTN      DiagUsbDisks (VOID);
UINTN      DiagDisks (UINT32 *SdMb);
UINT32     DiagUsbPorts (UINT32 *Port2);
VOID       CrashCatcherInstall (VOID);
VOID       ShowCrash (UINTN Line, CONST CHAR8 *A, CONST CHAR8 *B);   /* WinRe.c */
VOID       TouchDiag (VOID);                /* WinRe.c */

EFI_STATUS GeniOpen (CONST SPES_SE *Se);
UINTN      GeniSelect (UINTN Base);
EFI_STATUS I2cWrite (UINT8 Addr, CONST UINT8 *Buf, UINT32 Len, BOOLEAN Stop);
EFI_STATUS I2cRead (UINT8 Addr, UINT8 *Buf, UINT32 Len);

/* WinRE-look menu choices (same order as the text menu) */
enum { WINRE_WINDOWS, WINRE_WINDOWS_NOGPU, WINRE_ANDROID, WINRE_RECOVERY, WINRE_FASTBOOT, WINRE_POWEROFF, WINRE_BACK, WINRE_UNAVAILABLE };

/* Show the WinRE-look "Choose an option" page; touch + volume/power keys. Leaves SE1 selected.
   TimeoutSec != 0: count down and return WINRE_WINDOWS unless touched / a key is pressed. */
UINTN WinReMenu (UINTN TimeoutSec);

#endif
