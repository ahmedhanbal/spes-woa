/*
 * SpesSpeaker driver / device: KMDF + ACX 1.0 (Acx01000.sys is in-box on 22621). Root-enumerated
 * (Root\SpesSpeaker), static circuits "Speaker0" and "Microphone0" (as the INF interface references).
 */
#include "tspk.h"
#include "ta.h"
#include "../spes_shutdown.h"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD SpkEvtDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD SpkEvtDriverUnload;
static EVT_WDF_DEVICE_PREPARE_HARDWARE SpkEvtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE SpkEvtReleaseHardware;

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ACX_DRIVER_CONFIG acxCfg;
    WDFDRIVER driver;
    NTSTATUS status;

    LogOpen();
    HwInit();
    LogPrint("\r\n==== SpesSpeaker " TSPK_VERSION " ====\r\n");
    WDF_DRIVER_CONFIG_INIT(&cfg, SpkEvtDeviceAdd);
    cfg.EvtDriverUnload = SpkEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, &driver);
    if (!NT_SUCCESS(status)) {
        LogPrint("WdfDriverCreate: %08x\r\n", status);
        LogClose();
        return status;
    }
    ACX_DRIVER_CONFIG_INIT(&acxCfg);
    status = AcxDriverInitialize(driver, &acxCfg);
    LogPrint("AcxDriverInitialize: %08x\r\n", status);
    return status;
}

static VOID SpkEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    LogPrint("unload\r\n");
    LogClose();
}

/* IRP_MJ_SHUTDOWN: before the power IRPs, so no request to SpesAudio is open when it goes to D3 */
static VOID OnSystemShutdown(VOID)
{
    LogPrint("system shutdown: stopping\r\n");
    TaDown();
    HwJackStop();
    LogPrint("system shutdown: done\r\n");
}

static NTSTATUS SpkEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    ACX_DEVICEINIT_CONFIG initCfg;
    ACX_DEVICE_CONFIG devCfg;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_DEVICE_PNP_CAPABILITIES caps;
    WDFDEVICE device;
    SPK_DEVICE_CONTEXT *ctx;
    NTSTATUS status;

    ACX_DEVICEINIT_CONFIG_INIT(&initCfg);
    status = AcxDeviceInitInitialize(DeviceInit, &initCfg);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxDeviceInitInitialize: %08x\r\n", status);
        return status;
    }
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = SpkEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = SpkEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPK_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) {
        LogPrint("WdfDeviceCreate: %08x\r\n", status);
        return status;
    }
    ctx = SpkGetDevice(device);
    ctx->VolumeLevel = SPK_VOL_DEF;
    ctx->Mute = 0;
    ctx->HphLevel = HPH_VOL_DEF;
    ctx->HphMute = 0;
    ctx->HphConnected = FALSE;
    ctx->HphCircuit = NULL;
    ctx->HphJack = NULL;
    ctx->MicLevel = MIC_VOL_DEF;
    ctx->MicMute = 0;
    ctx->MicCircuit = NULL;
    ctx->HsMicLevel = MIC_VOL_DEF;
    ctx->HsMicMute = 0;
    ctx->HsMicCircuit = NULL;
    ctx->HsMicJack = NULL;
    HwSetVolume(device, FALSE, ctx->VolumeLevel, FALSE);
    HwSetVolume(device, TRUE, ctx->HphLevel, FALSE);
    HwMicSetVolume(FALSE, ctx->MicLevel, FALSE);
    HwMicSetVolume(TRUE, ctx->HsMicLevel, FALSE);

    ACX_DEVICE_CONFIG_INIT(&devCfg);
    status = AcxDeviceInitialize(device, &devCfg);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxDeviceInitialize: %08x\r\n", status);
        return status;
    }
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&caps);
    caps.SurpriseRemovalOK = WdfTrue;
    WdfDeviceSetPnpCapabilities(device, &caps);

    status = SpkCreateRenderCircuit(device, FALSE, &ctx->Circuit, NULL);
    LogPrint("render circuit speaker: %08x\r\n", status);
    if (NT_SUCCESS(status)) {
        LogPrint("render circuit headphone: %08x\r\n", SpkCreateRenderCircuit(device, TRUE, &ctx->HphCircuit, &ctx->HphJack));
        LogPrint("capture circuit mic: %08x\r\n", MicCreateCircuit(device, FALSE, &ctx->MicCircuit, NULL));
        LogPrint("capture circuit headset mic: %08x\r\n", MicCreateCircuit(device, TRUE, &ctx->HsMicCircuit, &ctx->HsMicJack));
        LogPrint("shutdown notification: %08x\r\n", SpesShutdownRegister(Driver, OnSystemShutdown));
    }
    return status;
}

static NTSTATUS SpkEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    status = AcxDeviceAddCircuit(Device, ctx->Circuit);
    LogPrint("AcxDeviceAddCircuit speaker: %08x\r\n", status);
    if (NT_SUCCESS(status) && ctx->HphCircuit != NULL) {
        NTSTATUS hph = AcxDeviceAddCircuit(Device, ctx->HphCircuit);
        LogPrint("AcxDeviceAddCircuit headphone: %08x\r\n", hph);
        if (!NT_SUCCESS(hph)) {
            ctx->HphCircuit = NULL;
            ctx->HphJack = NULL;
        }
    }
    if (NT_SUCCESS(status) && ctx->MicCircuit != NULL) {
        NTSTATUS mic = AcxDeviceAddCircuit(Device, ctx->MicCircuit);
        LogPrint("AcxDeviceAddCircuit microphone: %08x\r\n", mic);
        if (!NT_SUCCESS(mic)) {
            ctx->MicCircuit = NULL;
        }
    }
    if (NT_SUCCESS(status) && ctx->HsMicCircuit != NULL) {
        NTSTATUS hsm = AcxDeviceAddCircuit(Device, ctx->HsMicCircuit);
        LogPrint("AcxDeviceAddCircuit headset mic: %08x\r\n", hsm);
        if (!NT_SUCCESS(hsm)) {
            ctx->HsMicCircuit = NULL;
            ctx->HsMicJack = NULL;
        }
    }
    if (NT_SUCCESS(status)) {
        HwJackStart(Device);
    }
    return status;
}

static NTSTATUS SpkEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(Device);

    UNREFERENCED_PARAMETER(Translated);
    SpesShutdownUnregister();
    HwJackStop();
    if (ctx->HsMicCircuit != NULL) {
        (VOID)AcxDeviceRemoveCircuit(Device, ctx->HsMicCircuit);
    }
    if (ctx->MicCircuit != NULL) {
        (VOID)AcxDeviceRemoveCircuit(Device, ctx->MicCircuit);
    }
    if (ctx->HphCircuit != NULL) {
        (VOID)AcxDeviceRemoveCircuit(Device, ctx->HphCircuit);
    }
    if (ctx->Circuit != NULL) {
        (VOID)AcxDeviceRemoveCircuit(Device, ctx->Circuit);
    }
    LogPrint("release hardware\r\n");
    return STATUS_SUCCESS;
}
