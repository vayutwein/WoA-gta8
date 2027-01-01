/*
 * files.c - read a firmware file from disk into a buffer of its exact size.
 *
 * FirmwarePath under Device Parameters, if set, is the full path; otherwise
 * FirmwareDir (default \SystemRoot\System32\drivers\gcn) plus the file name.
 */

#include "gta8wcn.h"

NTSTATUS
Gta8LoadFile(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG MaxBytes,
             _Out_ PUCHAR *Data, _Out_ PULONG Length)
{
    DECLARE_UNICODE_STRING_SIZE(dir, 200);
    DECLARE_UNICODE_STRING_SIZE(path, 300);
    UNICODE_STRING valueName;
    WDFKEY key = NULL;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION info;
    HANDLE file = NULL;
    PUCHAR buf = NULL;
    NTSTATUS status;
    BOOLEAN havePath = FALSE;

    *Data = NULL;
    *Length = 0;

    if (NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_READ, &key))) {
        RtlInitUnicodeString(&valueName, L"FirmwarePath");
        if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &valueName, NULL, &path)) && path.Length > 0) {
            havePath = TRUE;
        }
        if (!havePath) {
            RtlInitUnicodeString(&valueName, L"FirmwareDir");
            if (!NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &valueName, NULL, &dir))) {
                dir.Length = 0;
            }
        }
        WdfRegistryClose(key);
    }
    if (!havePath) {
        if (dir.Length == 0) {
            (VOID)RtlUnicodeStringCopyString(&dir, GTA8_DEFAULT_FW_DIR);
        }
        status = RtlUnicodeStringPrintf(&path, L"%wZ\\%ws", &dir, Name);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status)) {
        GTA8_LOG("open %wZ failed 0x%08X", &path, status);
        return status;
    }
    status = ZwQueryInformationFile(file, &iosb, &info, sizeof(info), FileStandardInformation);
    if (NT_SUCCESS(status) && (info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > MaxBytes)) {
        status = STATUS_INVALID_IMAGE_FORMAT;
    }
    if (NT_SUCCESS(status)) {
        buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, (SIZE_T)info.EndOfFile.QuadPart, GTA8_POOL_TAG);
        if (buf == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (NT_SUCCESS(status)) {
        status = ZwReadFile(file, NULL, NULL, NULL, &iosb, buf, (ULONG)info.EndOfFile.QuadPart, NULL, NULL);
        if (NT_SUCCESS(status) && iosb.Information != (ULONG_PTR)info.EndOfFile.QuadPart) {
            status = STATUS_END_OF_FILE;
        }
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(buf, GTA8_POOL_TAG);
            buf = NULL;
        } else {
            *Data = buf;
            *Length = (ULONG)info.EndOfFile.QuadPart;
            GTA8_LOG("%wZ: %lu bytes", &path, *Length);
        }
    }
    ZwClose(file);
    return status;
}
