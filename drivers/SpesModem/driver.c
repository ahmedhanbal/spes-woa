/*
 * SpesModem: boots the modem DSP (MPSS) of Redmi Note 11 through TrustZone PAS and serves
 * what it needs from the apps side (SMP2P, GLINK/QRTR, pd-mapper, tftp, rmtfs, WLFW handshake),
 * so the WCN3990 WLAN firmware comes up. Root-enumerated KMDF driver, one polling system thread.
 * The modem code is ported from uefi/SpesOtgDxe (see compat.h / Modem.h).
 *
 * Safety: the thread only boots the modem when C:\spes\modem.arm exists and deletes it first,
 * so a crash cannot repeat on every boot. install.cmd creates it.
 */
#include <ntddk.h>
#include <wdf.h>
#include "Modem.h"

#define SPES_MODEM_VERSION "v0.15"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD SpesEvtDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD SpesEvtDriverUnload;
static EVT_WDF_DEVICE_D0_ENTRY SpesEvtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT SpesEvtD0Exit;
static EVT_WDF_DEVICE_RELEASE_HARDWARE SpesEvtReleaseHardware;
static VOID OnSystemShutdown(VOID);

#include "../spes_shutdown.h"

static PKTHREAD g_Thread;
static BOOLEAN  g_Started;

static VOID ModemThread(PVOID Context)
{
    EFI_STATUS s;

    UNREFERENCED_PARAMETER(Context);
    /* TZ resumes (INTERRUPTED -> x0 = 1) and the polling loop stay on one core */
    KeSetSystemAffinityThreadEx((KAFFINITY)1);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    if (SpesRegGetDword(MODEM_PARAMS, L"AutoBoot", 0) == 0) {
        LogPrint("AutoBoot=0: standalone modem not started\r\n");
        PsTerminateSystemThread(STATUS_SUCCESS);
    }
    LogPrint("booting the modem\r\n");
    ExSetTimerResolution(10000, TRUE);                 /* 1 ms sleeps in the polling loop */
    s = ModemPasTest();
    ModemOut("  ModemPasTest: %r%a\r\n", s, gModemStop ? " (driver stop)" : "");
    LogSetLazy(FALSE);
    ExSetTimerResolution(0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    LogOpen();
    LogPrint("\r\n==== SpesModem " SPES_MODEM_VERSION " ====\r\n");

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
    if (NT_SUCCESS(status)) {
        LogPrint("shutdown notification: %08x\r\n", SpesShutdownRegister(Driver, OnSystemShutdown));
    }
    return status;
}

static NTSTATUS SpesEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    HANDLE h;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    if (g_Started) {                                   /* the modem is booted once per Windows boot */
        return STATUS_SUCCESS;
    }
    g_Started = TRUE;
    gModemStop = FALSE;
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, ModemThread, NULL);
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
