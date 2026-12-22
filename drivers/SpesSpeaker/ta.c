/*
 * Kernel client of SpesAudio's \\.\SpesAudio interface (the same IOCTLs tools/audio/taudio.c uses):
 * MMIO in SpesAudio's allowlist, I2C on QUP0 SE1 (bus lock shared with SpesBattery), raw APR packets.
 * All calls at PASSIVE_LEVEL; one handle, serialized by a mutex.
 */
#include "tspk.h"
#include "ta.h"
#include "../SpesAudio/taudio_ioctl.h"

static HANDLE  g_Ta;
static volatile LONG g_TaDown;
static KMUTEX  g_TaLock;
static BOOLEAN g_TaInit;
static ULONG   g_Token = 0x5000;
static UCHAR   g_Pkt[TAUDIO_GPR_MAX];

static NTSTATUS TaIoctl(ULONG Code, PVOID In, ULONG InLen, PVOID Out, ULONG OutLen, ULONG *Got)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\??\\SpesAudio");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (g_TaDown) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (g_Ta == NULL) {
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        status = ZwCreateFile(&g_Ta, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL, 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
        if (!NT_SUCCESS(status)) {
            g_Ta = NULL;
            return status;
        }
    }
    status = ZwDeviceIoControlFile(g_Ta, NULL, NULL, NULL, &iosb, Code, In, InLen, Out, OutLen);
    if (Got != NULL) {
        *Got = NT_SUCCESS(status) ? (ULONG)iosb.Information : 0;
    }
    return status;
}

static VOID Lock(VOID)
{
    if (!g_TaInit) {
        KeInitializeMutex(&g_TaLock, 0);
        g_TaInit = TRUE;
    }
    KeWaitForSingleObject(&g_TaLock, Executive, KernelMode, FALSE, NULL);
}

static VOID Unlock(VOID)
{
    KeReleaseMutex(&g_TaLock, FALSE);
}

/* system shutdown: every later call fails at once instead of waiting for SpesAudio */
VOID TaDown(VOID)
{
    InterlockedExchange(&g_TaDown, 1);
}

VOID TaClose(VOID)
{
    if (g_Ta != NULL) {
        ZwClose(g_Ta);
        g_Ta = NULL;
    }
}

BOOLEAN TaAdspReady(VOID)
{
    TAUDIO_STATE st;
    NTSTATUS status;

    RtlZeroMemory(&st, sizeof(st));
    Lock();
    status = TaIoctl(IOCTL_TAUDIO_STATE, NULL, 0, &st, sizeof(st), NULL);
    Unlock();
    return NT_SUCCESS(status) && st.GprUp && st.SpfState == 1;
}

NTSTATUS TaWr(ULONGLONG Pa, ULONG Value)
{
    TAUDIO_MMIO m;
    NTSTATUS status;

    RtlZeroMemory(&m, sizeof(m));
    m.Op = 1;
    m.Pa = Pa;
    m.Value[0] = Value;
    Lock();
    status = TaIoctl(IOCTL_TAUDIO_MMIO, &m, sizeof(m), &m, sizeof(m), NULL);
    Unlock();
    if (!NT_SUCCESS(status)) {
        LogPrint("mmio wr %llx: %08x\r\n", Pa, status);
    }
    return status;
}

ULONG TaRd(ULONGLONG Pa)
{
    TAUDIO_MMIO m;

    RtlZeroMemory(&m, sizeof(m));
    m.Op = 0;
    m.Count = 1;
    m.Pa = Pa;
    Lock();
    if (!NT_SUCCESS(TaIoctl(IOCTL_TAUDIO_MMIO, &m, sizeof(m), &m, sizeof(m), NULL))) {
        m.Value[0] = 0xFFFFFFFF;
    }
    Unlock();
    return m.Value[0];
}

NTSTATUS TaI2cWrite(UCHAR Addr, UCHAR Reg, UCHAR Value)
{
    TAUDIO_I2C t;
    NTSTATUS status;

    RtlZeroMemory(&t, sizeof(t));
    t.Addr = Addr;
    t.WLen = 2;
    t.W[0] = Reg;
    t.W[1] = Value;
    Lock();
    status = TaIoctl(IOCTL_TAUDIO_I2C, &t, sizeof(t), &t, sizeof(t), NULL);
    Unlock();
    if (NT_SUCCESS(status) && t.Result != 0) {
        status = STATUS_IO_DEVICE_ERROR;
    }
    return status;
}

VOID TaSleep(ULONG Ms)
{
    LARGE_INTEGER t;

    t.QuadPart = -10000LL * Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* Several register writes to one amp, see TAUDIO_I2C_LIST */
NTSTATUS TaI2cList(UCHAR Addr, const UCHAR (*Pairs)[2], ULONG N, ULONG *Done)
{
    TAUDIO_I2C_LIST t;
    NTSTATUS status;

    RtlZeroMemory(&t, sizeof(t));
    t.Addr = Addr;
    t.Count = (UCHAR)min(N, 64);
    RtlCopyMemory(t.Pair, Pairs, t.Count * 2);
    Lock();
    status = TaIoctl(IOCTL_TAUDIO_I2C_LIST, &t, sizeof(t), &t, sizeof(t), NULL);
    Unlock();
    *Done = t.Done;
    if (NT_SUCCESS(status) && t.Result != 0) {
        LogPrint("amp %02x: i2c result %u (1 NACK, 2 error, 3 timeout, 4 no bus) after %u writes\r\n", Addr, t.Result, t.Done);
        status = STATUS_IO_DEVICE_ERROR;
    }
    return status;
}

/*
 * Send one APR command (header 20 bytes, techpack/audio/include/ipc/apr.h) and wait for the reply with the same token.
 * Returns the reply opcode in *RspOpcode and up to MaxWords payload dwords. Unrelated packets (events, late replies) are
 * dropped. STATUS_UNSUCCESSFUL + log line when the ADSP answers with a basic result whose status is not 0.
 */
NTSTATUS TaApr(UCHAR Svc, USHORT SrcPort, USHORT DstPort, ULONG Opcode, const ULONG *Dw, ULONG N,
               ULONG *RspOpcode, ULONG *Rsp, ULONG MaxWords, ULONG TimeoutMs)
{
    ULONG *pkt = (ULONG *)g_Pkt, i, n, bytes = 20 + 4 * N, token, got, waited, hdr;
    NTSTATUS status;

    if (bytes > sizeof(g_Pkt)) {
        return STATUS_INVALID_PARAMETER;
    }
    Lock();
    token = g_Token++;
    pkt[0] = 0x0250 | (bytes << 16);                                 /* sequential command, header 5 words */
    pkt[1] = Svc | (5u << 8) | ((ULONG)SrcPort << 16);               /* from us (domain APPS) */
    pkt[2] = Svc | (4u << 8) | ((ULONG)DstPort << 16);               /* to the same service on the ADSP */
    pkt[3] = token;
    pkt[4] = Opcode;
    for (i = 0; i < N; i++) {
        pkt[5 + i] = Dw[i];
    }
    status = TaIoctl(IOCTL_TAUDIO_GPR_SEND, g_Pkt, bytes, NULL, 0, NULL);
    for (waited = 0; NT_SUCCESS(status) && waited < TimeoutMs; ) {
        status = TaIoctl(IOCTL_TAUDIO_GPR_RECV, NULL, 0, g_Pkt, sizeof(g_Pkt), &got);
        if (!NT_SUCCESS(status)) {
            break;
        }
        if (got < 20) {
            TaSleep(2);
            waited += 2;
            continue;
        }
        if (pkt[3] != token) {
            continue;
        }
        /* header length is in the packet (bits 7:4, words): the ADSP of spes sends 8 words, 3 more than our 5 */
        hdr = (pkt[0] >> 4) & 0xF;
        if (hdr < 5 || hdr * 4 > got) {
            LogPrint("apr svc %u %08x: bad reply header %08x, %u bytes\r\n", Svc, Opcode, pkt[0], got);
            status = STATUS_INVALID_NETWORK_RESPONSE;
            break;
        }
        n = got / 4 - hdr;
        if (RspOpcode != NULL) {
            *RspOpcode = pkt[4];
        }
        for (i = 0; Rsp != NULL && i < MaxWords; i++) {
            Rsp[i] = i < n ? pkt[hdr + i] : 0;
        }
        if (pkt[4] == 0x000110E8 && n >= 2 && pkt[hdr + 1] != 0) {
            LogPrint("apr svc %u %08x: status %u\r\n", Svc, Opcode, pkt[hdr + 1]);
            status = STATUS_UNSUCCESSFUL;
        }
        Unlock();
        return status;
    }
    Unlock();
    LogPrint("apr svc %u %08x token %x: no reply (%08x)\r\n", Svc, Opcode, token, status);
    return NT_SUCCESS(status) ? STATUS_IO_TIMEOUT : status;
}
