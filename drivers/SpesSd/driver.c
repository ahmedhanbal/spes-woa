/*
 * SpesSd: StorPort virtual miniport for the microSD slot. One removable disk that is always there; without a card it answers
 * "no medium", so Windows notices cards that come and go by itself. One thread owns the hardware and works off the requests.
 *
 * Parameters (HKLM\SYSTEM\CurrentControlSet\Services\SpesSd\Parameters):
 *   ReadOnly  1 = Windows sees a write-protected card
 *   Dma       0 = the processor copies the data instead of the controller (slow)
 *   Starting  set while the controller is started for the first time. Still set at the next start = that start never finished:
 *             the hardware is left alone until the value is 0 again.
 */
#include "sdhc.h"
#include <stdarg.h>
#include <ntddscsi.h>

#define SD_TAG         'dSpS'
#define MAX_TRANSFER   (256u * 1024u)
#define DETECT_MS      500

typedef struct _SRB_EXT {
    LIST_ENTRY          Entry;
    PSCSI_REQUEST_BLOCK Srb;
} SRB_EXT;

typedef struct _ADAPTER {
    KSPIN_LOCK Lock;
    LIST_ENTRY Queue;
    KSEMAPHORE Work;
    PKTHREAD   Thread;
    BOOLEAN    Stop, Mapped, ReadOnly, Present, MediaChanged;
    SD_CARD    Card;
} ADAPTER;

DRIVER_INITIALIZE DriverEntry;
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(_In_ HANDLE Handle, _In_ BOOLEAN Alertable, _In_opt_ PLARGE_INTEGER Timeout);   /* ntifs.h */
volatile LONG g_SdQuiet;

/* ---- log ------------------------------------------------------------------- */

static HANDLE g_Log;

VOID SdLogClose(VOID)
{
    if (g_Log != NULL) {
        ZwClose(g_Log);
        g_Log = NULL;
    }
}

/* worker thread only */
VOID SdLog(PCSTR Fmt, ...)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(SPES_LOG_PATH(L"SpesSd.log"));
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    CHAR text[320], line[352];
    va_list ap;
    size_t len = 0;

    if (g_SdQuiet || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    va_start(ap, Fmt);
    (VOID)RtlStringCbVPrintfA(text, sizeof(text), Fmt, ap);
    va_end(ap);
    if (!NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "[%08llu] %s", KeQueryInterruptTime() / 10000ULL, text))) {
        return;
    }
    (VOID)RtlStringCbLengthA(line, sizeof(line), &len);
    if (g_Log == NULL) {
        SpesEnsureLogDir();
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (!NT_SUCCESS(ZwCreateFile(&g_Log, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                     FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
            g_Log = NULL;
            return;
        }
    }
    ZwWriteFile(g_Log, NULL, NULL, NULL, &iosb, line, (ULONG)len, NULL, NULL);
}

/* ---- SCSI ------------------------------------------------------------------ */

static UCHAR Sense(PSCSI_REQUEST_BLOCK Srb, UCHAR Key, UCHAR Asc, UCHAR Ascq)
{
    PSENSE_DATA s = (PSENSE_DATA)Srb->SenseInfoBuffer;

    Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    Srb->DataTransferLength = 0;
    if (s == NULL || Srb->SenseInfoBufferLength < 14) {
        return SRB_STATUS_ERROR;
    }
    RtlZeroMemory(s, Srb->SenseInfoBufferLength);
    s->ErrorCode = 0x70;
    s->Valid = 0;
    s->SenseKey = Key;
    s->AdditionalSenseLength = 10;
    s->AdditionalSenseCode = Asc;
    s->AdditionalSenseCodeQualifier = Ascq;
    return SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
}

static UCHAR Reply(PSCSI_REQUEST_BLOCK Srb, const VOID *Data, ULONG Len)
{
    ULONG n = min(Len, Srb->DataTransferLength);

    if (n != 0 && Srb->DataBuffer == NULL) {
        return SRB_STATUS_INVALID_REQUEST;
    }
    if (n != 0) {
        RtlZeroMemory(Srb->DataBuffer, Srb->DataTransferLength);
        RtlCopyMemory(Srb->DataBuffer, Data, n);
    }
    Srb->DataTransferLength = n;
    return SRB_STATUS_SUCCESS;
}

static ULONG Be32(const UCHAR *P) { return ((ULONG)P[0] << 24) | ((ULONG)P[1] << 16) | ((ULONG)P[2] << 8) | P[3]; }
static VOID PutBe32(UCHAR *P, ULONG V) { P[0] = (UCHAR)(V >> 24); P[1] = (UCHAR)(V >> 16); P[2] = (UCHAR)(V >> 8); P[3] = (UCHAR)V; }

static UCHAR Inquiry(PSCSI_REQUEST_BLOCK Srb)
{
    const UCHAR *c = Srb->Cdb;
    UCHAR d[64];

    RtlZeroMemory(d, sizeof(d));
    if (c[1] & 1) {
        switch (c[2]) {
        case 0x00:
            d[3] = 2; d[4] = 0x00; d[5] = 0x80;
            return Reply(Srb, d, 6);
        case 0x80:
            d[1] = 0x80; d[3] = 8;
            RtlCopyMemory(d + 4, "SPESSD01", 8);
            return Reply(Srb, d, 12);
        default:
            return Sense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, 0x24, 0);
        }
    }
    d[1] = 0x80;                            /* removable */
    d[2] = 5;                               /* SPC-3 */
    d[3] = 2;
    d[4] = 36 - 5;
    d[7] = 2;                               /* command queue */
    RtlCopyMemory(d + 8,  "spes-woa", 8);
    RtlCopyMemory(d + 16, "microSD card    ", 16);
    RtlCopyMemory(d + 32, "1.0 ", 4);
    return Reply(Srb, d, 36);
}

static UCHAR ReadWrite(ADAPTER *A, PSCSI_REQUEST_BLOCK Srb, ULONGLONG Block, ULONG Count, BOOLEAN Write)
{
    PVOID va = NULL;
    UCHAR *buf;
    NTSTATUS st;

    if (Block + Count > A->Card.Blocks || Block + Count < Block) {
        return Sense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_BLOCK, 0);
    }
    if (Write && (A->ReadOnly || A->Card.WriteProtected)) {
        return Sense(Srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT, 0);
    }
    if (Count == 0) {
        Srb->DataTransferLength = 0;
        return SRB_STATUS_SUCCESS;
    }
    if ((ULONGLONG)Count * SD_BLOCK > Srb->DataTransferLength) {
        return SRB_STATUS_INVALID_REQUEST;
    }
    if (StorPortGetSystemAddress(A, Srb, &va) != STOR_STATUS_SUCCESS || va == NULL) {
        return SRB_STATUS_INTERNAL_ERROR;
    }
    buf = (UCHAR *)va;
    Srb->DataTransferLength = Count * SD_BLOCK;
    while (Count != 0) {
        ULONG n = min(Count, 256u);
        st = SdhcTransfer(&A->Card, Block, n, buf, Write);
        if (!NT_SUCCESS(st)) {
            if (!SdhcCardDetect()) {
                return Sense(Srb, SCSI_SENSE_NOT_READY, SCSI_ADSENSE_NO_MEDIA_IN_DEVICE, 0);
            }
            return Write ? Sense(Srb, SCSI_SENSE_MEDIUM_ERROR, 0x0C, 0) : Sense(Srb, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0);
        }
        Block += n;
        buf += n * SD_BLOCK;
        Count -= n;
    }
    return SRB_STATUS_SUCCESS;
}

static UCHAR Scsi(ADAPTER *A, PSCSI_REQUEST_BLOCK Srb)
{
    const UCHAR *c = Srb->Cdb;
    UCHAR d[32];

    Srb->ScsiStatus = SCSISTAT_GOOD;
    RtlZeroMemory(d, sizeof(d));
    switch (c[0]) {                         /* these work without a card */
    case SCSIOP_INQUIRY:
        return Inquiry(Srb);
    case SCSIOP_REPORT_LUNS:
        PutBe32(d, 8);
        return Reply(Srb, d, 16);
    case SCSIOP_REQUEST_SENSE:
        d[0] = 0x70; d[7] = 10;
        return Reply(Srb, d, 18);
    case SCSIOP_MEDIUM_REMOVAL:
    case SCSIOP_START_STOP_UNIT:
        Srb->DataTransferLength = 0;
        return SRB_STATUS_SUCCESS;
    }
    if (!A->Card.Ready) {
        return Sense(Srb, SCSI_SENSE_NOT_READY, SCSI_ADSENSE_NO_MEDIA_IN_DEVICE, 0);
    }
    if (A->MediaChanged) {
        A->MediaChanged = FALSE;
        return Sense(Srb, SCSI_SENSE_UNIT_ATTENTION, SCSI_ADSENSE_MEDIUM_CHANGED, 0);
    }
    switch (c[0]) {
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY16:
    case SCSIOP_SYNCHRONIZE_CACHE:          /* every write is finished before it is reported */
    case SCSIOP_SYNCHRONIZE_CACHE16:
        Srb->DataTransferLength = 0;
        return SRB_STATUS_SUCCESS;
    case SCSIOP_READ_CAPACITY:
        PutBe32(d, A->Card.Blocks > 0xFFFFFFFFull ? 0xFFFFFFFFu : (ULONG)(A->Card.Blocks - 1));
        PutBe32(d + 4, SD_BLOCK);
        return Reply(Srb, d, 8);
    case SCSIOP_READ_CAPACITY16:
        PutBe32(d, (ULONG)((A->Card.Blocks - 1) >> 32));
        PutBe32(d + 4, (ULONG)(A->Card.Blocks - 1));
        PutBe32(d + 8, SD_BLOCK);
        return Reply(Srb, d, 32);
    case SCSIOP_MODE_SENSE:
        d[0] = 3;
        d[2] = (A->ReadOnly || A->Card.WriteProtected) ? 0x80 : 0;
        return Reply(Srb, d, 4);
    case SCSIOP_MODE_SENSE10:
        d[1] = 6;
        d[3] = (A->ReadOnly || A->Card.WriteProtected) ? 0x80 : 0;
        return Reply(Srb, d, 8);
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        return ReadWrite(A, Srb, Be32(c + 2), ((ULONG)c[7] << 8) | c[8], c[0] == SCSIOP_WRITE);
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        return ReadWrite(A, Srb, ((ULONGLONG)Be32(c + 2) << 32) | Be32(c + 6), Be32(c + 10), c[0] == SCSIOP_WRITE16);
    default:
        return Sense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ADSENSE_ILLEGAL_COMMAND, 0);
    }
}

/* ---- worker ---------------------------------------------------------------- */

static VOID SetStarting(ULONG Value)
{
    UNICODE_STRING key = RTL_CONSTANT_STRING(SD_PARAMS);
    OBJECT_ATTRIBUTES oa;
    HANDLE h;

    SpesRegSetDword(SD_PARAMS, L"Starting", Value);
    InitializeObjectAttributes(&oa, &key, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&h, KEY_ALL_ACCESS, &oa))) {
        ZwFlushKey(h);                      /* on the disk before the hardware is touched */
        ZwClose(h);
    }
}

static VOID CheckCard(ADAPTER *A)
{
    BOOLEAN now = SdhcCardDetect();

    if (now == A->Present) {
        return;
    }
    A->Present = now;
    if (now) {
        LARGE_INTEGER t;
        t.QuadPart = -10000LL * 300;        /* contacts settle */
        KeDelayExecutionThread(KernelMode, FALSE, &t);
        SdLog("card inserted\n");
        if (NT_SUCCESS(SdhcCardInit(&A->Card)) || NT_SUCCESS(SdhcCardInit(&A->Card))) {
            A->MediaChanged = TRUE;
        } else {
            SdhcCardOff(&A->Card);
        }
    } else {
        SdLog("card removed\n");
        SdhcCardOff(&A->Card);
    }
}

static VOID StartHardware(ADAPTER *A)
{
    LARGE_INTEGER t;
    ULONG i;

    A->ReadOnly = SpesRegGetDword(SD_PARAMS, L"ReadOnly", 0) != 0;
    g_SdDmaWanted = SpesRegGetDword(SD_PARAMS, L"Dma", 1) != 0;
    SdLog("==== SpesSd " SD_VERSION "%s ====\n", A->ReadOnly ? " (read only)" : "");
    if (SpesRegGetDword(SD_PARAMS, L"Starting", 0) != 0) {
        SdLog("the last start did not finish: leaving the hardware alone (Parameters\\Starting = 0 to try again)\n");
        return;
    }
    t.QuadPart = -10000LL * 100;
    for (i = 0; i < 100; i++) {
        if (SpesRegGetDword(L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\SpesRpm\\State", L"SdRails", 0) != 0) {
            break;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
    if (i == 100) {
        SdLog("no power for the card from SpesRpm: not starting\n");
        return;
    }
    SetStarting(1);
    A->Mapped = NT_SUCCESS(SdhcMap());
    if (A->Mapped) {
        CheckCard(A);
    }
    SetStarting(0);
}

static VOID Worker(PVOID Context)
{
    ADAPTER *a = (ADAPTER *)Context;
    LARGE_INTEGER t;

    StartHardware(a);
    t.QuadPart = -10000LL * DETECT_MS;
    while (!a->Stop) {
        PLIST_ENTRY e;
        NTSTATUS st = KeWaitForSingleObject(&a->Work, Executive, KernelMode, FALSE, &t);

        if (a->Mapped && !g_SdQuiet) {
            CheckCard(a);
        }
        if (st == STATUS_TIMEOUT) {
            continue;
        }
        e = ExInterlockedRemoveHeadList(&a->Queue, &a->Lock);
        if (e != NULL) {
            PSCSI_REQUEST_BLOCK srb = CONTAINING_RECORD(e, SRB_EXT, Entry)->Srb;
            srb->SrbStatus = Scsi(a, srb);
            StorPortNotification(RequestComplete, a, srb);
        }
    }
    if (a->Mapped) {
        SdhcCardOff(&a->Card);
        SdhcUnmap();
        a->Mapped = FALSE;
    }
    SdLogClose();
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- StorPort -------------------------------------------------------------- */

static ULONG FindAdapter(PVOID Ext, PVOID HwContext, PVOID BusInformation, PVOID LowerDevice, PCHAR ArgumentString,
                         PPORT_CONFIGURATION_INFORMATION Config, PBOOLEAN Again)
{
    ADAPTER *a = (ADAPTER *)Ext;
    HANDLE h;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);
    *Again = FALSE;
    Config->VirtualDevice = TRUE;
    Config->WmiDataProvider = FALSE;
    Config->MaximumTransferLength = MAX_TRANSFER;
    Config->NumberOfPhysicalBreaks = SP_UNINITIALIZED_VALUE;
    Config->AlignmentMask = FILE_LONG_ALIGNMENT;
    Config->CachesData = FALSE;
    Config->NumberOfBuses = 1;
    Config->MaximumNumberOfTargets = 1;
    Config->MaximumNumberOfLogicalUnits = 1;
    Config->SynchronizationModel = StorSynchronizeFullDuplex;
    Config->ScatterGather = TRUE;

    RtlZeroMemory(a, sizeof(*a));
    KeInitializeSpinLock(&a->Lock);
    InitializeListHead(&a->Queue);
    KeInitializeSemaphore(&a->Work, 0, MAXLONG);
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, Worker, a))) {
        return SP_RETURN_ERROR;
    }
    if (!NT_SUCCESS(ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&a->Thread, NULL))) {
        a->Stop = TRUE;
        ZwWaitForSingleObject(h, FALSE, NULL);
        ZwClose(h);
        return SP_RETURN_ERROR;
    }
    ZwClose(h);
    return SP_RETURN_FOUND;
}

static BOOLEAN Initialize(PVOID Ext) { UNREFERENCED_PARAMETER(Ext); return TRUE; }

static BOOLEAN ResetBus(PVOID Ext, ULONG PathId)
{
    UNREFERENCED_PARAMETER(Ext);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;                            /* every request ends by itself within seconds */
}

static BOOLEAN StartIo(PVOID Ext, PSCSI_REQUEST_BLOCK Srb)
{
    ADAPTER *a = (ADAPTER *)Ext;
    SRB_EXT *x;

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        if (Srb->PathId != 0 || Srb->TargetId != 0 || Srb->Lun != 0) {
            Srb->SrbStatus = SRB_STATUS_NO_DEVICE;
            break;
        }
        x = (SRB_EXT *)Srb->SrbExtension;
        x->Srb = Srb;
        ExInterlockedInsertTailList(&a->Queue, &x->Entry, &a->Lock);
        KeReleaseSemaphore(&a->Work, IO_NO_INCREMENT, 1, FALSE);
        return TRUE;
    case SRB_FUNCTION_SHUTDOWN:
        InterlockedExchange(&g_SdQuiet, 1); /* the file systems go down: no log file from here on */
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    case SRB_FUNCTION_PNP: {
        /* removable: the "internal disks stay offline" policy that protects the phone's storage must not catch cards */
        PSCSI_PNP_REQUEST_BLOCK p = (PSCSI_PNP_REQUEST_BLOCK)Srb;
        if (p->PnPAction == StorQueryCapabilities && (p->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0 && p->DataBuffer != NULL &&
            p->DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES)) {
            PSTOR_DEVICE_CAPABILITIES c = (PSTOR_DEVICE_CAPABILITIES)p->DataBuffer;
            c->Removable = 1;
            c->SurpriseRemovalOK = 1;
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    }
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_POWER:
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }
    StorPortNotification(RequestComplete, Ext, Srb);
    return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS AdapterControl(PVOID Ext, SCSI_ADAPTER_CONTROL_TYPE Type, PVOID Parameters)
{
    UNREFERENCED_PARAMETER(Ext);
    switch (Type) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST l = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        ULONG i;
        for (i = 0; i < l->MaxControlType; i++) {
            l->SupportedTypeList[i] = i == ScsiQuerySupportedControlTypes || i == ScsiStopAdapter || i == ScsiRestartAdapter;
        }
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:                   /* power down or removal */
        InterlockedExchange(&g_SdQuiet, 1);
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter:
        InterlockedExchange(&g_SdQuiet, 0);
        return ScsiAdapterControlSuccess;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

static VOID FreeAdapter(PVOID Ext)
{
    ADAPTER *a = (ADAPTER *)Ext;

    if (a->Thread != NULL) {
        a->Stop = TRUE;
        KeReleaseSemaphore(&a->Work, IO_NO_INCREMENT, 1, FALSE);
        KeWaitForSingleObject(a->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->Thread);
        a->Thread = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    VIRTUAL_HW_INITIALIZATION_DATA d;

    RtlZeroMemory(&d, sizeof(d));
    d.HwInitializationDataSize = sizeof(d);
    d.AdapterInterfaceType = Internal;
    d.HwInitialize = Initialize;
    d.HwStartIo = StartIo;
    d.HwFindAdapter = FindAdapter;
    d.HwResetBus = ResetBus;
    d.HwAdapterControl = AdapterControl;
    d.HwFreeAdapterResources = FreeAdapter;
    d.DeviceExtensionSize = sizeof(ADAPTER);
    d.SrbExtensionSize = sizeof(SRB_EXT);
    d.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    d.TaggedQueuing = TRUE;
    d.AutoRequestSense = TRUE;
    d.MultipleRequestPerLu = TRUE;
    d.ReceiveEvent = TRUE;
    return StorPortInitialize(DriverObject, RegistryPath, (PHW_INITIALIZATION_DATA)&d, NULL);
}
