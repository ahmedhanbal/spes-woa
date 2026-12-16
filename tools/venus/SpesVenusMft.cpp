/*
 * SpesVenusMft: Windows Media Foundation Video Decoder MFT backed by Qualcomm Venus VPU
 * (\\.\SpesVenus) for Redmi Note 11 (spes, SM6225 / AR50_LITE).
 *
 * Hardware-decodes H.264 (<= 1080p), HEVC, and VP9 to MFVideoFormat_NV12 via Qualcomm Venus.
 * Automatically delegates unsupported H.264 streams (>1080p, non-NV12, or secondary concurrent
 * sessions while Venus is busy) to Microsoft's inbox H.264 decoder (CLSID_CMSH264DecoderMFT).
 * Register with: regsvr32 /s SpesVenusMft.dll
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strsafe.h>
#include <vector>
#include <new>
#include "../../drivers/spes_venus_if.h"

/* {53504553-5645-4E55-534D-465444454301} ("SPESVENUSMFTDEC1") */
DEFINE_GUID(CLSID_SpesVenusMft,
    0x53504553, 0x5645, 0x4E55, 0x53, 0x4D, 0x46, 0x54, 0x44, 0x45, 0x43, 0x01);

/* Microsoft inbox H.264 Video Decoder MFT (used only as fallback for >1080p or busy VPU) */
DEFINE_GUID(CLSID_MsH264Fallback,
    0x62CE7E72, 0x4C71, 0x4D20, 0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D);

static const WCHAR kClsidStr[]   = L"{53504553-5645-4E55-534D-465444454301}";
static const WCHAR kMftName[]    = L"Qualcomm Venus Hardware Video Decoder (spes-woa)";
static HMODULE     g_Module      = nullptr;
static LONG        g_DllRefCount = 0;

static void MftLog(const char *Fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, Fmt);
    StringCchVPrintfA(buf, ARRAYSIZE(buf), Fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
    HANDLE h = CreateFileW(L"C:\\Windows\\Logs\\spes\\SpesVenusMft.log", FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, buf, (DWORD)strlen(buf), &w, NULL);
        CloseHandle(h);
    }
}

static ULONG SubtypeToVenusCodec(const GUID &Sub)
{
    if (IsEqualGUID(Sub, MFVideoFormat_H264) || IsEqualGUID(Sub, MFVideoFormat_H264_ES)) return VENUS_CODEC_H264;
    if (IsEqualGUID(Sub, MFVideoFormat_HEVC)) return VENUS_CODEC_HEVC;
    if (IsEqualGUID(Sub, MFVideoFormat_VP90)) return VENUS_CODEC_VP9;
    return 0;
}

static bool IsSupportedFrameSize(UINT32 W, UINT32 H)
{
    if (W == 0 && H == 0) return true; /* unspecified until SPS */
    if (W < 128 || H < 128 || W > 1920 || H > 1920) return false;
    UINT32 mbs = ((W + 15u) / 16u) * ((H + 15u) / 16u);
    return mbs <= 8160u; /* AR50_LITE max = 1920x1088 (8160 MBs) */
}

class SpesVenusMft final : public IMFTransform {
public:
    SpesVenusMft() : m_Ref(1), m_Dev(INVALID_HANDLE_VALUE), m_Codec(0),
                     m_Width(0), m_Height(0), m_OutWidth(0), m_OutHeight(0),
                     m_FpsNum(30), m_FpsDen(1), m_SessionOpen(false), m_Draining(false),
                     m_SentSeqHdr(false), m_HasPendingFrame(false),
                     m_InType(nullptr), m_OutType(nullptr), m_Attrs(nullptr), m_Fallback(nullptr),
                     m_FramesOut(0)
    {
        InitializeCriticalSection(&m_Cs);
        InterlockedIncrement(&g_DllRefCount);
        if (SUCCEEDED(MFCreateAttributes(&m_Attrs, 2))) {
            m_Attrs->SetUINT32(MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
            m_Attrs->SetUINT32(MF_SA_D3D_AWARE, FALSE);
        }
    }

    ~SpesVenusMft()
    {
        CloseSession();
        ReleaseFallback();
        if (m_InType)  m_InType->Release();
        if (m_OutType) m_OutType->Release();
        if (m_Attrs)   m_Attrs->Release();
        DeleteCriticalSection(&m_Cs);
        InterlockedDecrement(&g_DllRefCount);
    }

    /* IUnknown */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform)) {
            *ppv = static_cast<IMFTransform *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) delete this;
        return r;
    }

    /* IMFTransform */
    STDMETHODIMP GetStreamLimits(DWORD *InMin, DWORD *InMax, DWORD *OutMin, DWORD *OutMax) override
    {
        if (m_Fallback) return m_Fallback->GetStreamLimits(InMin, InMax, OutMin, OutMax);
        if (!InMin || !InMax || !OutMin || !OutMax) return E_POINTER;
        *InMin = *InMax = *OutMin = *OutMax = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamCount(DWORD *InCnt, DWORD *OutCnt) override
    {
        if (m_Fallback) return m_Fallback->GetStreamCount(InCnt, OutCnt);
        if (!InCnt || !OutCnt) return E_POINTER;
        *InCnt = *OutCnt = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamIDs(DWORD InSz, DWORD *InIds, DWORD OutSz, DWORD *OutIds) override
    {
        if (m_Fallback) return m_Fallback->GetStreamIDs(InSz, InIds, OutSz, OutIds);
        return E_NOTIMPL;
    }

    STDMETHODIMP GetInputStreamInfo(DWORD Id, MFT_INPUT_STREAM_INFO *Info) override
    {
        if (m_Fallback) return m_Fallback->GetInputStreamInfo(Id, Info);
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!Info) return E_POINTER;
        ZeroMemory(Info, sizeof(*Info));
        Info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamInfo(DWORD Id, MFT_OUTPUT_STREAM_INFO *Info) override
    {
        if (m_Fallback) return m_Fallback->GetOutputStreamInfo(Id, Info);
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!Info) return E_POINTER;
        EnterCriticalSection(&m_Cs);
        UINT32 w = m_OutWidth ? m_OutWidth : (m_Width ? m_Width : 1280);
        UINT32 h = m_OutHeight ? m_OutHeight : (m_Height ? m_Height : 720);
        ZeroMemory(Info, sizeof(*Info));
        Info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                        MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
        Info->cbSize = w * h * 3 / 2;
        Info->cbAlignment = 16;
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP GetAttributes(IMFAttributes **Attrs) override
    {
        if (m_Fallback) return m_Fallback->GetAttributes(Attrs);
        if (!Attrs) return E_POINTER;
        if (!m_Attrs) return E_FAIL;
        *Attrs = m_Attrs;
        (*Attrs)->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStreamAttributes(DWORD Id, IMFAttributes **Attrs) override
    {
        if (m_Fallback) return m_Fallback->GetInputStreamAttributes(Id, Attrs);
        return E_NOTIMPL;
    }

    STDMETHODIMP GetOutputStreamAttributes(DWORD Id, IMFAttributes **Attrs) override
    {
        if (m_Fallback) return m_Fallback->GetOutputStreamAttributes(Id, Attrs);
        return E_NOTIMPL;
    }

    STDMETHODIMP DeleteInputStream(DWORD Id) override
    {
        if (m_Fallback) return m_Fallback->DeleteInputStream(Id);
        return E_NOTIMPL;
    }

    STDMETHODIMP AddInputStreams(DWORD Cnt, DWORD *Ids) override
    {
        if (m_Fallback) return m_Fallback->AddInputStreams(Cnt, Ids);
        return E_NOTIMPL;
    }

    STDMETHODIMP GetInputAvailableType(DWORD Id, DWORD TypeIdx, IMFMediaType **Type) override
    {
        if (m_Fallback) return m_Fallback->GetInputAvailableType(Id, TypeIdx, Type);
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!Type) return E_POINTER;
        static const GUID subs[4] = { MFVideoFormat_H264, MFVideoFormat_H264_ES, MFVideoFormat_HEVC, MFVideoFormat_VP90 };
        if (TypeIdx >= 4) return MF_E_NO_MORE_TYPES;
        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr)) return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, subs[TypeIdx]);
        *Type = mt;
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD Id, DWORD TypeIdx, IMFMediaType **Type) override
    {
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            IMFTransform *fb = m_Fallback;
            fb->AddRef();
            LeaveCriticalSection(&m_Cs);
            HRESULT hr = fb->GetOutputAvailableType(Id, TypeIdx, Type);
            fb->Release();
            return hr;
        }
        if (Id != 0) { LeaveCriticalSection(&m_Cs); return MF_E_INVALIDSTREAMNUMBER; }
        if (!Type)   { LeaveCriticalSection(&m_Cs); return E_POINTER; }
        if (TypeIdx > 0) { LeaveCriticalSection(&m_Cs); return MF_E_NO_MORE_TYPES; }
        if (!m_InType) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        }
        UINT32 w = m_OutWidth ? m_OutWidth : (m_Width ? m_Width : 1280);
        UINT32 h = m_OutHeight ? m_OutHeight : (m_Height ? m_Height : 720);
        UINT32 fn = m_FpsNum, fd = m_FpsDen;
        LeaveCriticalSection(&m_Cs);

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr)) return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, fn, fd);
        MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, w * h * 3 / 2);
        *Type = mt;
        return S_OK;
    }

    STDMETHODIMP SetInputType(DWORD Id, IMFMediaType *Type, DWORD Flags) override
    {
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        EnterCriticalSection(&m_Cs);
        if (!Type) {
            if (!(Flags & MFT_SET_TYPE_TEST_ONLY)) {
                CloseSession();
                ReleaseFallback();
                if (m_InType) { m_InType->Release(); m_InType = nullptr; }
                m_SeqHdr.clear();
            }
            LeaveCriticalSection(&m_Cs);
            return S_OK;
        }
        GUID maj = {}, sub = {};
        ULONG codec = 0;
        if (FAILED(Type->GetGUID(MF_MT_MAJOR_TYPE, &maj)) || !IsEqualGUID(maj, MFMediaType_Video) ||
            FAILED(Type->GetGUID(MF_MT_SUBTYPE, &sub)) || (codec = SubtypeToVenusCodec(sub)) == 0) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_INVALIDMEDIATYPE;
        }
        UINT32 chkW = 0, chkH = 0;
        MFGetAttributeSize(Type, MF_MT_FRAME_SIZE, &chkW, &chkH);
        bool hwOk = IsSupportedFrameSize(chkW, chkH);
        if (!hwOk && codec != VENUS_CODEC_H264) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_INVALIDMEDIATYPE;
        }
        if (Flags & MFT_SET_TYPE_TEST_ONLY) {
            LeaveCriticalSection(&m_Cs);
            return S_OK;
        }

        CloseSession();
        ReleaseFallback();
        if (m_InType) m_InType->Release();
        m_InType = Type;
        m_InType->AddRef();
        m_Codec = codec;

        if (!hwOk && codec == VENUS_CODEC_H264) {
            HRESULT hr = ActivateH264Fallback(Type, nullptr);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }

        UINT32 fn = 30, fd = 1;
        if (FAILED(MFGetAttributeRatio(Type, MF_MT_FRAME_RATE, &fn, &fd)) || fd == 0) { fn = 30; fd = 1; }
        m_Width = chkW ? chkW : 1280;
        m_Height = chkH ? chkH : 720;
        m_OutWidth = m_Width;
        m_OutHeight = m_Height;
        m_FpsNum = fn;
        m_FpsDen = fd;
        m_SeqHdr.clear();
        m_SentSeqHdr = false;
        UINT32 blobLen = 0;
        if (SUCCEEDED(Type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobLen)) && blobLen > 0 && blobLen <= 4096) {
            m_SeqHdr.resize(blobLen);
            Type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, m_SeqHdr.data(), blobLen, nullptr);
        }
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP SetOutputType(DWORD Id, IMFMediaType *Type, DWORD Flags) override
    {
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->SetOutputType(Id, Type, Flags);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        if (!Type) {
            if (!(Flags & MFT_SET_TYPE_TEST_ONLY) && m_OutType) {
                m_OutType->Release();
                m_OutType = nullptr;
            }
            LeaveCriticalSection(&m_Cs);
            return S_OK;
        }
        GUID maj = {}, sub = {};
        if (FAILED(Type->GetGUID(MF_MT_MAJOR_TYPE, &maj)) || !IsEqualGUID(maj, MFMediaType_Video) ||
            FAILED(Type->GetGUID(MF_MT_SUBTYPE, &sub))) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_INVALIDMEDIATYPE;
        }
        if (!IsEqualGUID(sub, MFVideoFormat_NV12)) {
            if (m_Codec == VENUS_CODEC_H264 && m_InType) {
                if (Flags & MFT_SET_TYPE_TEST_ONLY) {
                    IMFTransform *probe = nullptr;
                    HRESULT hr = CoCreateInstance(CLSID_MsH264Fallback, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&probe));
                    if (SUCCEEDED(hr)) {
                        hr = probe->SetInputType(0, m_InType, 0);
                        if (SUCCEEDED(hr)) hr = probe->SetOutputType(0, Type, Flags);
                        probe->Release();
                    }
                    LeaveCriticalSection(&m_Cs);
                    return hr;
                }
                HRESULT hr = ActivateH264Fallback(m_InType, Type);
                LeaveCriticalSection(&m_Cs);
                return hr;
            }
            LeaveCriticalSection(&m_Cs);
            return MF_E_INVALIDMEDIATYPE;
        }
        if (!(Flags & MFT_SET_TYPE_TEST_ONLY)) {
            if (m_OutType) m_OutType->Release();
            m_OutType = Type;
            m_OutType->AddRef();
        }
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD Id, IMFMediaType **Type) override
    {
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->GetInputCurrentType(Id, Type);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        if (Id != 0) { LeaveCriticalSection(&m_Cs); return MF_E_INVALIDSTREAMNUMBER; }
        if (!Type)   { LeaveCriticalSection(&m_Cs); return E_POINTER; }
        if (!m_InType) { LeaveCriticalSection(&m_Cs); return MF_E_TRANSFORM_TYPE_NOT_SET; }
        *Type = m_InType;
        (*Type)->AddRef();
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP GetOutputCurrentType(DWORD Id, IMFMediaType **Type) override
    {
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->GetOutputCurrentType(Id, Type);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        if (Id != 0) { LeaveCriticalSection(&m_Cs); return MF_E_INVALIDSTREAMNUMBER; }
        if (!Type)   { LeaveCriticalSection(&m_Cs); return E_POINTER; }
        if (!m_OutType) { LeaveCriticalSection(&m_Cs); return MF_E_TRANSFORM_TYPE_NOT_SET; }
        *Type = m_OutType;
        (*Type)->AddRef();
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP GetInputStatus(DWORD Id, DWORD *Flags) override
    {
        if (m_Fallback) return m_Fallback->GetInputStatus(Id, Flags);
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!Flags) return E_POINTER;
        *Flags = MFT_INPUT_STATUS_ACCEPT_DATA;
        return S_OK;
    }

    STDMETHODIMP GetOutputStatus(DWORD *Flags) override
    {
        if (m_Fallback) return m_Fallback->GetOutputStatus(Flags);
        if (!Flags) return E_POINTER;
        *Flags = 0;
        return S_OK;
    }

    STDMETHODIMP SetOutputBounds(LONGLONG Lo, LONGLONG Hi) override
    {
        if (m_Fallback) return m_Fallback->SetOutputBounds(Lo, Hi);
        return E_NOTIMPL;
    }

    STDMETHODIMP ProcessEvent(DWORD Id, IMFMediaEvent *Ev) override
    {
        if (m_Fallback) return m_Fallback->ProcessEvent(Id, Ev);
        return E_NOTIMPL;
    }

    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE Msg, ULONG_PTR Param) override
    {
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->ProcessMessage(Msg, Param);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        switch (Msg) {
        case MFT_MESSAGE_COMMAND_FLUSH:
            if (m_SessionOpen && m_Dev != INVALID_HANDLE_VALUE) {
                DWORD br = 0;
                DeviceIoControl(m_Dev, IOCTL_VENUS_FLUSH, NULL, 0, NULL, 0, &br, NULL);
            }
            m_Draining = false;
            m_SentSeqHdr = false;
            m_HasPendingFrame = false;
            break;
        case MFT_MESSAGE_COMMAND_DRAIN:
            if (m_SessionOpen && m_Dev != INVALID_HANDLE_VALUE) {
                VENUS_DECODE_IN_HDR ih = {};
                DWORD br = 0;
                ih.Flags = VENUS_IN_FLAG_EOS;
                DeviceIoControl(m_Dev, IOCTL_VENUS_DECODE_IN, &ih, sizeof(ih), NULL, 0, &br, NULL);
                m_Draining = true;
            }
            break;
        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
            if (!EnsureSessionOpen() && m_Codec == VENUS_CODEC_H264 && m_InType) {
                if (SUCCEEDED(ActivateH264Fallback(m_InType, m_OutType))) {
                    m_Fallback->ProcessMessage(Msg, Param);
                }
            }
            break;
        case MFT_MESSAGE_NOTIFY_END_STREAMING:
            CloseSession();
            break;
        default:
            break;
        }
        LeaveCriticalSection(&m_Cs);
        return S_OK;
    }

    STDMETHODIMP ProcessInput(DWORD Id, IMFSample *Sample, DWORD Flags) override
    {
        if (Id != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!Sample) return E_POINTER;

        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->ProcessInput(Id, Sample, Flags);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        if (!m_InType || !m_OutType) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        }
        if (!EnsureSessionOpen()) {
            if (m_Codec == VENUS_CODEC_H264 && SUCCEEDED(ActivateH264Fallback(m_InType, m_OutType))) {
                m_Fallback->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
                HRESULT hr = m_Fallback->ProcessInput(Id, Sample, Flags);
                LeaveCriticalSection(&m_Cs);
                return hr;
            }
            LeaveCriticalSection(&m_Cs);
            return E_FAIL;
        }

        IMFMediaBuffer *buf = nullptr;
        HRESULT hr = Sample->ConvertToContiguousBuffer(&buf);
        if (FAILED(hr)) { LeaveCriticalSection(&m_Cs); return hr; }

        BYTE *pData = nullptr;
        DWORD curLen = 0;
        hr = buf->Lock(&pData, nullptr, &curLen);
        if (SUCCEEDED(hr) && curLen > 0) {
            LONGLONG ts100ns = 0;
            Sample->GetSampleTime(&ts100ns);
            size_t prefixLen = (!m_SentSeqHdr && !m_SeqHdr.empty()) ? m_SeqHdr.size() : 0;
            m_InScratch.resize(sizeof(VENUS_DECODE_IN_HDR) + prefixLen + curLen);
            VENUS_DECODE_IN_HDR *ih = reinterpret_cast<VENUS_DECODE_IN_HDR *>(m_InScratch.data());
            ih->TimestampUs = (ts100ns > 0) ? (ULONGLONG)(ts100ns / 10) : 0;
            ih->Flags = 0;
            ih->DataLen = (ULONG)(prefixLen + curLen);
            BYTE *dst = m_InScratch.data() + sizeof(VENUS_DECODE_IN_HDR);
            if (prefixLen > 0) {
                memcpy(dst, m_SeqHdr.data(), prefixLen);
                dst += prefixLen;
                m_SentSeqHdr = true;
            }
            memcpy(dst, pData, curLen);
            DWORD br = 0;
            if (!DeviceIoControl(m_Dev, IOCTL_VENUS_DECODE_IN, m_InScratch.data(),
                                 (DWORD)m_InScratch.size(), NULL, 0, &br, NULL)) {
                hr = E_FAIL;
            }
            buf->Unlock();
        }
        buf->Release();
        LeaveCriticalSection(&m_Cs);
        return hr;
    }

    STDMETHODIMP ProcessOutput(DWORD Flags, DWORD OutCnt, MFT_OUTPUT_DATA_BUFFER *OutBufs, DWORD *Status) override
    {
        if (OutCnt != 1 || !OutBufs || !Status) return E_INVALIDARG;
        EnterCriticalSection(&m_Cs);
        if (m_Fallback) {
            HRESULT hr = m_Fallback->ProcessOutput(Flags, OutCnt, OutBufs, Status);
            LeaveCriticalSection(&m_Cs);
            return hr;
        }
        *Status = 0;
        OutBufs[0].dwStatus = 0;
        OutBufs[0].pEvents = nullptr;

        if (!m_SessionOpen || m_Dev == INVALID_HANDLE_VALUE) {
            LeaveCriticalSection(&m_Cs);
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        }
        if (m_OutScratch.size() < sizeof(VENUS_DECODE_OUT_HDR) + 4 * 1024 * 1024) {
            m_OutScratch.resize(sizeof(VENUS_DECODE_OUT_HDR) + 4 * 1024 * 1024);
        }

        DWORD br = 0;
        VENUS_DECODE_OUT_HDR *oh = reinterpret_cast<VENUS_DECODE_OUT_HDR *>(m_OutScratch.data());
        if (!m_HasPendingFrame) {
            int maxTries = m_Draining ? 40 : 1;
            oh->Status = 1;
            for (int t = 0; t < maxTries; t++) {
                if (!DeviceIoControl(m_Dev, IOCTL_VENUS_DECODE_OUT, NULL, 0,
                                     m_OutScratch.data(), (DWORD)m_OutScratch.size(), &br, NULL)) {
                    LeaveCriticalSection(&m_Cs);
                    return MF_E_TRANSFORM_NEED_MORE_INPUT;
                }
                if (oh->Status == 0) {
                    break;
                }
                if (oh->Status == 2) {
                    m_Draining = false;
                    LeaveCriticalSection(&m_Cs);
                    return MF_E_TRANSFORM_NEED_MORE_INPUT;
                }
                if (t + 1 < maxTries) Sleep(5);
            }
            if (oh->Status != 0) {
                if (m_Draining) m_Draining = false;
                LeaveCriticalSection(&m_Cs);
                return MF_E_TRANSFORM_NEED_MORE_INPUT;
            }
        }

        /* Handle dynamic resolution change cleanly (cache this frame across STREAM_CHANGE) */
        if (oh->Width > 0 && oh->Height > 0 && (oh->Width != m_OutWidth || oh->Height != m_OutHeight)) {
            m_OutWidth  = oh->Width;
            m_OutHeight = oh->Height;
            m_HasPendingFrame = true;
            OutBufs[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            LeaveCriticalSection(&m_Cs);
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }

        UINT32 w = oh->Width ? oh->Width : m_OutWidth;
        UINT32 h = oh->Height ? oh->Height : m_OutHeight;
        UINT32 needBytes = w * h * 3 / 2;

        IMFSample *sample = OutBufs[0].pSample;
        if (!sample) {
            m_HasPendingFrame = true;
            LeaveCriticalSection(&m_Cs);
            return E_INVALIDARG;
        }
        IMFMediaBuffer *mb = nullptr;
        HRESULT hr = sample->GetBufferByIndex(0, &mb);
        if (FAILED(hr)) { m_HasPendingFrame = true; LeaveCriticalSection(&m_Cs); return hr; }

        BYTE *dst = nullptr;
        DWORD maxLen = 0;
        hr = mb->Lock(&dst, &maxLen, nullptr);
        if (SUCCEEDED(hr)) {
            if (maxLen < needBytes) {
                mb->Unlock();
                mb->Release();
                m_HasPendingFrame = true;
                OutBufs[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
                LeaveCriticalSection(&m_Cs);
                return MF_E_TRANSFORM_STREAM_CHANGE;
            }
            const BYTE *srcY  = m_OutScratch.data() + sizeof(VENUS_DECODE_OUT_HDR);
            const BYTE *srcUV = srcY + (size_t)oh->YStride * oh->YScanlines;
            for (UINT32 y = 0; y < h; y++) {
                memcpy(dst + (size_t)y * w, srcY + (size_t)y * oh->YStride, w);
            }
            BYTE *dstUV = dst + (size_t)w * h;
            for (UINT32 y = 0; y < h / 2; y++) {
                memcpy(dstUV + (size_t)y * w, srcUV + (size_t)y * oh->YStride, w);
            }
            mb->SetCurrentLength(needBytes);
            mb->Unlock();
            m_HasPendingFrame = false;
        }
        mb->Release();

        sample->SetSampleTime((LONGLONG)oh->TimestampUs * 10LL);
        sample->SetSampleDuration((LONGLONG)(10000000ULL * m_FpsDen / (m_FpsNum ? m_FpsNum : 30)));
        sample->SetUINT32(MFSampleExtension_CleanPoint, 1);
        m_FramesOut++;
        LeaveCriticalSection(&m_Cs);
        return hr;
    }

private:
    HRESULT ActivateH264Fallback(IMFMediaType *InType, IMFMediaType *OutType)
    {
        ReleaseFallback();
        IMFTransform *fb = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_MsH264Fallback, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fb));
        if (FAILED(hr)) return hr;
        hr = fb->SetInputType(0, InType, 0);
        if (SUCCEEDED(hr) && OutType) {
            hr = fb->SetOutputType(0, OutType, 0);
        }
        if (FAILED(hr)) {
            fb->Release();
            return hr;
        }
        m_Fallback = fb;
        MftLog("SpesVenusMft: SW fallback active (pid=%lu)\r\n", GetCurrentProcessId());
        return S_OK;
    }

    void ReleaseFallback()
    {
        if (m_Fallback) {
            m_Fallback->Release();
            m_Fallback = nullptr;
        }
    }

    bool EnsureSessionOpen()
    {
        if (m_SessionOpen) return true;
        if (m_Codec == 0) return false;
        m_Dev = CreateFileW(SPES_VENUS_WIN32_NAME, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (m_Dev == INVALID_HANDLE_VALUE) return false;
        VENUS_OPEN_IN in = { m_Codec, m_Width, m_Height };
        VENUS_OPEN_OUT out = {};
        DWORD br = 0;
        if (!DeviceIoControl(m_Dev, IOCTL_VENUS_OPEN, &in, sizeof(in), &out, sizeof(out), &br, NULL) ||
            out.Status != 0) {
            CloseHandle(m_Dev);
            m_Dev = INVALID_HANDLE_VALUE;
            return false;
        }
        m_SessionOpen = true;
        m_FramesOut = 0;
        m_HasPendingFrame = false;
        MftLog("SpesVenusMft: OPEN codec=0x%lx %ux%u (pid=%lu)\r\n", m_Codec, m_Width, m_Height, GetCurrentProcessId());
        return true;
    }

    void CloseSession()
    {
        if (m_Dev != INVALID_HANDLE_VALUE) {
            if (m_SessionOpen) {
                DWORD br = 0;
                DeviceIoControl(m_Dev, IOCTL_VENUS_CLOSE, NULL, 0, NULL, 0, &br, NULL);
                MftLog("SpesVenusMft: CLOSE frames=%lu (pid=%lu)\r\n", m_FramesOut, GetCurrentProcessId());
                m_SessionOpen = false;
            }
            CloseHandle(m_Dev);
            m_Dev = INVALID_HANDLE_VALUE;
        }
        m_HasPendingFrame = false;
    }

    LONG                m_Ref;
    CRITICAL_SECTION    m_Cs;
    HANDLE              m_Dev;
    ULONG               m_Codec;
    UINT32              m_Width, m_Height, m_OutWidth, m_OutHeight;
    UINT32              m_FpsNum, m_FpsDen;
    bool                m_SessionOpen, m_Draining, m_SentSeqHdr, m_HasPendingFrame;
    IMFMediaType       *m_InType, *m_OutType;
    IMFAttributes      *m_Attrs;
    IMFTransform       *m_Fallback;
    std::vector<BYTE>   m_SeqHdr, m_InScratch, m_OutScratch;
    ULONG               m_FramesOut;
};

class SpesVenusClassFactory final : public IClassFactory {
public:
    SpesVenusClassFactory() : m_Ref(1) { InterlockedIncrement(&g_DllRefCount); }
    ~SpesVenusClassFactory() { InterlockedDecrement(&g_DllRefCount); }
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_Ref); }
    STDMETHODIMP_(ULONG) Release() override
    {
        ULONG r = (ULONG)InterlockedDecrement(&m_Ref);
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP CreateInstance(IUnknown *Outer, REFIID riid, void **ppv) override
    {
        if (Outer) return CLASS_E_NOAGGREGATION;
        SpesVenusMft *mft = new (std::nothrow) SpesVenusMft();
        if (!mft) return E_OUTOFMEMORY;
        HRESULT hr = mft->QueryInterface(riid, ppv);
        mft->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL Lock) override
    {
        if (Lock) InterlockedIncrement(&g_DllRefCount);
        else      InterlockedDecrement(&g_DllRefCount);
        return S_OK;
    }
private:
    LONG m_Ref;
};

BOOL APIENTRY DllMain(HMODULE hMod, DWORD Reason, LPVOID)
{
    if (Reason == DLL_PROCESS_ATTACH) {
        g_Module = hMod;
        DisableThreadLibraryCalls(hMod);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() { return (g_DllRefCount == 0) ? S_OK : S_FALSE; }

STDAPI DllGetClassObject(REFCLSID Clsid, REFIID riid, void **ppv)
{
    if (!IsEqualCLSID(Clsid, CLSID_SpesVenusMft)) return CLASS_E_CLASSNOTAVAILABLE;
    SpesVenusClassFactory *cf = new (std::nothrow) SpesVenusClassFactory();
    if (!cf) return E_OUTOFMEMORY;
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

STDAPI DllRegisterServer()
{
    WCHAR modPath[MAX_PATH] = {};
    if (!GetModuleFileNameW(g_Module, modPath, MAX_PATH)) return E_FAIL;

    WCHAR keyPath[128];
    StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"CLSID\\%s", kClsidStr);
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CLASSES_ROOT, keyPath, 0, NULL, 0, KEY_WRITE, NULL, &hk, NULL) != ERROR_SUCCESS) {
        return E_ACCESSDENIED;
    }
    RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE *)kMftName, (DWORD)((wcslen(kMftName) + 1) * sizeof(WCHAR)));
    HKEY hkIn = nullptr;
    if (RegCreateKeyExW(hk, L"InprocServer32", 0, NULL, 0, KEY_WRITE, NULL, &hkIn, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hkIn, NULL, 0, REG_SZ, (const BYTE *)modPath, (DWORD)((wcslen(modPath) + 1) * sizeof(WCHAR)));
        const WCHAR tm[] = L"Both";
        RegSetValueExW(hkIn, L"ThreadingModel", 0, REG_SZ, (const BYTE *)tm, sizeof(tm));
        RegCloseKey(hkIn);
    }
    RegCloseKey(hk);

    MFT_REGISTER_TYPE_INFO inTypes[4] = {
        { MFMediaType_Video, MFVideoFormat_H264 },
        { MFMediaType_Video, MFVideoFormat_H264_ES },
        { MFMediaType_Video, MFVideoFormat_HEVC },
        { MFMediaType_Video, MFVideoFormat_VP90 }
    };
    MFT_REGISTER_TYPE_INFO outTypes[1] = {
        { MFMediaType_Video, MFVideoFormat_NV12 }
    };
    return MFTRegister(CLSID_SpesVenusMft, MFT_CATEGORY_VIDEO_DECODER, const_cast<LPWSTR>(kMftName),
                       MFT_ENUM_FLAG_SYNCMFT, 4, inTypes, 1, outTypes, nullptr);
}

STDAPI DllUnregisterServer()
{
    MFTUnregister(CLSID_SpesVenusMft);
    WCHAR keyPath[128];
    StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"CLSID\\%s\\InprocServer32", kClsidStr);
    RegDeleteKeyW(HKEY_CLASSES_ROOT, keyPath);
    StringCchPrintfW(keyPath, ARRAYSIZE(keyPath), L"CLSID\\%s", kClsidStr);
    RegDeleteKeyW(HKEY_CLASSES_ROOT, keyPath);
    return S_OK;
}
