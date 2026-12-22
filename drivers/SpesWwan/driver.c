/*
 * SpesWwan: NetAdapterCx 2.2 cellular network adapter for Redmi Note 11 (spes, SM6225).
 *
 * Root-enumerated Ethernet (802.3) adapter that attaches to SpesWifi's \Device\SpesWwan
 * kernel bridge (IPA v4.2 / QMAP data plane) and implements a lightweight in-kernel virtual
 * gateway (ARP responder + RFC 2131 DHCP server) so Windows 11 automatically configures the
 * carrier's IPv4 address, subnet mask, gateway, DNS servers, and MTU with zero user setup.
 */
#include <ntddk.h>
#include <ntstrsafe.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include "../spes_cfg.h"
#include "../spes_wwan_if.h"
#include "../spes_shutdown.h"

#define SPES_WWAN_VERSION  "v0.6"
#define SPES_WWAN_TAG      'wWpS'
#define WWAN_LOG_PATH      SPES_LOG_PATH(L"SpesWwan.log")

#define WWAN_MTU           1500u
#define WWAN_LINK_SPEED    50000000ULL          /* 50 Mbps -> automatic metric below Wi-Fi */
#define WWAN_RX_BUF_SIZE   2048u
#define WWAN_RXQ_N         128u
#define WWAN_FRAME_MAX     2048u

static const UCHAR g_OurMac[6] = { 0x02, 0x53, 0x50, 0x45, 0x53, 0x42 };   /* "SPESB" */
static const UCHAR g_GwMac[6]  = { 0x02, 0x53, 0x50, 0x45, 0x53, 0x41 };   /* "SPESA" */
static const UCHAR g_BcastMac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

typedef struct {
    USHORT Len;
    UCHAR  Data[WWAN_FRAME_MAX];
} RXQ_ENT;

typedef struct {
    NETPACKETQUEUE             Queue;
    NET_RING_COLLECTION const *Rings;
    NET_EXTENSION              Va;
    volatile LONG              Notify;
} WQUEUE;

/* ---------------- Global driver state (single root instance) ---------------- */

static WDFDEVICE          g_Device;
static NETADAPTER         g_Adapter;
static WDFTIMER           g_Timer;
static WDFWORKITEM        g_WorkItem;
static WQUEUE             g_Tx, g_Rx;
static RXQ_ENT           *g_Rxq;
static KSPIN_LOCK         g_RxLock;
static ULONG              g_RxHead, g_RxTail, g_RxDrop, g_RxPkts, g_TxPkts;
static ULONG              g_ArpReplies, g_DhcpOffers, g_DhcpAcks, g_LastStatsLog;

static PFILE_OBJECT       g_HostFile;
static PDEVICE_OBJECT     g_HostDev;
static SPES_WWAN_ATTACH_OUT g_Host;
static BOOLEAN            g_Attached;
static KEVENT             g_HostLock;      /* attach, detach and HostGone, one at a time (PASSIVE_LEVEL) */
static EX_RUNDOWN_REF     g_HostRef;       /* held around every call into SpesWifi; run down while detached */
static SPES_WWAN_CONFIG   g_Cfg;

/* ---------------- File log ---------------- */

static HANDLE g_LogFile;

static VOID LogOpen(VOID)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    SpesEnsureLogDir();
    RtlInitUnicodeString(&path, WWAN_LOG_PATH);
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

static VOID WLog(PCSTR Fmt, ...)
{
    CHAR buf[256];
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

/* ---------------- Byte-order & checksum helpers ---------------- */

static __inline VOID PutBe16(UCHAR *P, USHORT V)
{
    P[0] = (UCHAR)(V >> 8);
    P[1] = (UCHAR)(V & 0xFF);
}

static __inline VOID PutBe32(UCHAR *P, UINT32 V)
{
    P[0] = (UCHAR)(V >> 24);
    P[1] = (UCHAR)(V >> 16);
    P[2] = (UCHAR)(V >> 8);
    P[3] = (UCHAR)(V & 0xFF);
}

static __inline USHORT GetBe16(const UCHAR *P)
{
    return (USHORT)(((USHORT)P[0] << 8) | P[1]);
}

static __inline UINT32 GetBe32(const UCHAR *P)
{
    return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | P[3];
}

static USHORT Ip4Csum(const UCHAR *Buf, ULONG Len)
{
    ULONG sum = 0;

    while (Len > 1) {
        sum += GetBe16(Buf);
        Buf += 2;
        Len -= 2;
    }
    if (Len != 0) {
        sum += ((ULONG)Buf[0] << 8);
    }
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (USHORT)(~sum);
}

/* ---------------- RX ring injection ---------------- */

static VOID RxPushEth(const UCHAR *Eth, ULONG Len)
{
    KIRQL irql;
    BOOLEAN queued = FALSE;

    if (g_Rxq == NULL || Len < 14 || Len > WWAN_FRAME_MAX) {
        return;
    }
    KeAcquireSpinLock(&g_RxLock, &irql);
    if (g_RxTail - g_RxHead < WWAN_RXQ_N) {
        RXQ_ENT *e = &g_Rxq[g_RxTail % WWAN_RXQ_N];
        e->Len = (USHORT)Len;
        RtlCopyMemory(e->Data, Eth, Len);
        g_RxTail++;
        queued = TRUE;
    } else {
        g_RxDrop++;
    }
    KeReleaseSpinLock(&g_RxLock, irql);
    if (queued && g_Rx.Queue != NULL && g_Rx.Notify) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(g_Rx.Queue);
    }
}

/* Callback from SpesWifi (modem thread, DISPATCH_LEVEL under bridge spinlock) */
static VOID OnWwanIp4Rx(PVOID Ctx, const UCHAR *Ip4, ULONG Len)
{
    UCHAR eth[WWAN_FRAME_MAX];

    UNREFERENCED_PARAMETER(Ctx);
    if (Len < 20 || Len + 14 > sizeof(eth)) {
        return;
    }
    RtlCopyMemory(eth, g_OurMac, 6);
    RtlCopyMemory(eth + 6, g_GwMac, 6);
    eth[12] = 0x08;
    eth[13] = 0x00;
    RtlCopyMemory(eth + 14, Ip4, Len);
    g_RxPkts++;
    RxPushEth(eth, Len + 14);
}

/* ---------------- Virtual Gateway: ARP + DHCP ---------------- */

static VOID HandleArp(const UCHAR *F, ULONG Len)
{
    UCHAR rep[42];
    UINT32 targetIp;

    if (Len < 42 || GetBe16(F + 14) != 1 || GetBe16(F + 16) != 0x0800 ||
        F[18] != 6 || F[19] != 4 || GetBe16(F + 20) != 1) {
        return;
    }
    targetIp = GetBe32(F + 38);
    if (targetIp == 0 || (g_Cfg.LocalIp4 != 0 && targetIp == g_Cfg.LocalIp4)) {
        return;                             /* never answer DAD probes for our own IP */
    }
    /* Ethernet header */
    RtlCopyMemory(rep, F + 22, 6);          /* dst = requester MAC */
    RtlCopyMemory(rep + 6, g_GwMac, 6);     /* src = virtual gateway MAC */
    rep[12] = 0x08; rep[13] = 0x06;
    /* ARP reply */
    PutBe16(rep + 14, 1);                   /* Ethernet */
    PutBe16(rep + 16, 0x0800);              /* IPv4 */
    rep[18] = 6; rep[19] = 4;
    PutBe16(rep + 20, 2);                   /* REPLY */
    RtlCopyMemory(rep + 22, g_GwMac, 6);    /* sender MAC = gw */
    RtlCopyMemory(rep + 28, F + 38, 4);     /* sender IP  = requested target IP */
    RtlCopyMemory(rep + 32, F + 22, 6);     /* target MAC = requester */
    RtlCopyMemory(rep + 38, F + 28, 4);     /* target IP  = requester IP */
    g_ArpReplies++;
    RxPushEth(rep, sizeof(rep));
}

static BOOLEAN HandleDhcp(const UCHAR *Ip, ULONG IpLen, ULONG Ihl)
{
    const UCHAR *udp, *bp;
    ULONG bpLen, o;
    UCHAR msgType = 0, replyType;
    UCHAR pkt[512];
    UCHAR *eth = pkt, *rip, *rudp, *rbp, *opt;
    USHORT flags, udpLen, ipTotal;
    UINT32 ciaddr, dstIp;
    BOOLEAN bcast;

    if (IpLen < Ihl + 8 + 240) {
        return FALSE;
    }
    udp = Ip + Ihl;
    if (GetBe16(udp) != 68 || GetBe16(udp + 2) != 67) {
        return FALSE;
    }
    bp = udp + 8;
    bpLen = IpLen - Ihl - 8;
    if (bp[0] != 1 || bp[236] != 0x63 || bp[237] != 0x82 || bp[238] != 0x53 || bp[239] != 0x63) {
        return TRUE;
    }
    for (o = 240; o < bpLen; ) {
        UCHAR code = bp[o++];
        UCHAR olen;
        if (code == 0) {
            continue;
        }
        if (code == 255 || o >= bpLen) {
            break;
        }
        olen = bp[o++];
        if (o + olen > bpLen) {
            break;
        }
        if (code == 53 && olen >= 1) {
            msgType = bp[o];
        }
        o += olen;
    }
    if (!g_Cfg.Up || g_Cfg.LocalIp4 == 0) {
        return TRUE;
    }
    if (msgType == 1) {
        replyType = 2; /* OFFER */
        g_DhcpOffers++;
    } else if (msgType == 3) {
        replyType = 5; /* ACK */
        g_DhcpAcks++;
    } else {
        return TRUE;
    }

    flags  = GetBe16(bp + 10);
    ciaddr = GetBe32(bp + 12);
    bcast  = (ciaddr == 0) || ((flags & 0x8000u) != 0);
    dstIp  = bcast ? 0xFFFFFFFFu : ciaddr;

    RtlZeroMemory(pkt, sizeof(pkt));
    RtlCopyMemory(eth, bcast ? g_BcastMac : (bp + 28), 6);
    RtlCopyMemory(eth + 6, g_GwMac, 6);
    eth[12] = 0x08; eth[13] = 0x00;

    rip  = eth + 14;
    rudp = rip + 20;
    rbp  = rudp + 8;

    rbp[0] = 2;                             /* BOOTREPLY */
    rbp[1] = 1;                             /* Ethernet */
    rbp[2] = 6;                             /* HLEN */
    RtlCopyMemory(rbp + 4, bp + 4, 4);      /* xid */
    PutBe16(rbp + 10, flags);
    PutBe32(rbp + 16, g_Cfg.LocalIp4);      /* yiaddr */
    PutBe32(rbp + 20, g_Cfg.GwIp4);         /* siaddr */
    RtlCopyMemory(rbp + 28, bp + 28, 16);   /* chaddr */
    rbp[236] = 0x63; rbp[237] = 0x82; rbp[238] = 0x53; rbp[239] = 0x63;

    opt = rbp + 240;
    /* Option 53: DHCP message type */
    *opt++ = 53; *opt++ = 1; *opt++ = replyType;
    /* Option 54: Server Identifier */
    *opt++ = 54; *opt++ = 4; PutBe32(opt, g_Cfg.GwIp4); opt += 4;
    /* Option 51: Lease Time = 86400 s */
    *opt++ = 51; *opt++ = 4; PutBe32(opt, 86400u); opt += 4;
    /* Option 1: Subnet Mask */
    *opt++ = 1;  *opt++ = 4; PutBe32(opt, g_Cfg.MaskIp4); opt += 4;
    /* Option 3: Router */
    *opt++ = 3;  *opt++ = 4; PutBe32(opt, g_Cfg.GwIp4); opt += 4;
    /* Option 6: DNS Servers */
    if (g_Cfg.Dns2Ip4 != 0) {
        *opt++ = 6; *opt++ = 8;
        PutBe32(opt, g_Cfg.Dns1Ip4); opt += 4;
        PutBe32(opt, g_Cfg.Dns2Ip4); opt += 4;
    } else {
        *opt++ = 6; *opt++ = 4;
        PutBe32(opt, g_Cfg.Dns1Ip4); opt += 4;
    }
    /* Option 26: Interface MTU */
    *opt++ = 26; *opt++ = 2; PutBe16(opt, (USHORT)(g_Cfg.Mtu ? g_Cfg.Mtu : WWAN_MTU)); opt += 2;
    /* Option 255: End */
    *opt++ = 255;

    udpLen  = (USHORT)(8 + (ULONG)(opt - rbp));
    ipTotal = (USHORT)(20 + udpLen);

    /* IPv4 header */
    rip[0] = 0x45;
    PutBe16(rip + 2, ipTotal);
    rip[8] = 64;
    rip[9] = 17;                            /* UDP */
    PutBe32(rip + 12, g_Cfg.GwIp4);
    PutBe32(rip + 16, dstIp);
    PutBe16(rip + 10, Ip4Csum(rip, 20));

    /* UDP header (checksum 0 is valid for IPv4 DHCP per RFC 768) */
    PutBe16(rudp + 0, 67);
    PutBe16(rudp + 2, 68);
    PutBe16(rudp + 4, udpLen);
    PutBe16(rudp + 6, 0);

    RxPushEth(pkt, 14 + ipTotal);
    return TRUE;
}

/* ---------------- NetAdapterCx RX / TX queues ---------------- */

static void EvtRxAdvance(NETPACKETQUEUE Queue)
{
    NET_RING *pr = NetRingCollectionGetPacketRing(g_Rx.Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(g_Rx.Rings);
    KIRQL irql;

    UNREFERENCED_PARAMETER(Queue);
    while (pr->NextIndex != pr->EndIndex && fr->NextIndex != fr->EndIndex) {
        RXQ_ENT *e = NULL;
        UINT32 fi;
        NET_FRAGMENT *frag;
        UCHAR *va;
        ULONG len;
        NET_PACKET *pk;

        KeAcquireSpinLock(&g_RxLock, &irql);
        if (g_RxHead != g_RxTail) {
            e = &g_Rxq[g_RxHead % WWAN_RXQ_N];
        }
        KeReleaseSpinLock(&g_RxLock, irql);
        if (e == NULL) {
            break;
        }

        fi   = fr->NextIndex;
        frag = NetRingGetFragmentAtIndex(fr, fi);
        va   = (UCHAR *)NetExtensionGetFragmentVirtualAddress(&g_Rx.Va, fi)->VirtualAddress;
        len  = min((ULONG)e->Len, (ULONG)frag->Capacity);
        RtlCopyMemory(va + frag->Offset, e->Data, len);
        frag->ValidLength = len;

        pk = NetRingGetPacketAtIndex(pr, pr->NextIndex);
        RtlZeroMemory(&pk->Layout, sizeof(pk->Layout));
        pk->Layout.Layer2Type = NetPacketLayer2TypeEthernet;
        pk->Layout.Layer2HeaderLength = 14;
        pk->FragmentIndex = fi;
        pk->FragmentCount = 1;
        pk->Ignore = 0;

        fr->NextIndex = NetRingIncrementIndex(fr, fi);
        pr->NextIndex = NetRingIncrementIndex(pr, pr->NextIndex);

        KeAcquireSpinLock(&g_RxLock, &irql);
        g_RxHead++;
        KeReleaseSpinLock(&g_RxLock, irql);
    }
    pr->BeginIndex = pr->NextIndex;
    fr->BeginIndex = fr->NextIndex;
}

static void EvtRxSetNotificationEnabled(NETPACKETQUEUE Queue, BOOLEAN Enabled)
{
    UNREFERENCED_PARAMETER(Queue);
    InterlockedExchange(&g_Rx.Notify, Enabled ? 1 : 0);
    if (Enabled && g_RxHead != g_RxTail && g_Rx.Queue != NULL) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(g_Rx.Queue);
    }
}

static void EvtRxCancel(NETPACKETQUEUE Queue)
{
    NET_RING *pr = NetRingCollectionGetPacketRing(g_Rx.Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(g_Rx.Rings);
    UINT32 i;

    UNREFERENCED_PARAMETER(Queue);
    InterlockedExchange(&g_Rx.Notify, 0);
    for (i = pr->NextIndex; i != pr->EndIndex; i = NetRingIncrementIndex(pr, i)) {
        NetRingGetPacketAtIndex(pr, i)->Ignore = 1;
    }
    pr->BeginIndex = pr->NextIndex = pr->EndIndex;
    fr->BeginIndex = fr->NextIndex = fr->EndIndex;
}

static void EvtTxAdvance(NETPACKETQUEUE Queue)
{
    static UCHAR frame[WWAN_FRAME_MAX];
    NET_RING *pr = NetRingCollectionGetPacketRing(g_Tx.Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(g_Tx.Rings);

    UNREFERENCED_PARAMETER(Queue);
    while (pr->NextIndex != pr->EndIndex) {
        NET_PACKET *pk = NetRingGetPacketAtIndex(pr, pr->NextIndex);
        if (!pk->Ignore) {
            ULONG len = 0;
            UINT32 k;
            for (k = 0; k < pk->FragmentCount; k++) {
                UINT32 fi = NetRingAdvanceIndex(fr, pk->FragmentIndex, k);
                NET_FRAGMENT *frag = NetRingGetFragmentAtIndex(fr, fi);
                UCHAR *va = (UCHAR *)NetExtensionGetFragmentVirtualAddress(&g_Tx.Va, fi)->VirtualAddress;
                if (len + frag->ValidLength > sizeof(frame)) {
                    len = 0;
                    break;
                }
                RtlCopyMemory(frame + len, va + frag->Offset, (SIZE_T)frag->ValidLength);
                len += (ULONG)frag->ValidLength;
            }
            if (len >= 14) {
                USHORT ethType = GetBe16(frame + 12);
                if (ethType == 0x0806) {
                    HandleArp(frame, len);
                } else if (ethType == 0x0800 && len >= 34 && (frame[14] >> 4) == 4) {
                    const UCHAR *ip = frame + 14;
                    ULONG ipLen = len - 14;
                    ULONG ihl = (ULONG)(ip[0] & 0x0Fu) * 4u;
                    UINT32 dstIp = GetBe32(ip + 16);
                    if (ip[9] == 17 && ihl >= 20 && HandleDhcp(ip, ipLen, ihl)) {
                        /* handled by virtual DHCP server */
                    } else if (g_Attached && g_Cfg.Up && g_Host.TxFn != NULL &&
                               dstIp != 0xFFFFFFFFu && (ip[16] & 0xF0u) != 0xE0u &&
                               (g_Cfg.MaskIp4 == 0 || (dstIp & ~g_Cfg.MaskIp4) != ~g_Cfg.MaskIp4)) {
                        if (ExAcquireRundownProtection(&g_HostRef)) {
                            g_Host.TxFn(ip, ipLen);
                            ExReleaseRundownProtection(&g_HostRef);
                            g_TxPkts++;
                        }
                    }
                }
            }
        }
        if (pk->FragmentCount != 0) {
            fr->NextIndex = NetRingAdvanceIndex(fr, pk->FragmentIndex, pk->FragmentCount);
        }
        pr->NextIndex = NetRingIncrementIndex(pr, pr->NextIndex);
    }
    pr->BeginIndex = pr->NextIndex;
    fr->BeginIndex = fr->NextIndex;
}

static void EvtTxSetNotificationEnabled(NETPACKETQUEUE Queue, BOOLEAN Enabled)
{
    UNREFERENCED_PARAMETER(Queue);
    InterlockedExchange(&g_Tx.Notify, Enabled ? 1 : 0);
}

static void EvtTxCancel(NETPACKETQUEUE Queue)
{
    NET_RING *pr = NetRingCollectionGetPacketRing(g_Tx.Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(g_Tx.Rings);

    UNREFERENCED_PARAMETER(Queue);
    pr->BeginIndex = pr->NextIndex = pr->EndIndex;
    fr->BeginIndex = fr->NextIndex = fr->EndIndex;
}

static VOID VaQuery(NET_EXTENSION_QUERY *Q)
{
    NET_EXTENSION_QUERY_INIT(Q, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
}

static NTSTATUS EvtCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_EXTENSION_QUERY q;
    NETPACKETQUEUE queue;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Adapter);
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtTxAdvance, EvtTxSetNotificationEnabled, EvtTxCancel);
    status = NetTxQueueCreate(Init, WDF_NO_OBJECT_ATTRIBUTES, &cfg, &queue);
    if (NT_SUCCESS(status)) {
        g_Tx.Queue = queue;
        g_Tx.Rings = NetTxQueueGetRingCollection(queue);
        VaQuery(&q);
        NetTxQueueGetExtension(queue, &q, &g_Tx.Va);
    }
    WLog("NetTxQueueCreate: %08x\r\n", status);
    return status;
}

static NTSTATUS EvtCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *Init)
{
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_EXTENSION_QUERY q;
    NETPACKETQUEUE queue;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Adapter);
    if (g_Rxq == NULL) {
        g_Rxq = (RXQ_ENT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, WWAN_RXQ_N * sizeof(RXQ_ENT), SPES_WWAN_TAG);
    }
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtRxAdvance, EvtRxSetNotificationEnabled, EvtRxCancel);
    status = NetRxQueueCreate(Init, WDF_NO_OBJECT_ATTRIBUTES, &cfg, &queue);
    if (NT_SUCCESS(status)) {
        g_Rx.Rings = NetRxQueueGetRingCollection(queue);
        VaQuery(&q);
        NetRxQueueGetExtension(queue, &q, &g_Rx.Va);
        g_Rx.Queue = queue;
    }
    WLog("NetRxQueueCreate: %08x (ring %p)\r\n", status, g_Rxq);
    return status;
}

static void EvtSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER Handle)
{
    UNREFERENCED_PARAMETER(Adapter);
    UNREFERENCED_PARAMETER(Handle);
}

/* ---------------- Kernel bridge attach / detach & link polling ---------------- */

static NTSTATUS SendHostIoctl(ULONG Code, PVOID InBuf, ULONG InLen, PVOID OutBuf, ULONG OutLen)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;

    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(Code, g_HostDev, InBuf, InLen, OutBuf, OutLen, FALSE, &ev, &iosb);
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st = IoCallDriver(g_HostDev, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    return st;
}

static VOID HostLock(VOID)
{
    KeWaitForSingleObject(&g_HostLock, Executive, KernelMode, FALSE, NULL);
}

static VOID HostUnlock(VOID)
{
    KeSetEvent(&g_HostLock, IO_NO_INCREMENT, FALSE);
}

/* lock held: no call into SpesWifi is running afterwards, and it can be unloaded */
static VOID DropHost(VOID)
{
    g_Attached = FALSE;
    ExWaitForRundownProtectionRelease(&g_HostRef);
    RtlZeroMemory(&g_Host, sizeof(g_Host));
    if (g_HostFile != NULL) {
        ObDereferenceObject(g_HostFile);
        g_HostFile = NULL;
        g_HostDev  = NULL;
    }
}

static VOID OnHostGone(VOID)
{
    HostLock();
    if (g_Attached) {
        DropHost();
        WLog("SpesWifi is going away: detached\r\n");
    }
    HostUnlock();
}

static VOID TryAttachHostLocked(VOID)
{
    UNICODE_STRING name;
    NTSTATUS st;
    SPES_WWAN_ATTACH_IN inBuf;
    SPES_WWAN_ATTACH_OUT outBuf;

    if (g_Attached) {
        return;
    }
    RtlInitUnicodeString(&name, SPES_WWAN_DEV_NAME);
    st = IoGetDeviceObjectPointer(&name, FILE_ALL_ACCESS, &g_HostFile, &g_HostDev);
    if (!NT_SUCCESS(st)) {
        return;
    }
    inBuf.RxFn  = OnWwanIp4Rx;
    inBuf.RxCtx = NULL;
    inBuf.HostGoneFn = OnHostGone;
    RtlZeroMemory(&outBuf, sizeof(outBuf));
    st = SendHostIoctl(IOCTL_SPES_WWAN_ATTACH, &inBuf, sizeof(inBuf), &outBuf, sizeof(outBuf));
    if (!NT_SUCCESS(st) || outBuf.TxFn == NULL || outBuf.GetCfgFn == NULL) {
        WLog("ATTACH ioctl failed: %08x\r\n", st);
        ObDereferenceObject(g_HostFile);
        g_HostFile = NULL;
        g_HostDev  = NULL;
        return;
    }
    g_Host     = outBuf;
    ExReInitializeRundownProtection(&g_HostRef);
    g_Attached = TRUE;
    WLog("Attached to \\Device\\SpesWwan (TxFn %p, GetCfgFn %p)\r\n", g_Host.TxFn, g_Host.GetCfgFn);
}

static VOID TryAttachHost(VOID)
{
    HostLock();
    TryAttachHostLocked();
    HostUnlock();
}

static VOID DetachHost(VOID)
{
    HostLock();
    if (!g_Attached) {
        HostUnlock();
        return;
    }
    SendHostIoctl(IOCTL_SPES_WWAN_DETACH, NULL, 0, NULL, 0);
    DropHost();
    HostUnlock();
    WLog("Detached from \\Device\\SpesWwan (tx %u, rx %u, drop %u)\r\n", g_TxPkts, g_RxPkts, g_RxDrop);
}

static VOID UpdateLinkState(const SPES_WWAN_CONFIG *Raw)
{
    SPES_WWAN_CONFIG c = *Raw;
    NET_ADAPTER_LINK_STATE st;

    if (c.Up && c.LocalIp4 != 0) {
        if (c.MaskIp4 == 0 || c.MaskIp4 == 0xFFFFFFFFu) {
            c.MaskIp4 = 0xFFFFFFFCu;
        }
        if (c.GwIp4 == 0 || c.GwIp4 == c.LocalIp4 ||
            (c.LocalIp4 & c.MaskIp4) != (c.GwIp4 & c.MaskIp4)) {
            c.GwIp4 = c.LocalIp4 ^ 1u;
        }
        if (c.Dns1Ip4 == 0) {
            c.Dns1Ip4 = 0x08080808u;
        }
        if (c.Dns2Ip4 == 0) {
            c.Dns2Ip4 = 0x08080808u;
        }
        if (c.Mtu == 0 || c.Mtu > WWAN_MTU) {
            c.Mtu = WWAN_MTU;
        }
    } else {
        c.Up = FALSE;
    }

    if (c.Up == g_Cfg.Up && c.LocalIp4 == g_Cfg.LocalIp4 && c.GwIp4 == g_Cfg.GwIp4) {
        return;
    }
    g_Cfg = c;

    if (g_Adapter == NULL) {
        return;
    }
    if (c.Up) {
        NET_ADAPTER_LINK_STATE_INIT(&st, WWAN_LINK_SPEED, MediaConnectStateConnected,
                                    MediaDuplexStateFull, NetAdapterPauseFunctionTypeUnsupported,
                                    NetAdapterAutoNegotiationFlagNone);
        NetAdapterSetLinkState(g_Adapter, &st);
        WLog("Link UP: IP %u.%u.%u.%u mask %u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u mtu %u\r\n",
             (c.LocalIp4 >> 24) & 255, (c.LocalIp4 >> 16) & 255, (c.LocalIp4 >> 8) & 255, c.LocalIp4 & 255,
             (c.MaskIp4 >> 24) & 255, (c.MaskIp4 >> 16) & 255, (c.MaskIp4 >> 8) & 255, c.MaskIp4 & 255,
             (c.GwIp4 >> 24) & 255, (c.GwIp4 >> 16) & 255, (c.GwIp4 >> 8) & 255, c.GwIp4 & 255,
             (c.Dns1Ip4 >> 24) & 255, (c.Dns1Ip4 >> 16) & 255, (c.Dns1Ip4 >> 8) & 255, c.Dns1Ip4 & 255, c.Mtu);
    } else {
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&st);
        NetAdapterSetLinkState(g_Adapter, &st);
        WLog("Link DOWN\r\n");
    }
}

static VOID EvtPollWork(WDFWORKITEM WorkItem)
{
    SPES_WWAN_CONFIG cfg;

    UNREFERENCED_PARAMETER(WorkItem);
    if (!g_Attached) {
        TryAttachHost();
    }
    RtlZeroMemory(&cfg, sizeof(cfg));
    if (ExAcquireRundownProtection(&g_HostRef)) {
        g_Host.GetCfgFn(&cfg);
        ExReleaseRundownProtection(&g_HostRef);
    }
    {                                                      /* detached: cfg.Up is 0, the link goes down */
        ULONG tot;
        UpdateLinkState(&cfg);
        tot = g_DhcpOffers + g_DhcpAcks + g_ArpReplies;
        if (tot != g_LastStatsLog && tot <= 16) {
            g_LastStatsLog = tot;
            WLog("stats: dhcp_offer=%u dhcp_ack=%u arp=%u tx=%u rx=%u\r\n",
                 g_DhcpOffers, g_DhcpAcks, g_ArpReplies, g_TxPkts, g_RxPkts);
        }
    }
}

static VOID EvtPollTimer(WDFTIMER Timer)
{
    UNREFERENCED_PARAMETER(Timer);
    if (g_WorkItem != NULL) {
        WdfWorkItemEnqueue(g_WorkItem);
    }
}

/* ---------------- KMDF / NetAdapterCx driver lifecycle ---------------- */

static NTSTATUS EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    st = NetAdapterStart(g_Adapter);
    WLog("NetAdapterStart: %08x\r\n", st);
    if (NT_SUCCESS(st) && g_Timer != NULL) {
        WdfTimerStart(g_Timer, WDF_REL_TIMEOUT_IN_MS(500));
    }
    return st;
}

static VOID StopPolling(VOID)
{
    if (g_Timer != NULL) {
        WdfTimerStop(g_Timer, TRUE);
    }
    if (g_WorkItem != NULL) {
        WdfWorkItemFlush(g_WorkItem);
    }
    DetachHost();
}

/* IRP_MJ_SHUTDOWN: let go of SpesWifi's bridge while both devices are still in D0 */
static VOID OnSystemShutdown(VOID)
{
    WLog("system shutdown: stopping\r\n");
    StopPolling();
    WLog("system shutdown: done\r\n");
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Translated);

    WLog("ReleaseHardware\r\n");
    SpesShutdownUnregister();
    StopPolling();
    return STATUS_SUCCESS;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    NETADAPTER_INIT *aInit;
    NET_ADAPTER_DATAPATH_CALLBACKS datapath;
    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filterCaps;
    NET_ADAPTER_LINK_LAYER_ADDRESS mac;
    NET_ADAPTER_LINK_STATE linkState;
    WDF_TIMER_CONFIG tcfg;
    WDF_WORKITEM_CONFIG wcfg;
    WDF_OBJECT_ATTRIBUTES tattrs;
    NTSTATUS st;

    st = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) {
        WLog("NetDeviceInitConfig: %08x\r\n", st);
        return st;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    st = WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &g_Device);
    if (!NT_SUCCESS(st)) {
        WLog("WdfDeviceCreate: %08x\r\n", st);
        return st;
    }

    aInit = NetAdapterInitAllocate(g_Device);
    if (aInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&datapath, EvtCreateTxQueue, EvtCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(aInit, &datapath);

    st = NetAdapterCreate(aInit, WDF_NO_OBJECT_ATTRIBUTES, &g_Adapter);
    NetAdapterInitFree(aInit);
    if (!NT_SUCCESS(st)) {
        WLog("NetAdapterCreate: %08x\r\n", st);
        return st;
    }

    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, WWAN_RX_BUF_SIZE, 1);
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps, WWAN_LINK_SPEED, WWAN_LINK_SPEED);
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&filterCaps, EvtSetReceiveFilter);
    filterCaps.SupportedPacketFilters = NetPacketFilterFlagDirected | NetPacketFilterFlagBroadcast |
                                        NetPacketFilterFlagMulticast | NetPacketFilterFlagAllMulticast;
    filterCaps.MaximumMulticastAddresses = 32;

    NetAdapterSetLinkLayerCapabilities(g_Adapter, &linkCaps);
    NetAdapterSetLinkLayerMtuSize(g_Adapter, WWAN_MTU);
    NetAdapterSetDataPathCapabilities(g_Adapter, &txCaps, &rxCaps);
    NetAdapterSetReceiveFilterCapabilities(g_Adapter, &filterCaps);

    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&mac, sizeof(g_OurMac), g_OurMac);
    NetAdapterSetPermanentLinkLayerAddress(g_Adapter, &mac);
    NetAdapterSetCurrentLinkLayerAddress(g_Adapter, &mac);

    NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&linkState);
    NetAdapterSetLinkState(g_Adapter, &linkState);

    WDF_WORKITEM_CONFIG_INIT(&wcfg, EvtPollWork);
    WDF_OBJECT_ATTRIBUTES_INIT(&tattrs);
    tattrs.ParentObject = g_Device;
    st = WdfWorkItemCreate(&wcfg, &tattrs, &g_WorkItem);
    WLog("WdfWorkItemCreate: %08x\r\n", st);

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tcfg, EvtPollTimer, 1000);
    WDF_OBJECT_ATTRIBUTES_INIT(&tattrs);
    tattrs.ParentObject = g_Device;
    st = WdfTimerCreate(&tcfg, &tattrs, &g_Timer);
    WLog("shutdown notification: %08x\r\n", SpesShutdownRegister(Driver, OnSystemShutdown));
    WLog("EvtDeviceAdd ok (timer %08x)\r\n", st);
    return STATUS_SUCCESS;
}

static VOID EvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    if (g_Rxq != NULL) {
        ExFreePoolWithTag(g_Rxq, SPES_WWAN_TAG);
        g_Rxq = NULL;
    }
    WLog("Unload\r\n");
    LogClose();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS st;

    KeInitializeSpinLock(&g_RxLock);
    KeInitializeEvent(&g_HostLock, SynchronizationEvent, TRUE);
    ExInitializeRundownProtection(&g_HostRef);
    ExWaitForRundownProtectionRelease(&g_HostRef);         /* nothing to call until attached */
    LogOpen();
    WLog("\r\n==== SpesWwan " SPES_WWAN_VERSION " ====\r\n");

    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    cfg.EvtDriverUnload = EvtDriverUnload;
    cfg.DriverPoolTag   = SPES_WWAN_TAG;
    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    WLog("WdfDriverCreate: %08x\r\n", st);
    if (!NT_SUCCESS(st)) {
        LogClose();
    }
    return st;
}
