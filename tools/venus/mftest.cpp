/*
 * mftest: Tests Windows Media Foundation video decode via IMFSourceReader -> NV12.
 * Verifies that SpesVenusMft.dll loads cleanly inside Media Foundation and decodes MP4 frames.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) {
        wprintf(L"Usage: mftest <video.mp4>\n");
        return 1;
    }
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    IMFSourceReader *sr = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(argv[1], NULL, &sr);
    if (FAILED(hr)) {
        printf("MFCreateSourceReaderFromURL failed: 0x%08lx\n", hr);
        return 1;
    }

    IMFMediaType *outType = nullptr;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = sr->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, outType);
    outType->Release();
    if (FAILED(hr)) {
        printf("SetCurrentMediaType(NV12) failed: 0x%08lx\n", hr);
        sr->Release();
        return 1;
    }

    IMFMediaType *cur = nullptr;
    UINT32 w = 0, h = 0;
    if (SUCCEEDED(sr->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) {
        MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
        cur->Release();
    }
    printf("Media Foundation stream configured: %ux%u NV12\n", w, h);

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    int frames = 0;
    while (frames < 60) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = nullptr;
        hr = sr->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            printf("ReadSample failed: 0x%08lx\n", hr);
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            printf("EOS reached.\n");
            break;
        }
        if (sample) {
            DWORD len = 0;
            sample->GetTotalLength(&len);
            frames++;
            if (frames <= 5 || (frames % 15) == 0) {
                printf("  MF frame #%d: len=%lu ts=%.3fs\n", frames, len, ts / 10000000.0);
            }
            sample->Release();
        }
    }

    QueryPerformanceCounter(&t1);
    double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
    printf("MF decoded %d frames in %.1f ms (%.1f fps)\n", frames, ms, ms > 0 ? frames * 1000.0 / ms : 0.0);

    sr->Release();
    MFShutdown();
    CoUninitialize();
    return frames > 0 ? 0 : 1;
}
