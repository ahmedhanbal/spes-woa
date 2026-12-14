/*
 * Render circuit "Speaker0": host pin (sink, KSCATEGORY_AUDIO) -> volume -> mute -> bridge pin
 * (KSNODETYPE_SPEAKER, integrated jack). Formats: 48 kHz 16-bit stereo (the DSP takes 2 channels on
 * RX_CODEC_DMA_RX_1; RX2 = left feeds the mono speaker) and 48 kHz 16-bit mono.
 * Modeled on Windows-driver-samples audio/Acx/Samples/Common/RenderCircuit.cpp, rewritten in C.
 */
#include <initguid.h>
#include "tspk.h"

/* {5C8F2B61-3D0E-4F7A-9E51-6225A0D1C4B7} */
DEFINE_GUID(TSPK_COMPONENT_GUID, 0x5c8f2b61, 0x3d0e, 0x4f7a, 0x9e, 0x51, 0x62, 0x25, 0xa0, 0xd1, 0xc4, 0xb7);
/* {5C8F2B61-3D0E-4F7A-9E51-6225A0D1C4B9} */
DEFINE_GUID(THPH_COMPONENT_GUID, 0x5c8f2b61, 0x3d0e, 0x4f7a, 0x9e, 0x51, 0x62, 0x25, 0xa0, 0xd1, 0xc4, 0xb9);
DECLARE_CONST_UNICODE_STRING(SpkCircuitName, L"Speaker0");
DECLARE_CONST_UNICODE_STRING(HphCircuitName, L"Headphone0");

enum { PinHost = 0, PinBridge, PinCount };
enum { ElemVolume = 0, ElemMute, ElemCount };

typedef struct { WDFDEVICE Device; BOOLEAN Headphones; } SPK_ELEM_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SPK_ELEM_CONTEXT, SpkGetElem)

static KSDATAFORMAT_WAVEFORMATEXTENSIBLE g_Fmt48c2 = {
    { sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE), 0, 0, 0,
      STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO), STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
      STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) },
    { { WAVE_FORMAT_EXTENSIBLE, 2, 48000, 192000, 4, 16, sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) },
      { 16 }, KSAUDIO_SPEAKER_STEREO, STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM) }
};

static KSDATAFORMAT_WAVEFORMATEXTENSIBLE g_Fmt48c1 = {
    { sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE), 0, 0, 0,
      STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO), STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
      STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) },
    { { WAVE_FORMAT_EXTENSIBLE, 1, 48000, 96000, 2, 16, sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) },
      { 16 }, KSAUDIO_SPEAKER_MONO, STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM) }
};

/* ---------------- volume / mute ---------------- */

static EVT_ACX_RAMPED_VOLUME_ASSIGN_LEVEL SpkVolumeAssign;
static NTSTATUS SpkVolumeAssign(ACXVOLUME Volume, ULONG Channel, LONG VolumeLevel,
                                ACX_VOLUME_CURVE_TYPE CurveType, ULONGLONG CurveDuration)
{
    SPK_ELEM_CONTEXT *ec = SpkGetElem(Volume);
    WDFDEVICE dev = ec->Device;
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(dev);
    LONG clamped = max(SPK_VOL_MIN, min(SPK_VOL_MAX, VolumeLevel));

    UNREFERENCED_PARAMETER(Channel);
    UNREFERENCED_PARAMETER(CurveType);
    UNREFERENCED_PARAMETER(CurveDuration);
    if (ec->Headphones) {
        ctx->HphLevel = clamped;
        HwSetVolume(dev, TRUE, ctx->HphLevel, ctx->HphMute != 0);
    } else {
        ctx->VolumeLevel = clamped;
        HwSetVolume(dev, FALSE, ctx->VolumeLevel, ctx->Mute != 0);
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_VOLUME_RETRIEVE_LEVEL SpkVolumeRetrieve;
static NTSTATUS SpkVolumeRetrieve(ACXVOLUME Volume, ULONG Channel, LONG *VolumeLevel)
{
    SPK_ELEM_CONTEXT *ec = SpkGetElem(Volume);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);

    UNREFERENCED_PARAMETER(Channel);
    *VolumeLevel = ec->Headphones ? ctx->HphLevel : ctx->VolumeLevel;
    return STATUS_SUCCESS;
}

static EVT_ACX_MUTE_ASSIGN_STATE SpkMuteAssign;
static NTSTATUS SpkMuteAssign(ACXMUTE Mute, ULONG Channel, ULONG State)
{
    SPK_ELEM_CONTEXT *ec = SpkGetElem(Mute);
    WDFDEVICE dev = ec->Device;
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(dev);

    UNREFERENCED_PARAMETER(Channel);
    if (ec->Headphones) {
        ctx->HphMute = State;
        HwSetVolume(dev, TRUE, ctx->HphLevel, ctx->HphMute != 0);
    } else {
        ctx->Mute = State;
        HwSetVolume(dev, FALSE, ctx->VolumeLevel, ctx->Mute != 0);
    }
    return STATUS_SUCCESS;
}

static EVT_ACX_MUTE_RETRIEVE_STATE SpkMuteRetrieve;
static NTSTATUS SpkMuteRetrieve(ACXMUTE Mute, ULONG Channel, ULONG *State)
{
    SPK_ELEM_CONTEXT *ec = SpkGetElem(Mute);
    SPK_DEVICE_CONTEXT *ctx = SpkGetDevice(ec->Device);

    UNREFERENCED_PARAMETER(Channel);
    *State = ec->Headphones ? ctx->HphMute : ctx->Mute;
    return STATUS_SUCCESS;
}

static EVT_ACX_JACK_RETRIEVE_PRESENCE_STATE HphJackPresence;
static NTSTATUS HphJackPresence(ACXJACK Jack, PBOOLEAN IsConnected)
{
    SPK_ELEM_CONTEXT *ec = SpkGetElem(Jack);

    *IsConnected = SpkGetDevice(ec->Device)->HphConnected;
    return STATUS_SUCCESS;
}

/* ---------------- circuit callbacks ---------------- */

static EVT_ACX_CIRCUIT_CREATE_STREAM SpkEvtCreateStream;
static NTSTATUS SpkEvtCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit, ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                   ACXDATAFORMAT StreamFormat, const GUID *SignalProcessingMode,
                                   ACXOBJECTBAG VarArguments)
{
    BOOLEAN hph = (Circuit == SpkGetDevice(Device)->HphCircuit);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(VarArguments);
    LogPrint("circuit create stream %s (mode %08x)\r\n", hph ? "headphones" : "speaker",
             SignalProcessingMode ? SignalProcessingMode->Data1 : 0);
    status = SpkCreateStream(Device, Circuit, Pin, StreamInit, StreamFormat, hph);
    LogPrint("create stream %s: %08x\r\n", hph ? "headphones" : "speaker", status);
    return status;
}

static EVT_ACX_PIN_SET_DATAFORMAT SpkEvtPinSetFormat;
static NTSTATUS SpkEvtPinSetFormat(ACXPIN Pin, ACXDATAFORMAT DataFormat)
{
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(DataFormat);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS AddFormat(WDFDEVICE Device, ACXCIRCUIT Circuit, ACXDATAFORMATLIST List,
                          KSDATAFORMAT_WAVEFORMATEXTENSIBLE *Wave, ACXDATAFORMAT *Out)
{
    ACX_DATAFORMAT_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attr;
    ACXDATAFORMAT fmt;
    NTSTATUS status;

    ACX_DATAFORMAT_CONFIG_INIT_KS(&cfg, Wave);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Circuit;
    status = AcxDataFormatCreate(Device, &attr, &cfg, &fmt);
    if (NT_SUCCESS(status)) {
        status = AcxDataFormatListAddDataFormat(List, fmt);
    }
    if (NT_SUCCESS(status) && Out != NULL) {
        *Out = fmt;
    }
    return status;
}

NTSTATUS SpkCreateRenderCircuit(WDFDEVICE Device, BOOLEAN Headphones, ACXCIRCUIT *Circuit, ACXJACK *Jack)
{
    PACXCIRCUIT_INIT init;
    ACXCIRCUIT circuit = NULL;
    WDF_OBJECT_ATTRIBUTES attr;
    ACXELEMENT elements[ElemCount];
    ACXPIN pins[PinCount];
    ACX_VOLUME_CALLBACKS volCb;
    ACX_VOLUME_CONFIG volCfg;
    ACX_MUTE_CALLBACKS muteCb;
    ACX_MUTE_CONFIG muteCfg;
    ACX_PIN_CALLBACKS pinCb;
    ACX_PIN_CONFIG pinCfg;
    ACX_JACK_CALLBACKS jackCb;
    ACX_JACK_CONFIG jackCfg;
    ACXJACK jack = NULL;
    ACXDATAFORMATLIST list;
    NTSTATUS status;

    *Circuit = NULL;
    if (Jack != NULL) {
        *Jack = NULL;
    }
    init = AcxCircuitInitAllocate(Device);
    if (init == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    AcxCircuitInitSetComponentId(init, Headphones ? &THPH_COMPONENT_GUID : &TSPK_COMPONENT_GUID);
    (VOID)AcxCircuitInitAssignName(init, Headphones ? &HphCircuitName : &SpkCircuitName);
    AcxCircuitInitSetCircuitType(init, AcxCircuitTypeRender);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(init, SpkEvtCreateStream);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    status = AcxCircuitCreate(Device, &attr, &init, &circuit);
    if (!NT_SUCCESS(status)) {
        AcxCircuitInitFree(init);
        LogPrint("AcxCircuitCreate: %08x\r\n", status);
        return status;
    }

    /* elements */
    ACX_VOLUME_CALLBACKS_INIT(&volCb);
    volCb.EvtAcxRampedVolumeAssignLevel = SpkVolumeAssign;
    volCb.EvtAcxVolumeRetrieveLevel = SpkVolumeRetrieve;
    ACX_VOLUME_CONFIG_INIT(&volCfg);
    volCfg.ChannelsCount = 2;
    volCfg.Minimum = SPK_VOL_MIN;
    volCfg.Maximum = SPK_VOL_MAX;
    volCfg.SteppingDelta = SPK_VOL_STEP;
    volCfg.Name = &KSAUDFNAME_VOLUME_CONTROL;
    volCfg.Callbacks = &volCb;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPK_ELEM_CONTEXT);
    attr.ParentObject = circuit;
    status = AcxVolumeCreate(circuit, &attr, &volCfg, (ACXVOLUME *)&elements[ElemVolume]);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxVolumeCreate: %08x\r\n", status);
        return status;
    }
    SpkGetElem(elements[ElemVolume])->Device = Device;
    SpkGetElem(elements[ElemVolume])->Headphones = Headphones;
    ACX_MUTE_CALLBACKS_INIT(&muteCb);
    muteCb.EvtAcxMuteAssignState = SpkMuteAssign;
    muteCb.EvtAcxMuteRetrieveState = SpkMuteRetrieve;
    ACX_MUTE_CONFIG_INIT(&muteCfg);
    muteCfg.ChannelsCount = 2;
    muteCfg.Name = &KSAUDFNAME_WAVE_MUTE;
    muteCfg.Callbacks = &muteCb;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPK_ELEM_CONTEXT);
    attr.ParentObject = circuit;
    status = AcxMuteCreate(circuit, &attr, &muteCfg, (ACXMUTE *)&elements[ElemMute]);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxMuteCreate: %08x\r\n", status);
        return status;
    }
    SpkGetElem(elements[ElemMute])->Device = Device;
    SpkGetElem(elements[ElemMute])->Headphones = Headphones;
    status = AcxCircuitAddElements(circuit, elements, ElemCount);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* pins */
    ACX_PIN_CALLBACKS_INIT(&pinCb);
    pinCb.EvtAcxPinSetDataFormat = SpkEvtPinSetFormat;
    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSink;
    pinCfg.Communication = AcxPinCommunicationSink;
    pinCfg.Category = &KSCATEGORY_AUDIO;
    pinCfg.PinCallbacks = &pinCb;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attr, &pinCfg, &pins[PinHost]);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxPinCreate host: %08x\r\n", status);
        return status;
    }
    ACX_PIN_CONFIG_INIT(&pinCfg);
    pinCfg.Type = AcxPinTypeSource;
    pinCfg.Communication = AcxPinCommunicationNone;
    pinCfg.Category = Headphones ? &KSNODETYPE_HEADPHONES : &KSNODETYPE_SPEAKER;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attr, &pinCfg, &pins[PinBridge]);
    if (!NT_SUCCESS(status)) {
        LogPrint("AcxPinCreate bridge: %08x\r\n", status);
        return status;
    }

    ACX_JACK_CONFIG_INIT(&jackCfg);
    jackCfg.Description.ChannelMapping = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    jackCfg.Description.Color = 0;          /* RGB(0, 0, 0) */
    if (Headphones) {
        ACX_JACK_CALLBACKS_INIT(&jackCb);
        jackCb.EvtAcxJackRetrievePresenceState = HphJackPresence;
        jackCfg.Flags = AcxJackConfigJackDetection;
        jackCfg.Callbacks = &jackCb;
        jackCfg.Description.ConnectionType = AcxConnType3Point5mm;
        jackCfg.Description.GeoLocation = AcxGeoLocTop;
        jackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jackCfg.Description.PortConnection = AcxPortConnJack;
    } else {
        jackCfg.Description.ConnectionType = AcxConnTypeAtapiInternal;
        jackCfg.Description.GeoLocation = AcxGeoLocFront;
        jackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
        jackCfg.Description.PortConnection = AcxPortConnIntegratedDevice;
    }
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, SPK_ELEM_CONTEXT);
    attr.ParentObject = pins[PinBridge];
    status = AcxJackCreate(pins[PinBridge], &attr, &jackCfg, &jack);
    if (NT_SUCCESS(status)) {
        SpkGetElem(jack)->Device = Device;
        SpkGetElem(jack)->Headphones = Headphones;
        status = AcxPinAddJacks(pins[PinBridge], &jack, 1);
    }
    if (!NT_SUCCESS(status)) {
        LogPrint("jack: %08x\r\n", status);
        return status;
    }

    list = AcxPinGetRawDataFormatList(pins[PinHost]);
    if (list == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    {
        ACXDATAFORMAT def = NULL;
        status = AddFormat(Device, circuit, list, &g_Fmt48c2, &def);
        if (NT_SUCCESS(status)) {
            status = AddFormat(Device, circuit, list, &g_Fmt48c1, NULL);
        }
        /* v0.4: without a default format the endpoint builder computes no device format and the endpoint
           is unusable (GetMixFormat / endpoint volume 0x80070032) */
        if (NT_SUCCESS(status)) {
            status = AcxDataFormatListAssignDefaultDataFormat(list, def);
            LogPrint("default format 48k/16/2: %08x\r\n", status);
        }
    }
    if (NT_SUCCESS(status)) {
        status = AcxCircuitAddPins(circuit, pins, PinCount);
    }
    if (NT_SUCCESS(status)) {
        *Circuit = circuit;
        if (Jack != NULL) {
            *Jack = jack;
        }
    }
    return status;
}
