/*
 * APR (Asynchronous Packet Router) on the GLINK channel "apr_audio_svc": the ADSP firmware of spes is the older Elite
 * one (ADSP.VT.5.4.3, AVCS / AFE / ADM / ASM services), not AudioReach (GPR / APM) as on topaz. Header and opcodes from
 * the stock kernel: techpack/audio/include/ipc/apr.h, dsp/q6core.c.
 * First milestone: the core service (AVCS) answers ADSP_EVENT_GET_STATE with "ready" and lists its services.
 */
#include "Audio.h"

#define Out ModemOut
#define CHAN                 "apr_audio_svc"

#define APR_DOMAIN_ADSP      4
#define APR_DOMAIN_APPS      5
#define APR_SVC_ADSP_CORE    3
#define APR_SEQ_CMD          0x0250u       /* version 0, header 5 words, message type 2 */

#define AVCS_CMD_ADSP_EVENT_GET_STATE     0x0001290Cu
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE  0x0001290Du
#define AVCS_CMD_GET_FWK_VERSION          0x0001292Cu
#define AVCS_CMDRSP_GET_FWK_VERSION       0x0001292Du
#define APR_BASIC_RSP_RESULT              0x000110E8u

#pragma pack(1)
typedef struct {
  UINT16 Field, Size;                     /* Size in bytes, header included */
  UINT8  SrcSvc, SrcDomain;
  UINT16 SrcPort;
  UINT8  DestSvc, DestDomain;
  UINT16 DestPort;
  UINT32 Token, Opcode;
} APR_HDR;
#pragma pack()

STATIC UINT32  mToken = 0x100, mState = 0xFFFFFFFFu;
STATIC UINTN   mLastAsk, mAsks, mRx;

#define T  (UINT32)(AudMs () / 1000), (UINT32)(AudMs () % 1000)

STATIC VOID CoreCmd(UINT32 Opcode)
{
  APR_HDR h;

  ZeroMem (&h, sizeof (h));
  h.Field      = APR_SEQ_CMD;
  h.Size       = sizeof (h);
  h.SrcSvc     = APR_SVC_ADSP_CORE;
  h.SrcDomain  = APR_DOMAIN_APPS;
  h.DestSvc    = APR_SVC_ADSP_CORE;
  h.DestDomain = APR_DOMAIN_ADSP;
  h.Token      = mToken++;
  h.Opcode     = Opcode;
  GlinkSend (CHAN, &h, sizeof (h));
}

STATIC VOID AprRx(CONST UINT8 *Data, UINT32 Len)
{
  CONST APR_HDR *h = (CONST APR_HDR *)Data;
  CONST UINT32 *p;
  UINT32 n, i, hdr;

  mRx++;
  if (Len < sizeof (APR_HDR) || h->Size < sizeof (APR_HDR) || h->Size > Len) {
    Out ("  t=%u.%03u apr: bad packet, %u B\r\n", T, Len);
    return;
  }
  /* header length in words, bits 7:4: the ADSP of spes sends 8, i.e. 3 words more than sizeof (APR_HDR) */
  hdr = ((h->Field >> 4) & 0xF) * 4;
  if (hdr < sizeof (APR_HDR) || hdr > h->Size) {
    Out ("  t=%u.%03u apr: bad header %04x\r\n", T, h->Field);
    return;
  }
  p = (CONST UINT32 *)(Data + hdr);
  n = (h->Size - hdr) / 4;
  if (h->DestSvc == APR_SVC_ADSP_CORE && h->Opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE && n >= 1) {
    if (p[0] != mState) {
      Out ("  t=%u.%03u *** ADSP audio state = %u%a (after %u asks) ***\r\n", T, p[0], p[0] != 0 ? " READY" : "", (UINT32)mAsks);
      if (p[0] != 0) {
        CoreCmd (AVCS_CMD_GET_FWK_VERSION);
      }
    }
    mState = p[0] != 0 ? 1 : 0;
    return;
  }
  if (h->DestSvc == APR_SVC_ADSP_CORE && h->Opcode == AVCS_CMDRSP_GET_FWK_VERSION) {
    Out ("  t=%u.%03u adsp framework version:", T);
    for (i = 0; i < n && i < 64; i++) {
      Out (" %x", p[i]);
    }
    Out ("\r\n");
    return;
  }
  LabGprRx (Data, Len);                        /* everything else goes to the lab interface */
  if (mRx <= 32) {
    Out ("  t=%u.%03u apr rx %u B: svc %u->%u port %x->%x token %x opcode %08x%a payload %08x %08x\r\n", T, Len, h->SrcSvc,
         h->DestSvc, h->SrcPort, h->DestPort, h->Token, h->Opcode, h->Opcode == APR_BASIC_RSP_RESULT ? " (result)" : "",
         n >= 1 ? p[0] : 0, n >= 2 ? p[1] : 0);
  }
}

BOOLEAN GprIsUp(VOID)
{
  return GlinkChanUp (CHAN);
}

/* 1 = the audio services are ready */
UINT32 GprSpfState(VOID)
{
  return mState;
}

/* a whole packet built by the lab tool (header included) */
VOID GprSendRaw(CONST VOID *Pkt, UINT32 Len)
{
  GlinkSend (CHAN, Pkt, Len);
}

VOID GprInit(VOID)
{
  GlinkRegister (CHAN, AprRx, FALSE);
}

VOID GprPoll(VOID)
{
  if (!GlinkChanUp (CHAN) || mState == 1 || mAsks >= 120) {
    return;
  }
  if (mAsks == 0 || AudMs () - mLastAsk >= 1000) {
    mLastAsk = AudMs ();
    mAsks++;
    CoreCmd (AVCS_CMD_ADSP_EVENT_GET_STATE);
  }
}

VOID GprSummary(VOID)
{
  Out ("  apr: channel %a, rx %u, GET_STATE asked %u, state %d%a\r\n", GlinkChanUp (CHAN) ? "UP" : "down",
       (UINT32)mRx, (UINT32)mAsks, (INT32)mState, mState == 1 ? " (READY)" : "");
}
