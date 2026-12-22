/*
 * Windows Bluetooth Extensible Transport (BTHX) child PDO + H4 RX/TX engine.
 * Exposes child PDO with CompatibleID "MS_BTHX_BTHMINI" so Windows' inbox
 * bthmini.sys + bthport.sys attach automatically.
 */
#include "driver.h"

/* Internally connected device container ID (from Microsoft serialhcibus sample) */
static const GUID GUID_CONTAINERID_INTERNAL_BT = {
    0x00000000, 0x0000, 0x0000, { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }
};

/* ---- Packet Ring Helpers (caller holds Ctx->RxLock) -------------------- */

static BOOLEAN PktQueuePush(PHCI_PACKET_QUEUE Q, UCHAR Type, const UCHAR *Data, ULONG Len)
{
    HCI_PACKET_SLOT *s;
    if (Q->Slots == NULL || Len > BT_MAX_PKT_SIZE) {
        return FALSE;
    }
    if (Q->Count >= BT_RX_RING_SLOTS) {
        Q->Dropped++;
        return FALSE;
    }
    s = &Q->Slots[Q->Tail];
    s->Type = Type;
    s->Len = Len;
    RtlCopyMemory(s->Data, Data, Len);
    Q->Tail = (Q->Tail + 1u) % BT_RX_RING_SLOTS;
    Q->Count++;
    return TRUE;
}

/* Complete one pending READ_HCI request with an HCI packet */
static VOID CompleteReadRequest(WDFREQUEST Req, UCHAR Type, const UCHAR *Data, ULONG Len)
{
    PBTHX_HCI_READ_WRITE_CONTEXT hci = NULL;
    size_t outSize = 0;
    NTSTATUS st;
    ULONG need = (ULONG)FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Len;

    st = WdfRequestRetrieveOutputBuffer(Req, need, (PVOID *)&hci, &outSize);
    if (!NT_SUCCESS(st) || hci == NULL || outSize < need) {
        WdfRequestCompleteWithInformation(Req, STATUS_BUFFER_TOO_SMALL, 0);
        return;
    }
    hci->Type = Type;
    hci->DataLen = Len;
    RtlCopyMemory(hci->Data, Data, Len);
    WdfRequestCompleteWithInformation(Req, STATUS_SUCCESS, need);
}

/*
 * BTHport waits for the event of every HCI command, for minutes when the controller is silent. A power-down then
 * ends in bugcheck 0x9F (BthMini holds the power IRP). So every command gets an answer: the controller's own, or
 * after a timeout a Command Status event "Hardware Failure" from here.
 */
#define HCI_EVT_CMD_COMPLETE    0x0E
#define HCI_EVT_CMD_STATUS      0x0F
#define HCI_ERR_HW_FAILURE      0x03

static VOID CmdSent(PDEVICE_CONTEXT Ctx, USHORT Opcode)
{
    ULONG i;

    if (Opcode == 0 || Opcode == 0x0C35) {      /* Host_Number_Of_Completed_Packets has no answer */
        return;
    }
    WdfSpinLockAcquire(Ctx->RxLock);
    for (i = 0; i < BT_CMD_SLOTS; i++) {
        if (Ctx->Cmd[i].Opcode == 0) {
            Ctx->Cmd[i].Opcode = Opcode;
            Ctx->Cmd[i].Sent = KeQueryInterruptTime();
            break;
        }
    }
    WdfSpinLockRelease(Ctx->RxLock);
}

/* FALSE: a late answer to a command that was already answered here */
static BOOLEAN CmdAnswered(PDEVICE_CONTEXT Ctx, const UCHAR *Evt, ULONG Len)
{
    USHORT op;
    ULONG i;
    BOOLEAN ok = FALSE;

    if (Len >= 5 && Evt[0] == HCI_EVT_CMD_COMPLETE) {
        op = (USHORT)(Evt[3] | (Evt[4] << 8));
    } else if (Len >= 6 && Evt[0] == HCI_EVT_CMD_STATUS) {
        op = (USHORT)(Evt[4] | (Evt[5] << 8));
    } else {
        return TRUE;
    }
    if (op == 0) {
        return TRUE;
    }
    WdfSpinLockAcquire(Ctx->RxLock);
    for (i = 0; i < BT_CMD_SLOTS; i++) {
        if (Ctx->Cmd[i].Opcode == op) {
            Ctx->Cmd[i].Opcode = 0;
            Ctx->CmdLost = 0;
            ok = TRUE;
            break;
        }
    }
    if (Ctx->CntCmdLost == 0) {
        ok = TRUE;
    }
    WdfSpinLockRelease(Ctx->RxLock);
    return ok;
}

/* Dispatch a fully-assembled H4 Event or ACL packet to a waiting READ_HCI request or queue */
static VOID BthxDeliverPacket(PDEVICE_CONTEXT Ctx, UCHAR Type, const UCHAR *Data, ULONG Len)
{
    WDFQUEUE q = (Type == HciPacketEvent) ? Ctx->ReadEventQueue : Ctx->ReadDataQueue;
    PHCI_PACKET_QUEUE ring = (Type == HciPacketEvent) ? &Ctx->EventQ : &Ctx->DataQ;
    WDFREQUEST req = NULL;
    NTSTATUS st;

    if (Type == HciPacketEvent) {
        Ctx->CntEvtRx++;
    } else {
        Ctx->CntAclRx++;
    }

    WdfSpinLockAcquire(Ctx->RxLock);
    if (ring->Count == 0 && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(q, &req))) {
        /* Deliver directly in strict FIFO order */
    } else {
        req = NULL;
        (VOID)PktQueuePush(ring, Type, Data, Len);
    }
    WdfSpinLockRelease(Ctx->RxLock);

    if (req != NULL) {
        CompleteReadRequest(req, Type, Data, Len);
    }
}

/* ---- H4 Byte Stream Parser --------------------------------------------- */

/* RX thread: answer commands the controller left unanswered */
static VOID CmdCheckTimeouts(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    for (i = 0; i < BT_CMD_SLOTS; i++) {
        UCHAR evt[6] = { HCI_EVT_CMD_STATUS, 4, HCI_ERR_HW_FAILURE, 1, 0, 0 };
        USHORT op = 0;
        BOOLEAN down = g_BtSystemDown != 0;

        WdfSpinLockAcquire(Ctx->RxLock);
        if (Ctx->Cmd[i].Opcode != 0 &&
            (down || KeQueryInterruptTime() - Ctx->Cmd[i].Sent >
                         (Ctx->CmdLost >= BT_CMD_LOST_DEAD ? 100ULL : BT_CMD_TIMEOUT_MS) * 10000ULL)) {
            op = Ctx->Cmd[i].Opcode;
            Ctx->Cmd[i].Opcode = 0;
            Ctx->CmdLost++;
            Ctx->CntCmdLost++;
        }
        WdfSpinLockRelease(Ctx->RxLock);
        if (op == 0) {
            continue;
        }
        if (Ctx->CntCmdLost <= 20) {
            LogPrint("BTHX: no answer to HCI command %04x (cmd=%u evt=%u lost=%u)\n",
                     op, Ctx->CntCmdTx, Ctx->CntEvtRx, Ctx->CntCmdLost);
        }
        evt[4] = (UCHAR)op;
        evt[5] = (UCHAR)(op >> 8);
        BthxDeliverPacket(Ctx, HciPacketEvent, evt, sizeof(evt));
    }
}

static VOID H4FeedBytes(PDEVICE_CONTEXT Ctx, const UCHAR *Bytes, ULONG Count)
{
    PH4_PARSER p = &Ctx->H4;
    ULONG i;

    for (i = 0; i < Count; i++) {
        UCHAR b = Bytes[i];

        if (p->State == H4_WAIT_TYPE) {
            if (b == HCI_PKT_EVT) {
                p->Type = HciPacketEvent;
                p->HdrLen = 2;
                p->Expected = 2;
                p->Pos = 0;
                p->State = H4_READ_HDR;
            } else if (b == HCI_PKT_ACL) {
                p->Type = HciPacketAclData;
                p->HdrLen = 4;
                p->Expected = 4;
                p->Pos = 0;
                p->State = H4_READ_HDR;
            } else if (b == QCA_IBS_WAKE_IND) {
                UCHAR ack = QCA_IBS_WAKE_ACK;
                Ctx->CntIbs++;
                KeWaitForSingleObject(&Ctx->TxMutex, Executive, KernelMode, FALSE, NULL);
                (VOID)UartWrite(&Ctx->Uart, &ack, 1, 100);
                KeReleaseMutex(&Ctx->TxMutex, FALSE);
            } else if (b == QCA_IBS_SLEEP_IND || b == QCA_IBS_WAKE_ACK) {
                Ctx->CntIbs++;
            } else {
                /* Resync on unexpected byte */
                LogPrint("H4: stray byte 0x%02x\n", b);
            }
            continue;
        }

        if (p->Pos < sizeof(p->Buf)) {
            p->Buf[p->Pos] = b;
        }
        p->Pos++;

        if (p->State == H4_READ_HDR && p->Pos == p->HdrLen) {
            ULONG payLen = 0;
            if (p->Type == HciPacketEvent) {
                payLen = p->Buf[1];
            } else {
                payLen = (ULONG)p->Buf[2] | ((ULONG)p->Buf[3] << 8);
            }
            if (p->HdrLen + payLen > BT_MAX_PKT_SIZE) {
                LogPrint("H4: oversized pkt type=%u payLen=%u, dropping\n", p->Type, payLen);
                p->State = H4_WAIT_TYPE;
                continue;
            }
            p->Expected = p->HdrLen + payLen;
            if (payLen == 0) {
                BthxDeliverPacket(Ctx, p->Type, p->Buf, p->Pos);
                p->State = H4_WAIT_TYPE;
            } else {
                p->State = H4_READ_PAYLOAD;
            }
            continue;
        }

        if (p->State == H4_READ_PAYLOAD && p->Pos == p->Expected) {
            if (p->Type != HciPacketEvent || CmdAnswered(Ctx, p->Buf, p->Pos)) {
                BthxDeliverPacket(Ctx, p->Type, p->Buf, p->Pos);
            }
            p->State = H4_WAIT_TYPE;
        }
    }
}

/* Drain queued HCI packets into pending READ_HCI requests on the RX thread (flat loop, no stack recursion). */
static VOID BthxDrainOneQueue(PDEVICE_CONTEXT Ctx, UCHAR Type)
{
    WDFQUEUE q = (Type == HciPacketEvent) ? Ctx->ReadEventQueue : Ctx->ReadDataQueue;
    PHCI_PACKET_QUEUE ring = (Type == HciPacketEvent) ? &Ctx->EventQ : &Ctx->DataQ;
    UCHAR pktBuf[BT_MAX_PKT_SIZE];

    for (;;) {
        WDFREQUEST req = NULL;
        UCHAR pktType = 0;
        ULONG pktLen = 0;

        WdfSpinLockAcquire(Ctx->RxLock);
        if (ring->Count > 0 && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(q, &req))) {
            HCI_PACKET_SLOT *s = &ring->Slots[ring->Head];
            pktType = s->Type;
            pktLen = s->Len;
            RtlCopyMemory(pktBuf, s->Data, pktLen);
            ring->Head = (ring->Head + 1u) % BT_RX_RING_SLOTS;
            ring->Count--;
        } else {
            req = NULL;
        }
        WdfSpinLockRelease(Ctx->RxLock);

        if (req == NULL) {
            break;
        }
        CompleteReadRequest(req, pktType, pktBuf, pktLen);
    }
}

/* ---- Background UART RX Pump Thread ------------------------------------ */

static VOID BthxRxThreadProc(PVOID StartContext)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)StartContext;
    UCHAR buf[256];
    PVOID waitObjs[2];
    LARGE_INTEGER shortSleep;

    waitObjs[0] = &ctx->StopEvent;
    waitObjs[1] = &ctx->RxKickEvent;

    /* 500 microseconds idle poll; 0 wait while bytes or queued packets are arriving */
    shortSleep.QuadPart = -5000LL;

    LogPrint("RX thread started\n");
    while (!InterlockedCompareExchange(&ctx->Stopping, 0, 0)) {
        ULONG n;
        BthxDrainOneQueue(ctx, HciPacketEvent);
        BthxDrainOneQueue(ctx, HciPacketAclData);
        CmdCheckTimeouts(ctx);
        n = g_BtSystemDown ? 0 : UartReadPoll(&ctx->Uart, buf, sizeof(buf));
        if (n > 0) {
            H4FeedBytes(ctx, buf, n);
            continue;
        }
        KeWaitForMultipleObjects(2, waitObjs, WaitAny, Executive, KernelMode, FALSE, &shortSleep, NULL);
    }
    LogPrint("RX thread exiting (tx cmd=%u acl=%u | rx evt=%u acl=%u ibs=%u dropE=%u dropD=%u)\n",
             ctx->CntCmdTx, ctx->CntAclTx, ctx->CntEvtRx, ctx->CntAclRx,
             ctx->CntIbs, ctx->EventQ.Dropped, ctx->DataQ.Dropped);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS BthxStartRxThread(PDEVICE_CONTEXT Ctx)
{
    NTSTATUS st;

    if (Ctx->RxThreadObj != NULL) {
        return STATUS_SUCCESS;
    }
    InterlockedExchange(&Ctx->Stopping, 0);
    KeClearEvent(&Ctx->StopEvent);
    RtlZeroMemory(&Ctx->H4, sizeof(Ctx->H4));

    st = PsCreateSystemThread(&Ctx->RxThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                              BthxRxThreadProc, Ctx);
    if (!NT_SUCCESS(st)) {
        LogPrint("PsCreateSystemThread failed: %08x\n", st);
        return st;
    }
    st = ObReferenceObjectByHandle(Ctx->RxThreadHandle, SYNCHRONIZE, *PsThreadType, KernelMode,
                                   (PVOID *)&Ctx->RxThreadObj, NULL);
    ZwClose(Ctx->RxThreadHandle);
    Ctx->RxThreadHandle = NULL;
    return st;
}

VOID BthxStopRxThread(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->RxThreadObj == NULL) {
        return;
    }
    InterlockedExchange(&Ctx->Stopping, 1);
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(Ctx->RxThreadObj, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Ctx->RxThreadObj);
    Ctx->RxThreadObj = NULL;
}

/* ---- BTHX Queues & IOCTL Handler --------------------------------------- */

NTSTATUS BthxInitQueues(PDEVICE_CONTEXT Ctx)
{
    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_OBJECT_ATTRIBUTES attrs;
    NTSTATUS st;

    KeInitializeMutex(&Ctx->TxMutex, 0);
    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->RxKickEvent, SynchronizationEvent, FALSE);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Ctx->Device;
    st = WdfSpinLockCreate(&attrs, &Ctx->RxLock);
    if (!NT_SUCCESS(st)) return st;

    /* Default parallel queue on FDO receives forwarded BTHX IOCTLs from PDO.
       MUST be PowerManaged = WdfFalse: BthMini sends GET_VERSION / QUERY_CAPABILITIES before D0!
       ExecutionLevel = WdfExecutionLevelPassive ensures TxMutex & LogPrint are always IRQL-safe. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.PowerManaged = WdfFalse;
    qcfg.EvtIoDeviceControl = BthxEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(Ctx->Device, &qcfg, &attrs, NULL);
    if (!NT_SUCCESS(st)) return st;

    /* Manual queues hold pending IOCTL_BTHX_READ_HCI requests (WDF handles cancellation) */
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    qcfg.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(Ctx->Device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &Ctx->ReadEventQueue);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    qcfg.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(Ctx->Device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &Ctx->ReadDataQueue);
    if (!NT_SUCCESS(st)) return st;

    Ctx->EventQ.Slots = (HCI_PACKET_SLOT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(HCI_PACKET_SLOT) * BT_RX_RING_SLOTS, SPESBT_POOL_TAG);
    Ctx->DataQ.Slots = (HCI_PACKET_SLOT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(HCI_PACKET_SLOT) * BT_RX_RING_SLOTS, SPESBT_POOL_TAG);
    if (Ctx->EventQ.Slots == NULL || Ctx->DataQ.Slots == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Populate BTHX capabilities (matching Microsoft serialhcibus Fdo.c) */
    RtlZeroMemory(&Ctx->BthxCaps, sizeof(Ctx->BthxCaps));
    Ctx->BthxCaps.MaxAclTransferInSize = 4 + 1021;
    Ctx->BthxCaps.ScoSupport = ScoSupportHCIBypass;
    Ctx->BthxCaps.MaxScoChannels = 1;
    Ctx->BthxCaps.IsDeviceIdleCapable = FALSE;
    Ctx->BthxCaps.IsDeviceWakeCapable = FALSE;

    return STATUS_SUCCESS;
}

VOID BthxFreeQueues(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->EventQ.Slots != NULL) {
        ExFreePoolWithTag(Ctx->EventQ.Slots, SPESBT_POOL_TAG);
        Ctx->EventQ.Slots = NULL;
    }
    if (Ctx->DataQ.Slots != NULL) {
        ExFreePoolWithTag(Ctx->DataQ.Slots, SPESBT_POOL_TAG);
        Ctx->DataQ.Slots = NULL;
    }
}

VOID BthxEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                           SIZE_T OutputBufferLength, SIZE_T InputBufferLength,
                           ULONG IoControlCode)
{
    WDFDEVICE dev = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT ctx = DeviceGetContext(dev);
    NTSTATUS st = STATUS_INVALID_PARAMETER;
    PVOID inBuf = NULL, outBuf = NULL;
    size_t inSz = 0, outSz = 0;

    if (InputBufferLength > 0) {
        (VOID)WdfRequestRetrieveInputBuffer(Request, 1, &inBuf, &inSz);
    }
    if (OutputBufferLength > 0) {
        (VOID)WdfRequestRetrieveOutputBuffer(Request, 1, &outBuf, &outSz);
    }

    switch (IoControlCode) {
    case IOCTL_BTHX_GET_VERSION:
        if (outBuf != NULL && outSz >= sizeof(BTHX_VERSION)) {
            RtlCopyMemory(outBuf, &Microsoft_BTHX_DDI_Version, sizeof(BTHX_VERSION));
            LogPrint("BTHX: GET_VERSION -> 0x%x\n", Microsoft_BTHX_DDI_Version.Version);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(BTHX_VERSION));
            return;
        }
        break;

    case IOCTL_BTHX_SET_VERSION:
        if (inBuf != NULL && inSz >= sizeof(BTHX_VERSION)) {
            PBTHX_VERSION v = (PBTHX_VERSION)inBuf;
            LogPrint("BTHX: SET_VERSION 0x%x\n", v->Version);
            WdfRequestComplete(Request, STATUS_SUCCESS);
            return;
        }
        break;

    case IOCTL_BTHX_QUERY_CAPABILITIES:
        if (outBuf != NULL && outSz >= sizeof(BTHX_CAPABILITIES)) {
            RtlCopyMemory(outBuf, &ctx->BthxCaps, sizeof(BTHX_CAPABILITIES));
            LogPrint("BTHX: QUERY_CAPABILITIES (MaxAcl=%u Sco=%u)\n",
                     ctx->BthxCaps.MaxAclTransferInSize, ctx->BthxCaps.ScoSupport);
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(BTHX_CAPABILITIES));
            return;
        }
        break;

    case IOCTL_BTHX_WRITE_HCI:
        if (inBuf != NULL && inSz >= FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) &&
            outBuf != NULL && outSz >= sizeof(ULONG)) {
            PBTHX_HCI_READ_WRITE_CONTEXT hci = (PBTHX_HCI_READ_WRITE_CONTEXT)inBuf;
            ULONG need = (ULONG)FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + hci->DataLen;
            if (inSz >= need && (hci->Type == HciPacketCommand || hci->Type == HciPacketAclData)) {
                if (hci->Type == HciPacketCommand) {
                    ctx->CntCmdTx++;
                } else {
                    ctx->CntAclTx++;
                }
                if (hci->Type == HciPacketCommand && hci->DataLen >= 2) {
                    CmdSent(ctx, (USHORT)(hci->Data[0] | (hci->Data[1] << 8)));
                }
                if (g_BtSystemDown) {       /* CmdCheckTimeouts answers */
                    *(PULONG)outBuf = hci->DataLen;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(ULONG));
                    return;
                }
                /* H4 wire layout is literally [hci->Type, hci->Data[0..DataLen-1]]! */
                KeWaitForSingleObject(&ctx->TxMutex, Executive, KernelMode, FALSE, NULL);
                st = UartWrite(&ctx->Uart, &hci->Type, 1u + hci->DataLen, 2000);
                KeReleaseMutex(&ctx->TxMutex, FALSE);

                if (NT_SUCCESS(st)) {
                    *(PULONG)outBuf = hci->DataLen;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(ULONG));
                    return;
                }
                LogPrint("BTHX: WRITE_HCI type=%u len=%u failed: %08x\n", hci->Type, hci->DataLen, st);
                WdfRequestComplete(Request, st);
                return;
            }
        }
        break;

    case IOCTL_BTHX_READ_HCI:
        if (inBuf != NULL && inSz == sizeof(BTHX_HCI_PACKET_TYPE) &&
            outBuf != NULL && outSz >= sizeof(BTHX_HCI_READ_WRITE_CONTEXT)) {
            BTHX_HCI_PACKET_TYPE ptype = *(BTHX_HCI_PACKET_TYPE *)inBuf;
            if (ptype == HciPacketEvent || ptype == HciPacketAclData) {
                WDFQUEUE q = (ptype == HciPacketEvent) ? ctx->ReadEventQueue : ctx->ReadDataQueue;
                PHCI_PACKET_QUEUE ring = (ptype == HciPacketEvent) ? &ctx->EventQ : &ctx->DataQ;
                BOOLEAN kick = FALSE;

                /*
                 * Always queue READ_HCI asynchronously and let BthxRxThreadProc complete it.
                 * Completing synchronously here causes BTHMINI.sys's completion routine to
                 * immediately resubmit READ_HCI on the same stack, overflowing the kernel stack
                 * (0x2B PANIC_STACK_SWITCH) when a burst of HCI events/ACL packets is queued.
                 */
                WdfSpinLockAcquire(ctx->RxLock);
                st = WdfRequestForwardToIoQueue(Request, q);
                if (NT_SUCCESS(st) && ring->Count > 0) {
                    kick = TRUE;
                }
                WdfSpinLockRelease(ctx->RxLock);

                if (kick) {
                    KeSetEvent(&ctx->RxKickEvent, IO_NO_INCREMENT, FALSE);
                }
                if (NT_SUCCESS(st)) {
                    return;
                }
            }
        }
        break;

    default:
        LogPrint("BTHX: unknown IOCTL 0x%08x\n", IoControlCode);
        break;
    }

    WdfRequestComplete(Request, st);
}

/* ---- Child PDO (MS_BTHX_BTHMINI) --------------------------------------- */

static VOID PdoEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                  SIZE_T OutputBufferLength, SIZE_T InputBufferLength,
                                  ULONG IoControlCode)
{
    WDFDEVICE pdo = WdfIoQueueGetDevice(Queue);
    WDFDEVICE parent = WdfPdoGetParent(pdo);
    WDF_REQUEST_FORWARD_OPTIONS fwd;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_BTHX_GET_VERSION:
    case IOCTL_BTHX_SET_VERSION:
    case IOCTL_BTHX_QUERY_CAPABILITIES:
    case IOCTL_BTHX_WRITE_HCI:
    case IOCTL_BTHX_READ_HCI:
        WDF_REQUEST_FORWARD_OPTIONS_INIT(&fwd);
        fwd.Flags = WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET;
        st = WdfRequestForwardToParentDeviceIoQueue(Request, WdfDeviceGetDefaultQueue(parent), &fwd);
        if (!NT_SUCCESS(st)) {
            WdfRequestComplete(Request, st);
        }
        return;
    default:
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
}

NTSTATUS BthxCreateChildPdo(PDEVICE_CONTEXT Ctx)
{
    PWDFDEVICE_INIT init = NULL;
    WDFDEVICE pdo = NULL;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_DEVICE_POWER_CAPABILITIES powCaps;
    DECLARE_CONST_UNICODE_STRING(hwId, L"SpesBt\\UART_H4");
    DECLARE_CONST_UNICODE_STRING(compatId, L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(instId, L"00");
    DECLARE_CONST_UNICODE_STRING(desc, L"Qualcomm WCN3990 Bluetooth (Redmi Note 11)");
    DECLARE_CONST_UNICODE_STRING(loc, L"QUP0 SE3 UART");
    UNICODE_STRING containerStr = {0};
    NTSTATUS st;

    if (Ctx->ChildPdo != NULL) {
        return STATUS_SUCCESS;
    }

    init = WdfPdoInitAllocate(Ctx->Device);
    if (init == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BUS_EXTENDER);

    if (!NT_SUCCESS(st = WdfPdoInitAssignDeviceID(init, &hwId)) ||
        !NT_SUCCESS(st = WdfPdoInitAddHardwareID(init, &hwId)) ||
        !NT_SUCCESS(st = WdfPdoInitAddCompatibleID(init, &compatId)) ||
        !NT_SUCCESS(st = WdfPdoInitAssignInstanceID(init, &instId)) ||
        !NT_SUCCESS(st = WdfPdoInitAddDeviceText(init, &desc, &loc, 0x409))) {
        goto fail;
    }

    if (NT_SUCCESS(RtlStringFromGUID(&GUID_CONTAINERID_INTERNAL_BT, &containerStr))) {
        (VOID)WdfPdoInitAssignContainerID(init, &containerStr);
        RtlFreeUnicodeString(&containerStr);
    }

    WdfPdoInitSetDefaultLocale(init, 0x409);
    WdfPdoInitAllowForwardingRequestToParent(init);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, PDO_CONTEXT);
    st = WdfDeviceCreate(&init, &attrs, &pdo);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }
    PdoGetContext(pdo)->ParentDevice = Ctx->Device;

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfFalse;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.UniqueID = WdfTrue;
    pnpCaps.Address = 0;
    pnpCaps.UINumber = 0;
    WdfDeviceSetPnpCapabilities(pdo, &pnpCaps);

    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powCaps);
    powCaps.DeviceD1 = WdfFalse;
    powCaps.DeviceD2 = WdfFalse;
    powCaps.WakeFromD0 = WdfFalse;
    powCaps.WakeFromD1 = WdfFalse;
    powCaps.WakeFromD2 = WdfFalse;
    powCaps.WakeFromD3 = WdfFalse;
    powCaps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    powCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powCaps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(pdo, &powCaps);

    /* MUST be PowerManaged = WdfFalse (Microsoft serialhcibus pdo.c: BthMini sends
       IOCTL_BTHX_GET_VERSION/QUERY_CAPABILITIES before entering D0; PowerManaged=WdfTrue deadlocks!) */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.PowerManaged = WdfFalse;
    qcfg.EvtIoDeviceControl = PdoEvtIoDeviceControl;
    st = WdfIoQueueCreate(pdo, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(pdo);
        return st;
    }

    st = WdfFdoAddStaticChild(Ctx->Device, pdo);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(pdo);
        return st;
    }

    Ctx->ChildPdo = pdo;
    LogPrint("BTHX: created child PDO SpesBt\\UART_H4 (compat MS_BTHX_BTHMINI)\n");
    return STATUS_SUCCESS;

fail:
    if (init != NULL) {
        WdfDeviceInitFree(init);
    }
    LogPrint("BTHX: child PDO creation failed: %08x\n", st);
    return st;
}
