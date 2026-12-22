/*
 * SpesAudio: boots the ADSP (LPASS) of Redmi Note 11 through TrustZone PAS and talks to it
 * over SMP2P + GLINK (QRTR with pd-mapper, GPR for AudioReach). Step 1 of sound (docs/P9_audio.md).
 * Root-enumerated KMDF driver, one polling system thread (see Audio.h).
 *
 * Safety: the thread only boots the ADSP when C:\spes\audio.arm exists and deletes it first,
 * so a crash cannot repeat on every boot.
 */
#include <ntddk.h>
#include <wdf.h>
#include "Audio.h"

#define SPES_AUDIO_VERSION "v0.15 (spes: APR + QRTR + FastRPC)"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD SpesEvtDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD SpesEvtDriverUnload;
static EVT_WDF_DEVICE_D0_ENTRY SpesEvtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT SpesEvtD0Exit;
static EVT_WDF_DEVICE_RELEASE_HARDWARE SpesEvtReleaseHardware;
static VOID OnSystemShutdown(VOID);
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL SpesEvtIoctl;


#include "../spes_shutdown.h"

static PKTHREAD g_Thread;
static BOOLEAN  g_Started;

static VOID AudioThread(PVOID Context)
{
    EFI_STATUS s;

    UNREFERENCED_PARAMETER(Context);
    /* TZ resumes (INTERRUPTED -> x0 = 1) and the polling loop stay on one core; core 0 is
       SpesWifi's modem thread */
    KeSetSystemAffinityThreadEx((KAFFINITY)2);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    AmpBusInit();
    if (SpesRegConsumeDword(AUDIO_PARAMS, L"AmpProbe")) {
        AmpProbe();
        LogSetLazy(FALSE);
    }
    if (SpesRegGetDword(AUDIO_PARAMS, L"AutoBoot", 1) == 0) {
        LogPrint("AutoBoot=0: ADSP not started\r\n");
        PsTerminateSystemThread(STATUS_SUCCESS);
    }
    LogPrint("booting the ADSP\r\n");
    ExSetTimerResolution(10000, TRUE);                 /* 1 ms sleeps in the polling loop */
    s = AdspBoot();
    ModemOut("  AdspBoot: %r%a\r\n", s, gModemStop ? " (driver stop)" : "");
    LogSetLazy(FALSE);
    ExSetTimerResolution(0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    LogOpen();
    LogPrint("\r\n==== SpesAudio " SPES_AUDIO_VERSION " ====\r\n");
    LabInit();

    WDF_DRIVER_CONFIG_INIT(&config, SpesEvtDeviceAdd);
    config.EvtDriverUnload = SpesEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    LogPrint("WdfDriverCreate: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        LogClose();
    }
    return status;
}

static VOID SpesEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    LogPrint("unload\r\n");
    LogClose();
}

static NTSTATUS SpesEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG qcfg;
    DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\SpesAudio");
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = SpesEvtD0Entry;
    pnp.EvtDeviceD0Exit = SpesEvtD0Exit;
    pnp.EvtDeviceReleaseHardware = SpesEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    status = WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
    LogPrint("WdfDeviceCreate: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    LogPrint("shutdown notification: %08x\r\n", SpesShutdownRegister(Driver, OnSystemShutdown));
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    /*
     * Not power managed: SpesSpeaker sends its requests with its hardware lock held. If this device
     * goes to D3 first, a power-managed queue keeps such a request forever and SpesSpeaker's own
     * power-down waits for the lock (0x9F). Requests after the stop fail at once instead.
     */
    qcfg.PowerManaged = WdfFalse;
    qcfg.EvtIoDeviceControl = SpesEvtIoctl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (NT_SUCCESS(status)) {
        status = WdfDeviceCreateSymbolicLink(device, &link);
    }
    LogPrint("lab interface \\\\.\\SpesAudio: %08x\r\n", status);
    return STATUS_SUCCESS;                             /* the ADSP part works without the lab */
}

static VOID SpesEvtIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PVOID buf = NULL;
    size_t len = 0;
    UINT32 info = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Queue);
    if (gModemStop) {                                  /* ADSP stopped: its registers may not answer */
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    /* METHOD_BUFFERED: one system buffer of max(in, out) bytes */
    if (InLen != 0 || OutLen != 0) {
        status = (InLen != 0) ? WdfRequestRetrieveInputBuffer(Request, 1, &buf, &len)
                              : WdfRequestRetrieveOutputBuffer(Request, 1, &buf, &len);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }
    }
    status = LabIoctl(Code, buf, (UINT32)InLen, (UINT32)OutLen, &info);
    WdfRequestCompleteWithInformation(Request, status, info);
}

static NTSTATUS SpesEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    HANDLE h;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    if (g_Started) {                                   /* the ADSP is booted once per driver load */
        return STATUS_SUCCESS;
    }
    g_Started = TRUE;
    gModemStop = FALSE;
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, AudioThread, NULL);
    if (!NT_SUCCESS(status)) {
        LogPrint("PsCreateSystemThread: %08x\r\n", status);
        return STATUS_SUCCESS;
    }
    ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&g_Thread, NULL);
    ZwClose(h);
    return STATUS_SUCCESS;
}

static VOID ThreadStop(VOID)
{
    gModemStop = TRUE;
    if (g_Thread != NULL && SpesWaitThread(g_Thread, 5000)) {
        ObDereferenceObject(g_Thread);
        g_Thread = NULL;
    }
}

/* IRP_MJ_SHUTDOWN: the disk still works, the device power IRPs come later */
static VOID OnSystemShutdown(VOID)
{
    LogPrint("system shutdown: stopping\r\n");
    ThreadStop();
    LogPrint("system shutdown: thread %s\r\n", g_Thread == NULL ? "ended" : "STILL RUNNING after 5 s");
}

static NTSTATUS SpesEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    if (WdfDeviceGetSystemPowerAction(Device) != PowerActionNone) {
        InterlockedExchange(&g_SpesSystemDown, 1);     /* no log here: the file systems are gone */
    } else {
        LogPrint("D0Exit target=%u\r\n", (ULONG)TargetState);
    }
    ThreadStop();
    return STATUS_SUCCESS;
}

static NTSTATUS SpesEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Translated);
    SpesShutdownUnregister();
    return STATUS_SUCCESS;
}
