/*
 * tvenus: User-mode test CLI for SpesVenus (\\.\SpesVenus).
 * Queries Venus firmware/codecs and decodes an Annex-B H.264/HEVC bitstream to NV12,
 * measuring hardware decode throughput and verifying valid output frames.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/spes_venus_if.h"

static int FindStartCode(const BYTE *Buf, size_t Len, size_t From, size_t *ScLen)
{
    size_t i;
    for (i = From; i + 3 < Len; i++) {
        if (Buf[i] == 0 && Buf[i + 1] == 0) {
            if (Buf[i + 2] == 1) {
                *ScLen = 3;
                return (int)i;
            }
            if (i + 4 <= Len && Buf[i + 2] == 0 && Buf[i + 3] == 1) {
                *ScLen = 4;
                return (int)i;
            }
        }
    }
    return -1;
}

static void PrintInfo(HANDLE h)
{
    VENUS_INFO info;
    DWORD br = 0;

    ZeroMemory(&info, sizeof(info));
    if (!DeviceIoControl(h, IOCTL_VENUS_GET_INFO, NULL, 0, &info, sizeof(info), &br, NULL)) {
        printf("IOCTL_VENUS_GET_INFO failed (err %lu)\n", GetLastError());
        return;
    }
    printf("Venus Ready     : %lu\n", info.Ready);
    printf("HW Version      : 0x%08lx (%lu.%lu.%lu)\n", info.HwVersion,
           (info.HwVersion >> 28) & 0xF, (info.HwVersion >> 16) & 0xFFF, info.HwVersion & 0xFFFF);
    printf("FW Version      : %s\n", info.FwVersion);
    printf("Decoder Codecs  : 0x%08lx (%s%s%s%s)\n", info.DecCodecs,
           (info.DecCodecs & VENUS_CODEC_H264) ? "H264 " : "",
           (info.DecCodecs & VENUS_CODEC_HEVC) ? "HEVC " : "",
           (info.DecCodecs & VENUS_CODEC_VP8)  ? "VP8 "  : "",
           (info.DecCodecs & VENUS_CODEC_VP9)  ? "VP9 "  : "");
    printf("Encoder Codecs  : 0x%08lx\n", info.EncCodecs);
}

static int DecodeFile(HANDLE h, const char *Path, ULONG Codec)
{
    FILE *fp = fopen(Path, "rb");
    BYTE *fileBuf = NULL, *inBuf = NULL, *outBuf = NULL;
    long fsz;
    size_t pos = 0, scLen = 0, nextScLen = 0;
    VENUS_OPEN_IN oin;
    VENUS_OPEN_OUT oout;
    DWORD br = 0;
    ULONG framesOut = 0, auCount = 0;
    LARGE_INTEGER freq, t0, t1;

    if (!fp) {
        printf("Cannot open %s\n", Path);
        return 1;
    }
    fseek(fp, 0, SEEK_END);
    fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0) {
        fclose(fp);
        return 1;
    }
    fileBuf = (BYTE *)malloc((size_t)fsz);
    if (!fileBuf || fread(fileBuf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        fclose(fp);
        free(fileBuf);
        return 1;
    }
    fclose(fp);

    ZeroMemory(&oin, sizeof(oin));
    ZeroMemory(&oout, sizeof(oout));
    oin.Codec  = Codec;
    oin.Width  = 1280;
    oin.Height = 720;
    if (!DeviceIoControl(h, IOCTL_VENUS_OPEN, &oin, sizeof(oin), &oout, sizeof(oout), &br, NULL) ||
        oout.Status != 0) {
        printf("IOCTL_VENUS_OPEN failed (err %lu status %lu)\n", GetLastError(), oout.Status);
        free(fileBuf);
        return 1;
    }
    printf("Opened session: initial %lux%lu stride=%lu scanlines=%lu\n",
           oout.Width, oout.Height, oout.YStride, oout.YScanlines);

    inBuf  = (BYTE *)malloc(sizeof(VENUS_DECODE_IN_HDR) + 1024 * 1024);
    outBuf = (BYTE *)malloc(sizeof(VENUS_DECODE_OUT_HDR) + 4 * 1024 * 1024);
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    /* Split Annex-B stream into access units: group SPS/PPS/SEI with the following slice */
    {
        int cur = FindStartCode(fileBuf, (size_t)fsz, 0, &scLen);
        while (cur >= 0) {
            size_t auStart = (size_t)cur;
            size_t auEnd = (size_t)fsz;
            int hasSlice = 0;
            int p = cur;
            while (p >= 0) {
                BYTE nalType = fileBuf[p + scLen] & 0x1F;
                int nxt = FindStartCode(fileBuf, (size_t)fsz, (size_t)p + scLen, &nextScLen);
                if (Codec == VENUS_CODEC_H264) {
                    if (nalType >= 1 && nalType <= 5) {
                        if (hasSlice) {
                            auEnd = (size_t)p;
                            break;
                        }
                        hasSlice = 1;
                    } else if (hasSlice && (nalType == 7 || nalType == 8 || nalType == 9)) {
                        auEnd = (size_t)p;
                        break;
                    }
                } else {
                    if (hasSlice) {
                        auEnd = (size_t)p;
                        break;
                    }
                    hasSlice = 1;
                }
                if (nxt < 0) {
                    auEnd = (size_t)fsz;
                    p = -1;
                    break;
                }
                p = nxt;
                scLen = nextScLen;
            }
            cur = (auEnd < (size_t)fsz) ? (int)auEnd : -1;

            if (auEnd > auStart && (auEnd - auStart) <= 1024 * 1024) {
                VENUS_DECODE_IN_HDR *ih = (VENUS_DECODE_IN_HDR *)inBuf;
                ULONG dlen = (ULONG)(auEnd - auStart);
                ih->TimestampUs = (ULONGLONG)auCount * 33333ULL;
                ih->Flags       = 0;
                ih->DataLen     = dlen;
                memcpy(inBuf + sizeof(*ih), fileBuf + auStart, dlen);
                if (!DeviceIoControl(h, IOCTL_VENUS_DECODE_IN, inBuf, sizeof(*ih) + dlen, NULL, 0, &br, NULL)) {
                    printf("DECODE_IN #%lu (%lu B) failed err=%lu\n", auCount, dlen, GetLastError());
                    break;
                }
                auCount++;

                /* Drain any ready frames */
                for (;;) {
                    VENUS_DECODE_OUT_HDR *oh = (VENUS_DECODE_OUT_HDR *)outBuf;
                    oh->Status = 1;
                    if (!DeviceIoControl(h, IOCTL_VENUS_DECODE_OUT, NULL, 0,
                                         outBuf, sizeof(*oh) + 4 * 1024 * 1024, &br, NULL)) {
                        break;
                    }
                    if (oh->Status != 0) {
                        break;
                    }
                    framesOut++;
                    if (framesOut <= 5 || (framesOut % 10) == 0) {
                        const BYTE *y = outBuf + sizeof(*oh);
                        ULONG sum = 0, k;
                        for (k = 0; k < oh->DataLen && k < 65536; k += 17) sum += y[k];
                        printf("  FRAME #%lu: %lux%lu stride=%lu scl=%lu bytes=%lu ts=%llu csum=0x%lx\n",
                               framesOut, oh->Width, oh->Height, oh->YStride, oh->YScanlines,
                               oh->DataLen, oh->TimestampUs, sum);
                    }
                }
            }
        }
    }

    /* Send EOS & drain remaining frames */
    {
        VENUS_DECODE_IN_HDR ih;
        int tries;
        ih.TimestampUs = 0;
        ih.Flags       = VENUS_IN_FLAG_EOS;
        ih.DataLen     = 0;
        DeviceIoControl(h, IOCTL_VENUS_DECODE_IN, &ih, sizeof(ih), NULL, 0, &br, NULL);
        for (tries = 0; tries < 60; tries++) {
            VENUS_DECODE_OUT_HDR *oh = (VENUS_DECODE_OUT_HDR *)outBuf;
            if (!DeviceIoControl(h, IOCTL_VENUS_DECODE_OUT, NULL, 0,
                                 outBuf, sizeof(*oh) + 4 * 1024 * 1024, &br, NULL)) {
                break;
            }
            if (oh->Status == 0) {
                framesOut++;
                if (framesOut <= 5 || (framesOut % 10) == 0) {
                    printf("  FRAME #%lu (drain): %lux%lu bytes=%lu ts=%llu\n",
                           framesOut, oh->Width, oh->Height, oh->DataLen, oh->TimestampUs);
                }
            } else if (oh->Status == 2) {
                printf("  EOS reached!\n");
                break;
            } else {
                Sleep(10);
            }
        }
    }

    QueryPerformanceCounter(&t1);
    {
        double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        printf("Decoded %lu frames from %lu access units in %.1f ms (%.1f fps)\n",
               framesOut, auCount, ms, ms > 0 ? (framesOut * 1000.0 / ms) : 0.0);
    }

    DeviceIoControl(h, IOCTL_VENUS_CLOSE, NULL, 0, NULL, 0, &br, NULL);
    free(outBuf);
    free(inBuf);
    free(fileBuf);
    return framesOut > 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    HANDLE h = CreateFileW(SPES_VENUS_WIN32_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("Cannot open %ls (err %lu)\n", SPES_VENUS_WIN32_NAME, GetLastError());
        return 1;
    }
    PrintInfo(h);
    if (argc >= 2) {
        ULONG codec = VENUS_CODEC_H264;
        if (argc >= 3 && _stricmp(argv[2], "hevc") == 0) codec = VENUS_CODEC_HEVC;
        DecodeFile(h, argv[1], codec);
    }
    CloseHandle(h);
    return 0;
}
