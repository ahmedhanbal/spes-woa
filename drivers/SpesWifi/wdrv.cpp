/*
 * SpesWifi: driver/device setup (WDK wificx sample driver.cpp + device.cpp) and the modem thread
 * (SpesModem driver.c): the WLAN core boots the modem DSP through TrustZone and then runs its
 * polling loop forever on one thread. It boots on every start (Wi-Fi needs it) unless
 * C:\spes\modem.off exists; the boot guard below stops a crashing driver from starting again.
 */
#include "wpch.h"
#include "../spes_shutdown.h"

SPES_WIFI_DEVICE *g_Wifi;
const UCHAR g_WifiMac[6] = { 0x02, 0x53, 0x50, 0x45, 0x53, 0x11 };

extern "C" DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD EvtDriverUnload;
static EVT_WDF_DEVICE_PREPARE_HARDWARE EvtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE EvtReleaseHardware;

static BOOLEAN   g_GuardEnabled;
static WDFDEVICE g_WwanCtrlDev;

/* SpesWwan keeps function pointers into this driver and a handle to the bridge device. It must drop both before the bridge
   is deleted: its handle kept the old image loaded over a driver update, and its next request went to a deleted device. */
static PVOID volatile s_WwanGone;
static volatile LONG  s_WwanClosing;

static VOID EvtWwanIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    UNREFERENCED_PARAMETER(Queue);
    if (Code == IOCTL_SPES_WWAN_ATTACH) {
        SPES_WWAN_ATTACH_IN *inBuf = NULL;
        SPES_WWAN_ATTACH_OUT *outBuf = NULL;
        if (InLen >= sizeof(*inBuf) && OutLen >= sizeof(*outBuf) &&
            NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(*inBuf), (PVOID *)&inBuf, NULL)) &&
            NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(*outBuf), (PVOID *)&outBuf, NULL))) {
            SPES_WWAN_ATTACH_IN in = *inBuf;               /* METHOD_BUFFERED: same memory as outBuf */
            InterlockedExchangePointer(&s_WwanGone, (PVOID)in.HostGoneFn);
            if (InterlockedCompareExchange(&s_WwanClosing, 0, 0) != 0) {
                InterlockedExchangePointer(&s_WwanGone, NULL);
                status = STATUS_DELETE_PENDING;
            } else {
                WwanSetClient(in.RxFn, in.RxCtx);
                outBuf->TxFn     = WwanTxQueue;
                outBuf->GetCfgFn = WwanGetConfig;
                info   = sizeof(*outBuf);
                status = STATUS_SUCCESS;
            }
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (Code == IOCTL_SPES_WWAN_DETACH) {
        InterlockedExchangePointer(&s_WwanGone, NULL);
        WwanSetClient(NULL, NULL);
        status = STATUS_SUCCESS;
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}

static VOID WwanCtrlCreate(WDFDRIVER Driver)
{
    PWDFDEVICE_INIT init;
    UNICODE_STRING devName;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE dev = NULL;
    NTSTATUS status;

    if (g_WwanCtrlDev != NULL) {
        return;
    }
    InterlockedExchange(&s_WwanClosing, 0);
    init = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL);
    if (init == NULL) {
        WLOG("WwanCtrlCreate: alloc failed\r\n");
        return;
    }
    RtlInitUnicodeString(&devName, SPES_WWAN_DEV_NAME);
    status = WdfDeviceInitAssignName(init, &devName);
    if (NT_SUCCESS(status)) {
        status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &dev);
    }
    if (!NT_SUCCESS(status)) {
        if (init != NULL) {
            WdfDeviceInitFree(init);
        }
        WLOG("WwanCtrlCreate: WdfDeviceCreate %08x\r\n", status);
        return;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = EvtWwanIoctl;
    status = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(dev);
        WLOG("WwanCtrlCreate: WdfIoQueueCreate %08x\r\n", status);
        return;
    }
    WdfControlFinishInitializing(dev);
    g_WwanCtrlDev = dev;
    WLOG("WwanCtrlCreate: \\Device\\SpesWwan ready\r\n");
}

/*
 * Optional boot guard (registry BootGuard=1, default 0): sets GuardActive=1 at DeviceAdd
 * and clears it after 20 s or on ReleaseHardware so a crashing experimental build does not loop.
 */
static BOOLEAN GuardEnter(VOID)
{
    g_GuardEnabled = SpesRegGetDword(WIFI_PARAMS, L"BootGuard", 0) != 0;
    if (!g_GuardEnabled) {
        return TRUE;
    }
    if (SpesRegGetDword(WIFI_PARAMS, L"GuardActive", 0) != 0) {
        return FALSE;
    }
    SpesRegSetDword(WIFI_PARAMS, L"GuardActive", 1);
    return TRUE;
}

static VOID GuardLeave(VOID)
{
    if (g_GuardEnabled) {
        SpesRegDeleteValue(WIFI_PARAMS, L"GuardActive");
    }
}

static VOID EvtGuardTimer(WDFTIMER Timer)
{
    UNREFERENCED_PARAMETER(Timer);
    GuardLeave();
    WLOG("boot guard: 20 s up, GuardActive cleared\r\n");
}

static VOID GuardTimerStart(WDFDEVICE Device)
{
    WDF_TIMER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFTIMER timer;

    if (!g_GuardEnabled) {
        return;
    }
    WDF_TIMER_CONFIG_INIT(&config, EvtGuardTimer);
    config.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    if (NT_SUCCESS(WdfTimerCreate(&config, &attrs, &timer))) {
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(20000));
    }
}

static VOID ModemThread(PVOID Context)
{
    LONG_PTR s;

    UNREFERENCED_PARAMETER(Context);
    KeSetSystemAffinityThreadEx((KAFFINITY)1);         /* TZ resumes + polling stay on one core */
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    if (SpesRegGetDword(WIFI_PARAMS, L"ModemEnable", 1) == 0) {
        WLOG("ModemEnable=0: modem not started\r\n");
        WifiModemGone();
        WifiScanAbort();
        PsTerminateSystemThread(STATUS_SUCCESS);
    }
    WLOG("booting the modem\r\n");
    ExSetTimerResolution(10000, TRUE);
    s = ModemPasTest();                                /* returns only on gModemStop or a failure */
    WLOG("ModemPasTest returned %llx%s\r\n", (ULONGLONG)s, gModemStop ? " (driver stop)" : "");
    LogSetLazy(FALSE);
    WifiModemGone();                                   /* or WiFiCx waits for the tasks: 0x9F at shutdown */
    WifiScanAbort();
    ExSetTimerResolution(0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    LogOpen();
    WwanBridgeInit();
    WLOG("\r\n==== SpesWifi " SPES_WIFI_VERSION " ====\r\n");
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    config.EvtDriverUnload = EvtDriverUnload;
    config.DriverPoolTag = SPES_WIFI_TAG;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    WLOG("WdfDriverCreate: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        LogClose();
    }
    return status;
}

static VOID EvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    WLOG("unload\r\n");
    LogClose();
}

static VOID ModemThreadStop(SPES_WIFI_DEVICE *Dev)
{
    if (Dev->ModemThread == NULL) {
        return;
    }
    gModemStop = TRUE;
    if (SpesWaitThread(Dev->ModemThread, 5000)) {
        ObDereferenceObject(Dev->ModemThread);
        Dev->ModemThread = NULL;
    }
}

/* IRP_MJ_SHUTDOWN: end the polling loop and every open WDI task before the power IRPs */
static VOID OnSystemShutdown(VOID)
{
    WLOG("system shutdown: stopping\r\n");
    if (g_Wifi != NULL) {
        ModemThreadStop(g_Wifi);
        WLOG("system shutdown: modem thread %s\r\n", g_Wifi->ModemThread == NULL ? "ended" : "STILL RUNNING after 5 s");
        WifiModemGone();
        WifiScanAbort();
    }
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WIFI_DEVICE_CONFIG wifiConfig;
    WDFDEVICE device;
    NTSTATUS status;

    if (!GuardEnter()) {
        WLOG("boot guard: BootGuard=1 and GuardActive=1 -> not starting\r\n");
        return STATUS_UNSUCCESSFUL;
    }
    status = NetDeviceInitConfig(DeviceInit);          /* data path: NetAdapterCx */
    WLOG("NetDeviceInitConfig: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WifiDeviceInitConfig(DeviceInit);         /* control path: WiFiCx */
    WLOG("WifiDeviceInitConfig: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, SPES_WIFI_DEVICE);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    WLOG("WdfDeviceCreate: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WIFI_DEVICE_CONFIG_INIT(&wifiConfig, WDI_VERSION_LATEST, EvtWifiSendCommand, EvtWifiCreateAdapter,
                            EvtWifiCreateWifiDirectDevice);
    status = WifiDeviceInitialize(device, &wifiConfig);
    WLOG("WifiDeviceInitialize: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    g_Wifi = WifiDev(device);
    g_Wifi->WdfTriageInfoPtr = WdfGetTriageInfo();
    g_Wifi->Device = device;
    g_Wifi->Tlv.AllocationContext = 0;
    g_Wifi->Tlv.PeerVersion = WifiDeviceGetOsWdiVersion(device);
    WLOG("OS WDI version %08x (driver %08x)\r\n", g_Wifi->Tlv.PeerVersion, (ULONG)WDI_VERSION_LATEST);
    WwanCtrlCreate(Driver);
    WLOG("shutdown notification: %08x\r\n", SpesShutdownRegister(Driver, OnSystemShutdown));
    return STATUS_SUCCESS;
}

/* WiFiCx creates the station adapter (EvtWifiCreateAdapter) after this succeeds, so the Wi-Fi
   capabilities must be set here. They are static (WCN3950: 1x1, 2.4 + 5 GHz); the firmware boots
   in the background and scans wait for it (WlanOnReady). */
static NTSTATUS EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    HANDLE h;
    NTSTATUS status;
    SPES_WIFI_DEVICE *dev = WifiDev(Device);

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    status = WifiSetCapabilities(Device);
    WLOG("WifiSetCapabilities: %08x\r\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WifiConnInit(Device);
    if (!NT_SUCCESS(status)) {
        WLOG("WifiConnInit: %08x\r\n", status);
        return status;
    }
    GuardTimerStart(Device);
    if (dev->ModemThread == NULL) {
        gModemStop = FALSE;
        status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, ModemThread, NULL);
        if (NT_SUCCESS(status)) {
            ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&dev->ModemThread,
                                      NULL);
            ZwClose(h);
        } else {
            WLOG("PsCreateSystemThread: %08x\r\n", status);
        }
    }
    return STATUS_SUCCESS;
}

/* Device removal: stop the polling loop (the modem itself keeps running; reboot to retry). */
static NTSTATUS EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    SPES_WIFI_DEVICE *dev = WifiDev(Device);

    UNREFERENCED_PARAMETER(Translated);
    WLOG("ReleaseHardware\r\n");
    SpesShutdownUnregister();
    InterlockedExchange(&s_WwanClosing, 1);
    {
        PFN_SPES_WWAN_GONE gone = (PFN_SPES_WWAN_GONE)InterlockedExchangePointer(&s_WwanGone, NULL);
        if (gone != NULL) {
            gone();                                        /* returns when SpesWwan uses nothing of ours any more */
            WLOG("mobile data bridge released\r\n");
        }
    }
    WwanSetClient(NULL, NULL);
    if (g_WwanCtrlDev != NULL) {
        WdfObjectDelete(g_WwanCtrlDev);
        g_WwanCtrlDev = NULL;
    }
    GuardLeave();
    ModemThreadStop(dev);
    return STATUS_SUCCESS;
}
