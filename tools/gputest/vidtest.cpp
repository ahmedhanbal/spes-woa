/*
 * vidtest: D3D11 video on the SpesGpu driver. SPDX-License-Identifier: MIT
 *
 *   vidtest                       list the decoder profiles of every adapter
 *   vidtest file.mp4 out.bmp [n]  decode n frames (default 120) with Windows' own decoder on the GPU driver, convert
 *                                 frame n/2 with the video processor and save it
 */
#include <windows.h>
#include <initguid.h>   /* before d3d11.h: the decoder GUIDs are in no library */
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED 0x%08lx: %s (line %d)\n", hr_, #x, __LINE__); return 1; } } while (0)

static void name(const GUID &g)
{
    wchar_t s[64];
    StringFromGUID2(g, s, 64);
    printf("  %ls%s\n", s, g == D3D11_DECODER_PROFILE_H264_VLD_NOFGT ? "  H.264" : g == D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0 ? "  VP9" :
           g == D3D11_DECODER_PROFILE_HEVC_VLD_MAIN ? "  HEVC" : "");
}

static int save(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *frame, UINT slice, UINT w, UINT h, const char *path)
{
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    CHECK(dev->QueryInterface(IID_PPV_ARGS(&vdev)));
    CHECK(ctx->QueryInterface(IID_PPV_ARGS(&vctx)));
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = cd.OutputWidth = w;
    cd.InputHeight = cd.OutputHeight = h;
    cd.InputFrameRate = cd.OutputFrameRate = { 30, 1 };
    ComPtr<ID3D11VideoProcessorEnumerator> en;
    ComPtr<ID3D11VideoProcessor> proc;
    CHECK(vdev->CreateVideoProcessorEnumerator(&cd, &en));
    CHECK(vdev->CreateVideoProcessor(en.Get(), 0, &proc));

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rgb, st;
    CHECK(dev->CreateTexture2D(&td, nullptr, &rgb));
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(dev->CreateTexture2D(&td, nullptr, &st));

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    iv.Texture2D.ArraySlice = slice;
    ComPtr<ID3D11VideoProcessorInputView> in;
    CHECK(vdev->CreateVideoProcessorInputView(frame, en.Get(), &iv, &in));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorOutputView> out;
    CHECK(vdev->CreateVideoProcessorOutputView(rgb.Get(), en.Get(), &ov, &out));
    RECT r = { 0, 0, (LONG)w, (LONG)h };
    vctx->VideoProcessorSetStreamSourceRect(proc.Get(), 0, TRUE, &r);
    D3D11_VIDEO_PROCESSOR_STREAM s = {};
    s.Enable = TRUE;
    s.pInputSurface = in.Get();
    CHECK(vctx->VideoProcessorBlt(proc.Get(), out.Get(), 0, 1, &s));
    ctx->CopyResource(st.Get(), rgb.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    CHECK(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m));

    BITMAPFILEHEADER fh = { 0x4d42, (DWORD)(sizeof(fh) + sizeof(BITMAPINFOHEADER) + w * h * 4), 0, 0, sizeof(fh) + sizeof(BITMAPINFOHEADER) };
    BITMAPINFOHEADER ih = { sizeof(ih), (LONG)w, -(LONG)h, 1, 32 };
    FILE *f = fopen(path, "wb");
    if (!f) { printf("cannot write %s\n", path); return 1; }
    fwrite(&fh, sizeof fh, 1, f);
    fwrite(&ih, sizeof ih, 1, f);
    unsigned long long sum = 0;
    UINT same = 0, seen = 0;
    const DWORD ref = *(const DWORD *)((const BYTE *)m.pData + (size_t)(h / 2) * m.RowPitch + (size_t)(w * 3 / 4) * 4) & 0xffffff;
    for (UINT y = 0; y < h; y++) {
        const BYTE *p = (const BYTE *)m.pData + (size_t)y * m.RowPitch;
        fwrite(p, 4, w, f);
        for (UINT x = 0; x < w * 4; x += 64) {
            sum += p[x];
            same += (*(const DWORD *)(p + x) & 0xffffff) == ref;
            seen++;
        }
    }
    fclose(f);
    ctx->Unmap(st.Get(), 0);
    printf("saved %s (%ux%u, average blue %llu)\n", path, w, h, sum / ((unsigned long long)h * ((w * 4 + 63) / 64)));
    if (same > seen / 2) { printf("WRONG: %u%% of the picture is one flat colour\n", same * 100 / seen); return 1; }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    CHECK(MFStartup(MF_VERSION));
    ComPtr<IDXGIFactory1> factory;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; i++, a.Reset()) {
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        ComPtr<ID3D11Device> t;
        ComPtr<ID3D11DeviceContext> c;
        D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
        HRESULT hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       NULL, 0, D3D11_SDK_VERSION, &t, &fl, &c);
        printf("adapter %u: %ls, flags %u, device with video 0x%08lx, level 0x%x\n", i, d.Description, d.Flags, hr, fl);
        if (FAILED(hr)) continue;
        ComPtr<ID3D11VideoDevice> v;
        if (SUCCEEDED(t.As(&v))) {
            UINT n = v->GetVideoDecoderProfileCount();
            printf("  %u decoder profiles\n", n);
            for (UINT k = 0; k < n; k++) {
                GUID g;
                if (SUCCEEDED(v->GetVideoDecoderProfile(k, &g))) name(g);
            }
        }
        if (!dev && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { dev = t; ctx = c; }
    }
    if (argc < 3) return 0;
    if (!dev) { printf("no hardware adapter with video\n"); return 1; }
    UINT want = argc > 3 ? atoi(argv[3]) : 120, token, got = 0, onGpu = 0;

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
    ComPtr<IMFDXGIDeviceManager> mgr;
    CHECK(MFCreateDXGIDeviceManager(&token, &mgr));
    CHECK(mgr->ResetDevice(dev.Get(), token));
    ComPtr<IMFAttributes> at;
    CHECK(MFCreateAttributes(&at, 2));
    CHECK(at->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr.Get()));   /* no hardware transforms: SpesVenusMft must not take over */
    wchar_t url[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, argv[1], -1, url, MAX_PATH);
    ComPtr<IMFSourceReader> rd;
    CHECK(MFCreateSourceReaderFromURL(url, at.Get(), &rd));
    const DWORD V = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    CHECK(rd->SetStreamSelection(V, TRUE));
    ComPtr<IMFMediaType> mty, cur;
    CHECK(MFCreateMediaType(&mty));
    CHECK(mty->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    CHECK(mty->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    CHECK(rd->SetCurrentMediaType(V, NULL, mty.Get()));
    ULONGLONG t0 = GetTickCount64();
    int rc = 0;
    while (got < want) {
        DWORD flags = 0;
        LONGLONG ts;
        ComPtr<IMFSample> smp;
        CHECK(rd->ReadSample(V, 0, NULL, &flags, &ts, &smp));
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!smp) continue;
        ComPtr<IMFMediaBuffer> buf;
        ComPtr<IMFDXGIBuffer> db;
        CHECK(smp->GetBufferByIndex(0, &buf));
        if (SUCCEEDED(buf.As(&db))) {
            onGpu++;
            if (got == want / 2) {
                ComPtr<ID3D11Texture2D> tex;
                UINT slice = 0, w = 0, h = 0;
                CHECK(db->GetResource(IID_PPV_ARGS(&tex)));
                db->GetSubresourceIndex(&slice);
                CHECK(rd->GetCurrentMediaType(V, &cur));
                MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
                rc = save(dev.Get(), ctx.Get(), tex.Get(), slice, w, h, argv[2]);
            }
        }
        got++;
    }
    ULONGLONG ms = GetTickCount64() - t0;
    printf("%u frames, %u of them GPU textures, %llu ms = %.1f fps\n", got, onGpu, ms, ms ? got * 1000.0 / ms : 0.0);
    return rc || !got || onGpu != got;
}
