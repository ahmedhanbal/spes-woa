/*
 * File logger (C:\SpesBt.log) and small kernel file helpers.
 */
#include "driver.h"
#include <stdarg.h>

static HANDLE  g_LogFile;
static KMUTEX  g_LogLock;
static BOOLEAN g_LogInit;
volatile LONG  g_BtSystemDown;

VOID LogOpen(VOID)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(SPES_LOG_PATH(L"SpesBt.log"));
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;

    if (!g_LogInit) {
        KeInitializeMutex(&g_LogLock, 0);
        g_LogInit = TRUE;
    }
    if (g_LogFile != NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    SpesEnsureLogDir();
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&g_LogFile, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                                 FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN_IF,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                                 NULL, 0))) {
        g_LogFile = NULL;
    }
}

VOID LogClose(VOID)
{
    if (g_LogFile != NULL) {
        ZwClose(g_LogFile);
        g_LogFile = NULL;
    }
}

VOID LogPrint(PCSTR Fmt, ...)
{
    CHAR buf[512];
    CHAR line[560];
    va_list ap;
    LARGE_INTEGER ticks;
    ULONG ms;
    SIZE_T len = 0;
    IO_STATUS_BLOCK iosb;

    va_start(ap, Fmt);
    RtlStringCbVPrintfA(buf, sizeof(buf), Fmt, ap);
    va_end(ap);

    KeQueryTickCount(&ticks);
    ms = (ULONG)((ticks.QuadPart * KeQueryTimeIncrement()) / 10000ULL);
    if (!NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "[%08u] %s", ms, buf))) {
        return;
    }
    RtlStringCbLengthA(line, sizeof(line), &len);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "SpesBt: %s", line);
    /* a write after the file systems went down may never return */
    if (!g_LogInit || g_BtSystemDown || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    KeWaitForSingleObject(&g_LogLock, Executive, KernelMode, FALSE, NULL);
    if (g_LogFile == NULL) {
        LogOpen();
    }
    if (g_LogFile != NULL && len > 0) {
        ZwWriteFile(g_LogFile, NULL, NULL, NULL, &iosb, line, (ULONG)len, NULL, NULL);
    }
    KeReleaseMutex(&g_LogLock, FALSE);
}

BOOLEAN BtFileExists(PCWSTR NtPath)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;

    RtlInitUnicodeString(&us, NtPath);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE))) {
        return FALSE;
    }
    ZwClose(h);
    return TRUE;
}

NTSTATUS BtReadWholeFile(PCWSTR NtPath, PUCHAR *OutBuf, PULONG OutSize)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    HANDLE h = NULL;
    PUCHAR buf = NULL;
    NTSTATUS st;
    ULONG sz;

    *OutBuf = NULL;
    *OutSize = 0;

    RtlInitUnicodeString(&us, NtPath);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (2 * 1024 * 1024)) {
        ZwClose(h);
        return NT_SUCCESS(st) ? STATUS_INVALID_FILE_FOR_SECTION : st;
    }

    sz = (ULONG)fsi.EndOfFile.QuadPart;
    buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, SPESBT_POOL_TAG);
    if (buf == NULL) {
        ZwClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, sz, NULL, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st) || iosb.Information != sz) {
        ExFreePoolWithTag(buf, SPESBT_POOL_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }

    *OutBuf = buf;
    *OutSize = sz;
    return STATUS_SUCCESS;
}
