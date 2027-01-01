/******************************Module*Header*******************************\
* Module Name: gta8_log.cxx
*
* Best-effort debug log for the gta8 WDDM display-only driver.
* Appends lines to C:\gta8_gpu.log (same convention as the other gta8
* bring-up drivers).  Logging failures are ignored.
\**************************************************************************/

#include "BDD.hxx"

#pragma code_seg("PAGE")

VOID
Gta8GpuLog(
    _In_z_ _Printf_format_string_ PCSTR Format,
    ...)
{
    PAGED_CODE();

    CHAR Message[512];
    CHAR Line[600];
    va_list Args;

    va_start(Args, Format);
    if (!NT_SUCCESS(RtlStringCbVPrintfA(Message, sizeof(Message), Format, Args)))
    {
        va_end(Args);
        return;
    }
    va_end(Args);

    if (!NT_SUCCESS(RtlStringCbPrintfA(Line, sizeof(Line), "gta8gpu: %s\r\n", Message)))
    {
        return;
    }

    UNICODE_STRING FileName;
    RtlInitUnicodeString(&FileName, L"\\??\\C:\\gta8_gpu.log");

    OBJECT_ATTRIBUTES ObjectAttributes;
    InitializeObjectAttributes(&ObjectAttributes,
                               &FileName,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL,
                               NULL);

    HANDLE FileHandle = NULL;
    IO_STATUS_BLOCK IoStatus;
    NTSTATUS Status = ZwCreateFile(&FileHandle,
                                   FILE_APPEND_DATA | SYNCHRONIZE,
                                   &ObjectAttributes,
                                   &IoStatus,
                                   NULL,
                                   FILE_ATTRIBUTE_NORMAL,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   FILE_OPEN_IF,
                                   FILE_SYNCHRONOUS_IO_NONALERT,
                                   NULL,
                                   0);
    if (!NT_SUCCESS(Status))
    {
        return;
    }

    SIZE_T Length = 0;
    if (NT_SUCCESS(RtlStringCbLengthA(Line, sizeof(Line), &Length)) && Length > 0)
    {
        ZwWriteFile(FileHandle, NULL, NULL, NULL, &IoStatus, Line, (ULONG)Length, NULL, NULL);
    }

    ZwClose(FileHandle);
}
