/*
 * SpesOtgDxe - turn on USB OTG VBUS on Redmi Note 11 (spes/spes, SM6225).
 *
 * VBUS for USB host mode comes from the TI bq2589x charger boost (I2C 0x6A on
 * QUP0 SE1, GPIO4/5). Qualcomm's UsbPwrCtrlDxe only knows PMIC chargers, so
 * nothing enables the boost. This driver talks GENI I2C directly (polled FIFO,
 * same code as drivers/SpesTouch/hwio.c), disables the bq watchdog (otherwise
 * registers reset to defaults after 40 s) and sets OTG_CONFIG.
 * rt1711h (0x4E) registers are only logged.
 */
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/PrintLib.h>
#include <Guid/EventGroup.h>
#include <Guid/Acpi.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/EFIPmicPon.h>
#include "AbSlot.h"
#include "SpesOtg.h"
#include <Library/BootGraphicsLib.h>

#define TAG "SpesOtg: "

/*
 * Everything logged also goes into a buffer ("Show log" in the text menu; RELEASE builds drop DEBUG
 * output) and into Android's ramoops (Diag.c), readable over adb after a warm reset.
 */
STATIC CHAR8  mLog[32768];
STATIC UINTN  mLogLen;

VOID LogAdd(CONST CHAR8 *Fmt, ...)
{
  CHAR8   a[384];
  VA_LIST ap;
  UINTN   n;

  VA_START (ap, Fmt);
  n = AsciiVSPrint (a, sizeof (a), Fmt, ap);
  VA_END (ap);
  DEBUG ((DEBUG_ERROR, TAG "%a", a));
  RamLogAppend (a, n);
  if (mLogLen + n < sizeof (mLog)) {
    CopyMem (mLog + mLogLen, a, n);
    mLogLen += n;
  }
}


VOID LogToCard(VOID)
{
  STATIC UINTN  saved;

  if (mLogLen != saved) {
    saved = mLogLen;
    CardLogSave (mLog, mLogLen);
  }
}

/* TLMM */
#define TLMM_PIN(tile, pin)   (0x00400000UL + (tile) + (pin) * 0x1000UL)
#define TLMM_WEST             0x00100000UL
#define QUP1_I2C_SDA          4
#define QUP1_I2C_SCL          5
#define QUP1_FUNC             1
#define USB_SWITCH_GPIO       66

/* GCC */
#define GCC_BASE              0x01400000UL
#define GCC_QUP_VOTE          (GCC_BASE + 0x7900C)
#define GCC_QUP_VOTE_COMMON   ((1u << 6) | (1u << 7) | (1u << 8) | (1u << 9))
#define RCG_CMD_DFSR          0x14
#define RCG_PERF_DFSR(l)      (0x1C + 4 * (l))

/* GENI SE: SPES_SE1 (charger / Type-C) or SPES_SE2 (touch), selected by GeniOpen */
STATIC UINTN mSeBase = SPES_SE1_BASE;
#define GENI_FORCE_DEFAULT_REG   0x20
#define GENI_OUTPUT_CTRL         0x24
#define GENI_CGC_CTRL            0x28
#define SE_GENI_STATUS           0x40
#define GENI_SER_M_CLK_CFG       0x48
#define GENI_FW_REVISION_RO      0x68
#define SE_GENI_CLK_SEL          0x7C
#define SE_GENI_BYTE_GRAN        0x254
#define SE_GENI_DMA_MODE_EN      0x258
#define SE_GENI_TX_PACKING_CFG0  0x260
#define SE_GENI_TX_PACKING_CFG1  0x264
#define SE_I2C_TX_TRANS_LEN      0x26C
#define SE_I2C_RX_TRANS_LEN      0x270
#define SE_I2C_SCL_COUNTERS      0x278
#define SE_GENI_RX_PACKING_CFG0  0x284
#define SE_GENI_RX_PACKING_CFG1  0x288
#define SE_GENI_M_CMD0           0x600
#define SE_GENI_M_CMD_CTRL_REG   0x604
#define SE_GENI_M_IRQ_STATUS     0x610
#define SE_GENI_M_IRQ_EN         0x614
#define SE_GENI_M_IRQ_CLEAR      0x618
#define SE_GENI_S_IRQ_CLEAR      0x648
#define SE_GENI_TX_FIFOn         0x700
#define SE_GENI_RX_FIFOn         0x780
#define SE_GENI_TX_FIFO_STATUS   0x800
#define SE_GENI_RX_FIFO_STATUS   0x804
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_DMA_TX_IRQ_CLR        0xC44
#define SE_DMA_RX_IRQ_CLR        0xD44
#define SE_GSI_EVENT_EN          0xE18
#define SE_IRQ_EN                0xE1C
#define SE_HW_PARAM_0            0xE24

#define M_CMD_DONE_EN            (1u << 0)
#define M_CMD_CANCEL_EN          (1u << 4)
#define M_I2C_ERR_MASK           ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | \
                                  (1u << 10) | (1u << 12) | (1u << 13))
#define M_I2C_NACK               (1u << 10)

#define BQ_ADDR                  0x6A
#define TCPC_ADDR                0x4E

#ifdef SPES_CHG_MAX77729
/* spes: MAX77729 charger block on the same QUP0 SE1 bus (read back on the phone: i2c-0 addr 0x69, CNFG_00 = 0x15) */
#define MAX_CHG_ADDR             0x69
#define MAX_CHG_INT_OK           0xB2
#define MAX_CHG_DTLS00           0xB3   /* CHGIN_DTLS = bits 6:5, 3 = VBUS valid */
#define MAX_CHG_DTLS01           0xB4   /* CHG_DTLS = bits 3:0, 0xB = watchdog expired */
#define MAX_CHG_CNFG00           0xB7   /* MODE[3:0], WDTEN = bit 4 */
#define MAX_CHG_CNFG02           0xB9   /* OTG_ILIM = bits 7:6, 3 = 1.5 A */
#define MAX_USBC_ADDR            0x25   /* Type-C MCU (its own firmware runs the CC state machine) */
#define MAX_USBC_CC_STATUS0      0x0A   /* CCPinStat 7:6, CCIStat 5:4, CCVcnStat 3, CCStat 2:0 */
#define MAX_USBC_UIC_INT         0x02   /* read to clear; bit 7 = opcode answered */
#define MAX_USBC_OPCODE_W        0x21   /* opcode, data...; then 0 to 0x41 starts it */
#define MAX_USBC_OPCODE_END      0x41
#define MAX_USBC_OPCODE_R        0x51   /* echoed opcode, data... */
#define MAX_OP_CTRL1_R           0x05   /* D+/D- switch: NoBCComp 7, RCPS 6, D+ 5:3, D- 2:0 */
#define MAX_OP_CTRL1_W           0x06
#define MAX_COM_USB              0x09   /* D+ and D- to the SoC, what Linux sends for an OTG device */
#define MAX_OP_CCCTRL1_R         0x0B   /* SrcCurCh 7, SrcCur 6:5, SrcSnk 4, SnkSrc 3, DbgEn 2, AudEn 1, DetEn 0 */
#define MAX_OP_CCCTRL1_W         0x0C
#define MAX_OP_CCCTRL2_R         0x0D
#define MAX_OP_CCCTRL3_R         0x0F
#define MAX_CC_DUAL_ROLE         0x19   /* SrcSnk | SnkSrc | DetEn, the Linux default */
#define MAX_OP_AUTO_VBUS         0x54   /* data 0: the MCU leaves the boost to us, as Linux does */
#define MAX_OP_ALTMODE           0x55   /* data 3, part of the Linux start sequence */
#define MAX_OP_AUTO_IBUS         0x57   /* data 1, same */
#define MAX_COM_USB_MANUAL       0x89   /* like MAX_COM_USB, but ignoring the charger detection */
#define MAX_USBC_RESET           0x80   /* write 0x0F: restart the MCU (max77729_reset_ic) */
#define MAX_CHG_CNFG06           0xBD   /* CHGPROT = bits 3:2, 3 = CNFG registers writable */
#define MAX_CC_NONE              0
#define MAX_CC_SINK              1
#define MAX_CC_SOURCE            2
#define MAX_MODE_ALL_OFF         0x00
#define MAX_MODE_BUCK_CHG        0x05   /* what Android runs on battery and on a charger */
#define MAX_MODE_BOOST_OTG       0x0A   /* boost + OTG, buck off, WDTEN = 0 */
#endif

STATIC UINT32 mTxDepth = 16;
STATIC UINT32 mLastIrq;

#define SE_R(o)      MmioRead32(mSeBase + (o))
#define SE_W(o, v)   MmioWrite32(mSeBase + (o), (v))

STATIC VOID GeniCancel(VOID)
{
  UINTN i;

  SE_W(SE_GENI_M_CMD_CTRL_REG, 1u << 2);         /* cancel */
  for (i = 0; i < 1000 && (SE_R(SE_GENI_M_IRQ_STATUS) & M_CMD_CANCEL_EN) == 0; i++) {
    MicroSecondDelay(1);
  }
  if (SE_R(SE_GENI_STATUS) & 1u) {
    SE_W(SE_GENI_M_CMD_CTRL_REG, 1u << 1);       /* abort */
    MicroSecondDelay(100);
  }
  SE_W(SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
}

STATIC EFI_STATUS GeniWaitDone(VOID)
{
  UINTN i;
  UINT32 st = 0;

  for (i = 0; i < 20000; i++) {
    st = SE_R(SE_GENI_M_IRQ_STATUS);
    if (st & (M_CMD_DONE_EN | M_I2C_ERR_MASK)) {
      break;
    }
    MicroSecondDelay(1);
  }
  mLastIrq = st;
  SE_W(SE_GENI_M_IRQ_CLEAR, st);
  if (st & M_I2C_ERR_MASK) {
    GeniCancel();
    return (st & M_I2C_NACK) ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;
  }
  if ((st & M_CMD_DONE_EN) == 0) {
    GeniCancel();
    return EFI_TIMEOUT;
  }
  return EFI_SUCCESS;
}

EFI_STATUS I2cWrite(UINT8 Addr, CONST UINT8 *Buf, UINT32 Len, BOOLEAN Stop)
{
  UINT32 done = 0, word, n;
  UINTN i;

  SE_W(SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
  SE_W(SE_I2C_TX_TRANS_LEN, Len);
  SE_W(SE_GENI_M_CMD0, (1u << 27) | ((UINT32)Addr << 9) | (Stop ? 0 : (1u << 2)));
  while (done < Len) {
    for (i = 0; i < 20000 && (SE_R(SE_GENI_TX_FIFO_STATUS) & 0x0FFFFFFF) >= mTxDepth; i++) {
      MicroSecondDelay(1);
    }
    word = 0;
    n = MIN (4, Len - done);
    CopyMem (&word, Buf + done, n);
    SE_W(SE_GENI_TX_FIFOn, word);
    done += n;
  }
  return GeniWaitDone ();
}

EFI_STATUS I2cRead(UINT8 Addr, UINT8 *Buf, UINT32 Len)
{
  UINT32 got = 0, words, word, n;
  UINTN spins = 0;

  SE_W(SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
  SE_W(SE_I2C_RX_TRANS_LEN, Len);
  SE_W(SE_GENI_M_CMD0, (2u << 27) | ((UINT32)Addr << 9));
  while (got < Len && spins < 20000) {
    if (SE_R(SE_GENI_M_IRQ_STATUS) & M_I2C_ERR_MASK) {
      break;
    }
    words = SE_R(SE_GENI_RX_FIFO_STATUS) & 0x01FFFFFF;
    if (words == 0) {
      MicroSecondDelay(1);
      spins++;
      continue;
    }
    while (words-- && got < Len) {
      word = SE_R(SE_GENI_RX_FIFOn);
      n = MIN (4, Len - got);
      CopyMem (Buf + got, &word, n);
      got += n;
    }
  }
  if (got != Len) {
    GeniWaitDone ();
    return (mLastIrq & M_I2C_NACK) ? EFI_NOT_FOUND : EFI_TIMEOUT;
  }
  return GeniWaitDone ();
}

STATIC EFI_STATUS RegRead(UINT8 Addr, UINT8 Reg, UINT8 *Val)
{
  EFI_STATUS s = I2cWrite (Addr, &Reg, 1, FALSE);
  if (EFI_ERROR (s)) {
    return s;
  }
  return I2cRead (Addr, Val, 1);
}

STATIC EFI_STATUS RegWrite(UINT8 Addr, UINT8 Reg, UINT8 Val)
{
  UINT8 b[2] = { Reg, Val };
  return I2cWrite (Addr, b, 2, TRUE);
}

STATIC VOID ClocksOn(CONST SPES_SE *Se)
{
  UINT32 cbcr = 0, dfs, perf, lvl, sel = 0;
  UINTN i;

  MmioOr32 (GCC_QUP_VOTE, GCC_QUP_VOTE_COMMON | (1u << Se->VoteBit));
  for (i = 0; i < 1000; i++) {
    cbcr = MmioRead32 (GCC_BASE + Se->CbcrOff);
    if ((cbcr & (1u << 31)) == 0) {
      break;
    }
    MicroSecondDelay(1);
  }
  /* QUP RCGs run in DFS mode: pick the perf level that is XO (19.2 MHz) undivided. */
  dfs = MmioRead32 (GCC_BASE + Se->RcgOff + RCG_CMD_DFSR);
  for (lvl = 0; lvl < 8; lvl++) {
    perf = MmioRead32 (GCC_BASE + Se->RcgOff + RCG_PERF_DFSR (lvl));
    LOG ("dfs[%u]=%08x\n", lvl, perf);
    if (((perf >> 8) & 7) == 0 && ((perf >> 12) & 3) == 0 && (perf & 0x1F) <= 1) {
      sel = lvl;
      break;
    }
  }
  if (lvl == 8) {
    sel = 0;
  }
  SE_W(SE_GENI_CLK_SEL, sel);
  LOG ("vote=%08x cbcr=%08x cmd_dfsr=%08x clk_sel=%u\n",
          MmioRead32 (GCC_QUP_VOTE), cbcr, dfs, sel);
}

STATIC EFI_STATUS GeniInit(VOID)
{
  UINT32 fw = SE_R(GENI_FW_REVISION_RO), cfg0, cfg1, cfg[4] = { 0 }, i, idx = 7;

  mTxDepth = (SE_R(SE_HW_PARAM_0) >> 16) & 0x3F;
  LOG ("se %08x fw_rev=%08x proto=%u tx_depth=%u status=%08x\n",
          (UINT32)mSeBase, fw, (fw >> 8) & 0xFF, mTxDepth, SE_R(SE_GENI_STATUS));
  if (((fw >> 8) & 0xFF) != 3) {
    return EFI_UNSUPPORTED;
  }
  if (mTxDepth == 0) {
    mTxDepth = 16;
  }

  SE_W(SE_GSI_EVENT_EN, 0);
  SE_W(SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
  SE_W(SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFF);
  SE_W(SE_DMA_TX_IRQ_CLR, 0xFFFFFFFF);
  SE_W(SE_DMA_RX_IRQ_CLR, 0xFFFFFFFF);
  SE_W(GENI_CGC_CTRL, SE_R(GENI_CGC_CTRL) | 0x7F);
  SE_W(GENI_OUTPUT_CTRL, 0x7F);
  SE_W(GENI_FORCE_DEFAULT_REG, 1);
  SE_W(SE_IRQ_EN, SE_R(SE_IRQ_EN) | (1u << 2) | (1u << 3));
  SE_W(SE_GENI_DMA_MODE_EN, SE_R(SE_GENI_DMA_MODE_EN) & ~1u);
  SE_W(SE_GENI_RX_WATERMARK_REG, mTxDepth - 1);
  SE_W(SE_GENI_RX_RFR_WATERMARK_REG, mTxDepth);
  SE_W(SE_GENI_M_IRQ_EN, SE_R(SE_GENI_M_IRQ_EN) | M_CMD_DONE_EN | M_I2C_ERR_MASK |
       (1u << 26) | (1u << 27));

  /* geni_se_config_packing(8 bpw, 4 words, msb_to_lsb) */
  for (i = 0; i < 4; i++) {
    cfg[i] = (idx << 5) | (1u << 4) | (7u << 1);
    idx = (i + 1) * 8 + 7;
  }
  cfg[3] |= 1u;
  cfg0 = cfg[0] | (cfg[1] << 10);
  cfg1 = cfg[2] | (cfg[3] << 10);
  SE_W(SE_GENI_TX_PACKING_CFG0, cfg0);
  SE_W(SE_GENI_TX_PACKING_CFG1, cfg1);
  SE_W(SE_GENI_RX_PACKING_CFG0, cfg0);
  SE_W(SE_GENI_RX_PACKING_CFG1, cfg1);
  SE_W(SE_GENI_BYTE_GRAN, 0);

  /* 100 kHz from 19.2 MHz: {div 7, t_high 10, t_low 11, t_cycle 26}; slow and safe */
  SE_W(GENI_SER_M_CLK_CFG, (7u << 4) | 1u);
  SE_W(SE_I2C_SCL_COUNTERS, (10u << 20) | (11u << 10) | 26u);
  return EFI_SUCCESS;
}

/* Point I2cRead/I2cWrite at an engine GeniOpen already set up; returns the previous base. */
UINTN GeniSelect(UINTN Base)
{
  UINTN old = mSeBase;

  mSeBase = Base;
  return old;
}

/* Route I2cRead/I2cWrite to a serial engine: clocks on (XO DFS level) + FIFO-mode I2C setup. */
EFI_STATUS GeniOpen(CONST SPES_SE *Se)
{
  mSeBase = Se->Base;
  ClocksOn (Se);
  return GeniInit ();
}

CONST SPES_SE gSpesSe1 = { SPES_SE1_BASE, 0x1F274, 0x1F278, 11 };   /* charger / Type-C */
CONST SPES_SE gSpesSe2 = { SPES_SE2_BASE, 0x1F3A4, 0x1F3A8, 12 };   /* FocalTech touch */

#ifndef SPES_CHG_MAX77729
STATIC VOID DumpRegs(UINT8 Addr, CONST CHAR8 *Name, CONST UINT8 *Regs, UINTN Count)
{
  UINTN i;
  UINT8 v;
  EFI_STATUS s;

  for (i = 0; i < Count; i++) {
    v = 0;
    s = RegRead (Addr, Regs[i], &v);
    LOG ("%a[%02x]=%02x (%r)\n", Name, Regs[i], v, s);
  }
}
#endif

#ifndef SPES_CHG_MAX77729
UINT8 TypecPoll(VOID)
{
  return 0xFF;
}

VOID TypecRegs(UINT8 *Boost, UINT8 *Switch)
{
  *Boost = *Switch = 0;
}
#endif

CONST CHAR8 *TypecName(UINT8 Cc)
{
  switch (Cc) {
    case 0:  return "EMPTY";
    case 1:  return "PC OR CHARGER";
    case 2:  return "OTG DEVICE";
    case 0xFF: return "NO ANSWER";
    default: return "OTHER";
  }
}

#ifdef SPES_CHG_MAX77729
/* Same order as the Linux driver: all off first (>= 1 ms), then OTG limit, then boost + OTG. WDTEN stays 0: nothing kicks it here. */
STATIC EFI_STATUS MaxOtgSet(BOOLEAN On)
{
  UINT8 v = 0;
  EFI_STATUS s;

  if (!On) {
    return RegWrite (MAX_CHG_ADDR, MAX_CHG_CNFG00, MAX_MODE_BUCK_CHG);
  }
  s = RegWrite (MAX_CHG_ADDR, MAX_CHG_CNFG00, MAX_MODE_ALL_OFF);
  if (EFI_ERROR (s)) {
    return s;
  }
  MicroSecondDelay (2000);
  /* ABL leaves the charger config locked (BD = 61), then the OTG limit below is ignored */
  s = RegRead (MAX_CHG_ADDR, MAX_CHG_CNFG06, &v);
  if (!EFI_ERROR (s) && (v & 0x0C) != 0x0C) {
    RegWrite (MAX_CHG_ADDR, MAX_CHG_CNFG06, (UINT8)(v | 0x0C));
    MicroSecondDelay (20 * 1000);
  }
  s = RegRead (MAX_CHG_ADDR, MAX_CHG_CNFG02, &v);
  if (!EFI_ERROR (s)) {
    s = RegWrite (MAX_CHG_ADDR, MAX_CHG_CNFG02, (UINT8)(v | (3u << 6)));
  }
  if (EFI_ERROR (s)) {
    return s;
  }
  return RegWrite (MAX_CHG_ADDR, MAX_CHG_CNFG00, MAX_MODE_BOOST_OTG);
}

/*
 * Follow the Type-C state like the Linux driver (max77729_cc.c): the MCU reports SOURCE when an OTG
 * adapter or hub is plugged in, only then the boost goes on; it goes off again on detach. With the boost
 * always on the port shows VBUS before attach, so the MCU cannot detect a device properly, and the
 * charger refuses boost while a PC powers VBUS. Call from the menu loops (shares the I2C helpers with
 * the touch code, so never from a timer). Returns the CC state, 0xFF = MCU did not answer.
 */
STATIC UINT8 mCcLast = 0xFF;
STATIC UINT8 mCcRaw;
STATIC UINTN mEmptyPolls;
STATIC BOOLEAN mMcuReset, mForced;
STATIC UINTN mSourcePolls;                              /* polls (2 per second) since the OTG device was attached */
STATIC UINT8 mBoostReg, mSwitchReg;                     /* read back, shown on the touch page */

/* Run one opcode on the Type-C MCU (max77729_i2c_opcode_write/read in the Linux driver); one data byte each way. */
STATIC EFI_STATUS MaxOpcode(UINT8 Op, CONST UINT8 *In, UINT8 *Out)
{
  UINT8      w[3] = { MAX_USBC_OPCODE_W, Op, In != NULL ? *In : 0 }, r[2] = { 0, 0 }, irq = 0, reg = MAX_USBC_OPCODE_R;
  UINTN      i;
  EFI_STATUS s;

  RegRead (MAX_USBC_ADDR, MAX_USBC_UIC_INT, &irq);      /* drop stale answers */
  s = I2cWrite (MAX_USBC_ADDR, w, In != NULL ? 3 : 2, TRUE);
  if (!EFI_ERROR (s)) {
    s = RegWrite (MAX_USBC_ADDR, MAX_USBC_OPCODE_END, 0);
  }
  if (EFI_ERROR (s)) {
    return s;
  }
  for (i = 0; i < 100; i++) {
    MicroSecondDelay (5 * 1000);
    if (!EFI_ERROR (RegRead (MAX_USBC_ADDR, MAX_USBC_UIC_INT, &irq)) && (irq & 0x80) != 0) {
      break;
    }
  }
  if (i == 100) {
    return EFI_TIMEOUT;
  }
  s = I2cWrite (MAX_USBC_ADDR, &reg, 1, FALSE);
  s = EFI_ERROR (s) ? s : I2cRead (MAX_USBC_ADDR, r, sizeof (r));
  if (!EFI_ERROR (s) && r[0] != Op) {
    s = EFI_PROTOCOL_ERROR;
  }
  if (Out != NULL) {
    *Out = r[1];
  }
  return s;
}

/* Close the MAX77729 D+/D- switch towards the SoC; without it an OTG device has power but no data lines. */
STATIC EFI_STATUS MaxUsbSwitch(UINT8 v)
{
  UINT8      before = 0, after = 0;
  UINTN      old = GeniSelect (SPES_SE1_BASE);
  EFI_STATUS r = MaxOpcode (MAX_OP_CTRL1_R, NULL, &before);
  EFI_STATUS s = MaxOpcode (MAX_OP_CTRL1_W, &v, NULL);
  EFI_STATUS t = MaxOpcode (MAX_OP_CTRL1_R, NULL, &after);

  GeniSelect (old);
  mSwitchReg = after;
  LOG ("usb switch: %02x (%r) -> write %r -> %02x (%r)\n", before, r, s, after, t);
  return s;
}

/*
 * Android resets the MCU when it reboots and configures it again in its own probe; nothing does that for us.
 * Without both role bits the port never becomes a source and an OTG adapter looks like "nothing attached".
 * SE1 must be selected.
 */
STATIC VOID MaxCcInit(CONST CHAR8 *When)
{
  UINT8      c1 = 0, c2 = 0, c3 = 0, after = 0, v, off = 0, alt = 3, sw = MAX_COM_USB, ibus = 1;
  EFI_STATUS a = MaxOpcode (MAX_OP_CCCTRL1_R, NULL, &c1);
  EFI_STATUS b = MaxOpcode (MAX_OP_CCCTRL2_R, NULL, &c2);
  EFI_STATUS c = MaxOpcode (MAX_OP_CCCTRL3_R, NULL, &c3);
  EFI_STATUS w = EFI_SUCCESS, d;

  v = (UINT8)(c1 | MAX_CC_DUAL_ROLE);
  if (EFI_ERROR (a) || v != c1) {
    w = MaxOpcode (MAX_OP_CCCTRL1_W, &v, NULL);
  }
  MaxOpcode (MAX_OP_CCCTRL1_R, NULL, &after);
  d = MaxOpcode (MAX_OP_AUTO_VBUS, &off, NULL);
  MaxOpcode (MAX_OP_ALTMODE, &alt, NULL);               /* same order as dmesg of the working Android kernel */
  MaxOpcode (MAX_OP_CTRL1_W, &sw, NULL);
  MaxOpcode (MAX_OP_AUTO_IBUS, &ibus, NULL);
  LOG ("%a cc ctrl1=%02x (%r) ctrl2=%02x (%r) ctrl3=%02x (%r), write %02x: %r -> %02x, auto vbus off: %r\n",
       When, c1, a, c2, b, c3, c, v, w, after, d);
}

STATIC VOID MaxMcuReset(VOID)
{
  EFI_STATUS s = RegWrite (MAX_USBC_ADDR, MAX_USBC_RESET, 0x0F);
  UINT8      hw = 0;
  UINTN      i;

  for (i = 0; i < 20; i++) {
    MicroSecondDelay (100 * 1000);
    if (i >= 4 && !EFI_ERROR (RegRead (MAX_USBC_ADDR, 0x00, &hw)) && hw == 0x1A) {
      break;
    }
  }
  LOG ("usbc mcu reset: %r, back after %u00 ms, hw rev %02x\n", s, (UINT32)(i + 1), hw);
}

VOID TypecRegs(UINT8 *Boost, UINT8 *Switch)
{
  *Boost = mBoostReg;
  *Switch = mSwitchReg;
}

STATIC VOID MaxDump(CONST CHAR8 *When);

UINT8 TypecPoll(VOID)
{
  UINTN      old = GeniSelect (SPES_SE1_BASE);
  UINT8      cc = 0, cn = 0;
  EFI_STATUS s = RegRead (MAX_USBC_ADDR, MAX_USBC_CC_STATUS0, &cc);

  if (EFI_ERROR (s)) {
    GeniSelect (old);
    return 0xFF;
  }
  if (cc != mCcRaw) {
    LOG ("cc_status0=%02x\n", cc);
    mCcRaw = cc;
  }
  cc &= 7;
  if (cc == MAX_CC_NONE && ++mEmptyPolls == 3 && !mMcuReset) {
    /* as ABL leaves it the MCU never reports an OTG adapter; after a restart it does [measured] */
    mMcuReset = TRUE;
    MaxMcuReset ();
    MaxCcInit ("after reset");
  } else if (cc == MAX_CC_NONE && mEmptyPolls == 24 && !mForced) {
    /* still nothing after 12 s: power the port anyway. A plain stick needs only 5 V and the data lines. */
    mForced = TRUE;
    s = MaxOtgSet (TRUE);
    MicroSecondDelay (50 * 1000);
    RegRead (MAX_CHG_ADDR, MAX_CHG_CNFG00, &mBoostReg);
    LOG ("typec: nothing detected, forcing the boost: %r cnfg00=%02x\n", s, mBoostReg);
    MaxUsbSwitch (MAX_COM_USB_MANUAL);
    MaxDump ("forced");
  } else if (cc == MAX_CC_NONE && mEmptyPolls == 36 && mForced && DiagUsbDisks () == 0) {
    MaxDump ("forced, no disk after 6 s");
    DiagUsb ();
  } else if (cc != MAX_CC_NONE) {
    mEmptyPolls = 0;
  }
  if (cc != mCcLast) {
    if (cc == MAX_CC_SOURCE) {
      s = MaxOtgSet (TRUE);
      MicroSecondDelay (20 * 1000);
      RegRead (MAX_CHG_ADDR, MAX_CHG_CNFG00, &cn);
      mBoostReg = cn;
      LOG ("typec: %u -> source, boost on: %r cnfg00=%02x\n", mCcLast, s, cn);
      MaxUsbSwitch (MAX_COM_USB);
      MaxDump ("source");
    } else {
      if (mCcLast == MAX_CC_SOURCE || (mForced && cc == MAX_CC_SINK)) {
        mForced = FALSE;
        s = MaxOtgSet (FALSE);
        mBoostReg = MAX_MODE_BUCK_CHG;
      }
      LOG ("typec: %u -> %u (%r)\n", mCcLast, cc, s);
    }
    mCcLast = cc;
    mSourcePolls = 0;
  } else if (cc == MAX_CC_SOURCE && ++mSourcePolls == 8 && DiagUsbDisks () == 0) {
    MaxDump ("source, no disk after 4 s");
    DiagUsb ();
  }
  GeniSelect (old);
  return cc;
}

STATIC VOID MaxDump(CONST CHAR8 *When)
{
  UINT8      reg, u[0x12], c[14];
  UINTN      old = GeniSelect (SPES_SE1_BASE);
  EFI_STATUS s, t;

  reg = 0x00;
  s = I2cWrite (MAX_USBC_ADDR, &reg, 1, FALSE);
  s = EFI_ERROR (s) ? s : I2cRead (MAX_USBC_ADDR, u, sizeof (u));
  reg = 0xB0;
  t = I2cWrite (MAX_CHG_ADDR, &reg, 1, FALSE);
  t = EFI_ERROR (t) ? t : I2cRead (MAX_CHG_ADDR, c, sizeof (c));
  GeniSelect (old);
  if (!EFI_ERROR (s)) {
    LOG ("%a usbc[00..]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ccstat=%u\n", When,
         u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[10] & 7);
  } else {
    LOG ("%a usbc: %r\n", When, s);
  }
  if (!EFI_ERROR (t)) {
    LOG ("%a chg[b0..]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", When,
         c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13]);
  } else {
    LOG ("%a chg: %r\n", When, t);
  }
}
#endif

STATIC VOID ConPrint(CONST CHAR8 *Fmt, ...)
{
  CHAR8   a[160];
  CHAR16  w[160];
  VA_LIST ap;

  if (gST->ConOut == NULL) {
    return;
  }
  VA_START (ap, Fmt);
  AsciiVSPrint (a, sizeof (a), Fmt, ap);
  VA_END (ap);
  UnicodeSPrintAsciiFormat (w, sizeof (w), "%a", a);
  gST->ConOut->OutputString (gST->ConOut, w);
}

/* TRUE if a key is waiting; drains it into *Key */
STATIC BOOLEAN KeyPressed(EFI_INPUT_KEY *Key)
{
  return gST->ConIn != NULL && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, Key));
}


#define MENU_ROW_LOG  8

/* ---- diagnostics: on-screen log + manual OTG retry ----------------------------- */

STATIC VOID WaitKey(VOID)
{
  EFI_INPUT_KEY k;

  while (!KeyPressed (&k)) {
    gBS->Stall (100 * 1000);
  }
}

/* LOG() text is kept in mLog; nothing else shows it, so page it out on the text console */
STATIC VOID ShowLog(VOID)
{
  UINTN  i, col = 0, line = 0, cols = 80, rows = 30, page;
  CHAR16 b[2] = { 0, 0 };

  gST->ConOut->ClearScreen (gST->ConOut);
  gST->ConOut->QueryMode (gST->ConOut, gST->ConOut->Mode->Mode, &cols, &rows);
  page = rows > 8 ? rows - 4 : 20;
  gST->ConOut->SetCursorPosition (gST->ConOut, 0, MENU_ROW_LOG);
  for (i = 0; i < mLogLen; i++) {
    if (mLog[i] == '\n') {
      gST->ConOut->OutputString (gST->ConOut, L"\r\n");
      col = 0;
      line++;
    } else {
      b[0] = mLog[i];
      gST->ConOut->OutputString (gST->ConOut, b);
      if (++col >= cols) {
        col = 0;
        line++;
      }
    }
    if (line >= page) {
      ConPrint ("\r\n  -- any key --\r\n");
      WaitKey ();
      line = 0;
    }
  }
  ConPrint ("\r\n  -- end of log, any key --\r\n");
  WaitKey ();
}

STATIC VOID RetryOtg(VOID)
{
#ifdef SPES_CHG_MAX77729
  UINT8      d3 = 0xFF, ok = 0, cn = 0, d4 = 0;
  UINTN      i;
  EFI_STATUS s;

  gST->ConOut->ClearScreen (gST->ConOut);
  gST->ConOut->SetCursorPosition (gST->ConOut, 0, MENU_ROW_LOG);
  ConPrint ("  UNPLUG THE PC CABLE, plug the OTG adapter (30 s)\r\n");
  s = GeniOpen (&gSpesSe1);                   /* the touch page left the engine on SE2 */
  if (!EFI_ERROR (s)) {
    for (i = 0; i < 300; i++) {
      if (!EFI_ERROR (RegRead (MAX_CHG_ADDR, MAX_CHG_DTLS00, &d3)) && ((d3 >> 5) & 3) == 0) {
        break;
      }
      gBS->Stall (100 * 1000);
    }
    ConPrint ("  chgin_dtls=%u (0 = no VBUS)\r\n", (d3 >> 5) & 3);
    s = MaxOtgSet (TRUE);
    gBS->Stall (200 * 1000);
    RegRead (MAX_CHG_ADDR, MAX_CHG_CNFG00, &cn);
    RegRead (MAX_CHG_ADDR, MAX_CHG_DTLS00, &d3);
    RegRead (MAX_CHG_ADDR, MAX_CHG_INT_OK, &ok);
    RegRead (MAX_CHG_ADDR, MAX_CHG_DTLS01, &d4);
    LOG ("retry otg: %r cnfg00=%02x dtls00=%02x int_ok=%02x dtls01=%02x\n", s, cn, d3, ok, d4);
  }
  ConPrint ("  otg enable: %r\r\n  cnfg00=%02x (want 0a) dtls00=%02x int_ok=%02x dtls01=%02x\r\n"
            "  then pick Windows to boot from USB. Any key\r\n", s, cn, d3, ok, d4);
#else
  ConPrint ("\r\n  not available in this build. Any key\r\n");
#endif
  WaitKey ();
}


/* ---- Boot menu: Vol+/Vol- move, Power (any other key) selects ---------------- */

/* first six = WINRE_* order, so a WinRE-page choice is a menu choice */
enum { MENU_WINDOWS, MENU_WINDOWS_NOGPU, MENU_ANDROID, MENU_RECOVERY, MENU_FASTBOOT, MENU_POWEROFF, MENU_WINRE, MENU_LOG, MENU_USB, MENU_SAVELOG, MENU_COUNT };
STATIC CONST CHAR8 *mMenu[MENU_COUNT] = { "Windows", "Windows (no GPU, safe display)", "Android", "OrangeFox recovery",
                                          "Fastboot", "Power off",
                                          "Choose an option... (touch menu, WinRE look)",
                                          "Show log", "USB: force the OTG boost on (unplug PC first)",
                                          "Reboot to Android, keep log (adb: ramlog.py)" };

/*
 * Slot a = Android and OrangeFox. This menu runs either from RAM (fastboot boot, slot a stays active) or from boot_b with
 * slot b active. Slot b is chosen in Android or recovery: bootctl set-active-boot-slot 1. Back to a: StartAndroid().
 */
STATIC AB_SLOT_INFO mAb;
STATIC EFI_STATUS   mAbStatus = EFI_NOT_READY;

/*
 * Reboot into a specific ABL mode. Mu's ResetSystem is plain PSCI and drops the
 * reset data, so do what Android's qpnp-power-on does for "reboot recovery":
 * store the reason in PMIC PON SOFT_RB_SPARE (gen2 PON: reason << 1, bits 7:1)
 * and do a warm reset (the spare register only survives a warm reset).
 * ABL reads it back on the next boot. 0x01 = recovery (Android lives in
 * recovery_a when this UEFI is flashed to boot_a), 0x02 = fastboot.
 */
#define ABL_REASON_RECOVERY  0x01
#define ABL_REASON_FASTBOOT  0x02

STATIC VOID RebootWithReason(UINT8 Reason)
{
  EFI_QCOM_PMIC_PON_PROTOCOL *pon = NULL;
  EFI_STATUS s;
  UINT8 before = 0, after = 0;

  s = gBS->LocateProtocol (&gQcomPmicPonProtocolGuid, NULL, (VOID **)&pon);
  if (!EFI_ERROR (s)) {
    pon->GetSpareReg (0, EFI_PM_PON_SOFT_SPARE, &before);
    s = pon->SetSpareReg (0, EFI_PM_PON_SOFT_SPARE, (UINT8)(Reason << 1), 0xFE);
    pon->GetSpareReg (0, EFI_PM_PON_SOFT_SPARE, &after);
  }
  ConPrint ("  PON soft spare: %02x -> %02x (%r)\r\n", before, after, s);
  gBS->Stall (2 * 1000 * 1000);
  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
}

/*
 * "Windows (no GPU)": GPU0 in our DSDT has Name (GPUE, One) and _STA returns 0 when it is zero.
 * Patch the installed DSDT in place: GPUE OneOp -> ZeroOp, and _HID "SPSG0610" -> "SPSX0610"
 * because SpesDisplay yields the panel whenever HKLM\HARDWARE\ACPI\DSDT contains "SPSG0610".
 * Both edits lower the byte sum, the checksum byte takes the difference.
 */
STATIC EFI_STATUS DisableGpu0(VOID)
{
  STATIC CONST UINT8 Gpue[] = { 0x08, 'G', 'P', 'U', 'E', 0x01 };
  STATIC CONST UINT8 Hid[]  = { 'S', 'P', 'S', 'G', '0', '6', '1', '0' };
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *rsdp = NULL;
  EFI_ACPI_DESCRIPTION_HEADER *xsdt, *dsdt = NULL;
  EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE *fadt;
  UINT8 *p;
  UINTN i, n, gpue = 0, hid = 0;

  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, (VOID **)&rsdp)) || rsdp == NULL) {
    return EFI_NOT_FOUND;
  }
  xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)rsdp->XsdtAddress;
  n = (xsdt->Length - sizeof (*xsdt)) / sizeof (UINT64);
  for (i = 0; i < n && dsdt == NULL; i++) {
    UINT64 a = ReadUnaligned64 ((UINT64 *)((UINT8 *)xsdt + sizeof (*xsdt) + i * sizeof (UINT64)));
    fadt = (EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE *)(UINTN)a;
    if (fadt->Header.Signature == EFI_ACPI_2_0_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
      dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)(fadt->XDsdt != 0 ? fadt->XDsdt : fadt->Dsdt);
    }
  }
  if (dsdt == NULL) {
    return EFI_NOT_FOUND;
  }
  p = (UINT8 *)dsdt;
  for (i = sizeof (*dsdt); i + sizeof (Hid) <= dsdt->Length; i++) {
    if (CompareMem (p + i, Gpue, sizeof (Gpue)) == 0) {
      p[i + 5] = 0x00;
      p[9] += 1;                                       /* OneOp -> ZeroOp: sum - 1 */
      gpue++;
    } else if (CompareMem (p + i, Hid, sizeof (Hid)) == 0) {
      p[i + 3] = 'X';
      p[9] += (UINT8)('G' - 'X');                      /* sum + ('X' - 'G') */
      hid++;
    }
  }
  LOG ("DSDT %p len %u: GPUE %u, HID %u, sum %02x\n", dsdt, dsdt->Length, (UINT32)gpue, (UINT32)hid,
       CalculateCheckSum8 (p, dsdt->Length));
  return gpue == 1 ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/* first text row of the menu: rows above sit under the rounded corners / camera cut-out */
#define MENU_ROW  8

STATIC VOID MenuDraw(UINTN Sel, UINTN Left)
{
  UINTN i;

  gST->ConOut->SetCursorPosition (gST->ConOut, 0, MENU_ROW + 2);
  for (i = 0; i < MENU_COUNT; i++) {
    ConPrint ("  %a %a          \r\n", (i == Sel) ? ">>" : "  ", mMenu[i]);
  }
  ConPrint ("\r\n  Vol+/Vol- select, Power confirm. Default in %2us  \r\n", (UINT32)Left);
}

STATIC UINTN BootMenu(UINTN TimeoutSec)
{
  EFI_INPUT_KEY key;
  UINTN sel = MENU_WINDOWS, ticks = 0, quiet = 0, left = TimeoutSec;
  BOOLEAN touched = FALSE;

  if (gST->ConIn == NULL || gST->ConOut == NULL) {
    return MENU_WINDOWS;
  }
  /* Vol+ is held at power-on to get here: drop keys until the buttons are quiet for 0.5 s */
  while (quiet < 5 && ticks < 50) {
    quiet = KeyPressed (&key) ? 0 : quiet + 1;
    gBS->Stall (100 * 1000);
    ticks++;
  }
  /* no ClearScreen: the boot logos stay, the text cells only cover the top rows */
  gST->ConOut->SetCursorPosition (gST->ConOut, 0, MENU_ROW);
  ConPrint ("  ==== spes: choose OS ====\r\n");
  MenuDraw (sel, left);
  LOG ("slots: %r a=%016lx b=%016lx\n", mAbStatus, mAb.AttrA, mAb.AttrB);
  for (ticks = 0; touched || ticks < TimeoutSec * 10; ticks++) {
    if ((ticks % 5) == 0) {
      UINT8 cc = TypecPoll ();
      gST->ConOut->SetCursorPosition (gST->ConOut, 0, MENU_ROW + 2 + MENU_COUNT + 3);
      LogToCard ();
      ConPrint ("  USB port: %a, %u USB disk(s)          \r\n", TypecName (cc), (UINT32)DiagUsbDisks ());
    }
    if (KeyPressed (&key)) {
      touched = TRUE;
      if (key.ScanCode == SCAN_UP) {
        sel = (sel + MENU_COUNT - 1) % MENU_COUNT;
      } else if (key.ScanCode == SCAN_DOWN) {
        sel = (sel + 1) % MENU_COUNT;
      } else {
        LOG ("menu: key scan=%x char=%x -> %a\n", key.ScanCode, key.UnicodeChar, mMenu[sel]);
        return sel;
      }
      MenuDraw (sel, left);
    }
    if (!touched && (ticks % 10) == 0) {
      left = TimeoutSec - ticks / 10;
      MenuDraw (sel, left);
    }
    gBS->Stall (100 * 1000);
  }
  return sel;
}

/* Restart into slot a: Android or its recovery. Returns only on error, with nothing switched. */
STATIC VOID StartAndroid(BOOLEAN Recovery)
{
  EFI_STATUS st = mAbStatus;

  if (!EFI_ERROR (st) && AB_ACTIVE (mAb.AttrB)) {
    st = AbSlotRequestA (&mAb);
    ConPrint ("\r\n  switch to slot a: %r  a=%016lx b=%016lx\r\n", st, mAb.AttrA, mAb.AttrB);
    if (!EFI_ERROR (st) && Recovery) {
      EFI_STATUS m = AbMiscBootRecovery ();              /* survives the restart ABL does for the switch */
      ConPrint ("  boot-recovery in misc: %r\r\n", m);
    }
  }
  LOG ("start %a: %r a=%016lx b=%016lx\n", Recovery ? "recovery" : "android", st, mAb.AttrA, mAb.AttrB);
  if (EFI_ERROR (st)) {
    ConPrint ("\r\n  NOT switched: %r\r\n", st);
    return;
  }
  LogToCard ();
#ifdef SPES_CHG_MAX77729
  GeniSelect (SPES_SE1_BASE);
  MaxOtgSet (FALSE);                                    /* no 5 V on VBUS across the reset */
#endif
  if (Recovery && AB_ACTIVE (mAb.AttrA)) {
    RebootWithReason (ABL_REASON_RECOVERY);
  }
  gBS->Stall (1000 * 1000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

STATIC VOID EFIAPI OnReadyToBoot(IN EFI_EVENT Event, IN VOID *Context)
{
  EFI_INPUT_KEY key;
  UINTN choice;
  BOOLEAN textMenu = FALSE, firstMenu = TRUE;

  gBS->CloseEvent (Event);
  /*
   * Notify functions run at TPL_CALLBACK, which blocks the keypad polling timer, so
   * ConIn never sees a key. Drop to TPL_APPLICATION for the interactive part and raise
   * back before returning to the event dispatcher.
   */
  gBS->RestoreTPL (TPL_APPLICATION);
  CrashCatcherInstall ();

#ifdef SPES_AUTOTEST
  /* unattended: log the hardware state into ramoops and go back to Android (tools/android/uefi_selftest.sh) */
  DiagGpio ("rtb");
  DiagMdp ();
  MaxDump ("rtb");
  GeniSelect (SPES_SE1_BASE);
  MaxMcuReset ();
  MaxCcInit ("after reset");
  gBS->Stall (2 * 1000 * 1000);
  MaxDump ("after reset");
  DiagUsb ();
  LOG ("selftest: checkpoint before the usb switch\n");
  MaxUsbSwitch (MAX_COM_USB);                           /* harmless with a PC attached: already on USB */
  TouchDiag ();
  LOG ("selftest: done, warm reset\n");
  LogToCard ();
  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
#endif

  mAbStatus = AbSlotRead (&mAb);
#ifdef SPES_AB_FIX
  /* one-off repair: attributes say a, GUIDs are still on b -> put the attributes back on b */
  if (!EFI_ERROR (mAbStatus) && AB_ACTIVE (mAb.AttrA)) {
    EFI_INPUT_KEY k;
    EFI_STATUS st = AbSlotSetActive (&mAb, TRUE);
    gST->ConOut->ClearScreen (gST->ConOut);
    ConPrint ("  AB FIX: attributes back to slot b: %r\r\n  a=%016lx b=%016lx\r\n  Any key\r\n", st, mAb.AttrA, mAb.AttrB);
    while (!KeyPressed (&k)) {
      gBS->Stall (100 * 1000);
    }
  }
#endif
  if (!EFI_ERROR (mAbStatus) && AB_ACTIVE (mAb.AttrB) && !AB_SUCCESS (mAb.AttrB)) {
    mAbStatus = AbSlotMarkBSuccessful (&mAb);        /* keep ABL from falling back to slot a */
  }
  if (AbMiscTakeAndroidRequest () && !EFI_ERROR (mAbStatus) && AB_ACTIVE (mAb.AttrB)) {
    StartAndroid (FALSE);                              /* asked for in Windows (recovery: it also left boot-recovery in misc) */
  }

  /*
   * Main menu = WinRE-look touch page with a 5 s countdown to Windows. Its back arrow (or missing
   * bitmaps) falls back to the old 3 s text menu, whose last item opens the touch page again.
   */
  for (;;) {
    if (!textMenu) {
      choice = WinReMenu (firstMenu ? 5 : 0);
      firstMenu = FALSE;
      DisplayBootGraphic (BG_SYSTEM_LOGO);              /* logos back, boot messages / text menu on top */
      if (choice >= WINRE_BACK) {
        textMenu = TRUE;
        continue;
      }
    } else {
      choice = BootMenu (3);
      if (choice == MENU_WINRE) {
        textMenu = FALSE;
        continue;
      }
    }
    if (choice == MENU_SAVELOG) {
      DiagUsb ();
      MaxDump ("savelog");
#ifdef SPES_CHG_MAX77729
      GeniSelect (SPES_SE1_BASE);
      MaxOtgSet (FALSE);                                /* no 5 V on VBUS across the reset */
#endif
      gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
    }
    if (choice == MENU_LOG || choice == MENU_USB) {
      if (choice == MENU_LOG) {
        ShowLog ();
      } else {
        RetryOtg ();
      }
      DisplayBootGraphic (BG_SYSTEM_LOGO);
      continue;
    }
    if (choice == MENU_ANDROID || choice == MENU_RECOVERY) {
      StartAndroid (choice == MENU_RECOVERY);            /* returns only if it could not switch */
      ConPrint ("  Any key: back to menu\r\n");
      while (!KeyPressed (&key)) {
        gBS->Stall (100 * 1000);
      }
      continue;
    } else if (choice == MENU_FASTBOOT) {
      ConPrint ("\r\n  Rebooting to fastboot...\r\n");
      RebootWithReason (ABL_REASON_FASTBOOT);
    } else if (choice == MENU_WINDOWS_NOGPU) {
      EFI_STATUS st = DisableGpu0 ();
      ConPrint ("\r\n  GPU0 off in DSDT: %r\r\n", st);
      if (EFI_ERROR (st)) {
        ConPrint ("  NOT patched. Any key: back to menu\r\n");
        while (!KeyPressed (&key)) {
          gBS->Stall (100 * 1000);
        }
        continue;
      }
    } else if (choice == MENU_POWEROFF) {
      {
        /*
         * PSCI SYSTEM_OFF works, but the charger boost keeps 5 V on VBUS after the SoC is off;
         * the PMIC sees a cable and powers straight back on. Drop OTG_CONFIG first.
         */
#ifdef SPES_CHG_MAX77729
        UINT8 r03 = 0, r0b = 0;
        GeniOpen (&gSpesSe1);                          /* touch left the engine on SE2 */
        MaxOtgSet (FALSE);
        gBS->Stall (300 * 1000);
        RegRead (MAX_CHG_ADDR, MAX_CHG_DTLS00, &r0b);
        ConPrint ("\r\n  Powering off (OTG off, chgin_dtls=%u; a cable on USB turns it back on)\r\n", (r0b >> 5) & 3);
        (VOID)r03;
#else
        UINT8 r03 = 0, r0b = 0;
        RegRead (BQ_ADDR, 0x03, &r03);
        RegWrite (BQ_ADDR, 0x03, r03 & ~0x20);
        gBS->Stall (300 * 1000);
        RegRead (BQ_ADDR, 0x0B, &r0b);
        ConPrint ("\r\n  Powering off (OTG off, vbus_stat=%u; a cable on USB turns it back on)\r\n", r0b >> 5);
#endif
        gBS->Stall (1 * 1000 * 1000);
      }
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
    }
    break;                                              /* Windows */
  }

  /*
   * No USB 5V wait here any more: SpesBattery in Windows runs the Type-C roles itself
   * (rt1711h DRP toggling: hub -> OTG boost, charger -> sink), so hub/charger hot-swap there.
   */
  LOG ("boot: Windows%a\n", choice == MENU_WINDOWS_NOGPU ? " (no GPU)" : "");
  LogToCard ();
  gBS->RaiseTPL (TPL_CALLBACK);
}

EFI_STATUS
EFIAPI
SpesOtgEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  STATIC CONST UINT8 BqRegs[] = { 0x00, 0x03, 0x07, 0x0A, 0x0B, 0x0C, 0x14 };
  STATIC CONST UINT8 TcRegs[] = { 0x00, 0x01, 0x02, 0x03, 0x1A, 0x1C, 0x1D, 0x1E };
  EFI_STATUS s;
  UINT8 r03 = 0, r07 = 0, r0b = 0, r0c = 0;
  UINT32 ctl;
  EFI_EVENT ev;

  EfiCreateEventReadyToBootEx (TPL_CALLBACK, OnReadyToBoot, NULL, &ev);
#ifdef SPES_AUTOTEST
  DiagWatchdogStart (90);
  DiagGpio ("entry");
#endif

  LOG ("start, gpio4 ctl=%08x gpio5 ctl=%08x usb_sw(gpio66) ctl=%08x io=%08x\n",
          MmioRead32 (TLMM_PIN (TLMM_WEST, QUP1_I2C_SDA)), MmioRead32 (TLMM_PIN (TLMM_WEST, QUP1_I2C_SCL)),
          MmioRead32 (TLMM_PIN (TLMM_WEST, USB_SWITCH_GPIO)), MmioRead32 (TLMM_PIN (TLMM_WEST, USB_SWITCH_GPIO) + 4));

  /* qupv3_se1_i2c_active: func qup1, 2 mA, no bias */
  ctl = (QUP1_FUNC << 2) | (0u << 6);
  MmioWrite32 (TLMM_PIN (TLMM_WEST, QUP1_I2C_SDA), ctl);
  MmioWrite32 (TLMM_PIN (TLMM_WEST, QUP1_I2C_SCL), ctl);

  s = GeniOpen (&gSpesSe1);
  if (EFI_ERROR (s)) {
    LOG ("GENI init failed: %r\n", s);
    return EFI_SUCCESS;
  }

#ifdef SPES_CHG_MAX77729
  {
    MaxDump ("entry");
    MaxCcInit ("entry");
    TypecPoll ();
    (VOID)BqRegs; (VOID)TcRegs; (VOID)r03; (VOID)r07; (VOID)r0b; (VOID)r0c;
    return EFI_SUCCESS;
  }
#else
  DumpRegs (BQ_ADDR, "bq", BqRegs, ARRAY_SIZE (BqRegs));
  DumpRegs (TCPC_ADDR, "tcpc", TcRegs, ARRAY_SIZE (TcRegs));

  s = RegRead (BQ_ADDR, 0x07, &r07);
  if (!EFI_ERROR (s)) {
    s = RegWrite (BQ_ADDR, 0x07, r07 & ~0x30);          /* WATCHDOG[5:4] = 00: disabled */
  }
  if (!EFI_ERROR (s)) {
    s = RegRead (BQ_ADDR, 0x03, &r03);
  }
  if (!EFI_ERROR (s)) {
    s = RegWrite (BQ_ADDR, 0x03, r03 | 0x20);           /* OTG_CONFIG = 1 */
  }
  LOG ("bq otg enable: %r (reg07 %02x reg03 %02x)\n", s, r07, r03);

  MicroSecondDelay (100 * 1000);
  RegRead (BQ_ADDR, 0x0B, &r0b);
  RegRead (BQ_ADDR, 0x0C, &r0c);                       /* fault reg is read-to-clear: read twice */
  RegRead (BQ_ADDR, 0x0C, &r0c);
  RegRead (BQ_ADDR, 0x03, &r03);
  LOG ("after: reg03=%02x reg0b=%02x (vbus_stat=%u, 7=otg) reg0c=%02x\n",
          r03, r0b, r0b >> 5, r0c);
  return EFI_SUCCESS;
#endif
}
