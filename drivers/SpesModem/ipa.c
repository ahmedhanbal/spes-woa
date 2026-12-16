/*
 * Qualcomm IPA v4.2 / GSI v4.0 AP-side data-plane engine (SM6225 / Redmi Note 11 spes).
 *
 * Polled design (no GSI/IPA interrupts required; CNTXT_INTSET = IRQ with all masks 0):
 *  - IpaSetup(): called from ModemPas.c right after GSI firmware (ipa_fws, PAS 15) is running
 *    and BEFORE the modem boots:
 *      1. Allocates SMEM item 497 (8 KiB) in apps<->modem partition if absent.
 *      2. Programs IPA v4.2 core hardware registers & resource group limits.
 *      3. Allocates one contiguous write-combined DMA block (below 4 GiB) for all 4 AP TRE rings,
 *         4 AP event rings, zero buffer, filter/route table init buffer, immediate command pool,
 *         and RX/TX packet buffers.
 *      4. Initializes GSI IRQ mode (IRQ, not MSI), allocates & programs AP event rings 0..3 and
 *         AP channels 0..3 (ch 0 AP_MODEM_TX ep 1, ch 1 AP_COMMAND_TX ep 6, ch 2 AP_LAN_RX ep 8,
 *         ch 3 AP_MODEM_RX ep 9), and allocates modem channels 0..3 (EE 1 quirk on IPA v4.2).
 *      5. Programs IPA endpoint registers for ep 6, ep 8, ep 1, ep 9.
 *      6. Starts AP_COMMAND_TX (ch 1) and submits immediate commands to initialize IPA-local
 *         header memory, zero modem/AP proc-ctx & modem SRAM, set LOCAL_PKT_PROC_CNTXT, and
 *         initialize IPv4/IPv6 filter & route tables to the zero rule.
 *      7. Starts AP_LAN_RX (ch 2), posts exception RX buffers, and sets ROUTE default pipe = ep 8.
 *  - IpaModemStart(UlAgg, DlAgg): called by wwan.c right after WDA SET_DATA_FORMAT succeeds
 *    (before BIND_MUX_DATA_PORT / START_NETWORK). Programs ep 1 & ep 9 to match the negotiated
 *    framing (QMAP, QMAPv4, or raw-IP), starts ch 0 & ch 3, and posts 32 x 8192 B RX buffers.
 *  - IpaTxIp4(MuxId, Pkt, Len): wraps an IPv4 packet (QMAP / QMAPv4 / raw-IP) and submits a TRE
 *    on ch 0 (AP_MODEM_TX).
 *  - IpaPoll(): called from the GLINK polling loop to drain completed events on ch 0, ch 2, ch 3,
 *    unwrap QMAP / raw-IP downlink packets, pass them to WwanIp4Rx(), and replenish RX buffers.
 */
#include "Modem.h"

#define Out ModemOut

/* ---------------- Hardware addresses (spes.dts, SM6225 IPA v4.2 / GSI v4.0) ---------------- */

#define IPA_REG_PA            0x05840000u
#define IPA_REG_SIZE          0x00004000u
#define IPA_SRAM_PA           0x05847000u
#define IPA_SRAM_SIZE         0x00002000u

#define GSI_BASE_PA           0x05804000u
#define GSI_INTER_EE0_PA      (GSI_BASE_PA + 0x0C000u)
#define GSI_EE0_WIN_PA        (GSI_BASE_PA + 0x1C000u)
#define GSI_EE0_WIN_SIZE      0x00004000u   /* 0x1C000..0x1FFFF: ch, ev, db, ctrl */

/* Offsets within GSI_EE0_WIN_PA (relative to 0x1C000) */
#define GSI_CH_BASE           0x0000u       /* stride 0x80 */
#define GSI_EV_BASE           0x1000u       /* stride 0x80 */
#define GSI_CH_DB_BASE        0x2000u       /* stride 0x08 */
#define GSI_EV_DB_BASE        0x2100u       /* stride 0x08 */
#define GSI_CTRL_BASE         0x3000u

/* Channel context registers (offset from GSI_CH_BASE + 0x80 * ch) */
#define CH_CNTXT_0            0x00u
#define CH_CNTXT_1            0x04u
#define CH_CNTXT_2            0x08u
#define CH_CNTXT_3            0x0Cu
#define CH_QOS                0x5Cu
#define CH_SCRATCH_0          0x60u
#define CH_SCRATCH_1          0x64u
#define CH_SCRATCH_2          0x68u
#define CH_SCRATCH_3          0x6Cu

/* Event ring context registers (offset from GSI_EV_BASE + 0x80 * ev) */
#define EV_CNTXT_0            0x00u
#define EV_CNTXT_1            0x04u
#define EV_CNTXT_2            0x08u
#define EV_CNTXT_3            0x0Cu
#define EV_CNTXT_4            0x10u         /* hardware write pointer (low 32 bits of PA) */
#define EV_CNTXT_8            0x20u
#define EV_CNTXT_9            0x24u
#define EV_CNTXT_10           0x28u
#define EV_CNTXT_11           0x2Cu
#define EV_CNTXT_12           0x30u
#define EV_CNTXT_13           0x34u

/* GSI EE 0 control / IRQ registers (offset from GSI_CTRL_BASE) */
#define GSI_STATUS            0x000u
#define GSI_CH_CMD            0x008u
#define GSI_EV_CH_CMD         0x010u
#define GSI_GENERIC_CMD       0x018u
#define GSI_HW_PARAM_2        0x040u
#define GSI_TYPE_IRQ          0x080u
#define GSI_TYPE_IRQ_MSK      0x088u
#define GSI_SRC_CH_IRQ        0x090u
#define GSI_SRC_EV_IRQ        0x094u
#define GSI_SRC_CH_IRQ_MSK    0x098u
#define GSI_SRC_EV_IRQ_MSK    0x09Cu
#define GSI_SRC_CH_IRQ_CLR    0x0A0u
#define GSI_SRC_EV_IRQ_CLR    0x0A4u
#define GSI_SRC_IEOB_IRQ      0x0B0u
#define GSI_SRC_IEOB_IRQ_MSK  0x0B8u
#define GSI_SRC_IEOB_IRQ_CLR  0x0C0u
#define GSI_GLOB_IRQ_STTS     0x100u
#define GSI_GLOB_IRQ_EN       0x108u
#define GSI_GLOB_IRQ_CLR      0x110u
#define GSI_GSI_IRQ_STTS      0x118u
#define GSI_GSI_IRQ_EN        0x120u
#define GSI_GSI_IRQ_CLR       0x128u
#define GSI_CNTXT_INTSET      0x180u
#define GSI_ERROR_LOG         0x200u
#define GSI_ERROR_LOG_CLR     0x210u
#define GSI_CNTXT_SCRATCH_0   0x400u

/* GSI protocol & command opcodes */
#define GSI_PROTO_GPI         2u
#define GSI_CH_OP_ALLOC       0x0u
#define GSI_CH_OP_START       0x1u
#define GSI_CH_OP_STOP        0x2u
#define GSI_CH_OP_RESET       0x9u
#define GSI_EV_OP_ALLOC       0x0u
#define GSI_GEN_OP_ALLOC_CH   0x2u
#define GSI_EE_MODEM          1u

#define GSI_STATE_NOT_ALLOC   0u
#define GSI_STATE_ALLOCATED   1u
#define GSI_STATE_STARTED     2u

#define GSI_IRQ_CH_CTRL       (1u << 0)
#define GSI_IRQ_EV_CTRL       (1u << 1)
#define GSI_IRQ_GLOB_EE       (1u << 2)
#define GSI_GLOB_ERROR_INT    (1u << 0)
#define GSI_GLOB_GP_INT1      (1u << 1)

/* IPA v4.2 core registers (offset from IPA_REG_PA) */
#define IPA_COMP_CFG          0x003Cu
#define IPA_CLKON_CFG         0x0044u
#define IPA_ROUTE             0x0048u
#define IPA_SHARED_MEM_SIZE   0x0054u
#define IPA_QSB_MAX_WRITES    0x0074u
#define IPA_QSB_MAX_READS     0x0078u
#define IPA_FILT_ROUT_HASH_EN 0x0148u
#define IPA_BCR               0x01D0u
#define IPA_LOCAL_PROC_CNTXT  0x01E8u
#define IPA_COUNTER_CFG       0x01F0u
#define IPA_TX_CFG            0x01FCu
#define IPA_FLAVOR_0          0x0210u
#define IPA_IDLE_IND_CFG      0x0240u
#define IPA_SRC_RSRC_01_BASE  0x0400u       /* stride 0x20 per rsrc type */
#define IPA_DST_RSRC_01_BASE  0x0500u       /* stride 0x20 per rsrc type */

/* IPA v4.2 endpoint registers (base + 0x70 * endpoint_id) */
#define IPA_EP_STRIDE         0x0070u
#define IPA_EP_CFG(e)         (0x0808u + IPA_EP_STRIDE * (e))
#define IPA_EP_NAT(e)         (0x080Cu + IPA_EP_STRIDE * (e))
#define IPA_EP_HDR(e)         (0x0810u + IPA_EP_STRIDE * (e))
#define IPA_EP_HDR_EXT(e)     (0x0814u + IPA_EP_STRIDE * (e))
#define IPA_EP_HDR_META(e)    (0x0818u + IPA_EP_STRIDE * (e))
#define IPA_EP_MODE(e)        (0x0820u + IPA_EP_STRIDE * (e))
#define IPA_EP_AGGR(e)        (0x0824u + IPA_EP_STRIDE * (e))
#define IPA_EP_HOLB_EN(e)     (0x082Cu + IPA_EP_STRIDE * (e))
#define IPA_EP_DEAGGR(e)      (0x0834u + IPA_EP_STRIDE * (e))
#define IPA_EP_RSRC_GRP(e)    (0x0838u + IPA_EP_STRIDE * (e))
#define IPA_EP_SEQ(e)         (0x083Cu + IPA_EP_STRIDE * (e))
#define IPA_EP_STATUS(e)      (0x0840u + IPA_EP_STRIDE * (e))

#define IPA_IRQ_STTS_EE0      0x3008u
#define IPA_IRQ_EN_EE0        0x300Cu
#define IPA_IRQ_CLR_EE0       0x3010u
#define IPA_IRQ_SUSP_EN_EE0   0x3034u
#define IPA_IRQ_SUSP_CLR_EE0  0x3038u

/* IPA v4.2 AP channels & endpoints */
#define CH_MODEM_TX           0u
#define CH_CMD_TX             1u
#define CH_LAN_RX             2u
#define CH_MODEM_RX           3u
#define AP_CH_COUNT           4u

#define EP_AP_MODEM_TX        1u
#define EP_AP_CMD_TX          6u
#define EP_AP_LAN_RX          8u
#define EP_AP_MODEM_RX        9u
#define EP_MODEM_AP_RX        10u

/* IPA immediate command opcodes */
#define IPA_CMD_V4_FILT_INIT  0x03u
#define IPA_CMD_V6_FILT_INIT  0x04u
#define IPA_CMD_V4_ROUT_INIT  0x07u
#define IPA_CMD_V6_ROUT_INIT  0x08u
#define IPA_CMD_HDR_INIT_LOC  0x09u
#define IPA_CMD_DMA_SHARED    0x13u

/* GSI TRE types & flags */
#define GSI_RE_XFER           0x2u
#define GSI_RE_IMMD_CMD       0x3u
#define TRE_FLAG_CHAIN        (1u << 0)
#define TRE_FLAG_IEOT         (1u << 9)
#define TRE_FLAG_BEI          (1u << 10)
#define TRE_TYPE_SHIFT        16u

/* Ring and DMA pool geometry (all rings 256 x 16 = 4096 B -> naturally 4 KiB aligned) */
#define RING_ELEMS            256u
#define RING_BYTES            (RING_ELEMS * 16u)    /* 4096 */
#define ZERO_BUF_BYTES        8192u
#define CMD_POOL_SLOTS        64u
#define CMD_SLOT_BYTES        64u
#define LAN_RX_BUFS           16u
#define MODEM_RX_BUFS         64u
#define RX_BUF_BYTES          8192u
#define MODEM_TX_BUFS         64u
#define TX_BUF_BYTES          4096u

#define OFF_TRE_RINGS         0x00000u                                        /* 4 * 4K = 16K */
#define OFF_EV_RINGS          (OFF_TRE_RINGS + AP_CH_COUNT * RING_BYTES)      /* 0x04000, 16K */
#define OFF_ZERO_BUF          (OFF_EV_RINGS  + AP_CH_COUNT * RING_BYTES)      /* 0x08000,  8K */
#define OFF_TABLE_BUF         (OFF_ZERO_BUF  + ZERO_BUF_BYTES)                /* 0x0A000,  4K */
#define OFF_CMD_POOL          (OFF_TABLE_BUF + 4096u)                         /* 0x0B000,  4K */
#define OFF_LAN_RX_BUFS       (OFF_CMD_POOL  + 4096u)                         /* 0x0C000, 128K */
#define OFF_MODEM_RX_BUFS     (OFF_LAN_RX_BUFS + LAN_RX_BUFS * RX_BUF_BYTES)  /* 0x2C000, 256K */
#define OFF_MODEM_TX_BUFS     (OFF_MODEM_RX_BUFS + MODEM_RX_BUFS * RX_BUF_BYTES) /* 0x6C000, 128K */
#define IPA_DMA_TOTAL         (OFF_MODEM_TX_BUFS + MODEM_TX_BUFS * TX_BUF_BYTES) /* 0x8C000 = 560K */

#pragma pack(1)
typedef struct {
  UINT64 Addr;
  UINT16 LenOp;
  UINT16 Reserved;
  UINT32 Flags;
} GSI_TRE;

typedef struct {
  UINT64 XferPtr;
  UINT16 Len;
  UINT8  Reserved1;
  UINT8  Code;
  UINT16 Reserved2;
  UINT8  Type;
  UINT8  ChId;
} GSI_EVENT;

typedef struct {
  UINT64 HashRulesAddr;
  UINT64 Flags;
  UINT64 NhashRulesAddr;
} IPA_CMD_FLTRT_INIT;

typedef struct {
  UINT64 HdrTableAddr;
  UINT32 Flags;
  UINT32 Reserved;
} IPA_CMD_HDR_INIT_LOCAL;

typedef struct {
  UINT16 ClearAfterRead;
  UINT16 Size;
  UINT16 LocalAddr;
  UINT16 Flags;
  UINT64 SystemAddr;
} IPA_CMD_DMA_SHARED_MEM;
#pragma pack()

typedef struct {
  GSI_TRE   *TreVa;
  UINT64     TrePa;
  GSI_EVENT *EvVa;
  UINT64     EvPa;
  UINT32     TreIdx;       /* next TRE slot to write (free-running) */
  UINT32     EvIdx;        /* next event slot to consume (free-running) */
  UINT32     TlvCount;
  BOOLEAN    TowardIpa;
  BOOLEAN    IsCmd;
  BOOLEAN    Started;
} AP_CHAN;

/* ---------------- Module state ---------------- */

BOOLEAN gIpaReady;

STATIC volatile UINT8 *mIpa;
STATIC volatile UINT8 *mGsi;
STATIC UINT8          *mDmaVa;
STATIC UINT64          mDmaPa;
STATIC AP_CHAN         mCh[AP_CH_COUNT];
STATIC UINT32          mCmdSlot;
STATIC UINT32          mTxSlot;
STATIC UINT32          mUlAgg;
STATIC UINT32          mDlAgg;
STATIC BOOLEAN         mModemStarted;
STATIC UINTN           mTxPkts, mTxEvents, mRxPkts, mRxEvents, mLanEvents;

/* Track which buffer index each posted RX TRE refers to */
STATIC UINT8           mLanTreBuf[RING_ELEMS];
STATIC UINT8           mModemTreBuf[RING_ELEMS];

/* ---------------- MMIO helpers ---------------- */

STATIC UINT32 IpaR(UINT32 Off)            { return MmioRead32 ((UINTN)(mIpa + Off)); }
STATIC VOID   IpaW(UINT32 Off, UINT32 V)  { MmioWrite32 ((UINTN)(mIpa + Off), V); }
STATIC UINT32 GsiR(UINT32 Off)            { return MmioRead32 ((UINTN)(mGsi + Off)); }
STATIC VOID   GsiW(UINT32 Off, UINT32 V)  { MmioWrite32 ((UINTN)(mGsi + Off), V); }

STATIC UINT32 ChR(UINT32 Ch, UINT32 Reg)            { return GsiR (GSI_CH_BASE + Ch * 0x80u + Reg); }
STATIC VOID   ChW(UINT32 Ch, UINT32 Reg, UINT32 V)  { GsiW (GSI_CH_BASE + Ch * 0x80u + Reg, V); }
STATIC UINT32 EvR(UINT32 Ev, UINT32 Reg)            { return GsiR (GSI_EV_BASE + Ev * 0x80u + Reg); }
STATIC VOID   EvW(UINT32 Ev, UINT32 Reg, UINT32 V)  { GsiW (GSI_EV_BASE + Ev * 0x80u + Reg, V); }

STATIC VOID RingEvDb(UINT32 Ev, UINT32 NextIdx)
{
  UINT32 prev = (NextIdx - 1u) & (RING_ELEMS - 1u);
  UINT32 paLo = (UINT32)(mCh[Ev].EvPa + prev * 16u);
  mCh[Ev].EvIdx = NextIdx;
  MemoryFence ();
  GsiW (GSI_EV_DB_BASE + Ev * 8u, paLo);
}

STATIC VOID RingChDb(UINT32 Ch)
{
  UINT32 idx = mCh[Ch].TreIdx & (RING_ELEMS - 1u);
  UINT32 paLo = (UINT32)(mCh[Ch].TrePa + idx * 16u);
  MemoryFence ();
  GsiW (GSI_CH_DB_BASE + Ch * 8u, paLo);
}

/* ---------------- GSI control commands (polled) ---------------- */

STATIC BOOLEAN GsiEvCmd(UINT32 Ev, UINT32 Op, UINT32 WantState)
{
  UINT32 t, st, state;

  GsiW (GSI_CTRL_BASE + GSI_SRC_EV_IRQ_CLR, 0xFFFFFFFFu);
  GsiW (GSI_CTRL_BASE + GSI_SRC_EV_IRQ_MSK, 1u << Ev);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, GSI_IRQ_EV_CTRL);
  MemoryFence ();
  GsiW (GSI_CTRL_BASE + GSI_EV_CH_CMD, (Op << 24) | Ev);
  for (t = 0; t < 500; t++) {
    st = GsiR (GSI_CTRL_BASE + GSI_SRC_EV_IRQ);
    if ((st & (1u << Ev)) != 0) {
      break;
    }
    KeStallExecutionProcessor (100);
  }
  GsiW (GSI_CTRL_BASE + GSI_SRC_EV_IRQ_CLR, 1u << Ev);
  GsiW (GSI_CTRL_BASE + GSI_SRC_EV_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, 0);
  state = (EvR (Ev, EV_CNTXT_0) >> 20) & 0xFu;
  if (state != WantState) {
    Out ("  ipa: GSI ev %u op %u failed: state %u (want %u) t=%u err=%08x\r\n",
         Ev, Op, state, WantState, t, GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG));
    return FALSE;
  }
  return TRUE;
}

STATIC BOOLEAN GsiChCmd(UINT32 Ch, UINT32 Op, UINT32 WantState)
{
  UINT32 t, st, state;

  GsiW (GSI_CTRL_BASE + GSI_SRC_CH_IRQ_CLR, 0xFFFFFFFFu);
  GsiW (GSI_CTRL_BASE + GSI_SRC_CH_IRQ_MSK, 1u << Ch);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, GSI_IRQ_CH_CTRL);
  MemoryFence ();
  GsiW (GSI_CTRL_BASE + GSI_CH_CMD, (Op << 24) | Ch);
  for (t = 0; t < 500; t++) {
    st = GsiR (GSI_CTRL_BASE + GSI_SRC_CH_IRQ);
    if ((st & (1u << Ch)) != 0) {
      break;
    }
    KeStallExecutionProcessor (100);
  }
  GsiW (GSI_CTRL_BASE + GSI_SRC_CH_IRQ_CLR, 1u << Ch);
  GsiW (GSI_CTRL_BASE + GSI_SRC_CH_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, 0);
  state = (ChR (Ch, CH_CNTXT_0) >> 20) & 0xFu;
  if (state != WantState) {
    Out ("  ipa: GSI ch %u op %u failed: state %u (want %u) t=%u err=%08x\r\n",
         Ch, Op, state, WantState, t, GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG));
    return FALSE;
  }
  return TRUE;
}

STATIC VOID GsiProgramEv(UINT32 Ev)
{
  AP_CHAN *c = &mCh[Ev];

  EvW (Ev, EV_CNTXT_0, GSI_PROTO_GPI | (1u << 16) | (16u << 24));
  EvW (Ev, EV_CNTXT_1, RING_BYTES);
  EvW (Ev, EV_CNTXT_2, (UINT32)c->EvPa);
  EvW (Ev, EV_CNTXT_3, (UINT32)(c->EvPa >> 32));
  EvW (Ev, EV_CNTXT_8, 32u | (1u << 16));   /* 1 ms modt, modc = 1 */
  EvW (Ev, EV_CNTXT_9, 0);
  EvW (Ev, EV_CNTXT_10, 0);
  EvW (Ev, EV_CNTXT_11, 0);
  EvW (Ev, EV_CNTXT_12, 0);
  EvW (Ev, EV_CNTXT_13, 0);
  RingEvDb (Ev, 0);
}

STATIC VOID GsiProgramCh(UINT32 Ch)
{
  AP_CHAN *c = &mCh[Ch];
  UINT32 v, s3;

  v = GSI_PROTO_GPI | (c->TowardIpa ? (1u << 3) : 0u) | (Ch << 14) | (16u << 24);
  ChW (Ch, CH_CNTXT_0, v);
  ChW (Ch, CH_CNTXT_1, RING_BYTES);
  ChW (Ch, CH_CNTXT_2, (UINT32)c->TrePa);
  ChW (Ch, CH_CNTXT_3, (UINT32)(c->TrePa >> 32));

  /* Command channel gets low WRR priority (0xF); data channels use escape buffer only */
  ChW (Ch, CH_QOS, c->IsCmd ? 0x0000000Fu : (1u << 10));

  /* GPI scratch: word3 high16 = max_outstanding_tre, word4 high16 = outstanding_threshold (preserve low16) */
  ChW (Ch, CH_SCRATCH_0, 0);
  ChW (Ch, CH_SCRATCH_1, 0);
  ChW (Ch, CH_SCRATCH_2, (c->TlvCount * 16u) << 16);
  s3 = ChR (Ch, CH_SCRATCH_3);
  ChW (Ch, CH_SCRATCH_3, (s3 & 0xFFFFu) | ((2u * 16u) << 16));
  MemoryFence ();
}

STATIC BOOLEAN GsiAllocModemCh(UINT32 ModemCh)
{
  UINT32 t, st = 0, res, v;

  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, GSI_IRQ_GLOB_EE);
  GsiW (GSI_CTRL_BASE + GSI_GLOB_IRQ_CLR, GSI_GLOB_GP_INT1);
  GsiW (GSI_CTRL_BASE + GSI_GLOB_IRQ_EN, GSI_GLOB_ERROR_INT | GSI_GLOB_GP_INT1);
  v = GsiR (GSI_CTRL_BASE + GSI_CNTXT_SCRATCH_0);
  GsiW (GSI_CTRL_BASE + GSI_CNTXT_SCRATCH_0, v & ~(7u << 5));
  MemoryFence ();
  GsiW (GSI_CTRL_BASE + GSI_GENERIC_CMD, GSI_GEN_OP_ALLOC_CH | (ModemCh << 5) | (GSI_EE_MODEM << 10));
  for (t = 0; t < 500 && ((st = GsiR (GSI_CTRL_BASE + GSI_GLOB_IRQ_STTS)) & GSI_GLOB_GP_INT1) == 0; t++) {
    KeStallExecutionProcessor (100);
  }
  res = (GsiR (GSI_CTRL_BASE + GSI_CNTXT_SCRATCH_0) >> 5) & 7u;
  GsiW (GSI_CTRL_BASE + GSI_GLOB_IRQ_CLR, GSI_GLOB_GP_INT1);
  GsiW (GSI_CTRL_BASE + GSI_GLOB_IRQ_EN, GSI_GLOB_ERROR_INT);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, 0);
  Out ("  ipa: GSI allocate modem ch %u: %a (%u x 100 us) res %u%a (err %08x)\r\n",
       ModemCh, (st & GSI_GLOB_GP_INT1) ? "done" : "TIMEOUT", t, res,
       res == 1 ? " OK" : res == 2 ? " (already)" : "", GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG));
  return (st & GSI_GLOB_GP_INT1) != 0 && (res == 1 || res == 2);
}

/* ---------------- Immediate commands on AP_COMMAND_TX (ch 1) ---------------- */

STATIC VOID *AllocCmdPayload(UINT64 *OutPa)
{
  UINT32 slot = mCmdSlot++ % CMD_POOL_SLOTS;
  UINT32 off = OFF_CMD_POOL + slot * CMD_SLOT_BYTES;
  ZeroMem (mDmaVa + off, CMD_SLOT_BYTES);
  *OutPa = mDmaPa + off;
  return mDmaVa + off;
}

STATIC VOID PushCmdTre(UINT64 PayloadPa, UINT16 Opcode, BOOLEAN Last)
{
  AP_CHAN *c = &mCh[CH_CMD_TX];
  GSI_TRE *tre = &c->TreVa[c->TreIdx & (RING_ELEMS - 1u)];
  UINT32 flags = (GSI_RE_IMMD_CMD << TRE_TYPE_SHIFT) | (Last ? TRE_FLAG_IEOT : TRE_FLAG_CHAIN);

  tre->Addr     = PayloadPa;
  tre->LenOp    = Opcode;
  tre->Reserved = 0;
  tre->Flags    = flags;
  c->TreIdx++;
}

STATIC BOOLEAN CommitCmdAndWait(CONST CHAR8 *Tag)
{
  AP_CHAN *c = &mCh[CH_CMD_TX];
  UINT32 oldEv = c->EvIdx & (RING_ELEMS - 1u);
  UINT32 hwEv = oldEv, t;

  RingChDb (CH_CMD_TX);
  for (t = 0; t < 2000; t++) {
    UINT32 wp = EvR (CH_CMD_TX, EV_CNTXT_4);
    hwEv = ((wp - (UINT32)c->EvPa) >> 4) & (RING_ELEMS - 1u);
    if (hwEv != oldEv) {
      break;
    }
    KeStallExecutionProcessor (100);
  }
  if (hwEv == oldEv) {
    Out ("  ipa: cmd %a TIMEOUT (ev wp %08x, err %08x)\r\n",
         Tag, EvR (CH_CMD_TX, EV_CNTXT_4), GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG));
    return FALSE;
  }
  RingEvDb (CH_CMD_TX, hwEv);
  Out ("  ipa: cmd %a ok (%u x 100 us, ev %u->%u)\r\n", Tag, t, oldEv, hwEv);
  return TRUE;
}

STATIC VOID AddHdrInitLocal(UINT32 SramOff, UINT16 Size, UINT64 ZeroPa, BOOLEAN Last)
{
  UINT64 pa;
  IPA_CMD_HDR_INIT_LOCAL *p = (IPA_CMD_HDR_INIT_LOCAL *)AllocCmdPayload (&pa);

  p->HdrTableAddr = ZeroPa;
  p->Flags        = ((UINT32)Size & 0xFFFu) | ((SramOff & 0xFFFFu) << 12);
  PushCmdTre (pa, IPA_CMD_HDR_INIT_LOC, Last);
}

STATIC VOID AddDmaShared(UINT32 SramOff, UINT16 Size, UINT64 SrcPa, BOOLEAN Last)
{
  UINT64 pa;
  IPA_CMD_DMA_SHARED_MEM *p = (IPA_CMD_DMA_SHARED_MEM *)AllocCmdPayload (&pa);

  p->ClearAfterRead = 0;
  p->Size           = Size;
  p->LocalAddr      = (UINT16)SramOff;
  p->Flags          = 0; /* 0 = write to IPA SRAM */
  p->SystemAddr     = SrcPa;
  PushCmdTre (pa, IPA_CMD_DMA_SHARED, Last);
}

STATIC VOID AddTableInit(UINT16 Opcode, UINT16 Size, UINT32 SramOff, UINT64 SrcPa, BOOLEAN Last)
{
  UINT64 pa;
  IPA_CMD_FLTRT_INIT *p = (IPA_CMD_FLTRT_INIT *)AllocCmdPayload (&pa);

  p->HashRulesAddr  = 0;
  p->Flags          = (((UINT64)Size & 0xFFFu) << 28) | (((UINT64)SramOff & 0xFFFFu) << 40);
  p->NhashRulesAddr = SrcPa;
  PushCmdTre (pa, Opcode, Last);
}

/* ---------------- IPA v4.2 hardware, resource & endpoint config ---------------- */

STATIC VOID IpaHwConfig(VOID)
{
  UINT32 smem, flav, txCfg, comp;
  STATIC CONST UINT8 srcMin[5] = { 3, 3, 10, 1, 5 };
  STATIC CONST UINT8 srcMax[5] = { 63, 3, 10, 1, 5 };
  STATIC CONST UINT8 dstMin[2] = { 3, 1 };
  STATIC CONST UINT8 dstMax[2] = { 3, 63 };
  UINT32 i;

  smem = IpaR (IPA_SHARED_MEM_SIZE);
  flav = IpaR (IPA_FLAVOR_0);
  Out ("  ipa: hw SHARED_MEM_SIZE %08x (size %u B, base %u), FLAVOR_0 %08x\r\n",
       smem, (smem & 0xFFFFu) * 8u, (smem >> 16) * 8u, flav);

  /* Disable AP IPA IRQs (polled driver) */
  IpaW (IPA_IRQ_EN_EE0, 0);
  IpaW (IPA_IRQ_CLR_EE0, 0xFFFFFFFFu);
  IpaW (IPA_IRQ_SUSP_EN_EE0, 0);
  IpaW (IPA_IRQ_SUSP_CLR_EE0, 0xFFFFFFFFu);

  /* Core IPA v4.2 hardware configuration */
  IpaW (IPA_BCR, 0);
  txCfg = IpaR (IPA_TX_CFG);
  IpaW (IPA_TX_CFG, txCfg & ~(1u << 12));           /* clear PA_MASK_EN */
  IpaW (IPA_CLKON_CFG, (1u << 28) | (1u << 29));    /* CLKON_GLOBAL | GLOBAL_2X_CLK */
  comp = IpaR (IPA_COMP_CFG);
  IpaW (IPA_COMP_CFG, comp | (1u << 7) | (1u << 8) | (1u << 15));
  IpaW (IPA_QSB_MAX_WRITES, 8u);
  IpaW (IPA_QSB_MAX_READS, 12u);
  IpaW (IPA_COUNTER_CFG, 15u << 4);                 /* 500 us aggregation granularity (32 kHz) */
  IpaW (IPA_FILT_ROUT_HASH_EN, 0);                  /* IPA v4.2 has no hashed tables */
  IpaW (IPA_IDLE_IND_CFG, 256u);                    /* debounce 256, const_non_idle 0 */

  /* Resource group 0 limits for IPA v4.2 */
  for (i = 0; i < 5; i++) {
    IpaW (IPA_SRC_RSRC_01_BASE + i * 0x20u, (UINT32)srcMin[i] | ((UINT32)srcMax[i] << 8));
  }
  for (i = 0; i < 2; i++) {
    IpaW (IPA_DST_RSRC_01_BASE + i * 0x20u, (UINT32)dstMin[i] | ((UINT32)dstMax[i] << 8));
  }
  MemoryFence ();
}

STATIC VOID IpaProgramCoreEndpoints(VOID)
{
  /* EP 6: AP_COMMAND_TX (toward IPA, DMA -> EP 8 AP_LAN_RX) */
  IpaW (IPA_EP_CFG (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_NAT (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_HDR (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_HDR_EXT (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_MODE (EP_AP_CMD_TX), 3u | (EP_AP_LAN_RX << 4));   /* IPA_DMA -> ep 8 */
  IpaW (IPA_EP_AGGR (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_DEAGGR (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_RSRC_GRP (EP_AP_CMD_TX), 0);
  IpaW (IPA_EP_SEQ (EP_AP_CMD_TX), 0x00u);                       /* IPA_SEQ_DMA */
  IpaW (IPA_EP_STATUS (EP_AP_CMD_TX), 0);

  /* EP 8: AP_LAN_RX (from IPA, exception pipe, aggr + status_enable) */
  IpaW (IPA_EP_CFG (EP_AP_LAN_RX), 0);
  IpaW (IPA_EP_HDR (EP_AP_LAN_RX), 0);
  IpaW (IPA_EP_HDR_EXT (EP_AP_LAN_RX), 2u << 10);                /* pad_align = ilog2(4) = 2 */
  IpaW (IPA_EP_HDR_META (EP_AP_LAN_RX), 0);
  IpaW (IPA_EP_AGGR (EP_AP_LAN_RX), 1u | (4u << 2) | (6u << 5) | (1u << 10));
  IpaW (IPA_EP_HOLB_EN (EP_AP_LAN_RX), 0);
  IpaW (IPA_EP_RSRC_GRP (EP_AP_LAN_RX), 0);
  IpaW (IPA_EP_STATUS (EP_AP_LAN_RX), 1u);                       /* STATUS_EN */
  MemoryFence ();
}

STATIC VOID IpaProgramModemEndpoints(UINT32 UlAgg, UINT32 DlAgg)
{
  BOOLEAN qmapUl = (UlAgg == 5 || UlAgg == 8 || UlAgg == 9);
  BOOLEAN qmapDl = (DlAgg == 5 || DlAgg == 8 || DlAgg == 9);
  BOOLEAN csumUl = (UlAgg == 8 || UlAgg == 9);
  BOOLEAN csumDl = (DlAgg == 8 || DlAgg == 9);
  UINT32 txMode  = SpesRegGetDword (MODEM_PARAMS, L"IpaTxMode", 0);

  /* EP 1: AP_MODEM_TX (toward IPA, ch 0) */
  IpaW (IPA_EP_CFG (EP_AP_MODEM_TX), csumUl ? ((1u << 1) | (1u << 3)) : 0u);
  IpaW (IPA_EP_NAT (EP_AP_MODEM_TX), 0);
  IpaW (IPA_EP_HDR (EP_AP_MODEM_TX), qmapUl ? ((csumUl ? 8u : 4u) | (1u << 6)) : 0u);
  IpaW (IPA_EP_HDR_EXT (EP_AP_MODEM_TX), qmapUl ? 1u : 0u);
  if (txMode == 1) {
    IpaW (IPA_EP_MODE (EP_AP_MODEM_TX), 3u | (EP_MODEM_AP_RX << 4));   /* IPA_DMA -> ep 10 */
    IpaW (IPA_EP_SEQ (EP_AP_MODEM_TX), 0x00u);                         /* IPA_SEQ_DMA */
  } else {
    IpaW (IPA_EP_MODE (EP_AP_MODEM_TX), 0);                            /* IPA_BASIC */
    IpaW (IPA_EP_SEQ (EP_AP_MODEM_TX), 0x06u | (0x08u << 8));          /* 1_PASS_SKIP_LAST_UC | REP_DMA_PARSER */
  }
  IpaW (IPA_EP_AGGR (EP_AP_MODEM_TX), 0);                              /* IPA_BYPASS_AGGR */
  IpaW (IPA_EP_DEAGGR (EP_AP_MODEM_TX), 0);
  IpaW (IPA_EP_RSRC_GRP (EP_AP_MODEM_TX), 0);
  IpaW (IPA_EP_STATUS (EP_AP_MODEM_TX), 1u | (EP_MODEM_AP_RX << 1));

  /* EP 9: AP_MODEM_RX (from IPA, ch 3) */
  IpaW (IPA_EP_CFG (EP_AP_MODEM_RX), csumDl ? (2u << 1) : 0u);
  if (qmapDl) {
    IpaW (IPA_EP_HDR (EP_AP_MODEM_RX), 4u | (1u << 6) | (1u << 7) | (1u << 19) | (2u << 20));
    IpaW (IPA_EP_HDR_EXT (EP_AP_MODEM_RX), 1u | (1u << 1) | (1u << 3));
    IpaW (IPA_EP_HDR_META (EP_AP_MODEM_RX), 0xFF000000u);
    IpaW (IPA_EP_AGGR (EP_AP_MODEM_RX), 1u | (4u << 2) | (6u << 5) | (1u << 10) | (1u << 21));
  } else {
    IpaW (IPA_EP_HDR (EP_AP_MODEM_RX), 0);
    IpaW (IPA_EP_HDR_EXT (EP_AP_MODEM_RX), 0);
    IpaW (IPA_EP_HDR_META (EP_AP_MODEM_RX), 0);
    IpaW (IPA_EP_AGGR (EP_AP_MODEM_RX), 0);
  }
  IpaW (IPA_EP_HOLB_EN (EP_AP_MODEM_RX), 0);
  IpaW (IPA_EP_RSRC_GRP (EP_AP_MODEM_RX), 0);
  IpaW (IPA_EP_STATUS (EP_AP_MODEM_RX), 0);
  MemoryFence ();
}

/* ---------------- RX buffer posting ---------------- */

STATIC VOID PostRxBuf(UINT32 Ch, UINT32 BufIdx)
{
  AP_CHAN *c = &mCh[Ch];
  UINT32 slot = c->TreIdx & (RING_ELEMS - 1u);
  GSI_TRE *tre = &c->TreVa[slot];
  UINT64 bufPa = mDmaPa + ((Ch == CH_LAN_RX) ? OFF_LAN_RX_BUFS : OFF_MODEM_RX_BUFS) + (UINT64)BufIdx * RX_BUF_BYTES;

  if (Ch == CH_LAN_RX) {
    mLanTreBuf[slot] = (UINT8)BufIdx;
  } else {
    mModemTreBuf[slot] = (UINT8)BufIdx;
  }
  tre->Addr     = bufPa;
  tre->LenOp    = (UINT16)RX_BUF_BYTES;
  tre->Reserved = 0;
  tre->Flags    = (GSI_RE_XFER << TRE_TYPE_SHIFT) | TRE_FLAG_IEOT;
  c->TreIdx++;
}

/* ---------------- Top-level IPA setup (before modem boots) ---------------- */

BOOLEAN IpaSetup(VOID)
{
  UINT32 i;
  UINT64 zeroPa, tblPa;
  UINT64 *tbl;
  SMEM_PART_HDR *part;
  volatile UINT32 *interEe;

  if (SpesRegGetDword (MODEM_PARAMS, L"GsiEnable", 1) == 0) {
    Out ("  ipa: GsiEnable=0: skipping IPA/GSI setup\r\n");
    return FALSE;
  }

  /* 1. Allocate SMEM item 497 (8 KiB) for IPA if not already present */
  part = SmemPartition (0, 1);
  if (part != NULL) {
    VOID *sm = SmemPrivAlloc (part, 497, 0x2000);
    Out ("  ipa: SMEM item 497 -> %p\r\n", sm);
  }

  /* 2. Map IPA core regs & GSI EE 0 window */
  mIpa = (volatile UINT8 *)MapPhys (IPA_REG_PA, IPA_REG_SIZE, FALSE);
  mGsi = (volatile UINT8 *)MapPhys (GSI_EE0_WIN_PA, GSI_EE0_WIN_SIZE, FALSE);
  if (mIpa == NULL || mGsi == NULL) {
    Out ("  ipa: MMIO map failed (ipa %p gsi %p)\r\n", mIpa, mGsi);
    return FALSE;
  }

  /* 3. Allocate contiguous DMA block (all rings 4 KiB-aligned, below 4 GiB, write-combined) */
  mDmaVa = (UINT8 *)PhysAlloc (IPA_DMA_TOTAL, &mDmaPa);
  if (mDmaVa == NULL) {
    Out ("  ipa: DMA alloc %u B failed\r\n", IPA_DMA_TOTAL);
    return FALSE;
  }
  Out ("  ipa: DMA pool %u KiB at PA %08lx (VA %p)\r\n", IPA_DMA_TOTAL / 1024u, mDmaPa, mDmaVa);

  /* 4. Configure IPA hardware registers and resource limits */
  IpaHwConfig ();

  /* 5. Configure GSI IRQ mode (IRQ, not MSI!) and clear masks & ERROR_LOG */
  GsiW (GSI_CTRL_BASE + GSI_CNTXT_INTSET, 1u);
  GsiW (GSI_CTRL_BASE + GSI_TYPE_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_SRC_CH_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_SRC_EV_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_GLOB_IRQ_EN, 0);
  GsiW (GSI_CTRL_BASE + GSI_SRC_IEOB_IRQ_MSK, 0);
  GsiW (GSI_CTRL_BASE + GSI_GSI_IRQ_EN, 0);
  interEe = (volatile UINT32 *)MapPhys (GSI_INTER_EE0_PA, SIZE_4KB, FALSE);
  if (interEe != NULL) {
    interEe[0x20u / 4u] = 0;
    interEe[0x24u / 4u] = 0;
    UnmapPhys ((VOID *)interEe, SIZE_4KB);
  }
  GsiW (GSI_CTRL_BASE + GSI_ERROR_LOG, 0);
  MemoryFence ();

  Out ("  ipa: GSI STATUS %08x HW_PARAM_2 %08x\r\n",
       GsiR (GSI_CTRL_BASE + GSI_STATUS), GsiR (GSI_CTRL_BASE + GSI_HW_PARAM_2));

  /* 6. Initialize AP channel descriptors, allocate & program event rings 0..3 and channels 0..3 */
  {
    STATIC CONST struct { UINT32 Tlv; BOOLEAN Tx; BOOLEAN Cmd; } cfg[AP_CH_COUNT] = {
      { 8u,  TRUE,  FALSE },   /* ch 0: AP_MODEM_TX   (ep 1) */
      { 20u, TRUE,  TRUE  },   /* ch 1: AP_COMMAND_TX (ep 6) */
      { 6u,  FALSE, FALSE },   /* ch 2: AP_LAN_RX     (ep 8) */
      { 6u,  FALSE, FALSE },   /* ch 3: AP_MODEM_RX   (ep 9) */
    };
    for (i = 0; i < AP_CH_COUNT; i++) {
      mCh[i].TreVa     = (GSI_TRE *)(mDmaVa + OFF_TRE_RINGS + i * RING_BYTES);
      mCh[i].TrePa     = mDmaPa + OFF_TRE_RINGS + i * RING_BYTES;
      mCh[i].EvVa      = (GSI_EVENT *)(mDmaVa + OFF_EV_RINGS + i * RING_BYTES);
      mCh[i].EvPa      = mDmaPa + OFF_EV_RINGS + i * RING_BYTES;
      mCh[i].TreIdx    = 0;
      mCh[i].EvIdx     = 0;
      mCh[i].TlvCount  = cfg[i].Tlv;
      mCh[i].TowardIpa = cfg[i].Tx;
      mCh[i].IsCmd     = cfg[i].Cmd;
      mCh[i].Started   = FALSE;

      if (!GsiEvCmd (i, GSI_EV_OP_ALLOC, GSI_STATE_ALLOCATED)) {
        return FALSE;
      }
      GsiProgramEv (i);
      if (!GsiChCmd (i, GSI_CH_OP_ALLOC, GSI_STATE_ALLOCATED)) {
        return FALSE;
      }
      GsiProgramCh (i);
    }
    Out ("  ipa: AP GSI ch 0..3 & ev 0..3 allocated and programmed\r\n");
  }

  /* 7. Allocate modem GSI channels 0..3 (IPA v4.2 hardware quirk) */
  for (i = 0; i < 4; i++) {
    GsiAllocModemCh (i);
  }

  /* 8. Program IPA core endpoints (ep 6, ep 8) and default modem endpoints (ep 1, ep 9) */
  IpaProgramCoreEndpoints ();
  IpaProgramModemEndpoints (5, 5);

  /* 9. Start AP_COMMAND_TX (ch 1) */
  if (!GsiChCmd (CH_CMD_TX, GSI_CH_OP_START, GSI_STATE_STARTED)) {
    return FALSE;
  }
  mCh[CH_CMD_TX].Started = TRUE;

  /* 10. IPA SRAM memory setup (header local + zero proc ctx & modem SRAM) */
  zeroPa = mDmaPa + OFF_ZERO_BUF;
  AddHdrInitLocal (0x04A8u, 0x0140u, zeroPa, FALSE);
  AddDmaShared    (0x05F0u, 0x0200u, zeroPa, FALSE);
  AddDmaShared    (0x07F0u, 0x0200u, zeroPa, FALSE);
  AddDmaShared    (0x0BF0u, 0x140Cu, zeroPa, TRUE);
  if (!CommitCmdAndWait ("mem_setup")) {
    return FALSE;
  }
  IpaW (IPA_LOCAL_PROC_CNTXT, 0x05F0u);   /* IPA_MEM_MODEM_PROC_CTX */

  /* 11. IPA filter & route table setup (filtered eps: ep 1 & ep 4 -> bitmap (0x12 << 1) = 0x24) */
  tblPa = mDmaPa + OFF_TABLE_BUF;
  tbl   = (UINT64 *)(mDmaVa + OFF_TABLE_BUF);
  tbl[0] = 0;                 /* 64-bit zero rule at tblPa */
  tbl[1] = (UINT64)((1u << 1) | (1u << 4)) << 1;   /* 0x24: pre-v5.0 shifted filter bitmap */
  for (i = 0; i < 15; i++) {
    tbl[2 + i] = tblPa;       /* 15 slots pointing to zero rule */
  }
  MemoryFence ();

  AddTableInit (IPA_CMD_V4_ROUT_INIT, 0x0078u, 0x03A0u, tblPa + 16u, FALSE);
  AddTableInit (IPA_CMD_V6_ROUT_INIT, 0x0078u, 0x0428u, tblPa + 16u, FALSE);
  AddTableInit (IPA_CMD_V4_FILT_INIT, 0x0018u, 0x0290u, tblPa + 8u,  FALSE);
  AddDmaShared (0x02A8u,              0x0060u, zeroPa,               FALSE);
  AddTableInit (IPA_CMD_V6_FILT_INIT, 0x0018u, 0x0318u, tblPa + 8u,  FALSE);
  AddDmaShared (0x0330u,              0x0060u, zeroPa,               TRUE);
  if (!CommitCmdAndWait ("table_setup")) {
    return FALSE;
  }

  /* 12. Start AP_LAN_RX (ch 2, ep 8), post 16 RX buffers, and set default route -> ep 8 */
  if (!GsiChCmd (CH_LAN_RX, GSI_CH_OP_START, GSI_STATE_STARTED)) {
    return FALSE;
  }
  mCh[CH_LAN_RX].Started = TRUE;
  for (i = 0; i < LAN_RX_BUFS; i++) {
    PostRxBuf (CH_LAN_RX, i);
  }
  RingChDb (CH_LAN_RX);

  /* ROUTE: DEF_PIPE = ep 8 (bits 5:1), DEF_HDR_TABLE = 1 (bit 6), FRAG_DEF_PIPE = ep 8 (bits 21:17), RETAIN_HDR = 1 (bit 24) */
  IpaW (IPA_ROUTE, (EP_AP_LAN_RX << 1) | (1u << 6) | (EP_AP_LAN_RX << 17) | (1u << 24));
  MemoryFence ();

  gIpaReady = TRUE;
  Out ("  ipa: *** AP IPA v4.2 setup complete (cmd/mem/tables/lan_rx ready) ***\r\n");
  LogHardFlush ();
  return TRUE;
}

/* ---------------- Modem data endpoints start (called before WDS START_NETWORK) ---------------- */

BOOLEAN IpaModemStart(UINT32 UlAgg, UINT32 DlAgg)
{
  UINT32 i;

  if (!gIpaReady) {
    Out ("  ipa: IpaModemStart skipped (AP IPA not ready)\r\n");
    return FALSE;
  }
  if (mModemStarted) {
    return TRUE;
  }

  mUlAgg = UlAgg;
  mDlAgg = DlAgg;
  IpaProgramModemEndpoints (UlAgg, DlAgg);

  if (!GsiChCmd (CH_MODEM_TX, GSI_CH_OP_START, GSI_STATE_STARTED)) {
    return FALSE;
  }
  mCh[CH_MODEM_TX].Started = TRUE;

  if (!GsiChCmd (CH_MODEM_RX, GSI_CH_OP_START, GSI_STATE_STARTED)) {
    return FALSE;
  }
  mCh[CH_MODEM_RX].Started = TRUE;

  for (i = 0; i < MODEM_RX_BUFS; i++) {
    PostRxBuf (CH_MODEM_RX, i);
  }
  RingChDb (CH_MODEM_RX);

  mModemStarted = TRUE;
  Out ("  ipa: *** AP_MODEM_TX (ch 0 ep 1) & AP_MODEM_RX (ch 3 ep 9) STARTED (ulAgg=%u dlAgg=%u, %u rx bufs) ***\r\n",
       UlAgg, DlAgg, MODEM_RX_BUFS);
  return TRUE;
}

/* ---------------- TX path: wrap IPv4 packet & ring AP_MODEM_TX doorbell ---------------- */

BOOLEAN IpaTxIp4(UINT8 MuxId, CONST UINT8 *Pkt, UINT32 Len)
{
  AP_CHAN *c = &mCh[CH_MODEM_TX];
  UINT32 slot, bufOff, totalLen;
  UINT8 *dst;
  GSI_TRE *tre;
  BOOLEAN qmapUl = (mUlAgg == 5 || mUlAgg == 8 || mUlAgg == 9);
  BOOLEAN csumUl = (mUlAgg == 8 || mUlAgg == 9);

  if (!mModemStarted || Len == 0 || Len + 16 > TX_BUF_BYTES) {
    return FALSE;
  }

  slot   = mTxSlot++ % MODEM_TX_BUFS;
  bufOff = OFF_MODEM_TX_BUFS + slot * TX_BUF_BYTES;
  dst    = mDmaVa + bufOff;

  if (qmapUl) {
    /* QMAP header (4 B, big endian): [cd|rsvd|pad=0, mux_id, pkt_len_hi, pkt_len_lo] */
    UINT16 qlen = (UINT16)(Len + (csumUl ? 4u : 0u));
    dst[0] = 0;
    dst[1] = MuxId;
    dst[2] = (UINT8)(qlen >> 8);
    dst[3] = (UINT8)(qlen & 0xFFu);
    if (csumUl) {
      /* 4-byte UL checksum header: all zeros -> checksum offload disabled (SW checksum already valid) */
      dst[4] = 0; dst[5] = 0; dst[6] = 0; dst[7] = 0;
      CopyMem (dst + 8, Pkt, Len);
      totalLen = Len + 8u;
    } else {
      CopyMem (dst + 4, Pkt, Len);
      totalLen = Len + 4u;
    }
  } else {
    CopyMem (dst, Pkt, Len);
    totalLen = Len;
  }

  tre = &c->TreVa[c->TreIdx & (RING_ELEMS - 1u)];
  tre->Addr     = mDmaPa + bufOff;
  tre->LenOp    = (UINT16)totalLen;
  tre->Reserved = 0;
  tre->Flags    = (GSI_RE_XFER << TRE_TYPE_SHIFT) | TRE_FLAG_IEOT | TRE_FLAG_BEI;
  c->TreIdx++;
  RingChDb (CH_MODEM_TX);
  mTxPkts++;
  return TRUE;
}

/* ---------------- RX path: drain event rings & unwrap QMAP / raw-IP packets ---------------- */

STATIC VOID HandleModemRxBuf(CONST UINT8 *Buf, UINT32 Len)
{
  BOOLEAN qmapDl = (mDlAgg == 5 || mDlAgg == 8 || mDlAgg == 9);
  BOOLEAN csumDl = (mDlAgg == 8 || mDlAgg == 9);
  UINT32 off = 0;

  if (Len == 0) {
    return;
  }
  if (!qmapDl) {
    mRxPkts++;
    WwanIp4Rx (0, Buf, Len);
    return;
  }

  /* Walk aggregated QMAP frames inside the buffer */
  while (off + 4 <= Len) {
    UINT8  flags  = Buf[off];
    UINT8  muxId  = Buf[off + 1];
    UINT16 pktLen = (UINT16)((Buf[off + 2] << 8) | Buf[off + 3]);
    UINT8  pad    = flags & 0x3Fu;
    BOOLEAN isCmd = (flags & 0x80u) != 0;
    UINT32 frameLen = 4u + (UINT32)pktLen + (csumDl ? 8u : 0u);

    if (pktLen == 0) {
      /* IPA QMAP aggregation closes with a 4-byte zero-length EOF frame: normal, ignore */
      if (Len == 4u) {
        break;
      }
      if (mRxEvents <= 10) {
        Out ("  ipa: rx bad qmap off %u len %u hdr %02x %02x %02x %02x\r\n",
             off, Len, Buf[off], Buf[off + 1], Buf[off + 2], Buf[off + 3]);
      }
      break;
    }
    if (off + 4u + pktLen > Len) {
      if (mRxEvents <= 10) {
        Out ("  ipa: rx trunc qmap off %u len %u pktLen %u\r\n", off, Len, pktLen);
      }
      break;
    }
    if (!isCmd && pktLen > pad) {
      UINT32 ipLen = pktLen - pad;
      mRxPkts++;
      WwanIp4Rx (muxId, Buf + off + 4u, ipLen);
    }
    off += (frameLen <= Len - off) ? frameLen : (4u + (UINT32)pktLen);
  }
}

BOOLEAN IpaPoll(VOID)
{
  BOOLEAN busy = FALSE;
  UINT32 wp, hwEv, idx;

  if (!gIpaReady) {
    return FALSE;
  }

  /* 1. Drain AP_MODEM_TX (ch 0) completions so its event ring never fills */
  if (mCh[CH_MODEM_TX].Started) {
    AP_CHAN *c = &mCh[CH_MODEM_TX];
    wp = EvR (CH_MODEM_TX, EV_CNTXT_4);
    hwEv = ((wp - (UINT32)c->EvPa) >> 4) & (RING_ELEMS - 1u);
    idx = c->EvIdx & (RING_ELEMS - 1u);
    if (hwEv != idx) {
      while (idx != hwEv) {
        GSI_EVENT *ev = &c->EvVa[idx];
        mTxEvents++;
        if (mTxEvents <= 8) {
          Out ("  ipa: tx_compl #%u len=%u code=%u type=%u ch=%u ptr=%08lx\r\n",
               (UINT32)mTxEvents, ev->Len, ev->Code, ev->Type, ev->ChId, ev->XferPtr);
        }
        idx = (idx + 1u) & (RING_ELEMS - 1u);
      }
      RingEvDb (CH_MODEM_TX, hwEv);
      busy = TRUE;
    }
  }

  /* 2. Drain AP_LAN_RX (ch 2, exception pipe) & replenish */
  if (mCh[CH_LAN_RX].Started) {
    AP_CHAN *c = &mCh[CH_LAN_RX];
    wp = EvR (CH_LAN_RX, EV_CNTXT_4);
    hwEv = ((wp - (UINT32)c->EvPa) >> 4) & (RING_ELEMS - 1u);
    idx = c->EvIdx & (RING_ELEMS - 1u);
    if (hwEv != idx) {
      while (idx != hwEv) {
        GSI_EVENT *ev = &c->EvVa[idx];
        UINT32 treSlot = (((UINT32)ev->XferPtr - (UINT32)c->TrePa) >> 4) & (RING_ELEMS - 1u);
        UINT8 bufIdx = mLanTreBuf[treSlot];
        mLanEvents++;
        if (mLanEvents <= 8) {
          Out ("  ipa: lan_rx ev #%u len=%u code=%u buf=%u\r\n", (UINT32)mLanEvents, ev->Len, ev->Code, bufIdx);
        }
        PostRxBuf (CH_LAN_RX, bufIdx);
        idx = (idx + 1u) & (RING_ELEMS - 1u);
      }
      RingEvDb (CH_LAN_RX, hwEv);
      RingChDb (CH_LAN_RX);
      busy = TRUE;
    }
  }

  /* 3. Drain AP_MODEM_RX (ch 3, cellular downlink) & replenish */
  if (mCh[CH_MODEM_RX].Started) {
    AP_CHAN *c = &mCh[CH_MODEM_RX];
    wp = EvR (CH_MODEM_RX, EV_CNTXT_4);
    hwEv = ((wp - (UINT32)c->EvPa) >> 4) & (RING_ELEMS - 1u);
    idx = c->EvIdx & (RING_ELEMS - 1u);
    if (hwEv != idx) {
      while (idx != hwEv) {
        GSI_EVENT *ev = &c->EvVa[idx];
        UINT32 treSlot = (((UINT32)ev->XferPtr - (UINT32)c->TrePa) >> 4) & (RING_ELEMS - 1u);
        UINT8 bufIdx = mModemTreBuf[treSlot];
        CONST UINT8 *buf = mDmaVa + OFF_MODEM_RX_BUFS + (UINTN)bufIdx * RX_BUF_BYTES;
        mRxEvents++;
        if (mRxEvents <= 8) {
          Out ("  ipa: modem_rx ev #%u len=%u code=%u buf=%u first=%02x %02x %02x %02x %02x %02x %02x %02x\r\n",
               (UINT32)mRxEvents, ev->Len, ev->Code, bufIdx,
               buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
        }
        if (ev->Len > 0 && ev->Len <= RX_BUF_BYTES) {
          HandleModemRxBuf (buf, ev->Len);
        }
        PostRxBuf (CH_MODEM_RX, bufIdx);
        idx = (idx + 1u) & (RING_ELEMS - 1u);
      }
      RingEvDb (CH_MODEM_RX, hwEv);
      RingChDb (CH_MODEM_RX);
      busy = TRUE;
    }
  }

  return busy;
}

VOID IpaDebugDump(CONST CHAR8 *Tag)
{
  UINT32 i;
  UINT64 *sram;

  if (!gIpaReady) {
    return;
  }
  Out ("  ipa[%a]: err=%08x irq=%08x route=%08x tx=%u txEv=%u rx=%u rxEv=%u lanEv=%u\r\n",
       Tag, GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG), IpaR (IPA_IRQ_STTS_EE0), IpaR (IPA_ROUTE),
       (UINT32)mTxPkts, (UINT32)mTxEvents, (UINT32)mRxPkts, (UINT32)mRxEvents, (UINT32)mLanEvents);
  for (i = 0; i < AP_CH_COUNT; i++) {
    UINT32 c0 = ChR (i, CH_CNTXT_0), e0 = EvR (i, EV_CNTXT_0), e4 = EvR (i, EV_CNTXT_4);
    Out ("    ch%u: st=%u evSt=%u tre=%u ev=%u wp=%08x (idx %u)\r\n",
         i, (c0 >> 20) & 0xFu, (e0 >> 20) & 0xFu, mCh[i].TreIdx, mCh[i].EvIdx,
         e4, ((e4 - (UINT32)mCh[i].EvPa) >> 4) & (RING_ELEMS - 1u));
  }
  Out ("    ep1(TX): cfg=%08x hdr=%08x hext=%08x mode=%08x seq=%08x stts=%08x\r\n",
       IpaR (IPA_EP_CFG (EP_AP_MODEM_TX)), IpaR (IPA_EP_HDR (EP_AP_MODEM_TX)),
       IpaR (IPA_EP_HDR_EXT (EP_AP_MODEM_TX)), IpaR (IPA_EP_MODE (EP_AP_MODEM_TX)),
       IpaR (IPA_EP_SEQ (EP_AP_MODEM_TX)), IpaR (IPA_EP_STATUS (EP_AP_MODEM_TX)));
  Out ("    ep9(RX): cfg=%08x hdr=%08x hext=%08x meta=%08x aggr=%08x stts=%08x\r\n",
       IpaR (IPA_EP_CFG (EP_AP_MODEM_RX)), IpaR (IPA_EP_HDR (EP_AP_MODEM_RX)),
       IpaR (IPA_EP_HDR_EXT (EP_AP_MODEM_RX)), IpaR (IPA_EP_HDR_META (EP_AP_MODEM_RX)),
       IpaR (IPA_EP_AGGR (EP_AP_MODEM_RX)), IpaR (IPA_EP_STATUS (EP_AP_MODEM_RX)));
  sram = (UINT64 *)MapPhys (IPA_SRAM_PA, IPA_SRAM_SIZE, FALSE);
  if (sram != NULL) {
    Out ("    sram v4_filt(0x290): %016lx %016lx %016lx %016lx (tblPa=%08lx)\r\n",
         sram[0x290 / 8], sram[0x298 / 8], sram[0x2A0 / 8], sram[0x2A8 / 8], mDmaPa + OFF_TABLE_BUF);
    Out ("    sram v4_rout(0x3a0): %016lx %016lx %016lx %016lx\r\n",
         sram[0x3A0 / 8], sram[0x3A8 / 8], sram[0x3B0 / 8], sram[0x3B8 / 8]);
    UnmapPhys (sram, IPA_SRAM_SIZE);
  }
}

VOID IpaSummary(VOID)
{
  if (!gIpaReady) {
    return;
  }
  Out ("  ipa: ready=%u modem=%u ulAgg=%u dlAgg=%u tx=%u txEv=%u rx=%u rxEv=%u lanEv=%u err=%08x irq=%08x\r\n",
       gIpaReady, mModemStarted, mUlAgg, mDlAgg, (UINT32)mTxPkts, (UINT32)mTxEvents, (UINT32)mRxPkts,
       (UINT32)mRxEvents, (UINT32)mLanEvents, GsiR (GSI_CTRL_BASE + GSI_ERROR_LOG), IpaR (IPA_IRQ_STTS_EE0));
}
