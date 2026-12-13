/*
 * WinRE-look "Choose an option" page for the spes boot menu, with touch.
 *
 * The page is a set of pre-rendered 8-bit grey bitmaps (uefi/winre/mkwinre.py, RAW sections
 * of one FREEFORM file in FvMain). Grey = coverage: each bitmap is blended white over the
 * tile colour (black); focus is a white outline drawn in code.
 * Look, layout, icons and fonts: ntdevlabs/exynos9810-woa tools/twrp-winre (see NOTICE.md).
 *
 * Touch: FocalTech FT5452 @0x38 on QUP0 SE2, polled like drivers/SpesTouch (no firmware
 * download needed; reset pulse only if it does not answer). Keys: Vol+/Vol- move, Power selects.
 */
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/BmpSupportLib.h>
#include <Library/TimerLib.h>
#include <Library/PrintLib.h>
#include <Protocol/GraphicsOutput.h>
#include "SpesOtg.h"
#include "AbSlot.h"

/* FREEFORM file with the RAW sections, see build_spes_uefi.sh */
STATIC EFI_GUID  mWinReGuid = { 0x5d0b7a63, 0x2c84, 0x4e19, { 0xb7, 0x3f, 0x91, 0x0a, 0x6e, 0x52, 0xc4, 0x28 } };

enum { ASSET_HEADER, ASSET_TILE0, ASSET_BACK = ASSET_TILE0 + 6, ASSET_HINT, ASSET_COUNT1, ASSET_COUNT = ASSET_COUNT1 + 9 };

#define TILE_COUNT   6
#define FOCUS_BACK   TILE_COUNT          /* focus index of the back arrow */

/* exynos9810-woa layout (1080 x 1920 theme), rows spread for the 2400 px panel */
#define MARGIN_X     108
#define HEADER_Y     420
#define ROW0_Y       590
#define ROW_PITCH    236
#define BACK_BOX_X   60
#define BACK_BOX_Y   205
#define BACK_BOX     120
#define HINT_BOTTOM  260
#define COUNT_BOTTOM 340                 /* "Starting Windows in N s" above the hint */
#define OUTLINE      3                   /* focus: white outline, black inside */

typedef struct {
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Px;
  UINTN                          W, H;
} ASSET;

STATIC ASSET                         mAsset[ASSET_COUNT];
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;

/* ---- drawing ----------------------------------------------------------------- */

STATIC EFI_STATUS LoadAssets(VOID)
{
  UINTN i, size, bltSize;
  VOID  *bmp;

  for (i = 0; i < ASSET_COUNT; i++) {
    if (mAsset[i].Px != NULL) {
      continue;
    }
    bmp = NULL;
    if (EFI_ERROR (GetSectionFromAnyFv (&mWinReGuid, EFI_SECTION_RAW, i, &bmp, &size)) ||
        EFI_ERROR (TranslateBmpToGopBlt (bmp, size, &mAsset[i].Px, &bltSize, &mAsset[i].H, &mAsset[i].W))) {
      LOG ("winre: asset %u missing\n", (UINT32)i);
      if (bmp != NULL) {
        FreePool (bmp);
      }
      return EFI_NOT_FOUND;
    }
    FreePool (bmp);
  }
  return EFI_SUCCESS;
}

STATIC VOID Fill(UINTN X, UINTN Y, UINTN W, UINTN H, UINT8 Grey)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL c = { Grey, Grey, Grey, 0 };

  mGop->Blt (mGop, &c, EfiBltVideoFill, 0, 0, X, Y, W, H, 0);
}

STATIC VOID FillColor(UINTN X, UINTN Y, UINTN W, UINTN H, UINT8 R, UINT8 G, UINT8 B)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL c = { B, G, R, 0 };

  mGop->Blt (mGop, &c, EfiBltVideoFill, 0, 0, X, Y, W, H, 0);
}

STATIC CONST UINT8 mFont5x7[][5] = {
  [' '] = {0x00, 0x00, 0x00, 0x00, 0x00},
  ['0'] = {0x3E, 0x51, 0x49, 0x45, 0x3E},
  ['1'] = {0x00, 0x42, 0x7F, 0x40, 0x00},
  ['2'] = {0x42, 0x61, 0x51, 0x49, 0x46},
  ['3'] = {0x21, 0x41, 0x45, 0x4B, 0x31},
  ['4'] = {0x18, 0x14, 0x12, 0x7F, 0x10},
  ['5'] = {0x27, 0x45, 0x45, 0x45, 0x39},
  ['6'] = {0x3C, 0x4A, 0x49, 0x49, 0x30},
  ['7'] = {0x01, 0x71, 0x09, 0x05, 0x03},
  ['8'] = {0x36, 0x49, 0x49, 0x49, 0x36},
  ['9'] = {0x06, 0x49, 0x49, 0x29, 0x1E},
  [':'] = {0x00, 0x36, 0x36, 0x00, 0x00},
  ['='] = {0x14, 0x14, 0x14, 0x14, 0x14},
  ['-'] = {0x08, 0x08, 0x08, 0x08, 0x08},
  ['A'] = {0x7E, 0x11, 0x11, 0x11, 0x7E},
  ['B'] = {0x7F, 0x49, 0x49, 0x49, 0x36},
  ['C'] = {0x3E, 0x41, 0x41, 0x41, 0x22},
  ['D'] = {0x7F, 0x41, 0x41, 0x22, 0x1C},
  ['E'] = {0x7F, 0x49, 0x49, 0x49, 0x41},
  ['F'] = {0x7F, 0x09, 0x09, 0x09, 0x01},
  ['G'] = {0x3E, 0x41, 0x49, 0x49, 0x7A},
  ['H'] = {0x7F, 0x08, 0x08, 0x08, 0x7F},
  ['I'] = {0x00, 0x41, 0x7F, 0x41, 0x00},
  ['K'] = {0x7F, 0x08, 0x14, 0x22, 0x41},
  ['L'] = {0x7F, 0x40, 0x40, 0x40, 0x40},
  ['M'] = {0x7F, 0x02, 0x0C, 0x02, 0x7F},
  ['N'] = {0x7F, 0x04, 0x08, 0x10, 0x7F},
  ['O'] = {0x3E, 0x41, 0x41, 0x41, 0x3E},
  ['P'] = {0x7F, 0x09, 0x09, 0x09, 0x06},
  ['R'] = {0x7F, 0x09, 0x19, 0x29, 0x46},
  ['S'] = {0x46, 0x49, 0x49, 0x49, 0x31},
  ['T'] = {0x01, 0x01, 0x7F, 0x01, 0x01},
  ['U'] = {0x3F, 0x40, 0x40, 0x40, 0x3F},
  ['V'] = {0x1F, 0x20, 0x40, 0x20, 0x1F},
  ['W'] = {0x7F, 0x20, 0x18, 0x20, 0x7F},
  ['X'] = {0x63, 0x14, 0x08, 0x14, 0x63},
  ['Y'] = {0x07, 0x08, 0x70, 0x08, 0x07},
  ['Z'] = {0x61, 0x51, 0x49, 0x45, 0x43},
  ['x'] = {0x63, 0x14, 0x08, 0x14, 0x63},
};

STATIC VOID DrawChar(UINTN X, UINTN Y, CHAR8 Ch, UINTN Scale, UINT8 R, UINT8 G, UINT8 B)
{
  UINT8 col, row, bits;
  if (Ch >= 'a' && Ch <= 'z') {
    Ch -= 'a' - 'A';                                     /* the font has capitals only */
  }
  if ((UINTN)(UINT8)Ch >= ARRAY_SIZE (mFont5x7)) {
    Ch = ' ';
  }
  for (col = 0; col < 5; col++) {
    bits = mFont5x7[(UINT8)Ch][col];
    for (row = 0; row < 7; row++) {
      if (bits & (1u << row)) {
        FillColor (X + col * Scale, Y + row * Scale, Scale, Scale, R, G, B);
      }
    }
  }
}

STATIC VOID DrawStr(UINTN X, UINTN Y, CONST CHAR8 *Str, UINTN Scale, UINT8 R, UINT8 G, UINT8 B)
{
  while (*Str != '\0') {
    DrawChar (X, Y, *Str++, Scale, R, G, B);
    X += 6 * Scale;
  }
}

/* white over Bg, weighted by the asset's grey */
STATIC VOID Draw(UINTN Id, UINTN X, UINTN Y, UINT8 Bg)
{
  ASSET *a = &mAsset[Id];
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL *tmp;
  UINTN i, n = a->W * a->H;
  UINT8 v;

  tmp = AllocatePool (n * sizeof (*tmp));
  if (tmp == NULL) {
    return;
  }
  for (i = 0; i < n; i++) {
    v = (UINT8)(Bg + ((255 - Bg) * a->Px[i].Red) / 255);
    tmp[i].Blue = tmp[i].Green = tmp[i].Red = v;
    tmp[i].Reserved = 0;
  }
  mGop->Blt (mGop, tmp, EfiBltBufferToVideo, 0, 0, X, Y, a->W, a->H, a->W * sizeof (*tmp));
  FreePool (tmp);
}

STATIC VOID Frame(UINTN X, UINTN Y, UINTN W, UINTN H, UINT8 Grey)
{
  Fill (X, Y, W, OUTLINE, Grey);
  Fill (X, Y + H - OUTLINE, W, OUTLINE, Grey);
  Fill (X, Y, OUTLINE, H, Grey);
  Fill (X + W - OUTLINE, Y, OUTLINE, H, Grey);
}

/* focus = tile / back arrow with a white outline (WinRE keyboard focus), else plain */
STATIC VOID DrawFocus(UINTN F, BOOLEAN On)
{
  if (F == FOCUS_BACK) {
    Draw (ASSET_BACK, BACK_BOX_X + (BACK_BOX - mAsset[ASSET_BACK].W) / 2,
          BACK_BOX_Y + (BACK_BOX - mAsset[ASSET_BACK].H) / 2, 0);
    Frame (BACK_BOX_X, BACK_BOX_Y, BACK_BOX, BACK_BOX, On ? 255 : 0);
  } else if (F < TILE_COUNT) {
    Draw (ASSET_TILE0 + F, MARGIN_X, ROW0_Y + F * ROW_PITCH, 0);
    Frame (MARGIN_X, ROW0_Y + F * ROW_PITCH, mAsset[ASSET_TILE0].W, mAsset[ASSET_TILE0].H, On ? 255 : 0);
  }
}

STATIC BOOLEAN mTouch = FALSE;
STATIC UINT32  mDbgFwRev = 0;
STATIC UINT8   mDbgChipId = 0;
STATIC UINT32  mDbgStatus = 0;

STATIC VOID DrawPage(UINTN Focus)
{
  UINTN sx = mGop->Mode->Info->HorizontalResolution, sy = mGop->Mode->Info->VerticalResolution, t;
  CHAR8 buf[80];

  Fill (0, 0, sx, sy, 0);

  /* Touch diagnostic overlay at top of screen */
  AsciiSPrint (buf, sizeof (buf), "TOUCH: ID=0x%02X ST=0x%X FW=0x%04X", (UINT32)mDbgChipId, mDbgStatus, (mDbgFwRev >> 8) & 0xFFFF);
  if (mTouch) {
    DrawStr (MARGIN_X, 60, buf, 3, 50, 255, 50);
    DrawStr (MARGIN_X, 100, "TOUCH READY - TAP OPTION TO SELECT", 3, 50, 200, 255);
  } else {
    DrawStr (MARGIN_X, 60, buf, 3, 255, 60, 60);
    DrawStr (MARGIN_X, 100, "TOUCH FAILED - USE VOL KEYS", 3, 255, 180, 0);
  }

  Draw (ASSET_HEADER, MARGIN_X, HEADER_Y, 0);
  DrawFocus (FOCUS_BACK, Focus == FOCUS_BACK);
  for (t = 0; t < TILE_COUNT; t++) {
    DrawFocus (t, t == Focus);
  }
  Draw (ASSET_HINT, (sx - mAsset[ASSET_HINT].W) / 2, sy - HINT_BOTTOM, 0);
}

/* focus index under a screen point, or MAX_UINTN */
STATIC UINTN HitTest(UINTN X, UINTN Y)
{
  UINTN t;

  if (X >= BACK_BOX_X - 30 && X < BACK_BOX_X + BACK_BOX + 30 && Y >= BACK_BOX_Y - 30 && Y < BACK_BOX_Y + BACK_BOX + 30) {
    return FOCUS_BACK;
  }
  for (t = 0; t < TILE_COUNT; t++) {
    UINTN y0 = ROW0_Y + t * ROW_PITCH;
    if (X >= MARGIN_X && X < MARGIN_X + mAsset[ASSET_TILE0].W && Y >= y0 && Y < y0 + mAsset[ASSET_TILE0].H) {
      return t;
    }
  }
  return MAX_UINTN;
}

/* ---- touch (drivers/SpesTouch/hw.h) ----------------------------------------- */

#define TLMM_PIN(tile, pin)  (0x00400000UL + (tile) + (pin) * 0x1000UL)
#define TLMM_WEST            0x00100000UL
#define TLMM_SOUTH           0x00500000UL
#define TLMM_EAST            0x00900000UL
#define TLMM_CTL(func, pull, ma, oe)  (((pull) & 3) | ((func) << 2) | ((((ma) / 2) - 1) << 6) | ((oe) ? (1u << 9) : 0))
#define TS_ADDR              0x38
#define TS_SDA               6     /* WEST, func 1 = qup2 */
#define TS_SCL               7
#define TS_IRQ               80    /* WEST, active low */
#define TS_RESET             86    /* WEST, active low */
#define TS_AVDD              98    /* SOUTH, output high */
#define TS_CHIP_ID           0x54
#define TS_RAW_X             1080  /* spes display coords 1080x2400 */
#define TS_RAW_Y             2400
#define TS_DATA_LEN          (3 + 6 * 10)

/*
 * "egpio" pins (bit 11 set, e.g. GPIO98 = touch AVDD on spes) belong to another subsystem until bit 12 is
 * set; without it our output is never driven and the chip stays unpowered (I2C NACK). Same as
 * msm_pinmux_set_mux() in the Linux driver.
 */
#define TLMM_EGPIO_PRESENT   (1u << 11)
#define TLMM_EGPIO_ENABLE    (1u << 12)

STATIC VOID TsPinCtl(UINTN Pin, UINT32 Ctl)
{
  if (MmioRead32 (Pin) & TLMM_EGPIO_PRESENT) {
    Ctl |= TLMM_EGPIO_PRESENT | TLMM_EGPIO_ENABLE;
  }
  MmioWrite32 (Pin, Ctl);
}

STATIC EFI_STATUS TsReg(UINT8 Reg, UINT8 *Buf, UINT32 Len)
{
  EFI_STATUS s = I2cWrite (TS_ADDR, &Reg, 1, FALSE);

  return EFI_ERROR (s) ? s : I2cRead (TS_ADDR, Buf, Len);
}

STATIC VOID TouchInit(VOID)
{
  EFI_STATUS s;
  UINT8 id = 0;
  UINTN i = 0;

  /* 1. I2C SDA=6, SCL=7 on WEST (func 1 = qup2). Use internal pull-up (3) in case VCC_I2C is off */
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_SDA), TLMM_CTL (1, 3, 2, FALSE));
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_SCL), TLMM_CTL (1, 3, 2, FALSE));

  /* 2. IRQ pin 80 on WEST (input with pull-up) */
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_IRQ), TLMM_CTL (0, 3, 8, FALSE));

  /* 3. Pull RESET LOW first (active low, GPIO 86 on WEST) */
  MmioWrite32 (TLMM_PIN (TLMM_WEST, TS_RESET) + 4, 0);
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_RESET), TLMM_CTL (0, 3, 8, TRUE));

  /* 4. Drive AVDD HIGH (power supply, GPIO 98 on SOUTH) */
  MmioWrite32 (TLMM_PIN (TLMM_SOUTH, TS_AVDD) + 4, 2);
  TsPinCtl (TLMM_PIN (TLMM_SOUTH, TS_AVDD), TLMM_CTL (0, 3, 8, TRUE));

  /* 5. Hold reset low 30 ms while AVDD settles */
  gBS->Stall (30 * 1000);

  /* 6. Release RESET (drive HIGH) */
  MmioWrite32 (TLMM_PIN (TLMM_WEST, TS_RESET) + 4, 2);

  /* 7. Open GENI I2C engine on SE2 */
  s = GeniOpen (&gSpesSe2);
  mDbgFwRev = MmioRead32 (SPES_SE2_BASE + 0x68);

  /* 8. NACK for ~20 ms after reset, then 0xEF while the firmware starts, then 0x54 (FT5452) [measured] */
  if (!EFI_ERROR (s)) {
    for (i = 0; i < 100; i++) {
      s = TsReg (0xA3, &id, 1);
      if (!EFI_ERROR (s) && id == TS_CHIP_ID) {
        break;
      }
      gBS->Stall (10 * 1000);
    }
  }

  mDbgStatus = (UINT32)s;
  mDbgChipId = id;
  mTouch = (!EFI_ERROR (s) && id == TS_CHIP_ID);
  LOG ("winre: touch %r chip_id=%02x after %u polls, fw_rev=%08x\n", s, id, (UINT32)i, mDbgFwRev);
}

#ifdef SPES_AUTOTEST
STATIC VOID TouchTry(CONST CHAR8 *What)
{
  UINT8      a = 0, b = 0, fw = 0;
  EFI_STATUS s = TsReg (0xA3, &a, 1), t = TsReg (0x9F, &b, 1);

  TsReg (0xA6, &fw, 1);
  LOG ("touch %a: a3=%02x (%r) 9f=%02x (%r) fw=%02x\n", What, a, s, b, t, fw);
}

/* self-test: is the chip alive as ABL left it, and what changes it? */
VOID TouchDiag(VOID)
{
  UINTN  i;
  UINT8  id = 0;
  EFI_STATUS s;

  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_SDA), TLMM_CTL (1, 0, 2, FALSE));
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_SCL), TLMM_CTL (1, 0, 2, FALSE));
  gBS->Stall (1000);
  LOG ("touch: bus idle sda=%x scl=%x (no bias)\n", MmioRead32 (TLMM_PIN (TLMM_WEST, TS_SDA) + 4) & 1,
       MmioRead32 (TLMM_PIN (TLMM_WEST, TS_SCL) + 4) & 1);
  LOG ("touch: GeniOpen %r\n", GeniOpen (&gSpesSe2));
  TouchTry ("as left by ABL");

  MmioWrite32 (TLMM_PIN (TLMM_SOUTH, TS_AVDD) + 4, 2);
  TsPinCtl (TLMM_PIN (TLMM_SOUTH, TS_AVDD), TLMM_CTL (0, 3, 8, TRUE));
  gBS->Stall (20 * 1000);
  TouchTry ("avdd on");

  MmioWrite32 (TLMM_PIN (TLMM_WEST, TS_RESET) + 4, 0);
  TsPinCtl (TLMM_PIN (TLMM_WEST, TS_RESET), TLMM_CTL (0, 3, 8, TRUE));
  gBS->Stall (10 * 1000);
  DiagGpio ("in reset");
  MmioWrite32 (TLMM_PIN (TLMM_WEST, TS_RESET) + 4, 2);
  for (i = 0; i < 60; i++) {
    s = TsReg (0xA3, &id, 1);
    if (!EFI_ERROR (s) && id != 0) {
      break;
    }
    gBS->Stall (10 * 1000);
  }
  LOG ("touch: after reset %u polls, id=%02x (%r)\n", (UINT32)i, id, s);
  TouchTry ("after reset");
  DiagGpio ("after reset");
  TouchInit ();                                         /* the real init path, then a few live polls */
  if (mTouch) {
    UINT8 b[TS_DATA_LEN];
    for (i = 0; i < 3; i++) {
      s = TsReg (0x00, b, sizeof (b));
      LOG ("touch poll: %r points=%u first=%02x %02x %02x %02x\n", s, b[2] & 0x0F, b[3], b[4], b[5], b[6]);
      gBS->Stall (20 * 1000);
    }
  }
}
#endif

/* TRUE + panel coordinates while a finger is down */
STATIC BOOLEAN TouchPoll(UINTN *X, UINTN *Y)
{
  UINT8 b[TS_DATA_LEN];
  UINT8 *p = b + 3;
  UINTN x, y;

  if (!mTouch || EFI_ERROR (TsReg (0x00, b, sizeof (b)))) {
    return FALSE;
  }
  if ((b[2] & 0x0F) == 0 || (p[0] >> 6) == 1 || (p[0] >> 6) == 3) {   /* no points / up / none */
    return FALSE;
  }
  x = ((UINTN)(p[0] & 0x0F) << 8) | p[1];
  y = ((UINTN)(p[2] & 0x0F) << 8) | p[3];
  *X = MIN (x * mGop->Mode->Info->HorizontalResolution / TS_RAW_X, mGop->Mode->Info->HorizontalResolution - 1);
  *Y = MIN (y * mGop->Mode->Info->VerticalResolution / TS_RAW_Y, mGop->Mode->Info->VerticalResolution - 1);
  return TRUE;
}

/*
 * Type-C state under the touch line; redrawn only when it changes. FALSE = hold the countdown: there is no
 * USB disk, so starting by itself would only cut a USB test short. The tiles still work.
 */
STATIC BOOLEAN DrawUsb(BOOLEAN Force)
{
  STATIC UINT8  lastCc;
  STATIC UINTN  lastDisks;
  STATIC UINT32 lastP1, lastP2;
  BOOLEAN ready;
  UINT32  p1, p2;
  UINT8   boost, sw;
  UINT32  sdMb;
  UINTN   all;
  UINT8  cc = TypecPoll ();
  UINTN  disks = DiagUsbDisks ();
  CHAR8  buf[96];

  ready = disks != 0 || AbHasWindows ();                /* start by itself only if there is something to start */
  p1 = DiagUsbPorts (&p2);
  if (!Force && cc == lastCc && disks == lastDisks && p1 == lastP1 && p2 == lastP2) {
    return ready;
  }
  LOG ("usb: cc=%u disks=%u\n", cc, (UINT32)disks);
  lastCc = cc;
  lastDisks = disks;
  lastP1 = p1;
  lastP2 = p2;
  all = DiagDisks (&sdMb);
  LOG ("disks: %u in total, sd %u MB\n", (UINT32)all, sdMb);
  AsciiSPrint (buf, sizeof (buf), "USB: %a - DISKS: %u - SD: %u MB (%u)", TypecName (cc), (UINT32)disks, sdMb, (UINT32)all);
  Fill (0, 140, mGop->Mode->Info->HorizontalResolution, 24, 0);
  DrawStr (MARGIN_X, 140, buf, 3, 180, 180, 180);
  TypecRegs (&boost, &sw);
  AsciiSPrint (buf, sizeof (buf), "BOOST=%02X SW=%02X PORT=%08X %08X", boost, sw, p1, p2);
  Fill (0, 172, mGop->Mode->Info->HorizontalResolution, 24, 0);
  DrawStr (MARGIN_X, 172, buf, 3, 180, 180, 180);
  return ready;
}

/* two lines of text in the middle of the screen, away from the rounded corners */
VOID ShowCrash(UINTN Line, CONST CHAR8 *A, CONST CHAR8 *B)
{
  UINTN  y = 1500 + Line * 60;

  if (mGop != NULL) {
    Fill (0, y, mGop->Mode->Info->HorizontalResolution, 120, 0);
    DrawStr (60, y + 5, A, 5, 255, 60, 60);
    DrawStr (60, y + 65, B, 3, 255, 180, 0);
  }
}

/* ---- page loop ---------------------------------------------------------------- */

STATIC UINTN mCountShown;

/* countdown line: N = 1..9 seconds, 0 = erase */
STATIC VOID DrawCountdown(UINTN N)
{
  UINTN sx = mGop->Mode->Info->HorizontalResolution, sy = mGop->Mode->Info->VerticalResolution;
  ASSET *a = &mAsset[ASSET_COUNT1];

  if (N == mCountShown) {
    return;
  }
  Fill (0, sy - COUNT_BOTTOM, sx, a->H, 0);
  if (N >= 1 && N <= 9) {
    Draw (ASSET_COUNT1 + N - 1, (sx - mAsset[ASSET_COUNT1 + N - 1].W) / 2, sy - COUNT_BOTTOM, 0);
  }
  mCountShown = N;
}

UINTN WinReMenu(UINTN TimeoutSec)
{
  EFI_INPUT_KEY key;
  UINTN focus = 0, pressed = MAX_UINTN, x = 0, y = 0, hit, result, loops = 0;
  BOOLEAN down, ready, counting = (TimeoutSec != 0);
  UINT64 start;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop)) ||
      EFI_ERROR (LoadAssets ())) {
    return WINRE_UNAVAILABLE;
  }
  TouchInit ();
  DrawPage (focus);
  ready = DrawUsb (TRUE);
  mCountShown = 0;
  start = GetTimeInNanoSecond (GetPerformanceCounter ());
  while (gST->ConIn != NULL && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &key))) {
    /* drop the key that opened the page */
  }

  for (;;) {
    if ((++loops % 32) == 0) {                           /* about twice a second */
      ready = DrawUsb (FALSE);
      LogToCard ();
    }
    if (!ready) {
      start = GetTimeInNanoSecond (GetPerformanceCounter ());
    }
    if (counting) {
      UINT64 ms = (GetTimeInNanoSecond (GetPerformanceCounter ()) - start) / 1000000;
      if (ms >= TimeoutSec * 1000) {
        result = WINRE_WINDOWS;                          /* nobody touched it: default */
        break;
      }
      DrawCountdown (MIN (9, TimeoutSec - (UINTN)(ms / 1000)));
    }

    if (gST->ConIn != NULL && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &key))) {
      counting = FALSE;
      DrawCountdown (0);
      if (key.ScanCode == SCAN_UP || key.ScanCode == SCAN_DOWN) {
        DrawFocus (focus, FALSE);
        focus = (focus + (key.ScanCode == SCAN_UP ? FOCUS_BACK : 1)) % (FOCUS_BACK + 1);
        DrawFocus (focus, TRUE);
      } else {
        result = focus;
        break;
      }
    }

    down = TouchPoll (&x, &y);
    if (down) {
      FillColor (x > 15 ? x - 15 : 0, y > 15 ? y - 15 : 0, 30, 30, 0, 255, 0);
      if (counting) {
        counting = FALSE;
        DrawCountdown (0);
      }
    }
    hit  = down ? HitTest (x, y) : MAX_UINTN;
    if (down && pressed == MAX_UINTN && hit != MAX_UINTN) {
      pressed = hit;                                     /* finger down on an option */
      DrawFocus (focus, FALSE);
      DrawFocus (pressed, TRUE);
    } else if (down && pressed != MAX_UINTN && hit != pressed) {
      DrawFocus (pressed, FALSE);                            /* slid off: cancel */
      pressed = MAX_UINTN;
      DrawFocus (focus, TRUE);
    } else if (!down && pressed != MAX_UINTN) {
      result = pressed;                                  /* lifted on it: choose */
      break;
    }
    gBS->Stall (15 * 1000);
  }

  LOG ("winre: choice %u\n", (UINT32)result);
  GeniOpen (&gSpesSe1);
  return result == FOCUS_BACK ? WINRE_BACK : result;
}
