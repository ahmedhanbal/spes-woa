/*
 * SpesBt - Qualcomm WCN3990 Bluetooth BTHX transport driver for Redmi Note 11 (spes, SM6225).
 * Drives QUP0 SE3 GENI HS-UART (0x04A8C000) directly, initializes WCN3990 + downloads
 * crbtfw*.tlv & crnv*.bin from C:\spes\fw\bt\, and exposes child PDO MS_BTHX_BTHMINI
 * for Windows' inbox Bluetooth stack (bthmini.sys + bthport.sys).
 */
#include "driver.h"
#include "../spes_shutdown.h"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_UNLOAD SpesBtEvtDriverUnload;

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    LogOpen();
    LogPrint("==== SpesBt v0.10 spes (WCN3950/WCN3990 QUP0 SE3 UART + BTHX transport, async RX drain) ====\n");

    WDF_DRIVER_CONFIG_INIT(&config, SpesBtEvtDeviceAdd);
    config.EvtDriverUnload = SpesBtEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    LogPrint("WdfDriverCreate: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        LogClose();
    }
    return status;
}

static VOID SpesBtEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    LogPrint("unload\n");
    LogClose();
}

/* IRP_MJ_SHUTDOWN, before the device power IRPs: from here on HCI commands are answered without the chip */
static VOID OnSystemShutdown(VOID)
{
    LogPrint("system shutdown: HCI commands are answered by the driver from now on\n");
    InterlockedExchange(&g_BtSystemDown, 1);
}

NTSTATUS SpesBtEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BUS_EXTENDER);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = SpesBtEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = SpesBtEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = SpesBtEvtD0Entry;
    pnp.EvtDeviceD0Exit = SpesBtEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    LogPrint("WdfDeviceCreate: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = DeviceGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;

    status = BthxInitQueues(ctx);
    LogPrint("BthxInitQueues: %08x\n", status);
    return status;
}

/* The chip must not be started before its rails are on: SpesRpm votes for them and then sets State\BtRails */
static VOID WaitForRails(VOID)
{
    ULONG ms;

    for (ms = 0; ms < 3000; ms += 50) {
        if (SpesRegGetDword(L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\SpesRpm\\State", L"BtRails", 0) != 0) {
            LogPrint("rails: on after %u ms\n", ms);
            UartSleepMs(50);
            return;
        }
        UartSleepMs(50);
    }
    LogPrint("rails: no vote from SpesRpm in %u ms, starting anyway\n", ms);
}

NTSTATUS SpesBtEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    LogPrint("shutdown notification: %08x\n", SpesShutdownRegister(WdfDeviceGetDriver(Device), OnSystemShutdown));
    WaitForRails();
    status = UartInit(&ctx->Uart);
    LogPrint("UartInit: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        /* Keep FDO started even on failure so log stays readable & devcon update works cleanly */
        return STATUS_SUCCESS;
    }

    status = QcaWcn3990Init(ctx);
    LogPrint("QcaWcn3990Init: %08x (ready=%u baud=%u)\n", status, ctx->BtReady ? 1 : 0, ctx->OperBaud);
    if (!NT_SUCCESS(status)) {
        return STATUS_SUCCESS;
    }

    status = BthxStartRxThread(ctx);
    LogPrint("BthxStartRxThread: %08x\n", status);
    if (!NT_SUCCESS(status)) {
        return STATUS_SUCCESS;
    }

    if (SpesRegGetDword(BT_PARAMS, L"CreatePdo", 1) != 0) {
        status = BthxCreateChildPdo(ctx);
        LogPrint("BthxCreateChildPdo: %08x\n", status);
    } else {
        LogPrint("CreatePdo=0: skipping MS_BTHX_BTHMINI child PDO\n");
    }

    return STATUS_SUCCESS;
}

NTSTATUS SpesBtEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    LogPrint("ReleaseHardware\n");
    SpesShutdownUnregister();
    BthxStopRxThread(ctx);
    UartDeinit(&ctx->Uart);
    BthxFreeQueues(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS SpesBtEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    return STATUS_SUCCESS;
}

NTSTATUS SpesBtEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);
    return STATUS_SUCCESS;
}
