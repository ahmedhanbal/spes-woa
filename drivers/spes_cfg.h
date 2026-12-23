#pragma once
/*
 * Shared paths and registry configuration helpers for all spes-woa kernel drivers.
 *
 * Standard Windows layout:
 *   Firmware: \SystemRoot\System32\drivers\spes\fw
 *   Logs:     \SystemRoot\Logs\spes
 *
 * Configuration:
 *   HKLM\SYSTEM\CurrentControlSet\Services\<Driver>\Parameters  (REG_DWORD values)
 */

#define SPES_FW_ROOT            L"\\SystemRoot\\System32\\drivers\\spes\\fw"
#define SPES_LOG_DIR            L"\\SystemRoot\\Logs\\spes"
#define SPES_LOG_PATH(FileName) L"\\SystemRoot\\Logs\\spes\\" FileName
#define SPES_SVC_PARAMS(Svc)    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\" Svc L"\\Parameters"

static __inline VOID SpesEnsureDir(_In_ PCWSTR Path)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    RtlInitUnicodeString(&name, Path);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_DIRECTORY,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                FILE_OPEN_IF,
                                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                                NULL, 0))) {
        ZwClose(h);
    }
}

static __inline VOID SpesEnsureLogDir(VOID)
{
    SpesEnsureDir(L"\\SystemRoot\\Logs");
    SpesEnsureDir(SPES_LOG_DIR);
}

static __inline BOOLEAN SpesRegHasDword(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName, _Out_ PULONG OutVal)
{
    UNICODE_STRING keyStr, valStr;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG len = 0;
    BOOLEAN found = FALSE;

    *OutVal = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlInitUnicodeString(&keyStr, KeyPath);
    InitializeObjectAttributes(&oa, &keyStr, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_QUERY_VALUE, &oa))) {
        RtlInitUnicodeString(&valStr, ValueName);
        if (NT_SUCCESS(ZwQueryValueKey(hKey, &valStr, KeyValuePartialInformation, buf, sizeof(buf), &len))) {
            PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
            if (info->Type == REG_DWORD && info->DataLength >= sizeof(ULONG)) {
                *OutVal = *(PULONG)info->Data;
                found = TRUE;
            }
        }
        ZwClose(hKey);
    }
    return found;
}

static __inline ULONG SpesRegGetDword(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName, _In_ ULONG DefaultVal)
{
    ULONG val = 0;
    return SpesRegHasDword(KeyPath, ValueName, &val) ? val : DefaultVal;
}

static __inline BOOLEAN SpesRegSetDword(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName, _In_ ULONG Value)
{
    UNICODE_STRING keyStr, valStr;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlInitUnicodeString(&keyStr, KeyPath);
    InitializeObjectAttributes(&oa, &keyStr, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateKey(&hKey, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }
    RtlInitUnicodeString(&valStr, ValueName);
    st = ZwSetValueKey(hKey, &valStr, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(hKey);
    return NT_SUCCESS(st);
}

static __inline VOID SpesRegDeleteValue(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName)
{
    UNICODE_STRING keyStr, valStr;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    RtlInitUnicodeString(&keyStr, KeyPath);
    InitializeObjectAttributes(&oa, &keyStr, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_SET_VALUE, &oa))) {
        RtlInitUnicodeString(&valStr, ValueName);
        ZwDeleteValueKey(hKey, &valStr);
        ZwClose(hKey);
    }
}

/* Our network addresses, locally administered: 02:53:50 + the low 24 bits of SpesWifi's MacId, Bluetooth one higher.
 * The first start of a release image picks a random even MacId: phones with the same address disturb each other. */
#define SPES_MAC_ID_DEFAULT     0x455311u

static __inline VOID SpesOwnMac(_Out_writes_(6) PUCHAR Mac, _In_ ULONG Add)
{
    ULONG id = SpesRegGetDword(SPES_SVC_PARAMS(L"SpesWifi"), L"MacId", SPES_MAC_ID_DEFAULT) + Add;

    Mac[0] = 0x02;
    Mac[1] = 0x53;
    Mac[2] = 0x50;
    Mac[3] = (UCHAR)(id >> 16);
    Mac[4] = (UCHAR)(id >> 8);
    Mac[5] = (UCHAR)id;
}

static __inline BOOLEAN SpesRegConsumeDword(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName)
{
    ULONG val = 0;

    if (!SpesRegHasDword(KeyPath, ValueName, &val) || val == 0) {
        return FALSE;
    }
    SpesRegDeleteValue(KeyPath, ValueName);
    return TRUE;
}

static __inline BOOLEAN SpesRegGetAscii(_In_ PCWSTR KeyPath, _In_ PCWSTR ValueName,
                                        _Out_writes_(OutSize) PCHAR OutBuf, _In_ ULONG OutSize)
{
    UNICODE_STRING keyStr, valStr;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 128 * sizeof(WCHAR)];
    ULONG len = 0;
    BOOLEAN found = FALSE;

    if (OutSize == 0) {
        return FALSE;
    }
    OutBuf[0] = '\0';
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlInitUnicodeString(&keyStr, KeyPath);
    InitializeObjectAttributes(&oa, &keyStr, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_QUERY_VALUE, &oa))) {
        RtlInitUnicodeString(&valStr, ValueName);
        if (NT_SUCCESS(ZwQueryValueKey(hKey, &valStr, KeyValuePartialInformation, buf, sizeof(buf), &len))) {
            PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
            if ((info->Type == REG_SZ || info->Type == REG_EXPAND_SZ) && info->DataLength >= sizeof(WCHAR)) {
                PCWSTR ws = (PCWSTR)info->Data;
                ULONG wchars = info->DataLength / sizeof(WCHAR);
                ULONG i, o = 0;
                for (i = 0; i < wchars && ws[i] != L'\0' && o + 1 < OutSize; i++) {
                    OutBuf[o++] = (ws[i] < 0x80) ? (CHAR)ws[i] : '?';
                }
                OutBuf[o] = '\0';
                found = (o > 0);
            }
        }
        ZwClose(hKey);
    }
    return found;
}
