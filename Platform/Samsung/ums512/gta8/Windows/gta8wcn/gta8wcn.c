/*
 * gta8wcn.c - Unisoc UWE5622 (SC2355 Marlin3-Lite) SDIO bring-up driver for
 * the Galaxy Tab A8 (SM-X200, UMS512/T618).
 *
 * KMDF 1.33 function driver (Class System) on the SDIO card PDO enumerated
 * by sdbus.sys under the gta8sdio SDIO1 miniport. Everything that talks to
 * the chip runs at PASSIVE_LEVEL on one work item queued from
 * SelfManagedIoInit: Stage 0 reads the bus properties and CCCR, Stage 1
 * enables F1, sets the 840-byte block size, optionally raises the bus clock
 * and reads the chip ID, Stage 2 downloads the firmware, releases the CP,
 * does the sync handshake and the AT commands, Stage 3 sends a loopcheck.
 *
 * All results are written to the device's Device Parameters key (DbgPrint is
 * not available); the bring-up work item flushes the key after each step so
 * that a hang still leaves the last step readable.
 */

#include "gta8wcn.h"
#include "wpa.h"
#include "gta8_ini_main.h"
#include "gta8_ini_aa.h"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD Gta8EvtDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE Gta8EvtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Gta8EvtReleaseHardware;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT Gta8EvtSelfManagedIoInit;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND Gta8EvtSelfManagedIoSuspend;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP Gta8EvtSelfManagedIoCleanup;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL Gta8EvtSurpriseRemoval;
static EVT_WDF_WORKITEM Gta8EvtBringUp;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP Gta8EvtDeviceCleanup;

static VOID EarlyCrumb(_In_ PCSTR Step);
static VOID EarlyCrumbF(_In_ PCSTR Fmt, _In_ ULONG A, _In_ ULONG B);
static VOID Gta8WpaQueueFrame(_In_ PGTA8_DEVICE_CONTEXT Ctx,
                              _In_reads_(Len) const UCHAR *Frame, _In_ ULONG Len);
static VOID Gta8WpaProcessQueue(_In_ PGTA8_DEVICE_CONTEXT Ctx);

/* Called from Gta8NoteDataFrame (inside Gta8ParseRx): only copy the EAPOL
 * frame into the ring. Sending msg2/msg4 and KEY commands happens later from
 * Gta8WpaProcessQueue, outside the parser, because those reuse IoBuf. */
static VOID
Gta8WpaQueueFrame(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(Len) const UCHAR *Frame, _In_ ULONG Len)
{
    ULONG tail = Ctx->WpaQueueTail, head = Ctx->WpaQueueHead, slot;

    if (Len < 14 || Len > sizeof(Ctx->WpaQueue[0])) {
        Ctx->WpaBadFrames++;
        return;
    }
    if (tail - head >= RTL_NUMBER_OF(Ctx->WpaQueue)) {
        Ctx->WpaQueueDrop++;
        return;
    }
    slot = tail % RTL_NUMBER_OF(Ctx->WpaQueue);
    RtlZeroMemory(Ctx->WpaQueue[slot], sizeof(Ctx->WpaQueue[slot]));
    RtlCopyMemory(Ctx->WpaQueue[slot], Frame, Len);
    Ctx->WpaQueueLen[slot] = (UCHAR)Len;
    Ctx->WpaQueueTail = tail + 1;
}

#define GTA8_LE32(p) \
    ((ULONG)(p)[0] | ((ULONG)(p)[1] << 8) | ((ULONG)(p)[2] << 16) | ((ULONG)(p)[3] << 24))

/* Services\gta8wcn\Parameters (EarlyTrace and optional overrides) */
static WCHAR g_ParamsPath[256];
static BOOLEAN g_EarlyReady;

static VOID
Gta8PutLE32(_Out_writes_(4) PUCHAR p, _In_ ULONG v)
{
    p[0] = (UCHAR)(v & 0xFF);
    p[1] = (UCHAR)((v >> 8) & 0xFF);
    p[2] = (UCHAR)((v >> 16) & 0xFF);
    p[3] = (UCHAR)((v >> 24) & 0xFF);
}

/* ------------------------------------------------------------ registry */

NTSTATUS
Gta8OpenDeviceKey(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ACCESS_MASK Access, _Out_ WDFKEY *Key)
{
    return WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, Access,
                                    WDF_NO_OBJECT_ATTRIBUTES, Key);
}

VOID
Gta8PutULong(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG Value)
{
    WDFKEY key;
    UNICODE_STRING n;

    if (NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_WRITE, &key))) {
        RtlInitUnicodeString(&n, Name);
        (VOID)WdfRegistryAssignULong(key, &n, Value);
        WdfRegistryClose(key);
    }
}

VOID
Gta8PutWString(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ PCWSTR Value)
{
    WDFKEY key;
    UNICODE_STRING n, v;

    if (NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_WRITE, &key))) {
        RtlInitUnicodeString(&n, Name);
        RtlInitUnicodeString(&v, Value);
        (VOID)WdfRegistryAssignUnicodeString(key, &n, &v);
        WdfRegistryClose(key);
    }
}

#define GTA8_PUT_CHARS 1024

VOID
Gta8PutString(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ PCSTR Value)
{
    WCHAR buf[GTA8_PUT_CHARS];
    ULONG i;

    for (i = 0; i + 1 < GTA8_PUT_CHARS && Value[i]; i++) {
        CHAR c = Value[i];

        buf[i] = (WCHAR)((c == '\n' || (c >= 0x20 && c < 0x7F)) ? c : '?');
    }
    buf[i] = 0;
    Gta8PutWString(Ctx, Name, buf);
}

static VOID
Gta8PutHex(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_reads_(Len) const UCHAR *Data, _In_ ULONG Len)
{
    static const CHAR hex[] = "0123456789ABCDEF";
    CHAR out[1024];
    ULONG i, p = 0;

    for (i = 0; i < Len && p + 3 < sizeof(out); i++) {
        if (i != 0) {
            out[p++] = ' ';
        }
        out[p++] = hex[(Data[i] >> 4) & 0xF];
        out[p++] = hex[Data[i] & 0xF];
    }
    out[p] = 0;
    Gta8PutString(Ctx, Name, out);
}

/* Optional override from Services\gta8wcn\Parameters (easy to change offline
 * without touching the device's Device Parameters key). */
static BOOLEAN
Gta8QueryServiceULong(_In_ PCWSTR Name, _Out_ PULONG Value)
{
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG len = 0;
    NTSTATUS status;

    if (!g_EarlyReady || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlInitUnicodeString(&path, g_ParamsPath);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_READ, &oa);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, buf, sizeof(buf), &len);
    ZwClose(key);
    if (!NT_SUCCESS(status) || len < FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG) ||
        info->Type != REG_DWORD || info->DataLength < sizeof(ULONG)) {
        return FALSE;
    }
    RtlCopyMemory(Value, info->Data, sizeof(ULONG));
    return TRUE;
}

/* Read a REG_SZ string from Services\gta8wcn\Parameters (SSID/PSK for the
 * bring-up connect test). Non-printable/wide chars are clamped to ASCII. */
static BOOLEAN
Gta8QueryServiceString(_In_ PCWSTR Name, _Out_writes_(Cap) PCHAR Out, _In_ ULONG Cap)
{
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 512];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG len = 0, n = 0, i, wlen;
    NTSTATUS status;
    PWCHAR w;

    if (Cap == 0) {
        return FALSE;
    }
    Out[0] = 0;
    if (!g_EarlyReady || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    RtlInitUnicodeString(&path, g_ParamsPath);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_READ, &oa);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }
    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, buf, sizeof(buf), &len);
    ZwClose(key);
    if (!NT_SUCCESS(status) ||
        len < FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) ||
        (info->Type != REG_SZ && info->Type != REG_EXPAND_SZ) ||
        info->DataLength < sizeof(WCHAR)) {
        return FALSE;
    }
    w = (PWCHAR)info->Data;
    wlen = info->DataLength / sizeof(WCHAR);
    for (i = 0; i < wlen && n + 1 < Cap && w[i] != 0; i++) {
        Out[n++] = (w[i] >= 0x20 && w[i] < 0x7F) ? (CHAR)w[i] : '?';
    }
    Out[n] = 0;
    return n != 0;
}

ULONG
Gta8GetULong(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCWSTR Name, _In_ ULONG Default)
{
    WDFKEY key;
    UNICODE_STRING n;
    ULONG v = Default;

    if (Gta8QueryServiceULong(Name, &v)) {
        return v;
    }
    if (NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_READ, &key))) {
        RtlInitUnicodeString(&n, Name);
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v))) {
            v = Default;
        }
        WdfRegistryClose(key);
    }
    return v;
}

VOID
Gta8Crumb(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCSTR Step)
{
    DECLARE_UNICODE_STRING_SIZE(prev, 128);
    WCHAR step[128];
    UNICODE_STRING n, v;
    WDFKEY key;
    ULONG i;

    GTA8_LOG("%s", Step);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    for (i = 0; i + 1 < RTL_NUMBER_OF(step) && Step[i]; i++) {
        step[i] = (WCHAR)(UCHAR)Step[i];
    }
    step[i] = 0;
    if (!NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_READ | KEY_WRITE, &key))) {
        return;
    }
    RtlInitUnicodeString(&n, L"LastStep");
    if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &n, NULL, &prev))) {
        RtlInitUnicodeString(&v, L"PrevStep");
        (VOID)WdfRegistryAssignUnicodeString(key, &v, &prev);
    }
    RtlInitUnicodeString(&v, step);
    (VOID)WdfRegistryAssignUnicodeString(key, &n, &v);
    RtlInitUnicodeString(&n, L"StepSeq");
    (VOID)WdfRegistryAssignULong(key, &n, (ULONG)InterlockedIncrement(&Ctx->StepSeq));
    if (Ctx->FlushThread == KeGetCurrentThread()) {
        (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    }
    WdfRegistryClose(key);
}

VOID
Gta8DelayMs(_In_ ULONG Ms)
{
    LARGE_INTEGER t;

    t.QuadPart = -10000LL * (LONGLONG)Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static VOID
Gta8FlushDeviceKey(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    WDFKEY key;

    if (Ctx->FlushThread != KeGetCurrentThread()) {
        return;
    }
    if (NT_SUCCESS(Gta8OpenDeviceKey(Ctx, KEY_READ | KEY_WRITE, &key))) {
        (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
        WdfRegistryClose(key);
    }
}

static VOID
Gta8PutAll(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    Gta8PutULong(Ctx, L"StageSeen", Ctx->Stage);
    Gta8PutULong(Ctx, L"ClockKhz", Ctx->ClockKhz);
    Gta8PutULong(Ctx, L"BlockSize", Ctx->BlockSize);
    Gta8PutULong(Ctx, L"SdioConfig", Ctx->SdioConfig);
    Gta8PutULong(Ctx, L"FwLimit", Ctx->FwLimit);
    Gta8PutULong(Ctx, L"Verify", Ctx->Verify);

    Gta8PutULong(Ctx, L"SdOpenStatus", (ULONG)Ctx->SdOpenStatus);
    Gta8PutULong(Ctx, L"FunctionNumberStatus", (ULONG)Ctx->FunctionStatus);
    Gta8PutULong(Ctx, L"FunctionNumber", Ctx->Function);
    Gta8PutULong(Ctx, L"FunctionType", Ctx->FunctionType);
    Gta8PutULong(Ctx, L"MediaState", Ctx->MediaState);
    Gta8PutULong(Ctx, L"BusDriverVersion", Ctx->BusDriverVersion);
    Gta8PutULong(Ctx, L"BusWidth", Ctx->BusWidth);
    Gta8PutULong(Ctx, L"BusClock", Ctx->BusClock);
    Gta8PutULong(Ctx, L"HostBlockLength", Ctx->HostBlockLength);
    Gta8PutULong(Ctx, L"FunctionBlockLength", Ctx->FunctionBlockLength);
    Gta8PutULong(Ctx, L"Fn0BlockLength", Ctx->Fn0BlockLength);

    Gta8PutHex(Ctx, L"Cccr", Ctx->Cccr, 0x15);
    Gta8PutULong(Ctx, L"F1BlockReg", Ctx->F1BlockReg);
    Gta8PutULong(Ctx, L"F1Ready", Ctx->F1Ready);
    Gta8PutULong(Ctx, L"SetBlockLengthStatus", (ULONG)Ctx->SetBlockLengthStatus);
    Gta8PutULong(Ctx, L"FunctionBlockLengthAfter", Ctx->FunctionBlockLengthAfter);
    Gta8PutULong(Ctx, L"F1BlockRegAfter", Ctx->F1BlockRegAfter);
    Gta8PutULong(Ctx, L"BusClockStatus", (ULONG)Ctx->BusClockStatus);
    Gta8PutULong(Ctx, L"BusClockAfter", Ctx->BusClockAfter);
    Gta8PutULong(Ctx, L"ChipIdReg", Ctx->ChipIdReg);
    Gta8PutULong(Ctx, L"ChipIdM3e", Ctx->ChipIdM3e);
    Gta8PutULong(Ctx, L"ChipIdM3l", Ctx->ChipIdM3l);
    Gta8PutULong(Ctx, L"ChipId", Ctx->ChipId);
    Gta8PutULong(Ctx, L"ChipIdFound", Ctx->ChipIdFound);
    Gta8PutULong(Ctx, L"DtReadFallbacks", Ctx->DtReadFallbacks);

    Gta8PutULong(Ctx, L"FileStatus", (ULONG)Ctx->FileStatus);
    Gta8PutULong(Ctx, L"FileSize", Ctx->FileSize);
    Gta8PutULong(Ctx, L"FwFileMagic", Ctx->FwFileMagic);
    Gta8PutULong(Ctx, L"FwLimitUsed", Ctx->FwLimitUsed);
    Gta8PutULong(Ctx, L"FwChunks", Ctx->FwChunks);
    Gta8PutULong(Ctx, L"FwUploaded", Ctx->FwUploaded);
    Gta8PutULong(Ctx, L"FwWriteErrors", Ctx->FwWriteErrors);
    Gta8PutULong(Ctx, L"FwVerifyChecks", Ctx->FwVerifyChecks);
    Gta8PutULong(Ctx, L"FwVerifyErrors", Ctx->FwVerifyErrors);
    Gta8PutULong(Ctx, L"FwVerifyAddr", Ctx->FwVerifyAddr);
    Gta8PutULong(Ctx, L"CpResetBefore", Ctx->CpResetBefore);
    Gta8PutULong(Ctx, L"CpResetAfter", Ctx->CpResetAfter);

    Gta8PutULong(Ctx, L"ConfigWritten", Ctx->ConfigWritten);
    Gta8PutULong(Ctx, L"Sync0First", Ctx->Sync0First);
    Gta8PutULong(Ctx, L"Sync0Last", Ctx->Sync0Last);
    Gta8PutULong(Ctx, L"Sync0Tries", Ctx->Sync0Tries);
    Gta8PutULong(Ctx, L"Sync2Tries", Ctx->Sync2Tries);
    Gta8PutULong(Ctx, L"SyncStateLast", Ctx->SyncStateLast);
    Gta8PutULong(Ctx, L"SyncBlockReads", Ctx->SyncBlockReads);
    Gta8PutULong(Ctx, L"BindCount", Ctx->BindCount);
    Gta8PutULong(Ctx, L"SyncFinalWord", Ctx->SyncFinalWord);
    Gta8PutHex(Ctx, L"SyncFinal", Ctx->SyncFinal, sizeof(Ctx->SyncFinal));

    Gta8PutULong(Ctx, L"MemPd", Ctx->MemPd);
    Gta8PutULong(Ctx, L"PubIntEnBefore", Ctx->PubIntEnBefore);
    Gta8PutULong(Ctx, L"PubIntEnAfter", Ctx->PubIntEnAfter);
    Gta8PutULong(Ctx, L"PubIntEnStatus", Ctx->PubIntEnStatus);
    Gta8PutULong(Ctx, L"MemPdWaitTries", Ctx->MemPdWaitTries);
    Gta8PutULong(Ctx, L"MemPdSts0", Ctx->MemPdSts0);
    Gta8PutULong(Ctx, L"MemPdPresent", Ctx->MemPdPresent);
    Gta8PutULong(Ctx, L"MemPdClrStatus", Ctx->MemPdClrStatus);
    Gta8PutULong(Ctx, L"MemPdFallback", Ctx->MemPdFallback);
    Gta8PutULong(Ctx, L"MemPdBtStart", Ctx->MemPdBtStart);
    Gta8PutULong(Ctx, L"MemPdBtEnd", Ctx->MemPdBtEnd);
    Gta8PutULong(Ctx, L"MemPdWifiStart", Ctx->MemPdWifiStart);
    Gta8PutULong(Ctx, L"MemPdWifiEnd", Ctx->MemPdWifiEnd);
    Gta8PutULong(Ctx, L"MemPdBtSize", Ctx->MemPdBtSize);
    Gta8PutULong(Ctx, L"MemPdWifiSize", Ctx->MemPdWifiSize);
    Gta8PutULong(Ctx, L"MemPdWifiReadStatus", Ctx->MemPdWifiReadStatus);
    Gta8PutULong(Ctx, L"MemPdBtReadStatus", Ctx->MemPdBtReadStatus);
    Gta8PutULong(Ctx, L"MemPdWifiReadBytes", Ctx->MemPdWifiReadBytes);
    Gta8PutULong(Ctx, L"MemPdBtReadBytes", Ctx->MemPdBtReadBytes);
    Gta8PutULong(Ctx, L"MemPdWifiSum", Ctx->MemPdWifiSum);
    Gta8PutULong(Ctx, L"MemPdBtSum", Ctx->MemPdBtSum);
    Gta8PutULong(Ctx, L"MemPdAllocStatus", Ctx->MemPdAllocStatus);
    Gta8PutULong(Ctx, L"MemPdSpinBefore", Ctx->MemPdSpinBefore);
    Gta8PutULong(Ctx, L"MemPdSpinTries", Ctx->MemPdSpinTries);
    Gta8PutULong(Ctx, L"MemPdSpinHeld", Ctx->MemPdSpinHeld);
    Gta8PutULong(Ctx, L"MemPdSpinUnlock", Ctx->MemPdSpinUnlock);
    Gta8PutULong(Ctx, L"MemPdCgg1Before", Ctx->MemPdCgg1Before);
    Gta8PutULong(Ctx, L"MemPdCgg1After", Ctx->MemPdCgg1After);
    Gta8PutULong(Ctx, L"MemPdCgg2Before", Ctx->MemPdCgg2Before);
    Gta8PutULong(Ctx, L"MemPdCgg2After", Ctx->MemPdCgg2After);
    Gta8PutULong(Ctx, L"MemPdSaveIntStatus", Ctx->MemPdSaveIntStatus);
    Gta8PutHex(Ctx, L"WifiHead", Ctx->WifiHead, sizeof(Ctx->WifiHead));
    Gta8PutHex(Ctx, L"BtHead", Ctx->BtHead, sizeof(Ctx->BtHead));

    Gta8PutULong(Ctx, L"RestoreWifi", Ctx->RestoreWifi);
    Gta8PutULong(Ctx, L"RestoreStatus", Ctx->RestoreStatus);
    Gta8PutULong(Ctx, L"RestoreSts0", Ctx->RestoreSts0);
    Gta8PutULong(Ctx, L"RestoreWaitTries", Ctx->RestoreWaitTries);
    Gta8PutULong(Ctx, L"RestoreWriteBytes", Ctx->RestoreWriteBytes);
    Gta8PutULong(Ctx, L"RestoreWriteStatus", Ctx->RestoreWriteStatus);
    Gta8PutULong(Ctx, L"RestoreSpinBefore", Ctx->RestoreSpinBefore);
    Gta8PutULong(Ctx, L"RestoreSpinTries", Ctx->RestoreSpinTries);
    Gta8PutULong(Ctx, L"RestoreCgg1Before", Ctx->RestoreCgg1Before);
    Gta8PutULong(Ctx, L"RestoreCgg1After", Ctx->RestoreCgg1After);
    Gta8PutULong(Ctx, L"RestoreCgg2Before", Ctx->RestoreCgg2Before);
    Gta8PutULong(Ctx, L"RestoreCgg2After", Ctx->RestoreCgg2After);
    Gta8PutULong(Ctx, L"RestoreSpinUnlock", Ctx->RestoreSpinUnlock);
    Gta8PutULong(Ctx, L"RestoreIntStatus", Ctx->RestoreIntStatus);
    Gta8PutULong(Ctx, L"RestoreClrStatus", Ctx->RestoreClrStatus);

    Gta8PutULong(Ctx, L"Cmd52Count", Ctx->Cmd52);
    Gta8PutULong(Ctx, L"Cmd53Count", Ctx->Cmd53);
    Gta8PutULong(Ctx, L"Cmd52Errors", Ctx->Cmd52Errors);
    Gta8PutULong(Ctx, L"Cmd53Errors", Ctx->Cmd53Errors);
    Gta8PutULong(Ctx, L"LastSdStatus", (ULONG)Ctx->LastSdStatus);
    Gta8PutULong(Ctx, L"LastSdArg", Ctx->LastSdArg);
    Gta8PutULong(Ctx, L"LastR5Flags", Ctx->LastR5Flags);

    Gta8PutULong(Ctx, L"TxCount", Ctx->TxCount);
    Gta8PutULong(Ctx, L"TxErrors", Ctx->TxErrors);
    Gta8PutULong(Ctx, L"RxReads", Ctx->RxReads);
    Gta8PutULong(Ctx, L"RxPackets", Ctx->RxPackets);
    Gta8PutULong(Ctx, L"RxLogPkts", Ctx->RxLogPkts);
    Gta8PutULong(Ctx, L"RxAtPkts", Ctx->RxAtPkts);
    Gta8PutULong(Ctx, L"RxOtherPkts", Ctx->RxOtherPkts);
    Gta8PutULong(Ctx, L"RxCorrupt", Ctx->RxCorrupt);
    Gta8PutULong(Ctx, L"RxReadErrors", Ctx->RxReadErrors);
    Gta8PutULong(Ctx, L"RxValidLast", Ctx->RxValidLast);
    Gta8PutULong(Ctx, L"RxNextLast", Ctx->RxNextLast);
    Gta8PutULong(Ctx, L"RxLastChan", Ctx->RxLastChan);
    Gta8PutULong(Ctx, L"RxLastLen", Ctx->RxLastLen);
    Gta8PutULong(Ctx, L"RxEmpty", Ctx->RxEmpty);
    Gta8PutULong(Ctx, L"RxNonZero", Ctx->RxNonZero);
    Gta8PutULong(Ctx, L"RxBadTrailer", Ctx->RxBadTrailer);
    Gta8PutULong(Ctx, L"RxReadLenLast", Ctx->RxReadLenLast);
    Gta8PutULong(Ctx, L"RxSampleRead", Ctx->RxSampleRead);
    Gta8PutULong(Ctx, L"RxSampleLen", Ctx->RxSampleLen);
    Gta8PutULong(Ctx, L"RxSampleA5", Ctx->RxSampleA5);
    Gta8PutULong(Ctx, L"RxFillerHits", Ctx->RxFillerHits);
    Gta8PutHex(Ctx, L"RxSample", Ctx->RxSample, sizeof(Ctx->RxSample));
    Gta8PutHex(Ctx, L"RxTail", Ctx->RxTail, sizeof(Ctx->RxTail));
    Gta8PutULong(Ctx, L"RxLastErrorStatus", (ULONG)Ctx->RxLastErrorStatus);

    Gta8PutULong(Ctx, L"WakeCount", Ctx->WakeCount);
    Gta8PutULong(Ctx, L"WakeTries", Ctx->WakeTries);
    Gta8PutULong(Ctx, L"WakeStatus", Ctx->WakeStatus);
    Gta8PutULong(Ctx, L"WakeFail", Ctx->WakeFail);
    Gta8PutULong(Ctx, L"SlpCtlBefore", Ctx->SlpCtlBefore);
    Gta8PutULong(Ctx, L"SlpCtlAfterWake", Ctx->SlpCtlAfterWake);
    Gta8PutULong(Ctx, L"SlpStsBefore", Ctx->SlpStsBefore);
    Gta8PutULong(Ctx, L"SlpStsAfterWake", Ctx->SlpStsAfterWake);
    Gta8PutULong(Ctx, L"ApIntBefore", Ctx->ApIntBefore);
    Gta8PutULong(Ctx, L"ApIntAfter", Ctx->ApIntAfter);
    Gta8PutULong(Ctx, L"StbbaBeforeTx", Ctx->StbbaBeforeTx);
    Gta8PutULong(Ctx, L"StbbaAfterTx", Ctx->StbbaAfterTx);
    Gta8PutULong(Ctx, L"CpResetAfterTx", Ctx->CpResetAfterTx);
    Gta8PutULong(Ctx, L"SyncAfterTx", Ctx->SyncAfterTx);

    Gta8PutULong(Ctx, L"Cccr04Before", Ctx->Cccr04Before);
    Gta8PutULong(Ctx, L"Cccr04After", Ctx->Cccr04After);
    Gta8PutULong(Ctx, L"Cccr04WriteStatus", Ctx->Cccr04WriteStatus);
    Gta8PutULong(Ctx, L"Cccr05Reads", Ctx->Cccr05Reads);
    Gta8PutULong(Ctx, L"Cccr05First", Ctx->Cccr05First);
    Gta8PutULong(Ctx, L"Cccr05Max", Ctx->Cccr05Max);
    Gta8PutULong(Ctx, L"Cccr05PendSeen", Ctx->Cccr05PendSeen);

    Gta8PutULong(Ctx, L"At1Status", Ctx->At1Status);
    Gta8PutULong(Ctx, L"At1Len", Ctx->At1Len);
    Gta8PutString(Ctx, L"At1Reply", Ctx->At1Reply);
    Gta8PutULong(Ctx, L"At2Status", Ctx->At2Status);
    Gta8PutULong(Ctx, L"At2Len", Ctx->At2Len);
    Gta8PutString(Ctx, L"At2Reply", Ctx->At2Reply);
    Gta8PutULong(Ctx, L"At3Status", Ctx->At3Status);
    Gta8PutULong(Ctx, L"At3Len", Ctx->At3Len);
    Gta8PutString(Ctx, L"At3Reply", Ctx->At3Reply);
    Gta8PutULong(Ctx, L"LoopStatus", Ctx->LoopStatus);
    Gta8PutULong(Ctx, L"LoopLen", Ctx->LoopLen);
    Gta8PutString(Ctx, L"LoopReply", Ctx->LoopReply);
    Gta8PutULong(Ctx, L"WifiSyncStatus", Ctx->WifiSyncStatus);
    Gta8PutULong(Ctx, L"WifiSyncLen", Ctx->WifiSyncLen);
    Gta8PutULong(Ctx, L"WifiSyncCmd", Ctx->WifiSyncCmd);
    Gta8PutULong(Ctx, L"WifiSyncMstime", Ctx->WifiSyncMstime);
    Gta8PutULong(Ctx, L"WifiSyncPlen", Ctx->WifiSyncPlen);
    Gta8PutULong(Ctx, L"WifiSyncHdrCmd", Ctx->WifiSyncHdrCmd);
    Gta8PutULong(Ctx, L"WifiSyncHdrMstime", Ctx->WifiSyncHdrMstime);
    Gta8PutULong(Ctx, L"WifiSyncHdrStatus", Ctx->WifiSyncHdrStatus);
    Gta8PutULong(Ctx, L"WifiSyncHdrType", Ctx->WifiSyncHdrType);
    Gta8PutULong(Ctx, L"WifiSyncHdrRsp", Ctx->WifiSyncHdrRsp);
    Gta8PutULong(Ctx, L"WifiSyncHdrCtx", Ctx->WifiSyncHdrCtx);
    Gta8PutULong(Ctx, L"WifiSyncMainFw", Ctx->WifiSyncMainFw);
    Gta8PutULong(Ctx, L"WifiSyncApiCount", Ctx->WifiSyncApiCount);
    Gta8PutULong(Ctx, L"WifiSyncApiSum", Ctx->WifiSyncApiSum);
    Gta8PutHex(Ctx, L"WifiSyncRaw", Ctx->WifiSyncRaw, sizeof(Ctx->WifiSyncRaw));

    Gta8PutULong(Ctx, L"IniVariant", Ctx->IniVariant);
    Gta8PutULong(Ctx, L"IniRfLen", Ctx->IniRfLen);
    Gta8PutULong(Ctx, L"IniCrc1", Ctx->IniCrc1);
    Gta8PutULong(Ctx, L"IniCrc2", Ctx->IniCrc2);
    Gta8PutULong(Ctx, L"IniCrc3", Ctx->IniCrc3);
    Gta8PutULong(Ctx, L"Ini1Status", Ctx->Ini1Status);
    Gta8PutULong(Ctx, L"Ini1Len", Ctx->Ini1Len);
    Gta8PutULong(Ctx, L"Ini1Plen", Ctx->Ini1Plen);
    Gta8PutULong(Ctx, L"Ini1HdrStatus", Ctx->Ini1HdrStatus);
    Gta8PutULong(Ctx, L"Ini1HdrCmd", Ctx->Ini1HdrCmd);
    Gta8PutULong(Ctx, L"Ini1HdrMstime", Ctx->Ini1HdrMstime);
    Gta8PutULong(Ctx, L"Ini1Mstime", Ctx->Ini1Mstime);
    Gta8PutULong(Ctx, L"Ini2Status", Ctx->Ini2Status);
    Gta8PutULong(Ctx, L"Ini2Len", Ctx->Ini2Len);
    Gta8PutULong(Ctx, L"Ini2Plen", Ctx->Ini2Plen);
    Gta8PutULong(Ctx, L"Ini2HdrStatus", Ctx->Ini2HdrStatus);
    Gta8PutULong(Ctx, L"Ini2HdrCmd", Ctx->Ini2HdrCmd);
    Gta8PutULong(Ctx, L"Ini2HdrMstime", Ctx->Ini2HdrMstime);
    Gta8PutULong(Ctx, L"Ini2Mstime", Ctx->Ini2Mstime);
    Gta8PutULong(Ctx, L"Ini3Status", Ctx->Ini3Status);
    Gta8PutULong(Ctx, L"Ini3Len", Ctx->Ini3Len);
    Gta8PutULong(Ctx, L"Ini3Plen", Ctx->Ini3Plen);
    Gta8PutULong(Ctx, L"Ini3HdrStatus", Ctx->Ini3HdrStatus);
    Gta8PutULong(Ctx, L"Ini3HdrCmd", Ctx->Ini3HdrCmd);
    Gta8PutULong(Ctx, L"Ini3HdrMstime", Ctx->Ini3HdrMstime);
    Gta8PutULong(Ctx, L"Ini3Mstime", Ctx->Ini3Mstime);
    Gta8PutULong(Ctx, L"InfoStatus", Ctx->InfoStatus);
    Gta8PutULong(Ctx, L"InfoLen", Ctx->InfoLen);
    Gta8PutULong(Ctx, L"InfoPlen", Ctx->InfoPlen);
    Gta8PutULong(Ctx, L"InfoHdrCmd", Ctx->InfoHdrCmd);
    Gta8PutULong(Ctx, L"InfoHdrMstime", Ctx->InfoHdrMstime);
    Gta8PutULong(Ctx, L"InfoHdrStatus", Ctx->InfoHdrStatus);
    Gta8PutULong(Ctx, L"InfoMstime", Ctx->InfoMstime);
    Gta8PutULong(Ctx, L"InfoChipModel", Ctx->InfoChipModel);
    Gta8PutULong(Ctx, L"InfoChipVer", Ctx->InfoChipVer);
    Gta8PutULong(Ctx, L"InfoFwVer", Ctx->InfoFwVer);
    Gta8PutULong(Ctx, L"InfoFwStd", Ctx->InfoFwStd);
    Gta8PutULong(Ctx, L"InfoFwCapa", Ctx->InfoFwCapa);
    Gta8PutULong(Ctx, L"InfoMaxSta", Ctx->InfoMaxSta);
    Gta8PutULong(Ctx, L"InfoMaxAcl", Ctx->InfoMaxAcl);
    Gta8PutULong(Ctx, L"InfoMaxMc", Ctx->InfoMaxMc);
    Gta8PutULong(Ctx, L"InfoCredit", Ctx->InfoCredit);
    Gta8PutHex(Ctx, L"InfoMac", Ctx->InfoMac, sizeof(Ctx->InfoMac));
    Gta8PutHex(Ctx, L"InfoRaw", Ctx->InfoRaw, sizeof(Ctx->InfoRaw));

    Gta8PutULong(Ctx, L"OpenStatus", Ctx->OpenStatus);
    Gta8PutULong(Ctx, L"OpenLen", Ctx->OpenLen);
    Gta8PutULong(Ctx, L"OpenPlen", Ctx->OpenPlen);
    Gta8PutULong(Ctx, L"OpenHdrStatus", Ctx->OpenHdrStatus);
    Gta8PutULong(Ctx, L"OpenHdrCmd", Ctx->OpenHdrCmd);
    Gta8PutULong(Ctx, L"OpenHdrMstime", Ctx->OpenHdrMstime);
    Gta8PutULong(Ctx, L"OpenMstime", Ctx->OpenMstime);
    Gta8PutULong(Ctx, L"OpenCommon", Ctx->OpenCommon);
    Gta8PutULong(Ctx, L"OpenCtx", Ctx->OpenCtx);
    Gta8PutULong(Ctx, L"OpenPay0", Ctx->OpenPay0);
    Gta8PutHex(Ctx, L"OpenMac", Ctx->OpenMac, sizeof(Ctx->OpenMac));

    Gta8PutULong(Ctx, L"WifiEvents", Ctx->WifiEvents);
    Gta8PutULong(Ctx, L"WifiEvtCommon", Ctx->WifiEvtCommon);
    Gta8PutULong(Ctx, L"WifiEvtCmd", Ctx->WifiEvtCmd);
    Gta8PutULong(Ctx, L"WifiEvtPlen", Ctx->WifiEvtPlen);
    Gta8PutULong(Ctx, L"WifiEvtMstime", Ctx->WifiEvtMstime);
    Gta8PutULong(Ctx, L"WifiEvtStatus", Ctx->WifiEvtStatus);
    Gta8PutULong(Ctx, L"WifiEvtLen", Ctx->WifiEvtLen);
    Gta8PutHex(Ctx, L"WifiEvtRaw", Ctx->WifiEvtRaw, sizeof(Ctx->WifiEvtRaw));

    Gta8PutULong(Ctx, L"ScanStatus", Ctx->ScanStatus);
    Gta8PutULong(Ctx, L"ScanLen", Ctx->ScanLen);
    Gta8PutULong(Ctx, L"ScanPlen", Ctx->ScanPlen);
    Gta8PutULong(Ctx, L"ScanHdrStatus", Ctx->ScanHdrStatus);
    Gta8PutULong(Ctx, L"ScanHdrCmd", Ctx->ScanHdrCmd);
    Gta8PutULong(Ctx, L"ScanHdrMstime", Ctx->ScanHdrMstime);
    Gta8PutULong(Ctx, L"ScanMstime", Ctx->ScanMstime);
    Gta8PutULong(Ctx, L"ScanState", Ctx->ScanState);
    Gta8PutHex(Ctx, L"ScanReplyRaw", Ctx->ScanReplyRaw, sizeof(Ctx->ScanReplyRaw));
    Gta8PutULong(Ctx, L"ScanEvents", Ctx->ScanEvents);
    Gta8PutULong(Ctx, L"ScanMgmt", Ctx->ScanMgmt);
    Gta8PutULong(Ctx, L"ScanMgmtScan", Ctx->ScanMgmtScan);
    Gta8PutULong(Ctx, L"ScanMgmtOther", Ctx->ScanMgmtOther);
    Gta8PutULong(Ctx, L"ScanDoneSeen", Ctx->ScanDoneSeen);
    Gta8PutULong(Ctx, L"ScanDoneType", Ctx->ScanDoneType);
    Gta8PutULong(Ctx, L"ScanEvtOther", Ctx->ScanEvtOther);
    Gta8PutULong(Ctx, L"ScanEvtCmd", Ctx->ScanEvtCmd);
    Gta8PutULong(Ctx, L"ScanEvtPlen", Ctx->ScanEvtPlen);
    Gta8PutULong(Ctx, L"ScanEvtLen", Ctx->ScanEvtLen);
    Gta8PutHex(Ctx, L"ScanEvtRaw", Ctx->ScanEvtRaw, sizeof(Ctx->ScanEvtRaw));
    Gta8PutULong(Ctx, L"ScanFirstType", Ctx->ScanFirstType);
    Gta8PutULong(Ctx, L"ScanFirstChan", Ctx->ScanFirstChan);
    Gta8PutULong(Ctx, L"ScanFirstSig", Ctx->ScanFirstSig);
    Gta8PutHex(Ctx, L"ScanFirstBssid", Ctx->ScanFirstBssid, sizeof(Ctx->ScanFirstBssid));
    Gta8PutULong(Ctx, L"ScanFirstFrameLen", Ctx->ScanFirstFrameLen);
    Gta8PutULong(Ctx, L"ScanFirstSsidLen", Ctx->ScanFirstSsidLen);
    Gta8PutString(Ctx, L"ScanFirstSsid", Ctx->ScanFirstSsid);
    Gta8PutHex(Ctx, L"ScanFirstFrame", Ctx->ScanFirstFrame, sizeof(Ctx->ScanFirstFrame));

    Gta8PutULong(Ctx, L"MatchFound", Ctx->MatchFound);
    Gta8PutHex(Ctx, L"MatchBssid", Ctx->MatchBssid, sizeof(Ctx->MatchBssid));
    Gta8PutULong(Ctx, L"MatchChan", Ctx->MatchChan);
    Gta8PutULong(Ctx, L"MatchSig", Ctx->MatchSig);
    Gta8PutULong(Ctx, L"MatchFrameLen", Ctx->MatchFrameLen);
    Gta8PutULong(Ctx, L"ConnStatus", Ctx->ConnStatus);
    Gta8PutULong(Ctx, L"ConnLen", Ctx->ConnLen);
    Gta8PutULong(Ctx, L"ConnPlen", Ctx->ConnPlen);
    Gta8PutULong(Ctx, L"ConnHdrStatus", Ctx->ConnHdrStatus);
    Gta8PutULong(Ctx, L"ConnHdrCmd", Ctx->ConnHdrCmd);
    Gta8PutULong(Ctx, L"ConnHdrMstime", Ctx->ConnHdrMstime);
    Gta8PutULong(Ctx, L"ConnMstime", Ctx->ConnMstime);
    Gta8PutULong(Ctx, L"ConnCommon", Ctx->ConnCommon);
    Gta8PutHex(Ctx, L"ConnReplyRaw", Ctx->ConnReplyRaw, sizeof(Ctx->ConnReplyRaw));
    Gta8PutULong(Ctx, L"ConnSecUsed", Ctx->ConnSecUsed);
    Gta8PutULong(Ctx, L"ConnWpaVer", Ctx->ConnWpaVer);
    Gta8PutULong(Ctx, L"ConnPairCipher", Ctx->ConnPairCipher);
    Gta8PutULong(Ctx, L"ConnGroupCipher", Ctx->ConnGroupCipher);
    Gta8PutULong(Ctx, L"ConnAkm", Ctx->ConnAkm);
    Gta8PutHex(Ctx, L"ConnBssid", Ctx->ConnBssid, sizeof(Ctx->ConnBssid));
    Gta8PutULong(Ctx, L"ConnChannel", Ctx->ConnChannel);
    Gta8PutULong(Ctx, L"ConnDoneSeen", Ctx->ConnDoneSeen);
    Gta8PutULong(Ctx, L"ConnEvtStatus", Ctx->ConnEvtStatus);
    Gta8PutULong(Ctx, L"ConnEvtFailCode", Ctx->ConnEvtFailCode);
    Gta8PutHex(Ctx, L"ConnEvtBssid", Ctx->ConnEvtBssid, sizeof(Ctx->ConnEvtBssid));
    Gta8PutULong(Ctx, L"ConnEvtChan", Ctx->ConnEvtChan);
    Gta8PutULong(Ctx, L"ConnEvtSig", Ctx->ConnEvtSig);
    Gta8PutULong(Ctx, L"ConnEvtReqLen", Ctx->ConnEvtReqLen);
    Gta8PutULong(Ctx, L"ConnEvtRespLen", Ctx->ConnEvtRespLen);
    Gta8PutULong(Ctx, L"ConnEvtBeaLen", Ctx->ConnEvtBeaLen);
    Gta8PutULong(Ctx, L"ConnEvtLen", Ctx->ConnEvtLen);
    Gta8PutHex(Ctx, L"ConnEvtRaw", Ctx->ConnEvtRaw, sizeof(Ctx->ConnEvtRaw));
    Gta8PutULong(Ctx, L"ConnReqRawLen", Ctx->ConnReqRawLen);
    Gta8PutULong(Ctx, L"ConnRespRawLen", Ctx->ConnRespRawLen);
    Gta8PutULong(Ctx, L"ConnBeaRawLen", Ctx->ConnBeaRawLen);
    Gta8PutHex(Ctx, L"ConnReqRaw", Ctx->ConnReqRaw, sizeof(Ctx->ConnReqRaw));
    Gta8PutHex(Ctx, L"ConnRespRaw", Ctx->ConnRespRaw, sizeof(Ctx->ConnRespRaw));
    Gta8PutHex(Ctx, L"ConnBeaRaw", Ctx->ConnBeaRaw, sizeof(Ctx->ConnBeaRaw));

    Gta8PutULong(Ctx, L"SetIeStatus", Ctx->SetIeStatus);
    Gta8PutULong(Ctx, L"SetIeLen", Ctx->SetIeLen);
    Gta8PutULong(Ctx, L"SetIePlen", Ctx->SetIePlen);
    Gta8PutULong(Ctx, L"SetIeHdrStatus", Ctx->SetIeHdrStatus);
    Gta8PutULong(Ctx, L"SetIeHdrCmd", Ctx->SetIeHdrCmd);
    Gta8PutULong(Ctx, L"SetIeHdrMstime", Ctx->SetIeHdrMstime);
    Gta8PutULong(Ctx, L"SetIeMstime", Ctx->SetIeMstime);
    Gta8PutULong(Ctx, L"SetIeDataLen", Ctx->SetIeDataLen);
    Gta8PutHex(Ctx, L"SetIeReplyRaw", Ctx->SetIeReplyRaw, sizeof(Ctx->SetIeReplyRaw));

    Gta8PutULong(Ctx, L"LutEvents", Ctx->LutEvents);
    Gta8PutULong(Ctx, L"LutAction", Ctx->LutAction);
    Gta8PutULong(Ctx, L"LutIndex", Ctx->LutIndex);
    Gta8PutULong(Ctx, L"LutCtx", Ctx->LutCtx);
    Gta8PutULong(Ctx, L"LutHt", Ctx->LutHt);
    Gta8PutULong(Ctx, L"LutVht", Ctx->LutVht);
    Gta8PutULong(Ctx, L"LutValid", Ctx->LutValid);
    Gta8PutHex(Ctx, L"LutRa", Ctx->LutRa, sizeof(Ctx->LutRa));
    Gta8PutULong(Ctx, L"FlowEvents", Ctx->FlowEvents);
    Gta8PutULong(Ctx, L"Flow0", Ctx->Flow0);
    Gta8PutULong(Ctx, L"Flow1", Ctx->Flow1);
    Gta8PutULong(Ctx, L"Flow2", Ctx->Flow2);
    Gta8PutULong(Ctx, L"Flow3", Ctx->Flow3);
    Gta8PutULong(Ctx, L"DataTxCnt", Ctx->DataTxCnt);
    Gta8PutULong(Ctx, L"DataTxOk", Ctx->DataTxOk);
    Gta8PutULong(Ctx, L"DataTxErr", Ctx->DataTxErr);
    Gta8PutULong(Ctx, L"DataTxStatus", Ctx->DataTxStatus);
    Gta8PutULong(Ctx, L"DataTxLen", Ctx->DataTxLen);
    Gta8PutULong(Ctx, L"DataTxLut", Ctx->DataTxLut);
    Gta8PutULong(Ctx, L"DataRxPkts", Ctx->DataRxPkts);
    Gta8PutULong(Ctx, L"DataRxBad", Ctx->DataRxBad);
    Gta8PutULong(Ctx, L"DataRxFirstWord", Ctx->DataRxFirstWord);
    Gta8PutULong(Ctx, L"DataRxCtx", Ctx->DataRxCtx);
    Gta8PutULong(Ctx, L"DataRxOff", Ctx->DataRxOff);
    Gta8PutULong(Ctx, L"DataRxLen", Ctx->DataRxLen);
    Gta8PutULong(Ctx, L"DataRxProto", Ctx->DataRxProto);
    Gta8PutULong(Ctx, L"DataRxDone", Ctx->DataRxDone);
    Gta8PutHex(Ctx, L"DataRxDst", Ctx->DataRxDst, sizeof(Ctx->DataRxDst));
    Gta8PutHex(Ctx, L"DataRxSrc", Ctx->DataRxSrc, sizeof(Ctx->DataRxSrc));
    Gta8PutHex(Ctx, L"DataRxRaw", Ctx->DataRxRaw, sizeof(Ctx->DataRxRaw));
    Gta8PutHex(Ctx, L"DataRxFrame", Ctx->DataRxFrame, sizeof(Ctx->DataRxFrame));
    Gta8PutULong(Ctx, L"ArpReplySeen", Ctx->ArpReplySeen);
    Gta8PutULong(Ctx, L"ArpReplyIp", Ctx->ArpReplyIp);

    Gta8PutULong(Ctx, L"WpaState", Ctx->WpaState);
    Gta8PutULong(Ctx, L"WpaResult", Ctx->WpaResult);
    Gta8PutULong(Ctx, L"WpaStartMs", Ctx->WpaStartMs);
    Gta8PutULong(Ctx, L"WpaMsg3Version", Ctx->WpaMsg3Version);
    Gta8PutULong(Ctx, L"WpaEncrypted", Ctx->WpaEncrypted);
    Gta8PutULong(Ctx, L"WpaPmkKind", Ctx->WpaPmkKind);
    Gta8PutULong(Ctx, L"WpaPmkOk", Ctx->WpaPmkOk);
    Gta8PutULong(Ctx, L"WpaMsg1Seen", Ctx->WpaMsg1Seen);
    Gta8PutULong(Ctx, L"WpaMsg1Count", Ctx->WpaMsg1Count);
    Gta8PutULong(Ctx, L"WpaMsg1KeyInfo", Ctx->WpaMsg1KeyInfo);
    Gta8PutULong(Ctx, L"WpaMsg1KeyLen", Ctx->WpaMsg1KeyLen);
    Gta8PutULong(Ctx, L"WpaMsg1KdLen", Ctx->WpaMsg1KdLen);
    Gta8PutULong(Ctx, L"WpaMsg1Len", Ctx->WpaMsg1Len);
    Gta8PutULong(Ctx, L"WpaMsg1ReplayLo", Ctx->WpaMsg1ReplayLo);
    Gta8PutULong(Ctx, L"WpaMsg1ReplayHi", Ctx->WpaMsg1ReplayHi);
    Gta8PutHex(Ctx, L"WpaAnonce", Ctx->WpaAnonce, sizeof(Ctx->WpaAnonce));
    Gta8PutHex(Ctx, L"WpaSNonce", Ctx->WpaSNonce, sizeof(Ctx->WpaSNonce));
    Gta8PutULong(Ctx, L"WpaPtkOk", Ctx->WpaPtkOk);
    Gta8PutULong(Ctx, L"WpaMsg2Count", Ctx->WpaMsg2Count);
    Gta8PutULong(Ctx, L"WpaMsg2Len", Ctx->WpaMsg2Len);
    Gta8PutULong(Ctx, L"WpaMsg2TxStatus", Ctx->WpaMsg2TxStatus);
    Gta8PutHex(Ctx, L"WpaMsg2Mic", Ctx->WpaMsg2Mic, sizeof(Ctx->WpaMsg2Mic));
    Gta8PutULong(Ctx, L"WpaMsg3Seen", Ctx->WpaMsg3Seen);
    Gta8PutULong(Ctx, L"WpaMsg3Count", Ctx->WpaMsg3Count);
    Gta8PutULong(Ctx, L"WpaMsg3KeyInfo", Ctx->WpaMsg3KeyInfo);
    Gta8PutULong(Ctx, L"WpaMsg3KeyLen", Ctx->WpaMsg3KeyLen);
    Gta8PutULong(Ctx, L"WpaMsg3KdLen", Ctx->WpaMsg3KdLen);
    Gta8PutULong(Ctx, L"WpaMsg3Len", Ctx->WpaMsg3Len);
    Gta8PutULong(Ctx, L"WpaMsg3ReplayLo", Ctx->WpaMsg3ReplayLo);
    Gta8PutULong(Ctx, L"WpaMsg3ReplayHi", Ctx->WpaMsg3ReplayHi);
    Gta8PutULong(Ctx, L"WpaMsg3MicOk", Ctx->WpaMsg3MicOk);
    Gta8PutHex(Ctx, L"WpaMsg3MicRecv", Ctx->WpaMsg3MicRecv, sizeof(Ctx->WpaMsg3MicRecv));
    Gta8PutHex(Ctx, L"WpaMsg3MicCalc", Ctx->WpaMsg3MicCalc, sizeof(Ctx->WpaMsg3MicCalc));
    Gta8PutULong(Ctx, L"WpaUnwrapStatus", Ctx->WpaUnwrapStatus);
    Gta8PutULong(Ctx, L"WpaUnwrapLen", Ctx->WpaUnwrapLen);
    Gta8PutULong(Ctx, L"WpaKdeCount", Ctx->WpaKdeCount);
    Gta8PutULong(Ctx, L"WpaKdeType", Ctx->WpaKdeType);
    Gta8PutULong(Ctx, L"WpaGtkKeyId", Ctx->WpaGtkKeyId);
    Gta8PutULong(Ctx, L"WpaGtkLen", Ctx->WpaGtkLen);
    Gta8PutULong(Ctx, L"WpaGtkKdeLen", Ctx->WpaGtkKdeLen);
    Gta8PutHex(Ctx, L"WpaKdeHead", Ctx->WpaKdeHead, sizeof(Ctx->WpaKdeHead));
    Gta8PutULong(Ctx, L"WpaKeyPtStatus", Ctx->WpaKeyPtStatus);
    Gta8PutULong(Ctx, L"WpaKeyGtStatus", Ctx->WpaKeyGtStatus);
    Gta8PutULong(Ctx, L"WpaKeyDefStatus", Ctx->WpaKeyDefStatus);
    Gta8PutULong(Ctx, L"WpaMsg4Count", Ctx->WpaMsg4Count);
    Gta8PutULong(Ctx, L"WpaMsg4Len", Ctx->WpaMsg4Len);
    Gta8PutHex(Ctx, L"WpaMsg4Mic", Ctx->WpaMsg4Mic, sizeof(Ctx->WpaMsg4Mic));
    Gta8PutULong(Ctx, L"WpaMsg4TxStatus", Ctx->WpaMsg4TxStatus);
    Gta8PutULong(Ctx, L"WpaHandshakeMs", Ctx->WpaHandshakeMs);
    Gta8PutULong(Ctx, L"WpaLut", Ctx->WpaLut);
    Gta8PutULong(Ctx, L"WpaQueueDrop", Ctx->WpaQueueDrop);
    Gta8PutULong(Ctx, L"WpaBadFrames", Ctx->WpaBadFrames);
    Gta8PutULong(Ctx, L"WpaEapolRx", Ctx->WpaEapolRx);

    Gta8PutULong(Ctx, L"ConnPsk", Ctx->ConnPsk);
    Gta8PutULong(Ctx, L"ConnPskUsed", Ctx->ConnPskUsed);
    Gta8PutULong(Ctx, L"Rx24Pkts", Ctx->Rx24Pkts);
    Gta8PutULong(Ctx, L"Rx24Special", Ctx->Rx24Special);
    Gta8PutULong(Ctx, L"Rx24Bad", Ctx->Rx24Bad);
    Gta8PutULong(Ctx, L"Rx24Eapol", Ctx->Rx24Eapol);
    Gta8PutULong(Ctx, L"Rx24Arp", Ctx->Rx24Arp);
    Gta8PutULong(Ctx, L"Rx24AtConnectDone", Ctx->Rx24AtConnectDone);
    Gta8PutULong(Ctx, L"Rx24AtStage9", Ctx->Rx24AtStage9);
    Gta8PutULong(Ctx, L"Rx24EapolAtStage9", Ctx->Rx24EapolAtStage9);
    Gta8PutULong(Ctx, L"Rx24FirstWord", Ctx->Rx24FirstWord);
    Gta8PutULong(Ctx, L"Rx24LastWord", Ctx->Rx24LastWord);
    Gta8PutULong(Ctx, L"Rx24FirstLen", Ctx->Rx24FirstLen);
    Gta8PutULong(Ctx, L"Rx24LastLen", Ctx->Rx24LastLen);
    Gta8PutULong(Ctx, L"Rx24FirstOff", Ctx->Rx24FirstOff);
    Gta8PutULong(Ctx, L"Rx24LastOff", Ctx->Rx24LastOff);
    Gta8PutULong(Ctx, L"Rx24FirstProto", Ctx->Rx24FirstProto);
    Gta8PutULong(Ctx, L"Rx24EapolLen", Ctx->Rx24EapolLen);
    Gta8PutULong(Ctx, L"Rx24PuhIdx", Ctx->Rx24PuhIdx);
    Gta8PutHex(Ctx, L"Rx24FirstRaw", Ctx->Rx24FirstRaw, sizeof(Ctx->Rx24FirstRaw));
    Gta8PutHex(Ctx, L"Rx24LastRaw", Ctx->Rx24LastRaw, sizeof(Ctx->Rx24LastRaw));
    Gta8PutHex(Ctx, L"Rx24EapolFrame", Ctx->Rx24EapolFrame, sizeof(Ctx->Rx24EapolFrame));
    Gta8PutHex(Ctx, L"Rx24EapolLast", Ctx->Rx24EapolLast, sizeof(Ctx->Rx24EapolLast));
    Gta8PutHex(Ctx, L"Rx24PuhRaw", Ctx->Rx24PuhRaw, sizeof(Ctx->Rx24PuhRaw));
    Gta8PutULong(Ctx, L"Rx24Type2", Ctx->Rx24Type2);
    Gta8PutULong(Ctx, L"Rx24SpecPkts", Ctx->Rx24SpecPkts);
    Gta8PutULong(Ctx, L"Rx24SpecBad", Ctx->Rx24SpecBad);
    Gta8PutULong(Ctx, L"Rx24SpecWord", Ctx->Rx24SpecWord);
    Gta8PutULong(Ctx, L"Rx24SpecOff", Ctx->Rx24SpecOff);
    Gta8PutULong(Ctx, L"Rx24SpecLen", Ctx->Rx24SpecLen);
    Gta8PutULong(Ctx, L"Rx24SpecShort", Ctx->Rx24SpecShort);
    Gta8PutULong(Ctx, L"Rx24SpecFlags", Ctx->Rx24SpecFlags);
    Gta8PutULong(Ctx, L"Rx24SpecW8", Ctx->Rx24SpecW8);
    Gta8PutULong(Ctx, L"Rx24SpecW9", Ctx->Rx24SpecW9);
    Gta8PutULong(Ctx, L"Rx24SpecW10", Ctx->Rx24SpecW10);
    Gta8PutULong(Ctx, L"Rx24SpecW11", Ctx->Rx24SpecW11);
    Gta8PutULong(Ctx, L"Rx24SpecW12", Ctx->Rx24SpecW12);
    Gta8PutULong(Ctx, L"Rx24SpecW13", Ctx->Rx24SpecW13);
    Gta8PutULong(Ctx, L"Rx24SpecEapol", Ctx->Rx24SpecEapol);
    Gta8PutULong(Ctx, L"Rx24SpecEapolLen", Ctx->Rx24SpecEapolLen);
    Gta8PutULong(Ctx, L"Rx24SpecArp", Ctx->Rx24SpecArp);
    Gta8PutULong(Ctx, L"Rx24SpecLastWord", Ctx->Rx24SpecLastWord);
    Gta8PutULong(Ctx, L"Rx24SpecLastOff", Ctx->Rx24SpecLastOff);
    Gta8PutULong(Ctx, L"Rx24SpecLastLen", Ctx->Rx24SpecLastLen);
    Gta8PutULong(Ctx, L"Rx24SpecLastShort", Ctx->Rx24SpecLastShort);
    Gta8PutULong(Ctx, L"Rx24SpecAtConnectDone", Ctx->Rx24SpecAtConnectDone);
    Gta8PutULong(Ctx, L"Rx24SpecAtStage9", Ctx->Rx24SpecAtStage9);
    Gta8PutULong(Ctx, L"FlowRsvdEvents", Ctx->FlowRsvdEvents);
    Gta8PutULong(Ctx, L"FlowRsvd0", Ctx->FlowRsvd0);
    Gta8PutULong(Ctx, L"FlowRsvd1", Ctx->FlowRsvd1);
    Gta8PutULong(Ctx, L"FlowRsvd2", Ctx->FlowRsvd2);
    Gta8PutULong(Ctx, L"FlowRsvd3", Ctx->FlowRsvd3);
    Gta8PutHex(Ctx, L"Rx24SpecFirstRaw", Ctx->Rx24SpecFirstRaw, sizeof(Ctx->Rx24SpecFirstRaw));
    Gta8PutHex(Ctx, L"Rx24SpecLastRaw", Ctx->Rx24SpecLastRaw, sizeof(Ctx->Rx24SpecLastRaw));
    Gta8PutHex(Ctx, L"Rx24SpecFirstFrame", Ctx->Rx24SpecFirstFrame, sizeof(Ctx->Rx24SpecFirstFrame));
    Gta8PutHex(Ctx, L"Rx24SpecLastFrame", Ctx->Rx24SpecLastFrame, sizeof(Ctx->Rx24SpecLastFrame));
    Gta8PutHex(Ctx, L"Rx24SpecEapolFrame", Ctx->Rx24SpecEapolFrame, sizeof(Ctx->Rx24SpecEapolFrame));
    Gta8PutHex(Ctx, L"Rx24SpecEapolLast", Ctx->Rx24SpecEapolLast, sizeof(Ctx->Rx24SpecEapolLast));
}

static VOID
Gta8Fail(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ PCSTR Step, _In_ LONG Error)
{
    CHAR msg[128];

    if (NT_SUCCESS(RtlStringCbPrintfA(msg, sizeof(msg), "failed: %s (%d)", Step, Error))) {
        Gta8PutString(Ctx, L"FwState", msg);
        Gta8Crumb(Ctx, msg);
    }
    Gta8PutULong(Ctx, L"LastError", (ULONG)Error);
    Gta8PutULong(Ctx, L"ErrorDetail", Ctx->LastSdStatus);
}

/* ------------------------------------------------------------ SDIO helpers */

static int
Gta8ReadCccr(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_ UCHAR *Val)
{
    *Val = 0;
    return Gta8Cmd52(Ctx, 0, Addr, FALSE, Val);
}

static int
Gta8WriteCccr(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _In_ UCHAR Val)
{
    UCHAR v = Val;

    return Gta8Cmd52(Ctx, 0, Addr, TRUE, &v);
}

static int
Gta8ReadFn0U16(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_ USHORT *Val)
{
    UCHAR lo = 0, hi = 0;

    if (Gta8ReadCccr(Ctx, Addr, &lo) != 0 || Gta8ReadCccr(Ctx, Addr + 1, &hi) != 0) {
        *Val = 0;
        return -1;
    }
    *Val = (USHORT)(lo | ((USHORT)hi << 8));
    return 0;
}

static int
Gta8ReadFn0U32(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_ PULONG Val)
{
    ULONG v = 0;
    ULONG i;
    int err = 0;

    for (i = 0; i < 4; i++) {
        UCHAR b = 0;

        if (Gta8ReadCccr(Ctx, Addr + i, &b) != 0) {
            err = -1;
        }
        v |= ((ULONG)b) << (8 * i);
    }
    *Val = v;
    return err ? -1 : 0;
}

/* Wake the CP: clear CP_SLP_CTL (F0 0x1A2) and poll BTWF_SLP_STS (F0 0x148)
 * until bits 7:4 leave the sleep/wait values, for at most 30 ms. */
static int
Gta8WakeChip(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR ctl = 0, sts = 0;
    ULONG tries = 0;
    ULONGLONG deadline;

    Ctx->WakeCount++;
    if (Gta8ReadCccr(Ctx, 0x1A2, &ctl) == 0) {
        Ctx->SlpCtlBefore = ctl;
    }
    if (Gta8ReadCccr(Ctx, 0x148, &sts) == 0) {
        Ctx->SlpStsBefore = sts;
    }
    (VOID)Gta8WriteCccr(Ctx, 0x1A2, 0x00);
    if (Gta8ReadCccr(Ctx, 0x1A2, &ctl) == 0) {
        Ctx->SlpCtlAfterWake = ctl;
    }
    deadline = KeQueryInterruptTime() + 30ULL * 10000ULL;
    while (1) {
        if (Gta8ReadCccr(Ctx, 0x148, &sts) == 0) {
            UCHAR s = (UCHAR)(sts & 0xF0);

            Ctx->SlpStsAfterWake = sts;
            if (s != 0x00 && s != 0x10 && s != 0x20 && s != 0x30 && s != 0x40) {
                Ctx->WakeTries = tries + 1;
                Ctx->WakeStatus = 0;
                return 0;
            }
        }
        tries++;
        if (KeQueryInterruptTime() >= deadline) {
            break;
        }
        Gta8DelayMs(1);
    }
    Ctx->WakeTries = tries;
    Ctx->WakeStatus = 1;
    Ctx->WakeFail++;
    return -1;
}

static VOID
Gta8AbortIo(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    (VOID)Gta8WriteCccr(Ctx, 0x06, 0x01);
}

static int
Gta8DtSetAddr(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr)
{
    UCHAR b;
    int err = 0;

    b = (UCHAR)(Addr & 0xFF);
    err |= Gta8Cmd52(Ctx, 0, 0x15C, TRUE, &b);
    b = (UCHAR)((Addr >> 8) & 0xFF);
    err |= Gta8Cmd52(Ctx, 0, 0x15D, TRUE, &b);
    b = (UCHAR)((Addr >> 16) & 0xFF);
    err |= Gta8Cmd52(Ctx, 0, 0x15E, TRUE, &b);
    b = (UCHAR)((Addr >> 24) & 0xFF);
    err |= Gta8Cmd52(Ctx, 0, 0x15F, TRUE, &b);
    return err ? -1 : 0;
}

/* Read 64 bytes from a chip address (short CMD53 reads return zero on this
 * SDHCI; 64/512-byte DMA-aligned reads work). If the 64-byte read is all
 * zero, retry with 512 bytes. */
static int
Gta8DtRead64(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_writes_(64) PUCHAR Out)
{
    int r, i;
    BOOLEAN allzero = TRUE;

    if (Gta8DtSetAddr(Ctx, Addr) != 0) {
        return -1;
    }
    r = Gta8Cmd53(Ctx, 1, 0x0F, TRUE, FALSE, FALSE, Ctx->IoBuf, 64);
    if (r != 0) {
        return -1;
    }
    RtlCopyMemory(Out, Ctx->IoBuf, 64);
    for (i = 0; i < 64; i++) {
        if (Out[i] != 0) {
            allzero = FALSE;
            break;
        }
    }
    if (!allzero) {
        return 0;
    }
    if (Gta8DtSetAddr(Ctx, Addr) != 0) {
        return 0;
    }
    if (Gta8Cmd53(Ctx, 1, 0x0F, TRUE, FALSE, FALSE, Ctx->IoBuf, 512) == 0) {
        Ctx->DtReadFallbacks++;
        RtlCopyMemory(Out, Ctx->IoBuf, 64);
    }
    return 0;
}

static int
Gta8Readl(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_ ULONG *Val)
{
    UCHAR tmp[64];

    *Val = 0;
    if (Gta8DtRead64(Ctx, Addr, tmp) != 0) {
        return -1;
    }
    *Val = GTA8_LE32(tmp);
    return 0;
}

static int
Gta8DtWrite(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _In_reads_(Len) const UCHAR *Data, _In_ ULONG Len)
{
    if (Len == 0 || Len > 512) {
        return -1;
    }
    RtlCopyMemory(Ctx->IoBuf, Data, Len);
    if (Gta8DtSetAddr(Ctx, Addr) != 0) {
        return -1;
    }
    return Gta8Cmd53(Ctx, 1, 0x0F, TRUE, TRUE, FALSE, Ctx->IoBuf, Len);
}

static int
Gta8Writel(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _In_ ULONG Val)
{
    UCHAR b[4];

    Gta8PutLE32(b, Val);
    return Gta8DtWrite(Ctx, Addr, b, 4);
}

/* Direct-window block read of arbitrary length into paged memory. Each
 * chunk is read through Ctx->IoBuf in 512-byte CMD53 transfers (the short
 * read path on this SDHCI returns zeros); the direct address is re-armed
 * before every 512-byte transfer. */
static int
Gta8DtReadBuf(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _Out_writes_(Len) PUCHAR Out, _In_ ULONG Len)
{
    ULONG done = 0;

    while (done < Len) {
        ULONG avail = (ULONG)Ctx->IoBufSize;
        ULONG part = Len - done;
        ULONG off = 0;

        if (part > avail) {
            part = avail;
        }
        while (off < part) {
            ULONG chunk = part - off;

            if (chunk > 512) {
                chunk = 512;
            }
            if (Gta8DtSetAddr(Ctx, Addr + done + off) != 0) {
                return -1;
            }
            if (Gta8Cmd53(Ctx, 1, 0x0F, TRUE, FALSE, FALSE, Ctx->IoBuf + off, chunk) != 0) {
                return -1;
            }
            off += chunk;
        }
        RtlCopyMemory(Out + done, Ctx->IoBuf, part);
        done += part;
    }
    return 0;
}

/* Direct-window block write of arbitrary length from paged memory. */
static int
Gta8DtWriteBuf(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _In_reads_(Len) const UCHAR *Data, _In_ ULONG Len)
{
    ULONG done = 0;

    while (done < Len) {
        ULONG chunk = Len - done;

        if (chunk > 512) {
            chunk = 512;
        }
        RtlCopyMemory(Ctx->IoBuf, Data + done, chunk);
        if (Gta8DtSetAddr(Ctx, Addr + done) != 0) {
            return -1;
        }
        if (Gta8Cmd53(Ctx, 1, 0x0F, TRUE, TRUE, FALSE, Ctx->IoBuf, chunk) != 0) {
            return -1;
        }
        done += chunk;
    }
    return 0;
}

/* Poll one fn0 AON byte register until Mask is set, for at most TimeoutMs. */
static int
Gta8PollFn0Bit(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG Addr, _In_ UCHAR Mask,
               _Out_opt_ PUCHAR Val, _Out_ PULONG Tries, _In_ ULONG TimeoutMs)
{
    ULONGLONG deadline = KeQueryInterruptTime() + (ULONGLONG)TimeoutMs * 10000ULL;
    ULONG t = 0;
    UCHAR v = 0;

    while (1) {
        if (Gta8ReadCccr(Ctx, Addr, &v) == 0) {
            t++;
            if ((v & Mask) == Mask) {
                if (Val != NULL) {
                    *Val = v;
                }
                *Tries = t;
                return 0;
            }
        }
        if (KeQueryInterruptTime() >= deadline) {
            break;
        }
        Gta8DelayMs(5);
    }
    if (Val != NULL) {
        *Val = v;
    }
    *Tries = t;
    return -1;
}

/* Linux CONFIG_MEM_PD / mem_pd_save_bin() for Marlin3-Lite (UWE5622):
 * after the sync handshake the stock firmware raises PUB_INT_STS0 bit 0
 * (memory save bin) and spins. The host must save the BT and Wi-Fi RAM
 * images, power those RAMs down through the BTWF CGG registers, and reply
 * AP_INT_CP0 bit 3 (save CP memory). Without this the CP never services
 * the AT channels. The saved images stay in WifiMem/BtMem for the restore
 * (mem_pd_mgr(MARLIN_WIFI/BLUETOOTH, 1)) before Wi-Fi/BT is started. */
/* Cold-boot fallback: the Wi-Fi/BT RAM images are the sections embedded in
 * wcnmodem.bin (the same layout the stock firmware reports in SYNC after a
 * warm boot). Offsets are relative to the uploaded image base GTA8_FW_ADDR. */
#define GTA8_FW_WIFI_OFF   0x00020000UL
#define GTA8_FW_WIFI_SIZE  0x00070000UL
#define GTA8_FW_BT_OFF     0x000A8000UL
#define GTA8_FW_BT_SIZE    0x00036200UL

static VOID
Gta8MemPdSave(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(FwLen) const UCHAR *Fw, _In_ ULONG FwLen)
{
    UCHAR sts = 0;
    ULONG tries = 0;
    ULONG btStart, btEnd, wifiStart, wifiEnd;
    int r;

    if (Ctx->MemPd == 0) {
        return;
    }
    Gta8Crumb(Ctx, "stage 2: mem_pd wait save_bin");
    r = Gta8PollFn0Bit(Ctx, GTA8_FN0_PUB_INT_STS0, 0x01, &sts, &tries, 2000);
    Ctx->MemPdSts0 = sts;
    Ctx->MemPdWaitTries = tries;
    if (r != 0) {
        Ctx->MemPdPresent = 0;
        Gta8Crumb(Ctx, "stage 2: mem_pd not present");
        return;
    }
    Ctx->MemPdPresent = 1;
    Ctx->MemPdClrStatus = (Gta8WriteCccr(Ctx, GTA8_FN0_PUB_INT_CLR0, 0x01) == 0) ? 0 : 1;
    Gta8Crumb(Ctx, "stage 2: mem_pd save_bin seen");

    btStart = GTA8_LE32(Ctx->SyncFinal + 4);
    btEnd = GTA8_LE32(Ctx->SyncFinal + 8);
    wifiStart = GTA8_LE32(Ctx->SyncFinal + 12);
    wifiEnd = GTA8_LE32(Ctx->SyncFinal + 16);
    Ctx->MemPdBtStart = btStart + GTA8_CP_BASE;
    Ctx->MemPdBtEnd = btEnd + GTA8_CP_BASE;
    Ctx->MemPdWifiStart = wifiStart + GTA8_CP_BASE;
    Ctx->MemPdWifiEnd = wifiEnd + GTA8_CP_BASE;
    if (btEnd > btStart && btEnd - btStart <= GTA8_MEM_MAX_SIZE) {
        Ctx->MemPdBtSize = btEnd - btStart;
    }
    if (wifiEnd > wifiStart && wifiEnd - wifiStart <= GTA8_MEM_MAX_SIZE) {
        Ctx->MemPdWifiSize = wifiEnd - wifiStart;
    }
    /* Cold boot: the CP has not populated the SYNC ranges yet. Fall back to
     * the Wi-Fi/BT sections of the firmware we just uploaded. */
    if (Ctx->MemPdWifiSize == 0 && Fw != NULL &&
        FwLen >= GTA8_FW_WIFI_OFF + GTA8_FW_WIFI_SIZE) {
        Ctx->MemPdWifiStart = GTA8_FW_ADDR + GTA8_FW_WIFI_OFF;
        Ctx->MemPdWifiEnd = Ctx->MemPdWifiStart + GTA8_FW_WIFI_SIZE;
        Ctx->MemPdWifiSize = GTA8_FW_WIFI_SIZE;
        Ctx->MemPdFallback |= 1;
    }
    if (Ctx->MemPdBtSize == 0 && Fw != NULL &&
        FwLen >= GTA8_FW_BT_OFF + GTA8_FW_BT_SIZE) {
        Ctx->MemPdBtStart = GTA8_FW_ADDR + GTA8_FW_BT_OFF;
        Ctx->MemPdBtEnd = Ctx->MemPdBtStart + GTA8_FW_BT_SIZE;
        Ctx->MemPdBtSize = GTA8_FW_BT_SIZE;
        Ctx->MemPdFallback |= 2;
    }
    Ctx->MemPdAllocStatus = 0;
    if (Ctx->MemPdWifiSize != 0) {
        Ctx->WifiMem = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, Ctx->MemPdWifiSize, GTA8_POOL_TAG);
        if (Ctx->WifiMem == NULL) {
            Ctx->MemPdAllocStatus |= 1;
        } else {
            Ctx->WifiMemSize = Ctx->MemPdWifiSize;
        }
    }
    if (Ctx->MemPdBtSize != 0) {
        Ctx->BtMem = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, Ctx->MemPdBtSize, GTA8_POOL_TAG);
        if (Ctx->BtMem == NULL) {
            Ctx->MemPdAllocStatus |= 2;
        } else {
            Ctx->BtMemSize = Ctx->MemPdBtSize;
        }
    }

    if (Ctx->WifiMem != NULL) {
        r = Gta8DtReadBuf(Ctx, Ctx->MemPdWifiStart, Ctx->WifiMem, Ctx->WifiMemSize);
        if (r != 0 && Fw != NULL && FwLen >= GTA8_FW_WIFI_OFF + Ctx->WifiMemSize) {
            RtlCopyMemory(Ctx->WifiMem, Fw + GTA8_FW_WIFI_OFF, Ctx->WifiMemSize);
            Ctx->MemPdFallback |= 1;
            r = 0;
        }
        Ctx->MemPdWifiReadStatus = (r == 0) ? 0 : 1;
        if (r == 0) {
            ULONG k, sum = 0;

            Ctx->MemPdWifiReadBytes = Ctx->WifiMemSize;
            for (k = 0; k < Ctx->WifiMemSize; k++) {
                sum = (sum * 33) + Ctx->WifiMem[k];
            }
            Ctx->MemPdWifiSum = sum;
            RtlCopyMemory(Ctx->WifiHead, Ctx->WifiMem, sizeof(Ctx->WifiHead));
        }
    }
    if (Ctx->BtMem != NULL) {
        r = Gta8DtReadBuf(Ctx, Ctx->MemPdBtStart, Ctx->BtMem, Ctx->BtMemSize);
        if (r != 0 && Fw != NULL && FwLen >= GTA8_FW_BT_OFF + Ctx->BtMemSize) {
            RtlCopyMemory(Ctx->BtMem, Fw + GTA8_FW_BT_OFF, Ctx->BtMemSize);
            Ctx->MemPdFallback |= 2;
            r = 0;
        }
        Ctx->MemPdBtReadStatus = (r == 0) ? 0 : 1;
        if (r == 0) {
            ULONG k, sum = 0;

            Ctx->MemPdBtReadBytes = Ctx->BtMemSize;
            for (k = 0; k < Ctx->BtMemSize; k++) {
                sum = (sum * 33) + Ctx->BtMem[k];
            }
            Ctx->MemPdBtSum = sum;
            RtlCopyMemory(Ctx->BtHead, Ctx->BtMem, sizeof(Ctx->BtHead));
        }
    }
    Gta8Crumb(Ctx, "stage 2: mem_pd memory saved");

    /* Power down the BT/Wi-Fi RAMs under spinlock 0. The direct window only
     * reads 64/512-byte aligned blocks, and reading a free lock status slot
     * takes that lock, so a 64-byte read of SPINLOCKSTS(0) also grabs slots
     * 1..15; release the ones that read as free. */
    {
        UCHAR sl[64];
        ULONG heldMask = 0;
        ULONG val0 = 1;
        ULONG outer, k;

        for (outer = 0; outer < 400; outer++) {
            if (Gta8DtReadBuf(Ctx, GTA8_SPINLOCK_ADDR, sl, sizeof(sl)) != 0) {
                break;
            }
            val0 = GTA8_LE32(sl);
            if (val0 == 0) {
                for (k = 0; k < 16; k++) {
                    if (GTA8_LE32(sl + 4 * k) == 0) {
                        heldMask |= (1UL << k);
                    }
                }
                break;
            }
            Gta8DelayMs(1);
        }
        Ctx->MemPdSpinBefore = val0;
        Ctx->MemPdSpinTries = outer + 1;
        Ctx->MemPdSpinHeld = heldMask;
        if (val0 == 0) {
            ULONG reg = 0;

            if (Gta8Readl(Ctx, GTA8_CGG1_ADDR, &reg) == 0) {
                Ctx->MemPdCgg1Before = reg;
                if ((reg & GTA8_WIFI_IRAM_MASK) != GTA8_WIFI_IRAM_MASK) {
                    (VOID)Gta8Writel(Ctx, GTA8_CGG1_ADDR, reg | GTA8_WIFI_IRAM_MASK);
                }
                (VOID)Gta8Readl(Ctx, GTA8_CGG1_ADDR, &Ctx->MemPdCgg1After);
            }
            if (Gta8Readl(Ctx, GTA8_CGG2_ADDR, &reg) == 0) {
                ULONG mask = GTA8_WIFI_DRAM_MASK | GTA8_BT_DRAM_MASK;

                Ctx->MemPdCgg2Before = reg;
                if ((reg & mask) != mask) {
                    (VOID)Gta8Writel(Ctx, GTA8_CGG2_ADDR, reg | mask);
                }
                (VOID)Gta8Readl(Ctx, GTA8_CGG2_ADDR, &Ctx->MemPdCgg2After);
            }
            Ctx->MemPdSpinUnlock = (Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR, GTA8_SPINLOCK_TOKEN) == 0) ? 0 : 1;
            for (k = 1; k < 16; k++) {
                if ((heldMask & (1UL << k)) != 0) {
                    (VOID)Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR + 4 * k, GTA8_SPINLOCK_TOKEN);
                }
            }
        }
    }

    /* AP_INT_CP0 bit 3: memory image saved, CP may continue. */
    Ctx->MemPdSaveIntStatus = (Gta8WriteCccr(Ctx, GTA8_FN0_AP_INT_CP0, 0x08) == 0) ? 0 : 1;
    Gta8Crumb(Ctx, "stage 2: mem_pd save done");
}

/* Linux mem_pd_mgr(MARLIN_WIFI, 1): power the Wi-Fi RAMs back on, write the
 * saved image back to the CP2 Wi-Fi memory, tell the CP via AP_INT_CP0 bit 1
 * (WIFI_BIN_DOWNLOAD) and wait for PUB_INT_STS0 bit 3 (WIFI_OPEN). */
static VOID
Gta8MemPdRestoreWifi(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR sl[64];
    UCHAR sts = 0;
    ULONG heldMask = 0;
    ULONG val0 = 1;
    ULONG outer, k;
    ULONG reg = 0;
    int r;

    if (Ctx->MemPd == 0 || Ctx->MemPdPresent == 0 || Ctx->WifiMem == NULL || Ctx->WifiMemSize == 0) {
        /* Nothing to write back, but the save path may already have powered
         * the Wi-Fi RAMs down: always release the CGG masks. */
        if (Ctx->MemPd != 0 && Ctx->MemPdPresent != 0) {
            for (outer = 0; outer < 400; outer++) {
                if (Gta8DtReadBuf(Ctx, GTA8_SPINLOCK_ADDR, sl, sizeof(sl)) != 0) {
                    break;
                }
                val0 = GTA8_LE32(sl);
                if (val0 == 0) {
                    for (k = 0; k < 16; k++) {
                        if (GTA8_LE32(sl + 4 * k) == 0) {
                            heldMask |= (1UL << k);
                        }
                    }
                    break;
                }
                Gta8DelayMs(1);
            }
            Ctx->RestoreSpinBefore = val0;
            Ctx->RestoreSpinTries = outer + 1;
            if (val0 == 0) {
                if (Gta8Readl(Ctx, GTA8_CGG1_ADDR, &reg) == 0) {
                    Ctx->RestoreCgg1Before = reg;
                    (VOID)Gta8Writel(Ctx, GTA8_CGG1_ADDR, reg & ~GTA8_WIFI_IRAM_MASK);
                    (VOID)Gta8Readl(Ctx, GTA8_CGG1_ADDR, &Ctx->RestoreCgg1After);
                }
                if (Gta8Readl(Ctx, GTA8_CGG2_ADDR, &reg) == 0) {
                    Ctx->RestoreCgg2Before = reg;
                    (VOID)Gta8Writel(Ctx, GTA8_CGG2_ADDR, reg & ~GTA8_WIFI_DRAM_MASK);
                    (VOID)Gta8Readl(Ctx, GTA8_CGG2_ADDR, &Ctx->RestoreCgg2After);
                }
                Ctx->RestoreSpinUnlock = (Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR, GTA8_SPINLOCK_TOKEN) == 0) ? 0 : 1;
                for (k = 1; k < 16; k++) {
                    if ((heldMask & (1UL << k)) != 0) {
                        (VOID)Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR + 4 * k, GTA8_SPINLOCK_TOKEN);
                    }
                }
            }
        }
        Ctx->RestoreStatus = 1;
        return;
    }

    /* Acquire spinlock 0 (a 64-byte read also takes slots 1..15). */
    for (outer = 0; outer < 400; outer++) {
        if (Gta8DtReadBuf(Ctx, GTA8_SPINLOCK_ADDR, sl, sizeof(sl)) != 0) {
            break;
        }
        val0 = GTA8_LE32(sl);
        if (val0 == 0) {
            for (k = 0; k < 16; k++) {
                if (GTA8_LE32(sl + 4 * k) == 0) {
                    heldMask |= (1UL << k);
                }
            }
            break;
        }
        Gta8DelayMs(1);
    }
    Ctx->RestoreSpinBefore = val0;
    Ctx->RestoreSpinTries = outer + 1;
    if (val0 != 0) {
        Ctx->RestoreStatus = 2;
        return;
    }

    /* Power on: clear the Wi-Fi IRAM/DRAM power-down masks. On M3L the BT
     * DRAM mask shares CGG2 with the Wi-Fi DRAM mask; keep it untouched. */
    if (Gta8Readl(Ctx, GTA8_CGG1_ADDR, &reg) == 0) {
        Ctx->RestoreCgg1Before = reg;
        if ((reg & GTA8_WIFI_IRAM_MASK) != 0) {
            (VOID)Gta8Writel(Ctx, GTA8_CGG1_ADDR, reg & ~GTA8_WIFI_IRAM_MASK);
        }
        (VOID)Gta8Readl(Ctx, GTA8_CGG1_ADDR, &Ctx->RestoreCgg1After);
    }
    if (Gta8Readl(Ctx, GTA8_CGG2_ADDR, &reg) == 0) {
        Ctx->RestoreCgg2Before = reg;
        if ((reg & GTA8_WIFI_DRAM_MASK) != 0) {
            (VOID)Gta8Writel(Ctx, GTA8_CGG2_ADDR, reg & ~GTA8_WIFI_DRAM_MASK);
        }
        (VOID)Gta8Readl(Ctx, GTA8_CGG2_ADDR, &Ctx->RestoreCgg2After);
    }
    Ctx->RestoreSpinUnlock = (Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR, GTA8_SPINLOCK_TOKEN) == 0) ? 0 : 1;
    for (k = 1; k < 16; k++) {
        if ((heldMask & (1UL << k)) != 0) {
            (VOID)Gta8Writel(Ctx, GTA8_SPINLOCK_ADDR + 4 * k, GTA8_SPINLOCK_TOKEN);
        }
    }

    r = Gta8DtWriteBuf(Ctx, Ctx->MemPdWifiStart, Ctx->WifiMem, Ctx->WifiMemSize);
    Ctx->RestoreWriteStatus = (r == 0) ? 0 : 1;
    if (r != 0) {
        Ctx->RestoreStatus = 3;
        return;
    }
    Ctx->RestoreWriteBytes = Ctx->WifiMemSize;

    /* AP_INT_CP0 bit 1 = WIFI_BIN_DOWNLOAD. */
    Ctx->RestoreIntStatus = (Gta8WriteCccr(Ctx, GTA8_FN0_AP_INT_CP0, 0x02) == 0) ? 0 : 1;
    if (Ctx->RestoreIntStatus != 0) {
        Ctx->RestoreStatus = 4;
        return;
    }

    /* Wait for PUB_INT_STS0 bit 3 = WIFI_OPEN (CP_TIMEROUT is 30 s). */
    r = Gta8PollFn0Bit(Ctx, GTA8_FN0_PUB_INT_STS0, 0x08, &sts, &Ctx->RestoreWaitTries, 10000);
    Ctx->RestoreSts0 = sts;
    if (r != 0) {
        Ctx->RestoreStatus = 5;
        return;
    }
    Ctx->RestoreClrStatus = (Gta8WriteCccr(Ctx, GTA8_FN0_PUB_INT_CLR0, sts) == 0) ? 0 : 1;
    Ctx->RestoreStatus = 0;
}

/* ------------------------------------------------------------ bus record */

static VOID
Gta8RecordBus(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR fn = 0, width = 0;
    USHORT ver = 0, hostBlk = 0, fnBlk = 0, fn0Blk = 0;
    ULONG clock = 0, type = 0, media = 0;
    NTSTATUS status;

    Ctx->FunctionStatus = Gta8SdGetProperty(Ctx, SDP_FUNCTION_NUMBER, &fn, sizeof(fn));
    Ctx->Function = (UCHAR)(NT_SUCCESS(Ctx->FunctionStatus) ? fn : 0xFF);
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_FUNCTION_TYPE, &type, sizeof(type)))) {
        Ctx->FunctionType = type;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_MEDIA_STATE, &media, sizeof(media)))) {
        Ctx->MediaState = media;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_BUS_DRIVER_VERSION, &ver, sizeof(ver)))) {
        Ctx->BusDriverVersion = ver;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_BUS_WIDTH, &width, sizeof(width)))) {
        Ctx->BusWidth = width;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_BUS_CLOCK, &clock, sizeof(clock)))) {
        Ctx->BusClock = clock;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_HOST_BLOCK_LENGTH, &hostBlk, sizeof(hostBlk)))) {
        Ctx->HostBlockLength = hostBlk;
    }
    status = Gta8SdGetProperty(Ctx, SDP_FUNCTION_BLOCK_LENGTH, &fnBlk, sizeof(fnBlk));
    if (NT_SUCCESS(status)) {
        Ctx->FunctionBlockLength = fnBlk;
    }
    if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_FN0_BLOCK_LENGTH, &fn0Blk, sizeof(fn0Blk)))) {
        Ctx->Fn0BlockLength = fn0Blk;
    }
}

/* ------------------------------------------------------------ firmware */

static int
Gta8UploadFirmware(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(Len) const UCHAR *Fw, _In_ ULONG Len)
{
    ULONG off, bs = Ctx->BlockSize;
    int error = 0;

    for (off = 0; off < Len; off += 0x8000) {
        ULONG chunk = Len - off;
        ULONG pos = 0, addr = GTA8_FW_ADDR + off;
        CHAR step[64];

        if (chunk > 0x8000) {
            chunk = 0x8000;
        }
        Ctx->FwChunks++;
        (VOID)RtlStringCbPrintfA(step, sizeof(step), "fw chunk %u @%08x len %u", Ctx->FwChunks, addr, chunk);
        Gta8Crumb(Ctx, step);
        if (Gta8DtSetAddr(Ctx, addr) != 0) {
            Ctx->FwWriteErrors++;
            error = -1;
            break;
        }
        while (pos < chunk) {
            ULONG rem = chunk - pos;
            ULONG n;
            BOOLEAN block;
            int r;

            if (rem >= bs) {
                n = bs;
                block = TRUE;
            } else {
                n = rem > 512 ? 512 : rem;
                block = FALSE;
            }
            RtlCopyMemory(Ctx->IoBuf, Fw + off + pos, n);
            r = Gta8Cmd53(Ctx, 1, 0x0F, TRUE, TRUE, block, Ctx->IoBuf, n);
            if (r != 0) {
                Ctx->FwWriteErrors++;
                error = -1;
                Gta8AbortIo(Ctx);
                break;
            }
            pos += n;
            Ctx->FwUploaded += n;
        }
        if (error != 0) {
            break;
        }
        if (Ctx->Verify) {
            UCHAR tmp[64];
            ULONG vn = chunk < 64 ? chunk : 64;

            Ctx->FwVerifyChecks++;
            if (Gta8DtRead64(Ctx, addr, tmp) != 0 || RtlCompareMemory(tmp, Fw + off, vn) != vn) {
                Ctx->FwVerifyErrors++;
            }
            Ctx->FwVerifyAddr = addr;
        }
    }
    if (error == 0 && Ctx->Verify && Len >= 64) {
        UCHAR tmp[64];
        ULONG addr = GTA8_FW_ADDR + Len - 64;

        Ctx->FwVerifyChecks++;
        if (Gta8DtRead64(Ctx, addr, tmp) != 0 || RtlCompareMemory(tmp, Fw + Len - 64, 64) != 64) {
            Ctx->FwVerifyErrors++;
        }
        Ctx->FwVerifyAddr = addr;
    }
    return error;
}

/* ------------------------------------------------------------ packet RX */

static ULONG
Gta8Align4(_In_ ULONG n)
{
    return (n + 3) & ~3UL;
}

#define GTA8_WIFI_CHAN_RX_CMD     22
#define GTA8_WIFI_CHAN_TX_DATA    10
#define GTA8_WIFI_CHAN_RX_DATA    24
#define GTA8_WIFI_EVT_CONNECT     0x80
#define GTA8_WIFI_EVT_SCAN_DONE   0x82
#define GTA8_WIFI_EVT_MGMT_FRAME  0x83
#define GTA8_WIFI_EVT_FLOWCON     0xB3
#define GTA8_WIFI_EVT_STA_LUT     0xF5

/* Handle one unsolicited Wi-Fi event (sprdwl_cmd_hdr with type = EVENT)
 * received on RX channel 22 while pumping scan results. */
static VOID
Gta8WifiEvent(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(Len) PUCHAR P, _In_ ULONG Len)
{
    ULONG cmd, plen, copy;

    if (Len < 12) {
        Ctx->ScanEvtOther++;
        return;
    }
    cmd = P[1];
    plen = (ULONG)P[2] | ((ULONG)P[3] << 8);
    Ctx->ScanEvents++;
    Ctx->ScanEvtCmd = cmd;
    Ctx->ScanEvtPlen = plen;
    Ctx->ScanEvtLen = Len;
    RtlZeroMemory(Ctx->ScanEvtRaw, sizeof(Ctx->ScanEvtRaw));
    copy = Len < sizeof(Ctx->ScanEvtRaw) ? Len : sizeof(Ctx->ScanEvtRaw);
    RtlCopyMemory(Ctx->ScanEvtRaw, P, copy);
    if (cmd == GTA8_WIFI_EVT_SCAN_DONE) {
        if (Len >= 13) {
            Ctx->ScanDoneType = P[12];
            Ctx->ScanDoneSeen = 1;
        }
    } else if (cmd == GTA8_WIFI_EVT_MGMT_FRAME) {
        Ctx->ScanMgmt++;
        if (Len >= 24) {
            PUCHAR f = P + 12;
            UCHAR ftype = f[0];
            UCHAR fchan = f[1];
            LONG fsig = (LONG)(signed char)f[2];
            ULONG flen = (ULONG)f[10] | ((ULONG)f[11] << 8);
            ULONG avail = Len - 24;
            PUCHAR frame = P + 24;

            if (ftype == 4) { /* SPRDWL_FRAME_SCAN */
                CHAR ssid[33];
                UCHAR bssid[6];
                ULONG ssidLen = 0;

                RtlZeroMemory(ssid, sizeof(ssid));
                RtlZeroMemory(bssid, sizeof(bssid));
                if (flen < avail) {
                    avail = flen;
                }
                /* The event's bssid field is only filled for roaming frames;
                 * scan frames carry the BSSID in the 802.11 header (addr3). */
                RtlCopyMemory(bssid, f + 4, sizeof(bssid));
                {
                    BOOLEAN zero = TRUE;
                    ULONG k;

                    for (k = 0; k < sizeof(bssid); k++) {
                        if (bssid[k] != 0) {
                            zero = FALSE;
                            break;
                        }
                    }
                    if (zero && avail >= 22) {
                        RtlCopyMemory(bssid, frame + 16, sizeof(bssid));
                    }
                }
                if (avail >= 36) {
                    ULONG q = 36;

                    while (q + 2 <= avail) {
                        UCHAR id = frame[q];
                        UCHAR ilen = frame[q + 1];

                        q += 2;
                        if (q + ilen > avail) {
                            break;
                        }
                        if (id == 0) {
                            ULONG sl = ilen > 32 ? 32 : ilen;
                            ULONG k;

                            for (k = 0; k < sl; k++) {
                                UCHAR ch = frame[q + k];

                                ssid[k] = (ch >= 0x20 && ch < 0x7F) ?
                                          (CHAR)ch : '.';
                            }
                            ssid[sl] = 0;
                            ssidLen = sl;
                            break;
                        }
                        q += ilen;
                    }
                }
                Ctx->ScanMgmtScan++;
                if (Ctx->ScanMgmtScan == 1) {
                    Ctx->ScanFirstType = ftype;
                    Ctx->ScanFirstChan = fchan;
                    Ctx->ScanFirstSig = (ULONG)fsig;
                    RtlCopyMemory(Ctx->ScanFirstBssid, bssid, sizeof(bssid));
                    Ctx->ScanFirstFrameLen = flen;
                    copy = avail < sizeof(Ctx->ScanFirstFrame) ?
                           avail : sizeof(Ctx->ScanFirstFrame);
                    if (copy != 0) {
                        RtlCopyMemory(Ctx->ScanFirstFrame, frame, copy);
                    }
                    RtlCopyMemory(Ctx->ScanFirstSsid, ssid, sizeof(ssid));
                    Ctx->ScanFirstSsidLen = ssidLen;
                }
                if (Ctx->SsidLen != 0 && !Ctx->MatchFound && ssidLen == Ctx->SsidLen &&
                    RtlCompareMemory(ssid, Ctx->Ssid, ssidLen) == ssidLen) {
                    Ctx->MatchFound = 1;
                    RtlCopyMemory(Ctx->MatchBssid, bssid, sizeof(bssid));
                    Ctx->MatchChan = fchan;
                    Ctx->MatchSig = (ULONG)fsig;
                    Ctx->MatchFrameLen = flen;
                }
            } else {
                Ctx->ScanMgmtOther++;
            }
        }
    } else if (cmd == GTA8_WIFI_EVT_CONNECT) {
        if (Len >= 13) {
            Ctx->ConnEvtStatus = P[12];
            Ctx->ConnDoneSeen = 1;
            Ctx->ConnEvtLen = Len;
            RtlZeroMemory(Ctx->ConnEvtRaw, sizeof(Ctx->ConnEvtRaw));
            copy = Len < sizeof(Ctx->ConnEvtRaw) ? Len : sizeof(Ctx->ConnEvtRaw);
            RtlCopyMemory(Ctx->ConnEvtRaw, P, copy);
            if (Ctx->ConnEvtStatus == 0 || Ctx->ConnEvtStatus == 2) {
                if (Len >= 23) {
                    ULONG pos = 21;
                    ULONG rl;

                    RtlCopyMemory(Ctx->ConnEvtBssid, P + 13, 6);
                    Ctx->ConnEvtChan = P[19];
                    Ctx->ConnEvtSig = (ULONG)(LONG)(signed char)P[20];
                    rl = (ULONG)P[21] | ((ULONG)P[22] << 8);
                    Ctx->ConnEvtReqLen = rl;
                    pos = 23;
                    if (rl <= Len - pos) {
                        ULONG respLen = 0, beaLen = 0;

                        Ctx->ConnReqRawLen = rl;
                        RtlZeroMemory(Ctx->ConnReqRaw, sizeof(Ctx->ConnReqRaw));
                        if (rl != 0) {
                            ULONG rc = rl < sizeof(Ctx->ConnReqRaw) ? rl : sizeof(Ctx->ConnReqRaw);

                            RtlCopyMemory(Ctx->ConnReqRaw, P + pos, rc);
                        }
                        pos += rl;
                        if (pos + 2 <= Len) {
                            respLen = (ULONG)P[pos] | ((ULONG)P[pos + 1] << 8);
                            pos += 2;
                            Ctx->ConnRespRawLen = respLen;
                            RtlZeroMemory(Ctx->ConnRespRaw, sizeof(Ctx->ConnRespRaw));
                            if (respLen <= Len - pos) {
                                if (respLen != 0) {
                                    ULONG rc = respLen < sizeof(Ctx->ConnRespRaw) ? respLen : sizeof(Ctx->ConnRespRaw);

                                    RtlCopyMemory(Ctx->ConnRespRaw, P + pos, rc);
                                }
                                pos += respLen;
                                if (pos + 2 <= Len) {
                                    beaLen = (ULONG)P[pos] | ((ULONG)P[pos + 1] << 8);
                                    pos += 2;
                                    Ctx->ConnBeaRawLen = beaLen;
                                    RtlZeroMemory(Ctx->ConnBeaRaw, sizeof(Ctx->ConnBeaRaw));
                                    if (beaLen <= Len - pos && beaLen != 0) {
                                        ULONG bc = beaLen < sizeof(Ctx->ConnBeaRaw) ? beaLen : sizeof(Ctx->ConnBeaRaw);

                                        RtlCopyMemory(Ctx->ConnBeaRaw, P + pos, bc);
                                    }
                                }
                            }
                        }
                        Ctx->ConnEvtRespLen = respLen;
                        Ctx->ConnEvtBeaLen = beaLen;
                    }
                }
            } else if (Len >= 15) {
                Ctx->ConnEvtFailCode = P[14];
            }
        }
    } else if (cmd == GTA8_WIFI_EVT_STA_LUT) {
        /* sprdwl_sta_lut_ind (packed): ctx_id, action, sta_lut_index,
         * ra[6], is_ht_enable, is_vht_enable. action: 0=DEL, 1=ADD, 2=UPD. */
        if (Len >= 12 + 11) {
            Ctx->LutEvents++;
            Ctx->LutCtx = P[12];
            Ctx->LutAction = P[13];
            Ctx->LutIndex = P[14];
            RtlZeroMemory(Ctx->LutRa, sizeof(Ctx->LutRa));
            RtlCopyMemory(Ctx->LutRa, P + 15, sizeof(Ctx->LutRa));
            Ctx->LutHt = P[21];
            Ctx->LutVht = P[22];
            if (Ctx->LutAction == 1 || Ctx->LutAction == 2) {
                if (Ctx->LutIndex < 32) {
                    Ctx->LutValid = 1;
                }
            } else if (Ctx->LutAction == 0) {
                if (Ctx->LutIndex < 32) {
                    Ctx->LutValid = 0;
                }
            }
        } else {
            Ctx->ScanEvtOther++;
        }
    } else if (cmd == GTA8_WIFI_EVT_FLOWCON) {
        /* TX credit update: four flow bytes in paydata. */
        if (Len >= 16) {
            Ctx->FlowEvents++;
            Ctx->Flow0 = P[12];
            Ctx->Flow1 = P[13];
            Ctx->Flow2 = P[14];
            Ctx->Flow3 = P[15];
        } else {
            Ctx->ScanEvtOther++;
        }
    } else {
        Ctx->ScanEvtOther++;
    }
}

/* Account one decoded Ethernet frame from RX channel 24: persistent chan-24
 * counters (including first/last EAPOL frames) plus the Stage-9 window. */
static VOID
Gta8NoteDataFrame(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(Len) PUCHAR P, _In_ ULONG Len,
                  _In_reads_(flen) PUCHAR frame, _In_ ULONG flen,
                  _In_ ULONG word0, _In_ ULONG off, _In_ ULONG hostType)
{
    ULONG proto, xcopy, copy;

    Ctx->Rx24Pkts++;
    proto = ((ULONG)frame[12] << 8) | frame[13];
    if (proto == 0x888e) {
        Gta8WpaQueueFrame(Ctx, frame, flen);
    }
    if (Ctx->Rx24Pkts == 1) {
        Ctx->Rx24FirstProto = proto;
    }
    if (proto == 0x0806) {
        Ctx->Rx24Arp++;
        if (hostType == 3) {
            Ctx->Rx24SpecArp++;
        }
        if (flen >= 42 && frame[20] == 0x00 && frame[21] == 0x02) {
            Ctx->ArpReplySeen++;
            Ctx->ArpReplyIp = ((ULONG)frame[28] << 24) | ((ULONG)frame[29] << 16) |
                              ((ULONG)frame[30] << 8) | (ULONG)frame[31];
        }
    } else if (proto == 0x888e) {
        Ctx->Rx24Eapol++;
        if (Ctx->Rx24Eapol == 1) {
            Ctx->Rx24EapolLen = flen;
            xcopy = flen < sizeof(Ctx->Rx24EapolFrame) ?
                    flen : sizeof(Ctx->Rx24EapolFrame);
            RtlZeroMemory(Ctx->Rx24EapolFrame, sizeof(Ctx->Rx24EapolFrame));
            if (xcopy != 0) {
                RtlCopyMemory(Ctx->Rx24EapolFrame, frame, xcopy);
            }
        }
        xcopy = flen < sizeof(Ctx->Rx24EapolLast) ? flen : sizeof(Ctx->Rx24EapolLast);
        RtlZeroMemory(Ctx->Rx24EapolLast, sizeof(Ctx->Rx24EapolLast));
        if (xcopy != 0) {
            RtlCopyMemory(Ctx->Rx24EapolLast, frame, xcopy);
        }
        if (hostType == 3) {
            Ctx->Rx24SpecEapol++;
            if (Ctx->Rx24SpecEapol == 1) {
                Ctx->Rx24SpecEapolLen = flen;
                xcopy = flen < sizeof(Ctx->Rx24SpecEapolFrame) ?
                        flen : sizeof(Ctx->Rx24SpecEapolFrame);
                RtlZeroMemory(Ctx->Rx24SpecEapolFrame, sizeof(Ctx->Rx24SpecEapolFrame));
                if (xcopy != 0) {
                    RtlCopyMemory(Ctx->Rx24SpecEapolFrame, frame, xcopy);
                }
            }
            xcopy = flen < sizeof(Ctx->Rx24SpecEapolLast) ?
                    flen : sizeof(Ctx->Rx24SpecEapolLast);
            RtlZeroMemory(Ctx->Rx24SpecEapolLast, sizeof(Ctx->Rx24SpecEapolLast));
            if (xcopy != 0) {
                RtlCopyMemory(Ctx->Rx24SpecEapolLast, frame, xcopy);
            }
        }
    }
    Ctx->DataRxPkts++;
    if (Ctx->DataRxDone != 0) {
        return;
    }
    Ctx->DataRxDone = 1;
    Ctx->DataRxFirstWord = word0;
    Ctx->DataRxCtx = (word0 >> 4) & 0x0F;
    Ctx->DataRxOff = off;
    Ctx->DataRxLen = flen;
    if (flen >= 14) {
        RtlCopyMemory(Ctx->DataRxDst, frame, 6);
        RtlCopyMemory(Ctx->DataRxSrc, frame + 6, 6);
        Ctx->DataRxProto = proto;
    }
    copy = Len < sizeof(Ctx->DataRxRaw) ? Len : sizeof(Ctx->DataRxRaw);
    RtlZeroMemory(Ctx->DataRxRaw, sizeof(Ctx->DataRxRaw));
    if (copy != 0) {
        RtlCopyMemory(Ctx->DataRxRaw, P, copy);
    }
    copy = flen < sizeof(Ctx->DataRxFrame) ? flen : sizeof(Ctx->DataRxFrame);
    RtlZeroMemory(Ctx->DataRxFrame, sizeof(Ctx->DataRxFrame));
    if (copy != 0) {
        RtlCopyMemory(Ctx->DataRxFrame, frame, copy);
    }
}

/* RX channel 24 carries data frames. The payload after the SDIO puh begins
 * with rx_msdu_desc (packed, 28 bytes); word0 bits: host_type[3:0],
 * ctx_id[7:4], msdu_offset[15:8], msdu_len[31:16]. The Ethernet frame is at
 * payload + msdu_offset with length msdu_len.
 *
 * On SDIO the firmware delivers real data frames (EAPOL, Ethernet) as
 * host_type=3 (SPRDWL_TYPE_DATA_SPECIAL): the Linux reference feeds that type
 * to sprdwl_rx_mh_data_process -> mm_mh_data_process -> sprdwl_rx_skb_process,
 * while host_type=2 (SPRDWL_TYPE_DATA) goes to the empty
 * sprdwl_rx_data_process stub. Both types are parsed as data here; type 3
 * keeps its descriptor words and raw frames for diagnostics. A
 * short_pkt_num (payload[8]) > 1 means the payload holds several MSDUs
 * (mm_compound_data_process). rsvd5 (payload[24..27]) still carries the TX
 * flow-control credits for type 3. */
static VOID
Gta8ParseDataRx(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(Len) PUCHAR P, _In_ ULONG Len)
{
    ULONG word0, hostType, off, flen, xcopy;
    ULONG shortNum = 0;
    PUCHAR frame;

    if (Len < 4) {
        Ctx->DataRxBad++;
        Ctx->Rx24Bad++;
        return;
    }
    word0 = GTA8_LE32(P);
    hostType = word0 & 0x0F;
    off = (word0 >> 8) & 0xFF;
    flen = (word0 >> 16) & 0xFFFF;
    if (hostType != 2 && hostType != 3) {
        Ctx->DataRxBad++;
        Ctx->Rx24Bad++;
        return;
    }
    if (hostType == 2) {
        Ctx->Rx24Type2++;
    } else {
        Ctx->Rx24Special++;
        if (Len >= 28) {
            ULONG w8 = GTA8_LE32(P + 4);
            ULONG w9 = GTA8_LE32(P + 8);
            ULONG w10 = GTA8_LE32(P + 12);
            ULONG w11 = GTA8_LE32(P + 16);
            ULONG w12 = GTA8_LE32(P + 20);
            ULONG w13 = GTA8_LE32(P + 24);

            shortNum = P[8];
            if (Ctx->Rx24SpecPkts == 0) {
                Ctx->Rx24SpecWord = word0;
                Ctx->Rx24SpecOff = off;
                Ctx->Rx24SpecLen = flen;
                Ctx->Rx24SpecShort = shortNum;
                Ctx->Rx24SpecFlags = ((ULONG)P[10]) | ((ULONG)P[11] << 8);
                Ctx->Rx24SpecW8 = w8;
                Ctx->Rx24SpecW9 = w9;
                Ctx->Rx24SpecW10 = w10;
                Ctx->Rx24SpecW11 = w11;
                Ctx->Rx24SpecW12 = w12;
                Ctx->Rx24SpecW13 = w13;
                xcopy = Len < sizeof(Ctx->Rx24SpecFirstRaw) ?
                        Len : sizeof(Ctx->Rx24SpecFirstRaw);
                RtlZeroMemory(Ctx->Rx24SpecFirstRaw, sizeof(Ctx->Rx24SpecFirstRaw));
                if (xcopy != 0) {
                    RtlCopyMemory(Ctx->Rx24SpecFirstRaw, P, xcopy);
                }
            }
            Ctx->Rx24SpecLastWord = word0;
            Ctx->Rx24SpecLastOff = off;
            Ctx->Rx24SpecLastLen = flen;
            Ctx->Rx24SpecLastShort = shortNum;
            xcopy = Len < sizeof(Ctx->Rx24SpecLastRaw) ?
                    Len : sizeof(Ctx->Rx24SpecLastRaw);
            RtlZeroMemory(Ctx->Rx24SpecLastRaw, sizeof(Ctx->Rx24SpecLastRaw));
            if (xcopy != 0) {
                RtlCopyMemory(Ctx->Rx24SpecLastRaw, P, xcopy);
            }
            if ((P[24] | P[25] | P[26] | P[27]) != 0) {
                Ctx->FlowRsvdEvents++;
                Ctx->FlowRsvd0 = P[24];
                Ctx->FlowRsvd1 = P[25];
                Ctx->FlowRsvd2 = P[26];
                Ctx->FlowRsvd3 = P[27];
            }
        }
    }
    if (Len < 28 || flen < 14 || off > Len || flen > Len - off) {
        if (hostType == 3) {
            Ctx->Rx24SpecBad++;
        }
        Ctx->DataRxBad++;
        Ctx->Rx24Bad++;
        return;
    }
    frame = P + off;
    if (hostType == 3) {
        Ctx->Rx24SpecPkts++;
        if (Ctx->Rx24SpecPkts == 1) {
            xcopy = flen < sizeof(Ctx->Rx24SpecFirstFrame) ?
                    flen : sizeof(Ctx->Rx24SpecFirstFrame);
            RtlZeroMemory(Ctx->Rx24SpecFirstFrame, sizeof(Ctx->Rx24SpecFirstFrame));
            if (xcopy != 0) {
                RtlCopyMemory(Ctx->Rx24SpecFirstFrame, frame, xcopy);
            }
        }
        xcopy = flen < sizeof(Ctx->Rx24SpecLastFrame) ?
                flen : sizeof(Ctx->Rx24SpecLastFrame);
        RtlZeroMemory(Ctx->Rx24SpecLastFrame, sizeof(Ctx->Rx24SpecLastFrame));
        if (xcopy != 0) {
            RtlCopyMemory(Ctx->Rx24SpecLastFrame, frame, xcopy);
        }
        if (shortNum > 1) {
            PUCHAR desc = P;
            PUCHAR end = P + Len;
            ULONG i;

            for (i = 0; i < shortNum && i < 16 && desc + 28 <= end; i++) {
                ULONG sw = GTA8_LE32(desc);
                ULONG so = (sw >> 8) & 0xFF;
                ULONG sl = (sw >> 16) & 0xFFFF;
                ULONG total = so + sl;
                ULONG step = (total + 28 + 7) & ~7UL;

                if (sl < 14 || (ULONG)(end - desc) < so ||
                    sl > (ULONG)(end - desc) - so) {
                    Ctx->Rx24SpecBad++;
                    break;
                }
                Gta8NoteDataFrame(Ctx, P, Len, desc + so, sl, sw, so, 3);
                desc += step;
            }
            return;
        }
    }
    /* Single-MSDUs (host_type 2 always, host_type 3 when not compound). */
    Ctx->Rx24LastWord = word0;
    Ctx->Rx24LastLen = flen;
    Ctx->Rx24LastOff = off;
    if (Ctx->Rx24Pkts == 0) {
        Ctx->Rx24FirstWord = word0;
        Ctx->Rx24FirstLen = flen;
        Ctx->Rx24FirstOff = off;
        xcopy = Len < sizeof(Ctx->Rx24FirstRaw) ? Len : sizeof(Ctx->Rx24FirstRaw);
        RtlZeroMemory(Ctx->Rx24FirstRaw, sizeof(Ctx->Rx24FirstRaw));
        if (xcopy != 0) {
            RtlCopyMemory(Ctx->Rx24FirstRaw, P, xcopy);
        }
    }
    xcopy = Len < sizeof(Ctx->Rx24LastRaw) ? Len : sizeof(Ctx->Rx24LastRaw);
    RtlZeroMemory(Ctx->Rx24LastRaw, sizeof(Ctx->Rx24LastRaw));
    if (xcopy != 0) {
        RtlCopyMemory(Ctx->Rx24LastRaw, P, xcopy);
    }
    Gta8NoteDataFrame(Ctx, P, Len, frame, flen, word0, off, hostType);
}

/* Parse one FIFO read (SDMA packed layout) and capture the first packet on
 * WaitChan, if any. Sets *Next to the trailer's pending byte count. When
 * DrainEvents is set, unsolicited events on RX channel 22 are dispatched. */
static VOID
Gta8ParseRx(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_reads_(ReadLen) PUCHAR Buf, _In_ ULONG ReadLen,
            _In_opt_ UCHAR WaitChan, _Out_writes_opt_(ReplyCap) PCHAR Reply, _In_ ULONG ReplyCap,
            _Inout_ PULONG ReplyLen, _Out_ PULONG Next,
            _In_ ULONG MatchCmd, _In_ ULONG MatchMstime, _In_ BOOLEAN DrainEvents)
{
    ULONG validLen, next, off = 0, sum = 0;
    ULONG limit;
    ULONG iter;

    *Next = 0;
    if (ReadLen < 16) {
        return;
    }
    validLen = GTA8_LE32(Buf + ReadLen - 8);
    next = GTA8_LE32(Buf + ReadLen - 4);
    Ctx->RxValidLast = validLen;
    Ctx->RxNextLast = next;
    limit = ReadLen - 8;
    if (validLen > limit) {
        Ctx->RxBadTrailer++;
        return;
    }
    *Next = next;
    if (validLen == 0) {
        if (next == 0) {
            Ctx->RxEmpty++;
        }
        return;
    }

    for (iter = 0; iter < 200 && sum < validLen; iter++) {
        ULONG hdr, len, stored, pstart, psize, chan;
        UCHAR type, subtype;
        BOOLEAN eof, csum;

        if (off + 4 > limit) {
            break;
        }
        hdr = GTA8_LE32(Buf + off);
        if (hdr == 0) {
            break;
        }
        type = (UCHAR)((hdr >> 28) & 0xF);
        subtype = (UCHAR)((hdr >> 24) & 0xF);
        eof = ((hdr >> 23) & 1) != 0;
        len = (hdr >> 7) & 0xFFFF;
        csum = ((hdr >> 6) & 1) != 0;
        if (eof) {
            break;
        }
        if (type == 0xF) {
            stored = len + (csum ? 2 : 0);
            if (len > 4096) {
                break;
            }
            off += 4 + Gta8Align4(stored);
            continue;
        }
        if (len == 0 || len > 1676) {
            Ctx->RxCorrupt++;
            break;
        }
        stored = len + (csum ? 2 : 0);
        pstart = off + 4;
        psize = Gta8Align4(stored);
        if (pstart + len > limit || pstart + psize > ReadLen) {
            Ctx->RxCorrupt++;
            break;
        }
        chan = (ULONG)subtype + 12;
        Ctx->RxPackets++;
        Ctx->RxLastChan = chan;
        Ctx->RxLastLen = len;
        if (chan == 15) {
            Ctx->RxLogPkts++;
        } else if (chan == 13) {
            Ctx->RxAtPkts++;
        } else {
            Ctx->RxOtherPkts++;
        }
        if (chan == GTA8_WIFI_CHAN_RX_DATA) {
            ULONG slot = (Ctx->Rx24PuhIdx & 7UL) * 4UL;

            Gta8PutLE32(Ctx->Rx24PuhRaw + slot, hdr);
            Ctx->Rx24PuhIdx++;
            Gta8ParseDataRx(Ctx, Buf + pstart, len);
        }
        if (DrainEvents && chan == GTA8_WIFI_CHAN_RX_CMD) {
            PUCHAR ep = Buf + pstart;

            if (len >= 12 && (ep[0] & 0x07) == 1) {
                Gta8WifiEvent(Ctx, ep, len);
            } else {
                Ctx->ScanEvtOther++;
            }
        }
        if (WaitChan != 0 && chan == WaitChan && Reply != NULL && ReplyLen != NULL && *ReplyLen == 0) {
            BOOLEAN accept = TRUE;

            if (MatchCmd != 0 || MatchMstime != 0) {
                /* Wi-Fi command reply: sprdwl_cmd_hdr at payload start, type CMD
                 * (bits 2:0 == 0), matching cmd_id and echoed mstime. Anything
                 * else on RX chan 22 is an unsolicited event; remember it and
                 * keep scanning for the real reply. */
                if (len < 12) {
                    accept = FALSE;
                } else {
                    PUCHAR p = Buf + pstart;
                    ULONG common = p[0];
                    ULONG ecmd = p[1];
                    ULONG emt = GTA8_LE32(p + 4);

                    accept = (((common & 0x07) == 0) && ecmd == MatchCmd && emt == MatchMstime);
                    if (!accept) {
                        Ctx->WifiEvents++;
                        Ctx->WifiEvtCommon = common;
                        Ctx->WifiEvtCmd = ecmd;
                        Ctx->WifiEvtPlen = (ULONG)p[2] | ((ULONG)p[3] << 8);
                        Ctx->WifiEvtMstime = emt;
                        Ctx->WifiEvtStatus = (ULONG)(LONG)(signed char)p[8];
                        Ctx->WifiEvtLen = len;
                        RtlZeroMemory(Ctx->WifiEvtRaw, sizeof(Ctx->WifiEvtRaw));
                        {
                            ULONG copy = len < sizeof(Ctx->WifiEvtRaw) ? len : sizeof(Ctx->WifiEvtRaw);

                            RtlCopyMemory(Ctx->WifiEvtRaw, p, copy);
                        }
                        if ((common & 0x07) == 1) {
                            Gta8WifiEvent(Ctx, p, len);
                        }
                    }
                }
            }
            if (accept) {
                ULONG n = len;

                if (ReplyCap == 0) {
                    n = 0;
                } else if (n > ReplyCap - 1) {
                    n = ReplyCap - 1;
                }
                if (n != 0) {
                    RtlCopyMemory(Reply, Buf + pstart, n);
                }
                Reply[n] = 0;
                *ReplyLen = n;
            }
        }
        sum += len;
        off = pstart + psize;
    }
    /* EAPOL frames were queued by Gta8NoteDataFrame while parsing; handle
     * them here, after the parser is done with IoBuf (msg2/msg4 TX reuse it). */
    if (Ctx->WpaActive != 0 && Ctx->WpaBusy == 0 &&
        Ctx->WpaQueueHead != Ctx->WpaQueueTail) {
        Gta8WpaProcessQueue(Ctx);
    }
}

/* Poll the FIFO blindly (Linux rx-polling style) and parse until a packet on
 * WaitChan arrives or TimeoutMs elapses. CCCR 0x05 is only sampled for
 * diagnostics: on this board the in-band pending bit stays clear even when
 * the FIFO can be read. Returns 0 when the packet arrived. */
static int
Gta8RxWait(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR WaitChan, _Out_writes_opt_(ReplyCap) PCHAR Reply,
           _In_ ULONG ReplyCap, _Out_ PULONG ReplyLen, _In_ ULONG TimeoutMs,
           _In_ ULONG MatchCmd, _In_ ULONG MatchMstime)
{
    ULONGLONG deadline = KeQueryInterruptTime() + (ULONGLONG)TimeoutMs * 10000ULL;
    ULONG readLen = GTA8_BLOCK_SIZE * 2;
    ULONG outer = 0;

    *ReplyLen = 0;
    if (ReplyCap != 0) {
        Reply[0] = 0;
    }
    Gta8DelayMs(10);
    while (KeQueryInterruptTime() < deadline) {
        UCHAR pend = 0;
        ULONG budget;
        BOOLEAN more = FALSE;

        if (outer < 4 || (outer % 10) == 0) {
            if (Gta8ReadCccr(Ctx, 0x05, &pend) == 0) {
                Ctx->Cccr05Reads++;
                if (Ctx->Cccr05Reads == 1) {
                    Ctx->Cccr05First = pend;
                }
                if (pend > Ctx->Cccr05Max) {
                    Ctx->Cccr05Max = pend;
                }
                if ((pend & 0x02) != 0) {
                    Ctx->Cccr05PendSeen++;
                }
            }
        }
        budget = 16;
        while (budget-- > 0) {
            ULONG next = 0;
            ULONG i;
            BOOLEAN nonzero = FALSE;
            int r;

            if (readLen < GTA8_BLOCK_SIZE || readLen > GTA8_RX_MAX ||
                (readLen % GTA8_BLOCK_SIZE) != 0) {
                readLen = GTA8_BLOCK_SIZE * 2;
            }
            Ctx->RxReadLenLast = readLen;
            RtlZeroMemory(Ctx->IoBuf, readLen);
            r = Gta8Cmd53(Ctx, 1, 0x20, FALSE, FALSE, TRUE, Ctx->IoBuf, readLen);
            Ctx->RxReads++;
            if (r != 0) {
                Ctx->RxReadErrors++;
                Ctx->RxLastErrorStatus = Ctx->LastSdStatus;
                Gta8AbortIo(Ctx);
                readLen = GTA8_BLOCK_SIZE * 2;
                break;
            }
            for (i = 0; i < readLen; i++) {
                if (Ctx->IoBuf[i] != 0) {
                    nonzero = TRUE;
                    break;
                }
            }
            if (nonzero) {
                Ctx->RxNonZero++;
                if (Ctx->RxSampleRead == 0) {
                    ULONG copy = readLen < sizeof(Ctx->RxSample) ? readLen : sizeof(Ctx->RxSample);
                    ULONG a5 = 0, fill = 0, k;

                    Ctx->RxSampleRead = Ctx->RxReads;
                    Ctx->RxSampleLen = readLen;
                    for (k = 0; k < readLen; k++) {
                        if (Ctx->IoBuf[k] == 0xA5) {
                            a5++;
                        }
                    }
                    for (k = 0; k + 4 <= readLen; k += 4) {
                        if (GTA8_LE32(Ctx->IoBuf + k) == 0xFF001E3FUL) {
                            fill++;
                        }
                    }
                    Ctx->RxSampleA5 = a5;
                    Ctx->RxFillerHits = fill;
                    RtlZeroMemory(Ctx->RxSample, sizeof(Ctx->RxSample));
                    RtlCopyMemory(Ctx->RxSample, Ctx->IoBuf, copy);
                    if (readLen >= sizeof(Ctx->RxTail)) {
                        RtlCopyMemory(Ctx->RxTail,
                                      Ctx->IoBuf + readLen - sizeof(Ctx->RxTail),
                                      sizeof(Ctx->RxTail));
                    }
                }
            }
            Gta8ParseRx(Ctx, Ctx->IoBuf, readLen, WaitChan, Reply, ReplyCap, ReplyLen, &next,
                        MatchCmd, MatchMstime, FALSE);
            if (*ReplyLen != 0) {
                return 0;
            }
            if (next == 0) {
                readLen = GTA8_BLOCK_SIZE * 2;
                break;
            }
            {
                ULONG k = (next >> 10) + 1;
                ULONG want = next + 8 * k + 64;
                ULONG aligned = ((want + GTA8_BLOCK_SIZE - 1) / GTA8_BLOCK_SIZE) * GTA8_BLOCK_SIZE;

                if (aligned < GTA8_BLOCK_SIZE * 2) {
                    aligned = GTA8_BLOCK_SIZE * 2;
                }
                if (aligned > GTA8_RX_MAX) {
                    aligned = GTA8_RX_MAX;
                }
                readLen = aligned;
            }
            more = TRUE;
        }
        if (KeQueryInterruptTime() >= deadline) {
            break;
        }
        if (more) {
            Gta8DelayMs(1);
        } else {
            Gta8DelayMs(outer < 10 ? 10 : 50);
        }
        outer++;
    }
    return -1;
}

/* Poll the FIFO and dispatch unsolicited events until ScanDoneSeen is set or
 * TimeoutMs elapses. Used after WIFI_CMD_SCAN: results are MGMT_FRAME events
 * followed by SCAN_DONE, all on RX channel 22. */
static VOID
Gta8RxPumpEvents(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ ULONG TimeoutMs, _In_ PULONG Stop)
{
    ULONGLONG deadline = KeQueryInterruptTime() + (ULONGLONG)TimeoutMs * 10000ULL;
    ULONG readLen = GTA8_BLOCK_SIZE * 2;

    while (KeQueryInterruptTime() < deadline && *Stop == 0) {
        ULONG next = 0, dummy = 0, i;
        BOOLEAN nonzero = FALSE;
        int r;

        if (readLen < GTA8_BLOCK_SIZE || readLen > GTA8_RX_MAX ||
            (readLen % GTA8_BLOCK_SIZE) != 0) {
            readLen = GTA8_BLOCK_SIZE * 2;
        }
        Ctx->RxReadLenLast = readLen;
        RtlZeroMemory(Ctx->IoBuf, readLen);
        r = Gta8Cmd53(Ctx, 1, 0x20, FALSE, FALSE, TRUE, Ctx->IoBuf, readLen);
        Ctx->RxReads++;
        if (r != 0) {
            Ctx->RxReadErrors++;
            Ctx->RxLastErrorStatus = Ctx->LastSdStatus;
            Gta8AbortIo(Ctx);
            readLen = GTA8_BLOCK_SIZE * 2;
            Gta8DelayMs(20);
            continue;
        }
        for (i = 0; i < readLen; i++) {
            if (Ctx->IoBuf[i] != 0) {
                nonzero = TRUE;
                break;
            }
        }
        Gta8ParseRx(Ctx, Ctx->IoBuf, readLen, 0, NULL, 0, &dummy, &next,
                    0, 0, TRUE);
        if (next == 0) {
            readLen = GTA8_BLOCK_SIZE * 2;
        } else {
            ULONG k = (next >> 10) + 1;
            ULONG want = next + 8 * k + 64;
            ULONG aligned = ((want + GTA8_BLOCK_SIZE - 1) / GTA8_BLOCK_SIZE) * GTA8_BLOCK_SIZE;

            if (aligned < GTA8_BLOCK_SIZE * 2) {
                aligned = GTA8_BLOCK_SIZE * 2;
            }
            if (aligned > GTA8_RX_MAX) {
                aligned = GTA8_RX_MAX;
            }
            readLen = aligned;
        }
        if (!nonzero && next == 0) {
            Gta8DelayMs(20);
        } else {
            Gta8DelayMs(1);
        }
    }
}

/* Send one packet on TX channel Chan (one block of zeros padded to 840)
 * and wait for a reply on RX channel WaitChan. */
static int
Gta8TxRxMatch(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Chan, _In_reads_(Len) const UCHAR *Payload, _In_ ULONG Len,
              _In_ UCHAR WaitChan, _In_ ULONG TimeoutMs, _Out_writes_opt_(ReplyCap) PCHAR Reply, _In_ ULONG ReplyCap,
              _Out_ PULONG ReplyLen, _Out_ PULONG ReplyStatus, _In_ ULONG MatchCmd, _In_ ULONG MatchMstime)
{
    ULONG total;
    int r;

    *ReplyLen = 0;
    *ReplyStatus = 0xFFFFFFFF;
    if (ReplyCap != 0) {
        Reply[0] = 0;
    }
    if (Len == 0 || Len > 1676) {
        return -1;
    }
    (VOID)Gta8WakeChip(Ctx);
    total = Gta8Align4(4 + Gta8Align4(Len) + 4);
    total = ((total + GTA8_BLOCK_SIZE - 1) / GTA8_BLOCK_SIZE) * GTA8_BLOCK_SIZE;
    if (total > Ctx->IoBufSize) {
        return -1;
    }
    RtlZeroMemory(Ctx->IoBuf, total);
    Gta8PutLE32(Ctx->IoBuf, ((ULONG)(Chan & 0xF) << 24) | ((Len & 0xFFFF) << 7));
    RtlCopyMemory(Ctx->IoBuf + 4, Payload, Len);
    Gta8PutLE32(Ctx->IoBuf + 4 + Gta8Align4(Len), 0x00800000);
    r = Gta8Cmd53(Ctx, 1, 0x20, FALSE, TRUE, TRUE, Ctx->IoBuf, total);
    Ctx->TxCount++;
    if (r != 0) {
        Ctx->TxErrors++;
        Gta8AbortIo(Ctx);
        *ReplyStatus = 2;
        return -1;
    }
    if (Gta8RxWait(Ctx, WaitChan, Reply, ReplyCap, ReplyLen, TimeoutMs, MatchCmd, MatchMstime) == 0) {
        *ReplyStatus = 0;
        return 0;
    }
    *ReplyStatus = 1;
    return -1;
}

static int
Gta8TxRx(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Chan, _In_reads_(Len) const UCHAR *Payload, _In_ ULONG Len,
         _In_ UCHAR WaitChan, _In_ ULONG TimeoutMs, _Out_writes_opt_(ReplyCap) PCHAR Reply, _In_ ULONG ReplyCap,
         _Out_ PULONG ReplyLen, _Out_ PULONG ReplyStatus)
{
    return Gta8TxRxMatch(Ctx, Chan, Payload, Len, WaitChan, TimeoutMs, Reply, ReplyCap,
                         ReplyLen, ReplyStatus, 0, 0);
}

/* Fire-and-forget packet send on TX channel Chan (puh + payload + EOF in one
 * 840-byte block). Used for data frames on TX channel 10, which have no
 * command reply; credit/LUT updates and RX data arrive asynchronously. */
static int
Gta8TxPacket(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Chan, _In_reads_(Len) const UCHAR *Payload, _In_ ULONG Len)
{
    ULONG total;
    int r;

    if (Len == 0 || Len > 1676) {
        return -1;
    }
    (VOID)Gta8WakeChip(Ctx);
    total = Gta8Align4(4 + Gta8Align4(Len) + 4);
    total = ((total + GTA8_BLOCK_SIZE - 1) / GTA8_BLOCK_SIZE) * GTA8_BLOCK_SIZE;
    if (total > Ctx->IoBufSize) {
        return -1;
    }
    RtlZeroMemory(Ctx->IoBuf, total);
    Gta8PutLE32(Ctx->IoBuf, ((ULONG)(Chan & 0xF) << 24) | ((Len & 0xFFFF) << 7));
    RtlCopyMemory(Ctx->IoBuf + 4, Payload, Len);
    Gta8PutLE32(Ctx->IoBuf + 4 + Gta8Align4(Len), 0x00800000);
    r = Gta8Cmd53(Ctx, 1, 0x20, FALSE, TRUE, TRUE, Ctx->IoBuf, total);
    Ctx->TxCount++;
    if (r != 0) {
        Ctx->TxErrors++;
        Gta8AbortIo(Ctx);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------ bring-up */

/* Wi-Fi CPU command protocol (Linux wl_intf.c / cmdevt.c):
 * TX channel 8 is puh subtype 8; replies arrive on RX channel 22 (subtype 10,
 * +12 in the SDIO HAL mapping). Payload is sprdwl_cmd_hdr (12 bytes):
 *   [0] type:3=0 | reserve:1 | rsp:1 | ctx_id:3
 *   [1] cmd_id, [2:3] plen (LE16, includes hdr), [4:7] mstime (LE32),
 *   [8] status (s8), [9] rsp_cnt, [10:11] reserved, then paydata. */
#define GTA8_WIFI_CHAN_TX_CMD     8
#define GTA8_WIFI_CMD_SYNC_VERSION 9
#define GTA8_WIFI_API_MAP_SIZE    256
#define GTA8_WIFI_SYNC_MSTIME     0x13572468UL

static VOID
Gta8WifiSyncVersion(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR payload[12 + 4 + GTA8_WIFI_API_MAP_SIZE];
    UCHAR reply[512];
    PUCHAR map;
    ULONG replyLen = 0, status = 0, plen = 0, i;

    RtlZeroMemory(payload, sizeof(payload));
    map = payload + 16;
    payload[0] = 0x10; /* type = CMD (0), rsp = 1, ctx_id = 0 */
    payload[1] = GTA8_WIFI_CMD_SYNC_VERSION;
    payload[2] = (UCHAR)(sizeof(payload) & 0xFF);
    payload[3] = (UCHAR)((sizeof(payload) >> 8) & 0xFF);
    Gta8PutLE32(payload + 4, GTA8_WIFI_SYNC_MSTIME);
    Gta8PutLE32(payload + 12, 1); /* sprdwl_cmd_api_t.main_ver */
    /* Driver API map from api_version.c (g_api_array[].drv_version). */
    for (i = 0; i <= 41; i++) {
        map[i] = 1;
    }
    for (i = 56; i <= 80; i++) {
        map[i] = 1;
    }
    for (i = 128; i <= 134; i++) {
        map[i] = 1;
    }
    map[136] = 1;
    map[137] = 1;
    map[160] = 1;
    map[161] = 1;
    for (i = 176; i <= 179; i++) {
        map[i] = 1;
    }
    map[224] = 1;
    for (i = 242; i <= 248; i++) {
        map[i] = 1;
    }

    Gta8Crumb(Ctx, "stage 4: wifi sync_version");
    RtlZeroMemory(reply, sizeof(reply));
    (VOID)Gta8TxRx(Ctx, GTA8_WIFI_CHAN_TX_CMD, payload, sizeof(payload),
                   GTA8_WIFI_CHAN_RX_CMD, 3000, (PCHAR)reply, sizeof(reply),
                   &replyLen, &status);
    Ctx->WifiSyncStatus = status;
    Ctx->WifiSyncLen = replyLen;
    Ctx->WifiSyncCmd = GTA8_WIFI_CMD_SYNC_VERSION;
    Ctx->WifiSyncMstime = GTA8_WIFI_SYNC_MSTIME;
    if (replyLen != 0) {
        ULONG copy = replyLen < sizeof(Ctx->WifiSyncRaw) ? replyLen : sizeof(Ctx->WifiSyncRaw);

        RtlCopyMemory(Ctx->WifiSyncRaw, reply, copy);
    }
    if (replyLen >= 12) {
        ULONG common = reply[0];

        Ctx->WifiSyncHdrType = common & 0x07;
        Ctx->WifiSyncHdrRsp = (common >> 4) & 0x01;
        Ctx->WifiSyncHdrCtx = (common >> 5) & 0x07;
        Ctx->WifiSyncHdrCmd = reply[1];
        plen = (ULONG)reply[2] | ((ULONG)reply[3] << 8);
        Ctx->WifiSyncPlen = plen;
        Ctx->WifiSyncHdrMstime = GTA8_LE32(reply + 4);
        Ctx->WifiSyncHdrStatus = (ULONG)(LONG)(signed char)reply[8];
        if (plen >= 16 && replyLen >= 16) {
            Ctx->WifiSyncMainFw = GTA8_LE32(reply + 12);
        }
        if (plen >= 16 + GTA8_WIFI_API_MAP_SIZE && replyLen >= 16 + GTA8_WIFI_API_MAP_SIZE) {
            for (i = 0; i < GTA8_WIFI_API_MAP_SIZE; i++) {
                UCHAR v = reply[16 + i];

                if (v != 0) {
                    Ctx->WifiSyncApiCount++;
                    Ctx->WifiSyncApiSum += v;
                }
            }
        }
    }
    if (status == 0) {
        Gta8PutString(Ctx, L"FwState", "wifi-sync");
    }
    Gta8Crumb(Ctx, "stage 4: wifi sync_version done");
}

/* Stage 5: download the Board/RF calibration INI (3 sections) and query
 * firmware info. INI binary sections are generated offline from the stock
 * Samsung wifi_board_config.ini (main) / wifi_board_config_aa.ini (variant 1)
 * with the exact struct layout and parser of Linux rf_marlin3.c. */
#define GTA8_WIFI_CMD_GET_INFO     1
#define GTA8_WIFI_CMD_DOWNLOAD_INI 76
#define GTA8_WIFI_CMD_MAX_DATA     1600

static USHORT
Gta8Crc16(_In_reads_(Len) const UCHAR *Buf, _In_ ULONG Len)
{
    static const USHORT table[16] = {
        0x0000, 0xCC01, 0xD801, 0x1400, 0xF001, 0x3C00,
        0x2800, 0xE401, 0xA001, 0x6C00, 0x7800, 0xB401,
        0x5000, 0x9C01, 0x8801, 0x4400,
    };
    USHORT crc = 0xFFFF;
    ULONG i;

    for (i = 0; i < Len; i++) {
        UCHAR ch = Buf[i];

        crc = (USHORT)(table[(ch ^ crc) & 15] ^ (crc >> 4));
        crc = (USHORT)(table[((ch >> 4) ^ crc) & 15] ^ (crc >> 4));
    }
    return crc;
}

/* Returns 0 when the reply arrived, matched cmd_id/mstime and hdr.status == 0;
 * 1 on transport/timeout, 2 on malformed/mismatched reply, 3 on hdr.status. */
static int
Gta8WifiCommand(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR CmdId,
                _In_reads_(DataLen) const UCHAR *Data, _In_ ULONG DataLen,
                _Out_writes_opt_(ReplyCap) PCHAR Reply, _In_ ULONG ReplyCap,
                _Out_ PULONG ReplyLen, _Out_ PULONG Mstime,
                _Out_ PULONG HdrStatus, _Out_ PULONG HdrCmd,
                _Out_ PULONG HdrMstime, _Out_ PULONG Plen)
{
    UCHAR cmd[12 + GTA8_WIFI_CMD_MAX_DATA];
    PUCHAR raw = (PUCHAR)Reply;
    ULONG transport = 0xFFFFFFFF;
    ULONG len = 0, plen, mstime;
    int r;

    *ReplyLen = 0;
    *Mstime = 0;
    *HdrStatus = 0xFFFFFFFF;
    *HdrCmd = 0;
    *HdrMstime = 0;
    *Plen = 0;
    if (ReplyCap != 0) {
        Reply[0] = 0;
    }
    if (DataLen > GTA8_WIFI_CMD_MAX_DATA) {
        return 2;
    }
    RtlZeroMemory(cmd, 12 + DataLen);
    cmd[0] = 0x10; /* type = CMD, rsp = 1, ctx_id = 0 */
    cmd[1] = CmdId;
    plen = 12 + DataLen;
    cmd[2] = (UCHAR)(plen & 0xFF);
    cmd[3] = (UCHAR)((plen >> 8) & 0xFF);
    mstime = Ctx->WifiMstime++;
    Gta8PutLE32(cmd + 4, mstime);
    if (DataLen != 0) {
        RtlCopyMemory(cmd + 12, Data, DataLen);
    }
    (VOID)Gta8TxRxMatch(Ctx, GTA8_WIFI_CHAN_TX_CMD, cmd, 12 + DataLen,
                        GTA8_WIFI_CHAN_RX_CMD, 5000, Reply, ReplyCap, &len, &transport,
                        CmdId, mstime);
    *ReplyLen = len;
    *Mstime = mstime;
    if (transport != 0) {
        return 1;
    }
    if (len < 12 || Reply == NULL) {
        return 2;
    }
    *HdrCmd = raw[1];
    plen = (ULONG)raw[2] | ((ULONG)raw[3] << 8);
    *Plen = plen;
    *HdrMstime = GTA8_LE32(raw + 4);
    *HdrStatus = (ULONG)(LONG)(signed char)raw[8];
    if (*HdrCmd != CmdId || *HdrMstime != mstime) {
        return 2;
    }
    if (*HdrStatus != 0) {
        return 3;
    }
    return 0;
}

static VOID
Gta8WifiDownloadIni(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    const UCHAR *sec[3];
    ULONG lens[3];
    ULONG k;
    UCHAR buf[4 + GTA8_WIFI_CMD_MAX_DATA + 2];
    CHAR reply[512];

    if (Ctx->IniVariant) {
        sec[0] = g_gta8IniAa_Sec1;
        sec[1] = g_gta8IniAa_Sec2;
        sec[2] = g_gta8IniAa_Sec3;
        lens[0] = sizeof(g_gta8IniAa_Sec1);
        lens[1] = sizeof(g_gta8IniAa_Sec2);
        lens[2] = sizeof(g_gta8IniAa_Sec3);
    } else {
        sec[0] = g_gta8IniMain_Sec1;
        sec[1] = g_gta8IniMain_Sec2;
        sec[2] = g_gta8IniMain_Sec3;
        lens[0] = sizeof(g_gta8IniMain_Sec1);
        lens[1] = sizeof(g_gta8IniMain_Sec2);
        lens[2] = sizeof(g_gta8IniMain_Sec3);
    }
    Ctx->IniRfLen = lens[2];
    for (k = 0; k < 3; k++) {
        ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
        USHORT crc;
        int r;

        RtlZeroMemory(buf, 4 + lens[k] + 2);
        buf[0] = (UCHAR)(k + 1);
        RtlCopyMemory(buf + 4, sec[k], lens[k]);
        crc = Gta8Crc16(sec[k], lens[k]);
        buf[4 + lens[k]] = (UCHAR)(crc & 0xFF);
        buf[4 + lens[k] + 1] = (UCHAR)((crc >> 8) & 0xFF);
        if (k == 0) {
            Ctx->IniCrc1 = crc;
            Gta8Crumb(Ctx, "stage 5: download ini sec1");
        } else if (k == 1) {
            Ctx->IniCrc2 = crc;
            Gta8Crumb(Ctx, "stage 5: download ini sec2");
        } else {
            Ctx->IniCrc3 = crc;
            Gta8Crumb(Ctx, "stage 5: download ini sec3");
        }
        RtlZeroMemory(reply, sizeof(reply));
        r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_DOWNLOAD_INI, buf, 4 + lens[k] + 2,
                            reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                            &hdrCmd, &hdrMstime, &plen);
        if (k == 0) {
            Ctx->Ini1Status = (ULONG)r;
            Ctx->Ini1Len = replyLen;
            Ctx->Ini1Plen = plen;
            Ctx->Ini1HdrStatus = hdrStatus;
            Ctx->Ini1HdrCmd = hdrCmd;
            Ctx->Ini1HdrMstime = hdrMstime;
            Ctx->Ini1Mstime = mstime;
        } else if (k == 1) {
            Ctx->Ini2Status = (ULONG)r;
            Ctx->Ini2Len = replyLen;
            Ctx->Ini2Plen = plen;
            Ctx->Ini2HdrStatus = hdrStatus;
            Ctx->Ini2HdrCmd = hdrCmd;
            Ctx->Ini2HdrMstime = hdrMstime;
            Ctx->Ini2Mstime = mstime;
        } else {
            Ctx->Ini3Status = (ULONG)r;
            Ctx->Ini3Len = replyLen;
            Ctx->Ini3Plen = plen;
            Ctx->Ini3HdrStatus = hdrStatus;
            Ctx->Ini3HdrCmd = hdrCmd;
            Ctx->Ini3HdrMstime = hdrMstime;
            Ctx->Ini3Mstime = mstime;
        }
        if (r != 0) {
            Gta8Crumb(Ctx, k == 0 ? "stage 5: ini sec1 failed" :
                              (k == 1 ? "stage 5: ini sec2 failed" : "stage 5: ini sec3 failed"));
            return;
        }
    }
    Gta8PutString(Ctx, L"FwState", "wifi-ini");
    Gta8Crumb(Ctx, "stage 5: download ini done");
}

static VOID
Gta8WifiGetInfo(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR tlv[5];
    CHAR reply[512];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    int r;

    /* struct ap_version_tlv_elmt: type=NOTIFY_AP_VERSION(2) u16, len=1 u16,
     * ap_version=NOTIFY_AP_VERSION_USER(0). */
    tlv[0] = 2;
    tlv[1] = 0;
    tlv[2] = 1;
    tlv[3] = 0;
    tlv[4] = 0;
    Gta8Crumb(Ctx, "stage 5: get info");
    RtlZeroMemory(reply, sizeof(reply));
    r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_GET_INFO, tlv, sizeof(tlv),
                        reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                        &hdrCmd, &hdrMstime, &plen);
    Ctx->InfoStatus = (ULONG)r;
    Ctx->InfoPlen = plen;
    Ctx->InfoHdrStatus = hdrStatus;
    Ctx->InfoHdrCmd = hdrCmd;
    Ctx->InfoHdrMstime = hdrMstime;
    Ctx->InfoMstime = mstime;
    Ctx->InfoLen = 0;
    if (replyLen >= 12 && plen >= 12) {
        PUCHAR pay = (PUCHAR)reply + 12;
        ULONG payLen = plen - 12;

        if (payLen > replyLen - 12) {
            payLen = replyLen - 12;
        }
        Ctx->InfoLen = payLen;
        RtlZeroMemory(Ctx->InfoRaw, sizeof(Ctx->InfoRaw));
        {
            ULONG copy = payLen < sizeof(Ctx->InfoRaw) ? payLen : sizeof(Ctx->InfoRaw);

            if (copy != 0) {
                RtlCopyMemory(Ctx->InfoRaw, pay, copy);
            }
        }
        if (payLen >= 20) {
            Ctx->InfoChipModel = GTA8_LE32(pay + 0);
            Ctx->InfoChipVer = GTA8_LE32(pay + 4);
            Ctx->InfoFwVer = GTA8_LE32(pay + 8);
            Ctx->InfoFwStd = GTA8_LE32(pay + 12);
            Ctx->InfoFwCapa = GTA8_LE32(pay + 16);
        }
        if (payLen >= 24) {
            Ctx->InfoMaxSta = pay[20];
            Ctx->InfoMaxAcl = pay[21];
            Ctx->InfoMaxMc = pay[22];
        }
        if (payLen >= 82) {
            RtlCopyMemory(Ctx->InfoMac, pay + 76, sizeof(Ctx->InfoMac));
        }
        if (payLen >= 83) {
            Ctx->InfoCredit = pay[82];
        }
    }
    if (r == 0) {
        Gta8PutString(Ctx, L"FwState", "wifi-ready");
        Gta8Crumb(Ctx, "stage 5: get info done");
    } else {
        Gta8Crumb(Ctx, "stage 5: get info failed");
    }
}

/* Stage 6: WIFI_CMD_OPEN (3) with struct sprdwl_cmd_open (packed):
 * u8 mode (1 = STATION), u8 reserved (0), u8 mac[6]. The reply carries the
 * assigned ctx_id in hdr.common.ctx_id (bits 7:5 of the first byte) and the
 * one-byte paydata mirrors it. */
#define GTA8_WIFI_CMD_OPEN 3
#define GTA8_WIFI_MODE_STATION 1

static VOID
Gta8WifiOpen(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR data[8];
    CHAR reply[512];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    UCHAR mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    BOOLEAN haveMac = FALSE;
    int r;

    /* Use the firmware MAC if GET_INFO returned a valid unicast address. */
    if (Ctx->InfoMac[0] != 0 || Ctx->InfoMac[1] != 0 || Ctx->InfoMac[2] != 0 ||
        Ctx->InfoMac[3] != 0 || Ctx->InfoMac[4] != 0 || Ctx->InfoMac[5] != 0) {
        if ((Ctx->InfoMac[0] & 0x01) == 0) {
            RtlCopyMemory(mac, Ctx->InfoMac, sizeof(mac));
            haveMac = TRUE;
        }
    }
    if (!haveMac) {
        mac[0] |= 0x02; /* locally administered */
    }
    RtlZeroMemory(data, sizeof(data));
    data[0] = GTA8_WIFI_MODE_STATION;
    data[1] = 0;
    RtlCopyMemory(data + 2, mac, sizeof(mac));
    RtlCopyMemory(Ctx->OpenMac, mac, sizeof(mac));
    Gta8Crumb(Ctx, "stage 6: open fw");
    RtlZeroMemory(reply, sizeof(reply));
    r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_OPEN, data, sizeof(data),
                        reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                        &hdrCmd, &hdrMstime, &plen);
    Ctx->OpenStatus = (ULONG)r;
    Ctx->OpenLen = replyLen;
    Ctx->OpenPlen = plen;
    Ctx->OpenHdrStatus = hdrStatus;
    Ctx->OpenHdrCmd = hdrCmd;
    Ctx->OpenHdrMstime = hdrMstime;
    Ctx->OpenMstime = mstime;
    Ctx->OpenCommon = 0;
    Ctx->OpenCtx = 0xFF;
    Ctx->OpenPay0 = 0xFFFFFFFFUL;
    if (replyLen >= 12) {
        PUCHAR raw = (PUCHAR)reply;

        Ctx->OpenCommon = raw[0];
        Ctx->OpenCtx = (ULONG)((raw[0] >> 5) & 0x07);
        if (plen >= 13 && replyLen >= 13) {
            Ctx->OpenPay0 = raw[12];
        }
    }
    if (r == 0) {
        Gta8PutString(Ctx, L"FwState", "wifi-open");
        Gta8Crumb(Ctx, "stage 6: open done");
    } else {
        Gta8Crumb(Ctx, "stage 6: open failed");
    }
}

/* Stage 7: WIFI_CMD_SCAN (11) on ctx 0. Payload is struct sprdwl_cmd_scan
 * (packed): le32 channels bitmask (bit 0 = channel 1), le32 reserved,
 * le16 ssid_len (0 = wildcard), then struct sprdwl_5g_chn { le16 n_5g_chn }
 * = 12 bytes total. Reply paydata: sprdwl_cmd_rsp_state_code (le32). Scan
 * results arrive asynchronously on RX chan 22 as WIFI_EVENT_MGMT_FRAME
 * (0x83, frame type 4 = SPRDWL_FRAME_SCAN) followed by WIFI_EVENT_SCAN_DONE
 * (0x82, type 1 = SPRDWL_SCAN_DONE). */
#define GTA8_WIFI_CMD_SCAN      11
#define GTA8_WIFI_SCAN_CH_2G    0x3FFFUL
#define GTA8_SCAN_PUMP_MS       9000

static VOID
Gta8WifiScan(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR data[12];
    CHAR reply[512];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    int r;

    Ctx->ScanEvents = 0;
    Ctx->ScanMgmt = 0;
    Ctx->ScanMgmtScan = 0;
    Ctx->ScanMgmtOther = 0;
    Ctx->ScanDoneSeen = 0;
    Ctx->ScanDoneType = 0;
    Ctx->ScanEvtOther = 0;
    Ctx->ScanEvtCmd = 0;
    Ctx->ScanEvtPlen = 0;
    Ctx->ScanEvtLen = 0;
    RtlZeroMemory(Ctx->ScanEvtRaw, sizeof(Ctx->ScanEvtRaw));
    Ctx->ScanFirstType = 0;
    Ctx->ScanFirstChan = 0;
    Ctx->ScanFirstSig = 0;
    RtlZeroMemory(Ctx->ScanFirstBssid, sizeof(Ctx->ScanFirstBssid));
    Ctx->ScanFirstFrameLen = 0;
    Ctx->ScanFirstSsidLen = 0;
    RtlZeroMemory(Ctx->ScanFirstSsid, sizeof(Ctx->ScanFirstSsid));
    RtlZeroMemory(Ctx->ScanFirstFrame, sizeof(Ctx->ScanFirstFrame));
    Ctx->MatchFound = 0;
    RtlZeroMemory(Ctx->MatchBssid, sizeof(Ctx->MatchBssid));
    Ctx->MatchChan = 0;
    Ctx->MatchSig = 0;
    Ctx->MatchFrameLen = 0;

    RtlZeroMemory(data, sizeof(data));
    Gta8PutLE32(data, GTA8_WIFI_SCAN_CH_2G); /* channels 1..14 */
    Gta8Crumb(Ctx, "stage 7: scan request");
    RtlZeroMemory(reply, sizeof(reply));
    r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_SCAN, data, sizeof(data),
                        reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                        &hdrCmd, &hdrMstime, &plen);
    Ctx->ScanStatus = (ULONG)r;
    Ctx->ScanLen = replyLen;
    Ctx->ScanPlen = plen;
    Ctx->ScanHdrStatus = hdrStatus;
    Ctx->ScanHdrCmd = hdrCmd;
    Ctx->ScanHdrMstime = hdrMstime;
    Ctx->ScanMstime = mstime;
    Ctx->ScanState = 0xFFFFFFFFUL;
    RtlZeroMemory(Ctx->ScanReplyRaw, sizeof(Ctx->ScanReplyRaw));
    if (replyLen != 0) {
        ULONG copy = replyLen < sizeof(Ctx->ScanReplyRaw) ?
                     replyLen : sizeof(Ctx->ScanReplyRaw);

        RtlCopyMemory(Ctx->ScanReplyRaw, reply, copy);
        if (replyLen >= 16) {
            Ctx->ScanState = GTA8_LE32((PUCHAR)reply + 12);
        }
    }
    if (r == 0) {
        Gta8Crumb(Ctx, "stage 7: scan pump events");
        Gta8RxPumpEvents(Ctx, GTA8_SCAN_PUMP_MS, &Ctx->ScanDoneSeen);
        Gta8PutString(Ctx, L"FwState",
                      (Ctx->ScanDoneSeen && Ctx->ScanDoneType == 1) ?
                      "wifi-scan" : "wifi-scan-partial");
        Gta8Crumb(Ctx, "stage 7: scan done");
    } else {
        Gta8Crumb(Ctx, "stage 7: scan failed");
    }
}

/* WIFI_CMD_SET_IE (25): struct sprdwl_cmd_set_ie (packed) = u8 type,
 * le16 len, u8 data[len]. Linux calls sprdwl_set_ie(SPRDWL_IE_ASSOC_REQ,
 * sme->ie, sme->ie_len) right before WIFI_CMD_CONNECT so the firmware adds
 * the wpa_supplicant association-request IEs (RSN/WPA IE, ext caps) to the
 * (Re)Association Request. Without the RSN IE the AP associates in open
 * mode and never starts the WPA2 4-way handshake (no EAPOL on RX chan 24). */
#define GTA8_WIFI_CMD_SET_IE       25
#define GTA8_IE_ASSOC_REQ          3
static const UCHAR g_Gta8RsnIeWpa2Psk[22] = {
    0x30, 0x14,                         /* RSN IE, len 20 */
    0x01, 0x00,                         /* version 1 */
    0x00, 0x0F, 0xAC, 0x04,             /* group cipher: CCMP */
    0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, /* pairwise: 1 x CCMP */
    0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02, /* AKM: 1 x PSK */
    0x00, 0x00                          /* RSN capabilities */
};

static int
Gta8WifiSetIe(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Type,
              _In_reads_(IeLen) const UCHAR *Ie, _In_ ULONG IeLen)
{
    UCHAR data[3 + 64];
    CHAR reply[256];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    int r;

    if (IeLen > sizeof(data) - 3) {
        return 2;
    }
    RtlZeroMemory(data, sizeof(data));
    data[0] = Type;
    data[1] = (UCHAR)(IeLen & 0xFF);
    data[2] = (UCHAR)((IeLen >> 8) & 0xFF);
    if (IeLen != 0) {
        RtlCopyMemory(data + 3, Ie, IeLen);
    }
    RtlZeroMemory(reply, sizeof(reply));
    r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_SET_IE, data, 3 + IeLen,
                        reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                        &hdrCmd, &hdrMstime, &plen);
    Ctx->SetIeStatus = (ULONG)r;
    Ctx->SetIeLen = replyLen;
    Ctx->SetIePlen = plen;
    Ctx->SetIeHdrStatus = hdrStatus;
    Ctx->SetIeHdrCmd = hdrCmd;
    Ctx->SetIeHdrMstime = hdrMstime;
    Ctx->SetIeMstime = mstime;
    Ctx->SetIeDataLen = IeLen;
    RtlZeroMemory(Ctx->SetIeReplyRaw, sizeof(Ctx->SetIeReplyRaw));
    if (replyLen != 0) {
        ULONG copy = replyLen < sizeof(Ctx->SetIeReplyRaw) ?
                     replyLen : sizeof(Ctx->SetIeReplyRaw);

        RtlCopyMemory(Ctx->SetIeReplyRaw, reply, copy);
    }
    return r;
}

/* Stage 8: WIFI_CMD_CONNECT (10). Payload is struct sprdwl_cmd_connect
 * (packed, 82 bytes): le32 wpa_versions, u8 bssid[6], u8 channel, u8 auth_type,
 * u8 pairwise_cipher, u8 group_cipher, u8 key_mgmt, u8 mfp_enable, u8 psk_len,
 * u8 ssid_len, u8 psk[32], u8 ssid[32]. The target BSSID/channel come from a
 * fresh wildcard scan. For WPA2-PSK: wpa_versions=2 (WPA_VERSION_2), CCMP(4)
 * and PSK(2) each OR'ed with SPRDWL_VALID_CONFIG (0x80). */
#define GTA8_WIFI_CMD_CONNECT     10
#define GTA8_CONNECT_PUMP_MS      12000
#define GTA8_CONNECT_PAYLOAD      82
#define GTA8_CONN_SEC_AUTO        0
#define GTA8_CONN_SEC_OPEN        1
#define GTA8_CONN_SEC_WPA2PSK     2

static VOID
Gta8WifiConnect(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    UCHAR con[GTA8_CONNECT_PAYLOAD];
    CHAR reply[512];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    ULONG sec, wpa = 0, pair = 0, group = 0, akm = 0, pskLen;
    int r;

    pskLen = (Ctx->ConnPsk != 0) ? Ctx->PskLen : 0;
    Ctx->ConnPskUsed = pskLen;
    Ctx->WpaQueueHead = 0;
    Ctx->WpaQueueTail = 0;
    Ctx->WpaActive = 0;
    Ctx->WpaBusy = 0;
    Ctx->WpaState = 0;
    Ctx->ConnStatus = 0xFFFFFFFFUL;
    Ctx->ConnLen = 0;
    Ctx->ConnPlen = 0;
    Ctx->ConnHdrStatus = 0xFFFFFFFFUL;
    Ctx->ConnHdrCmd = 0;
    Ctx->ConnHdrMstime = 0;
    Ctx->ConnMstime = 0;
    Ctx->ConnCommon = 0;
    RtlZeroMemory(Ctx->ConnReplyRaw, sizeof(Ctx->ConnReplyRaw));
    Ctx->ConnSecUsed = 0;
    Ctx->ConnWpaVer = 0;
    Ctx->ConnPairCipher = 0;
    Ctx->ConnGroupCipher = 0;
    Ctx->ConnAkm = 0;
    RtlZeroMemory(Ctx->ConnBssid, sizeof(Ctx->ConnBssid));
    Ctx->ConnChannel = 0;
    Ctx->ConnDoneSeen = 0;
    Ctx->ConnEvtStatus = 0xFFFFFFFFUL;
    Ctx->ConnEvtFailCode = 0;
    RtlZeroMemory(Ctx->ConnEvtBssid, sizeof(Ctx->ConnEvtBssid));
    Ctx->ConnEvtChan = 0;
    Ctx->ConnEvtSig = 0;
    Ctx->ConnEvtReqLen = 0;
    Ctx->ConnEvtRespLen = 0;
    Ctx->ConnEvtBeaLen = 0;
    Ctx->ConnEvtLen = 0;
    RtlZeroMemory(Ctx->ConnEvtRaw, sizeof(Ctx->ConnEvtRaw));
    Ctx->ConnReqRawLen = 0;
    Ctx->ConnRespRawLen = 0;
    Ctx->ConnBeaRawLen = 0;
    RtlZeroMemory(Ctx->ConnReqRaw, sizeof(Ctx->ConnReqRaw));
    RtlZeroMemory(Ctx->ConnRespRaw, sizeof(Ctx->ConnRespRaw));
    RtlZeroMemory(Ctx->ConnBeaRaw, sizeof(Ctx->ConnBeaRaw));
    Ctx->SetIeStatus = 0xFFFFFFFFUL;
    Ctx->SetIeLen = 0;
    Ctx->SetIePlen = 0;
    Ctx->SetIeHdrStatus = 0xFFFFFFFFUL;
    Ctx->SetIeHdrCmd = 0;
    Ctx->SetIeHdrMstime = 0;
    Ctx->SetIeMstime = 0;
    Ctx->SetIeDataLen = 0;
    RtlZeroMemory(Ctx->SetIeReplyRaw, sizeof(Ctx->SetIeReplyRaw));

    if (Ctx->SsidLen == 0) {
        Ctx->ConnStatus = 0xFFFFFFFEUL;
        Gta8PutString(Ctx, L"FwState", "wifi-no-ssid");
        Gta8Crumb(Ctx, "stage 8: no ssid");
        return;
    }
    Gta8Crumb(Ctx, "stage 8: scan target");
    Gta8WifiScan(Ctx);
    if (!Ctx->MatchFound) {
        Ctx->ConnStatus = 0xFFFFFFFDUL;
        Gta8PutString(Ctx, L"FwState", "wifi-ssid-not-found");
        Gta8Crumb(Ctx, "stage 8: ssid not found");
        return;
    }
    sec = Ctx->SecMode;
    if (sec == GTA8_CONN_SEC_AUTO) {
        sec = Ctx->PskLen != 0 ? GTA8_CONN_SEC_WPA2PSK : GTA8_CONN_SEC_OPEN;
    }
    if (sec == GTA8_CONN_SEC_WPA2PSK) {
        wpa = 2;
        pair = 0x80 | 4;  /* SPRDWL_VALID_CONFIG | CCMP */
        group = 0x80 | 4;
        akm = 0x80 | 2;   /* SPRDWL_VALID_CONFIG | PSK */
    }
    Ctx->ConnSecUsed = sec;
    Ctx->ConnWpaVer = wpa;
    Ctx->ConnPairCipher = pair;
    Ctx->ConnGroupCipher = group;
    Ctx->ConnAkm = akm;
    RtlZeroMemory(con, sizeof(con));
    Gta8PutLE32(con, wpa);
    RtlCopyMemory(con + 4, Ctx->MatchBssid, 6);
    con[10] = (UCHAR)Ctx->MatchChan;
    con[11] = 0; /* SPRDWL_AUTH_OPEN */
    con[12] = (UCHAR)pair;
    con[13] = (UCHAR)group;
    con[14] = (UCHAR)akm;
    con[15] = 0; /* mfp_enable */
    con[16] = (UCHAR)pskLen;
    con[17] = (UCHAR)Ctx->SsidLen;
    if (pskLen != 0) {
        RtlCopyMemory(con + 18, Ctx->Psk, pskLen);
    }
    RtlCopyMemory(con + 50, Ctx->Ssid, Ctx->SsidLen);
    RtlCopyMemory(Ctx->ConnBssid, Ctx->MatchBssid, 6);
    Ctx->ConnChannel = Ctx->MatchChan;
    if (sec == GTA8_CONN_SEC_WPA2PSK) {
        Gta8Crumb(Ctx, "stage 8: set assoc req rsn ie");
        (VOID)Gta8WifiSetIe(Ctx, GTA8_IE_ASSOC_REQ, g_Gta8RsnIeWpa2Psk,
                            sizeof(g_Gta8RsnIeWpa2Psk));
    }
    Gta8Crumb(Ctx, "stage 8: connect request");
    RtlZeroMemory(reply, sizeof(reply));
    r = Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_CONNECT, con, sizeof(con),
                        reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                        &hdrCmd, &hdrMstime, &plen);
    Ctx->ConnStatus = (ULONG)r;
    Ctx->ConnLen = replyLen;
    Ctx->ConnPlen = plen;
    Ctx->ConnHdrStatus = hdrStatus;
    Ctx->ConnHdrCmd = hdrCmd;
    Ctx->ConnHdrMstime = hdrMstime;
    Ctx->ConnMstime = mstime;
    if (replyLen != 0) {
        ULONG copy = replyLen < sizeof(Ctx->ConnReplyRaw) ?
                     replyLen : sizeof(Ctx->ConnReplyRaw);

        RtlCopyMemory(Ctx->ConnReplyRaw, reply, copy);
        Ctx->ConnCommon = (UCHAR)reply[0];
    }
    if (r == 0) {
        Gta8Crumb(Ctx, "stage 8: connect pump events");
        Gta8RxPumpEvents(Ctx, GTA8_CONNECT_PUMP_MS, &Ctx->ConnDoneSeen);
        Ctx->Rx24AtConnectDone = Ctx->Rx24Pkts;
        Ctx->Rx24SpecAtConnectDone = Ctx->Rx24SpecPkts;
        if (Ctx->ConnDoneSeen &&
            (Ctx->ConnEvtStatus == 0 || Ctx->ConnEvtStatus == 2)) {
            Gta8PutString(Ctx, L"FwState", "wifi-connected");
            Gta8Crumb(Ctx, "stage 8: connected");
        } else {
            Gta8PutString(Ctx, L"FwState", "wifi-connect-failed");
            Gta8Crumb(Ctx, "stage 8: connect failed");
        }
    } else {
        Gta8PutString(Ctx, L"FwState", "wifi-connect-cmd-failed");
        Gta8Crumb(Ctx, "stage 8: connect cmd failed");
    }
}

/* Stage 9: data-path probe. Pump pending events (STA LUT index 0xf5 and
 * SDIO flow-control credit 0xb3) after CONNECT, then send one Ethernet ARP
 * request to the gateway on TX channel 10 and wait for an ARP reply on RX
 * channel 24. Payload after puh is tx_msdu_dscr (11 bytes packed):
 *   [0] common = type(2=DATA) | ctx_id<<5
 *   [1] offset = 11
 *   [2] tx_ctrl (bit2 sw_rate = 1 for ARP)
 *   [3:4] pkt_len (LE16, Ethernet frame length)
 *   [5] buffer_info (msdu_tid | mac_data_offset<<4)
 *   [6] sta_lut_index
 *   [7:8] color_bit:2 | rsvd:14
 *   [9:10] tcp_udp_header_offset (LE16)
 * followed by the Ethernet frame. */
#define GTA8_DATA_DSCR_LEN        11
#define GTA8_DATA_ARP_LEN         42
#define GTA8_DATA_PUMP_PRE_MS     1500
#define GTA8_DATA_PUMP_RX_MS      3000
#define GTA8_WIFI_CMD_KEY         14
#define GTA8_WIFI_CMD_TX_DATA     72
#define GTA8_WPA_HANDSHAKE_MS     12000

#define GTA8_BE16(p) \
    ((((ULONG)(p)[0]) << 8) | (ULONG)(p)[1])
#define GTA8_BE32(p) \
    ((((ULONG)(p)[0]) << 24) | (((ULONG)(p)[1]) << 16) | \
     (((ULONG)(p)[2]) << 8) | (ULONG)(p)[3])

static BOOLEAN
Gta8WpaMemEq(_In_reads_(Len) const UCHAR *A, _In_reads_(Len) const UCHAR *B, _In_ ULONG Len)
{
    ULONG i;

    for (i = 0; i < Len; i++) {
        if (A[i] != B[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

static VOID
Gta8WpaResetDiag(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    Ctx->WpaState = 0;
    Ctx->WpaResult = 0;
    Ctx->WpaStartMs = 0;
    Ctx->WpaMsg3Version = 0;
    Ctx->WpaEncrypted = 0;
    Ctx->WpaPmkKind = 0;
    Ctx->WpaPmkOk = 0;
    Ctx->WpaMsg1Seen = 0;
    Ctx->WpaMsg1Count = 0;
    Ctx->WpaMsg1KeyInfo = 0;
    Ctx->WpaMsg1KeyLen = 0;
    Ctx->WpaMsg1KdLen = 0;
    Ctx->WpaMsg1Len = 0;
    Ctx->WpaMsg1ReplayLo = 0;
    Ctx->WpaMsg1ReplayHi = 0;
    RtlZeroMemory(Ctx->WpaAnonce, sizeof(Ctx->WpaAnonce));
    RtlZeroMemory(Ctx->WpaSNonce, sizeof(Ctx->WpaSNonce));
    Ctx->WpaPtkOk = 0;
    Ctx->WpaMsg2Count = 0;
    Ctx->WpaMsg2Len = 0;
    Ctx->WpaMsg2TxStatus = 0;
    RtlZeroMemory(Ctx->WpaMsg2Mic, sizeof(Ctx->WpaMsg2Mic));
    Ctx->WpaMsg3Seen = 0;
    Ctx->WpaMsg3Count = 0;
    Ctx->WpaMsg3KeyInfo = 0;
    Ctx->WpaMsg3KeyLen = 0;
    Ctx->WpaMsg3KdLen = 0;
    Ctx->WpaMsg3Len = 0;
    Ctx->WpaMsg3ReplayLo = 0;
    Ctx->WpaMsg3ReplayHi = 0;
    Ctx->WpaMsg3MicOk = 0;
    RtlZeroMemory(Ctx->WpaMsg3MicRecv, sizeof(Ctx->WpaMsg3MicRecv));
    RtlZeroMemory(Ctx->WpaMsg3MicCalc, sizeof(Ctx->WpaMsg3MicCalc));
    Ctx->WpaUnwrapStatus = 0;
    Ctx->WpaUnwrapLen = 0;
    Ctx->WpaKdeCount = 0;
    Ctx->WpaKdeType = 0;
    Ctx->WpaGtkKeyId = 0;
    Ctx->WpaGtkLen = 0;
    Ctx->WpaGtkKdeLen = 0;
    RtlZeroMemory(Ctx->WpaKdeHead, sizeof(Ctx->WpaKdeHead));
    Ctx->WpaKeyPtStatus = 0;
    Ctx->WpaKeyGtStatus = 0;
    Ctx->WpaKeyDefStatus = 0;
    Ctx->WpaMsg4Count = 0;
    Ctx->WpaMsg4Len = 0;
    RtlZeroMemory(Ctx->WpaMsg4Mic, sizeof(Ctx->WpaMsg4Mic));
    Ctx->WpaMsg4TxStatus = 0;
    Ctx->WpaHandshakeMs = 0;
    Ctx->WpaLut = 0;
    Ctx->WpaQueueDrop = 0;
    Ctx->WpaBadFrames = 0;
    Ctx->WpaEapolRx = 0;
    RtlZeroMemory(Ctx->WpaPmk, sizeof(Ctx->WpaPmk));
    RtlZeroMemory(Ctx->WpaPtk, sizeof(Ctx->WpaPtk));
    RtlZeroMemory(Ctx->WpaKck, sizeof(Ctx->WpaKck));
    RtlZeroMemory(Ctx->WpaKek, sizeof(Ctx->WpaKek));
    RtlZeroMemory(Ctx->WpaTk, sizeof(Ctx->WpaTk));
    RtlZeroMemory(Ctx->WpaGtk, sizeof(Ctx->WpaGtk));
    RtlZeroMemory(Ctx->WpaReplay, sizeof(Ctx->WpaReplay));
    RtlZeroMemory(Ctx->WpaSta, sizeof(Ctx->WpaSta));
    RtlZeroMemory(Ctx->WpaAp, sizeof(Ctx->WpaAp));
}

/* Generate a 32-byte SNonce from time/counter entropy (no BCrypt link). */
static VOID
Gta8WpaMakeSNonce(_In_ PGTA8_DEVICE_CONTEXT Ctx, _Out_writes_(32) UCHAR Out[32])
{
    LARGE_INTEGER pc;
    ULONG t, i;
    UCHAR seed[36];
    UCHAR dig[20];

    for (i = 0; i < 2; i++) {
        RtlZeroMemory(seed, sizeof(seed));
        pc = KeQueryPerformanceCounter(NULL);
        t = (ULONG)KeQueryInterruptTime();
        RtlCopyMemory(seed, &pc, sizeof(pc));
        RtlCopyMemory(seed + 8, &t, sizeof(t));
        seed[12] = (UCHAR)(ULONG_PTR)Ctx;
        seed[13] = (UCHAR)((ULONG_PTR)Ctx >> 8);
        seed[14] = (UCHAR)((ULONG_PTR)Ctx >> 16);
        seed[15] = (UCHAR)((ULONG_PTR)Ctx >> 24);
        seed[16] = (UCHAR)Ctx->TxCount;
        seed[17] = (UCHAR)Ctx->RxReads;
        seed[18] = (UCHAR)Ctx->StepSeq;
        seed[19] = (UCHAR)(Ctx->StepSeq >> 8);
        seed[32] = (UCHAR)i;
        seed[33] = (UCHAR)(i + 0x5A);
        Gta8Sha1(seed, sizeof(seed), dig);
        if (i == 0) {
            RtlCopyMemory(Out, dig, 20);
        } else {
            RtlCopyMemory(Out + 20, dig, 12);
        }
    }
}

static BOOLEAN
Gta8WpaComputePmk(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    ULONG i;

    if (Ctx->WpaPmkOk != 0) {
        return TRUE;
    }
    if (Ctx->PskLen == 0 || Ctx->SsidLen == 0 || Ctx->SsidLen > 32) {
        return FALSE;
    }
    if (Ctx->PskLen == 64) {
        BOOLEAN hex = TRUE;
        UCHAR tmp[32];

        RtlZeroMemory(tmp, sizeof(tmp));
        for (i = 0; i < 64; i++) {
            UCHAR ch = (UCHAR)Ctx->Psk[i];
            UCHAR v;

            if (ch >= '0' && ch <= '9') {
                v = (UCHAR)(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                v = (UCHAR)(ch - 'a' + 10);
            } else if (ch >= 'A' && ch <= 'F') {
                v = (UCHAR)(ch - 'A' + 10);
            } else {
                hex = FALSE;
                break;
            }
            if ((i & 1) == 0) {
                tmp[i >> 1] = (UCHAR)(v << 4);
            } else {
                tmp[i >> 1] |= v;
            }
        }
        if (hex) {
            RtlCopyMemory(Ctx->WpaPmk, tmp, 32);
            Ctx->WpaPmkKind = 1;
            Ctx->WpaPmkOk = 1;
            return TRUE;
        }
    }
    Gta8WpaPmk((const UCHAR *)Ctx->Psk, Ctx->PskLen,
               (const UCHAR *)Ctx->Ssid, Ctx->SsidLen, Ctx->WpaPmk);
    Ctx->WpaPmkKind = 0;
    Ctx->WpaPmkOk = 1;
    return TRUE;
}

static BOOLEAN
Gta8WpaDerivePtk(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    if (Ctx->WpaPmkOk == 0) {
        return FALSE;
    }
    Gta8WpaPtk(Ctx->WpaPmk, Ctx->WpaAp, Ctx->WpaSta,
               Ctx->WpaAnonce, Ctx->WpaSNonce, Ctx->WpaPtk);
    RtlCopyMemory(Ctx->WpaKck, Ctx->WpaPtk, 16);
    RtlCopyMemory(Ctx->WpaKek, Ctx->WpaPtk + 16, 16);
    RtlCopyMemory(Ctx->WpaTk, Ctx->WpaPtk + 32, 16);
    Ctx->WpaPtkOk = 1;
    return TRUE;
}

/* Build an EAPOL-Key frame (Ethernet + 802.1X + RSN key descriptor) with the
 * MIC computed from WpaKck. Nonce may be NULL (zero); Kd may be NULL. */
static ULONG
Gta8WpaBuildFrame(_In_ PGTA8_DEVICE_CONTEXT Ctx, _Out_writes_(260) UCHAR *Out,
                  _In_ USHORT KeyInfo, _In_reads_(8) const UCHAR *Replay,
                  _In_reads_opt_(32) const UCHAR *Nonce,
                  _In_reads_bytes_opt_(KdLen) const UCHAR *Kd, _In_ ULONG KdLen)
{
    ULONG total = 113 + KdLen;
    ULONG eapolLen = 95 + KdLen;
    UCHAR mic[16];

    RtlZeroMemory(Out, total);
    RtlCopyMemory(Out + 0, Ctx->WpaAp, 6);
    RtlCopyMemory(Out + 6, Ctx->WpaSta, 6);
    Out[12] = 0x88;
    Out[13] = 0x8E;
    Out[14] = 1; /* 802.1X version */
    Out[15] = 3; /* EAPOL-Key */
    Out[16] = (UCHAR)((eapolLen >> 8) & 0xFF);
    Out[17] = (UCHAR)(eapolLen & 0xFF);
    Out[18] = 2; /* RSN key descriptor type */
    Out[19] = (UCHAR)((KeyInfo >> 8) & 0xFF);
    Out[20] = (UCHAR)(KeyInfo & 0xFF);
    Out[21] = 0;
    Out[22] = 16; /* key length */
    RtlCopyMemory(Out + 23, Replay, 8);
    if (Nonce != NULL) {
        RtlCopyMemory(Out + 31, Nonce, 32);
    }
    if (KdLen != 0 && Kd != NULL) {
        Out[111] = (UCHAR)((KdLen >> 8) & 0xFF);
        Out[112] = (UCHAR)(KdLen & 0xFF);
        RtlCopyMemory(Out + 113, Kd, KdLen);
    }
    /* MIC field (95..110) is zero here; MIC covers the EAPOL frame from the
     * 802.1X header (offset 14) to the end. */
    Gta8WpaMic(Ctx->WpaKck, Out + 14, 4 + 95 + KdLen, mic);
    RtlCopyMemory(Out + 95, mic, 16);
    return total;
}

/* EAPOL/ARP TX path (Linux sprdwl_xmit_data2cmd / main.c): WIFI_CMD_TX_DATA
 * (72) command carrying "01234" + tx_msdu_dscr(11, type CMD) + Ethernet frame.
 * sw_rate=0 for EAPOL, sw_rate=1 for ARP (is_special_data in Linux). */
static int
Gta8WpaTxFrameCmd(_In_ PGTA8_DEVICE_CONTEXT Ctx,
                  _In_reads_bytes_(Flen) const UCHAR *Frame, _In_ ULONG Flen,
                  _In_ UCHAR SwRate)
{
    UCHAR payload[5 + 11 + 260];
    CHAR reply[64];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;
    ULONG lut;

    if (Flen == 0 || Flen > 240) {
        return -1;
    }
    lut = (Ctx->LutValid != 0 && Ctx->LutIndex < 32) ? Ctx->LutIndex : 6;
    RtlZeroMemory(payload, 16);
    payload[0] = '0';
    payload[1] = '1';
    payload[2] = '2';
    payload[3] = '3';
    payload[4] = '4';
    payload[5] = 0x00; /* dscr.common: type = SPRDWL_TYPE_CMD, ctx 0 */
    payload[6] = GTA8_DATA_DSCR_LEN;
    payload[7] = SwRate ? 0x04 : 0x00; /* tx_ctrl.sw_rate */
    payload[8] = (UCHAR)(Flen & 0xFF);
    payload[9] = (UCHAR)((Flen >> 8) & 0xFF);
    payload[10] = 0; /* buffer_info */
    payload[11] = (UCHAR)lut;
    payload[12] = 0;
    payload[13] = 0;
    payload[14] = 0;
    payload[15] = 0;
    RtlCopyMemory(payload + 16, Frame, Flen);
    return Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_TX_DATA, payload, 16 + Flen,
                           reply, sizeof(reply), &replyLen, &mstime, &hdrStatus,
                           &hdrCmd, &hdrMstime, &plen);
}

static int
Gta8WpaTxEapol(_In_ PGTA8_DEVICE_CONTEXT Ctx,
               _In_reads_bytes_(Flen) const UCHAR *Frame, _In_ ULONG Flen)
{
    return Gta8WpaTxFrameCmd(Ctx, Frame, Flen, 0);
}

static int
Gta8WpaKeyCmd(_In_ PGTA8_DEVICE_CONTEXT Ctx,
              _In_reads_bytes_(Len) const UCHAR *Data, _In_ ULONG Len)
{
    CHAR reply[64];
    ULONG replyLen = 0, mstime = 0, hdrStatus = 0, hdrCmd = 0, hdrMstime = 0, plen = 0;

    return Gta8WifiCommand(Ctx, GTA8_WIFI_CMD_KEY, Data, Len, reply, sizeof(reply),
                           &replyLen, &mstime, &hdrStatus, &hdrCmd, &hdrMstime, &plen);
}

/* Handle one queued EAPOL-Key frame (msg1 -> msg2, msg3 -> keys + msg4). */
static VOID
Gta8WpaHandleFrame(_In_ PGTA8_DEVICE_CONTEXT Ctx,
                   _In_reads_bytes_(Flen) const UCHAR *Frame, _In_ ULONG Flen)
{
    ULONG kid, kdlen, pairwise, ack, micf, enc;
    USHORT keyLen;

    if (Flen < 113 || Frame[12] != 0x88 || Frame[13] != 0x8E) {
        Ctx->WpaBadFrames++;
        return;
    }
    if (Frame[15] != 3 || Frame[18] != 2) {
        Ctx->WpaBadFrames++;
        return;
    }
    kid = GTA8_BE16(Frame + 19);
    keyLen = (USHORT)GTA8_BE16(Frame + 21);
    kdlen = GTA8_BE16(Frame + 111);
    if (kdlen > Flen - 113) {
        kdlen = Flen - 113;
    }
    pairwise = (kid & 0x0008) != 0;
    ack = (kid & 0x0080) != 0;
    micf = (kid & 0x0100) != 0;
    enc = (kid & 0x1000) != 0;
    Ctx->WpaEapolRx++;

    if (pairwise && ack && !micf) {
        /* Message 1 (AP -> STA): ANonce + replay counter. */
        UCHAR msg2[260];
        USHORT info;
        ULONG total;
        int r;

        Ctx->WpaMsg1Seen = 1;
        Ctx->WpaMsg1Count++;
        Ctx->WpaMsg1KeyInfo = kid;
        Ctx->WpaMsg1KeyLen = keyLen;
        Ctx->WpaMsg1KdLen = kdlen;
        Ctx->WpaMsg1Len = Flen;
        Ctx->WpaMsg1ReplayHi = GTA8_BE32(Frame + 23);
        Ctx->WpaMsg1ReplayLo = GTA8_BE32(Frame + 27);
        RtlZeroMemory(Ctx->WpaReplay, sizeof(Ctx->WpaReplay));
        RtlCopyMemory(Ctx->WpaReplay, Frame + 23, 8);
        RtlCopyMemory(Ctx->WpaAnonce, Frame + 31, 32);
        if (Ctx->WpaSta[0] == 0 && Ctx->WpaSta[1] == 0 && Ctx->WpaSta[2] == 0 &&
            Ctx->WpaSta[3] == 0 && Ctx->WpaSta[4] == 0 && Ctx->WpaSta[5] == 0) {
            RtlCopyMemory(Ctx->WpaSta, Ctx->OpenMac, 6);
            if (Ctx->WpaSta[0] == 0 && Ctx->WpaSta[1] == 0 && Ctx->WpaSta[2] == 0 &&
                Ctx->WpaSta[3] == 0 && Ctx->WpaSta[4] == 0 && Ctx->WpaSta[5] == 0) {
                Ctx->WpaSta[0] = 0x02;
                Ctx->WpaSta[5] = 0x01;
            }
        }
        RtlZeroMemory(Ctx->WpaAp, sizeof(Ctx->WpaAp));
        RtlCopyMemory(Ctx->WpaAp, Frame + 6, 6);
        if (Ctx->WpaAp[0] == 0 && Ctx->WpaAp[1] == 0 && Ctx->WpaAp[2] == 0 &&
            Ctx->WpaAp[3] == 0 && Ctx->WpaAp[4] == 0 && Ctx->WpaAp[5] == 0) {
            RtlCopyMemory(Ctx->WpaAp, Ctx->ConnEvtBssid, 6);
        }
        if (Ctx->WpaState != 1 && Ctx->WpaState != 2) {
            return;
        }
        if (!Gta8WpaComputePmk(Ctx) || !Gta8WpaDerivePtk(Ctx)) {
            Ctx->WpaResult = 1;
            Ctx->WpaState = 4;
            return;
        }
        info = (USHORT)((kid & 7) | 0x0108); /* pairwise + MIC, no ACK/install */
        total = Gta8WpaBuildFrame(Ctx, msg2, info, Ctx->WpaReplay, Ctx->WpaSNonce,
                                  g_Gta8RsnIeWpa2Psk, sizeof(g_Gta8RsnIeWpa2Psk));
        RtlZeroMemory(Ctx->WpaMsg2Mic, sizeof(Ctx->WpaMsg2Mic));
        RtlCopyMemory(Ctx->WpaMsg2Mic, msg2 + 95, 16);
        Ctx->WpaMsg2Len = total;
        Ctx->WpaMsg2Count++;
        Gta8Crumb(Ctx, "stage 9: wpa tx msg2");
        r = Gta8WpaTxEapol(Ctx, msg2, total);
        Ctx->WpaMsg2TxStatus = (ULONG)r;
        if (r != 0) {
            Ctx->WpaResult = 3;
            Ctx->WpaState = 4;
            return;
        }
        Ctx->WpaState = 2;
        return;
    }

    if (pairwise && ack && micf) {
        /* Message 3 (AP -> STA): encrypted GTK KDE; reply msg4. */
        const UCHAR *kd;
        ULONG kdl, pos, gotGtk;
        UCHAR plain[256];
        UCHAR msg4[160];
        USHORT info;
        ULONG total;
        int rp = 0, rg = 0, rd = 0, rt;

        Ctx->WpaMsg3Seen = 1;
        Ctx->WpaMsg3Count++;
        Ctx->WpaMsg3KeyInfo = kid;
        Ctx->WpaMsg3KeyLen = keyLen;
        Ctx->WpaMsg3KdLen = kdlen;
        Ctx->WpaMsg3Len = Flen;
        Ctx->WpaMsg3ReplayHi = GTA8_BE32(Frame + 23);
        Ctx->WpaMsg3ReplayLo = GTA8_BE32(Frame + 27);
        Ctx->WpaMsg3Version = kid & 7;
        Ctx->WpaEncrypted = enc ? 1 : 0;
        if (Ctx->WpaState != 2 && Ctx->WpaState != 3) {
            return;
        }
        RtlZeroMemory(Ctx->WpaMsg3MicRecv, sizeof(Ctx->WpaMsg3MicRecv));
        RtlCopyMemory(Ctx->WpaMsg3MicRecv, Frame + 95, 16);
        RtlZeroMemory(Ctx->WpaMsg3MicCalc, sizeof(Ctx->WpaMsg3MicCalc));
        {
            /* The MIC is computed with the MIC field zeroed. */
            UCHAR micbuf[240];

            RtlZeroMemory(micbuf, sizeof(micbuf));
            RtlCopyMemory(micbuf, Frame, Flen < sizeof(micbuf) ? Flen : sizeof(micbuf));
            RtlZeroMemory(micbuf + 95, 16);
            Gta8WpaMic(Ctx->WpaKck, micbuf + 14, Flen - 14, Ctx->WpaMsg3MicCalc);
        }
        if (!Gta8WpaMemEq(Ctx->WpaMsg3MicRecv, Ctx->WpaMsg3MicCalc, 16)) {
            Ctx->WpaMsg3MicOk = 0;
            Ctx->WpaResult = 4;
            Ctx->WpaState = 4;
            return;
        }
        Ctx->WpaMsg3MicOk = 1;

        if (Ctx->WpaState == 2) {
            kd = Frame + 113;
            kdl = kdlen;
            if (enc) {
                ULONG outLen = sizeof(plain);

                if (kdl < 24 || !Gta8AesUnwrap(Ctx->WpaKek, kd, kdl, plain, &outLen)) {
                    Ctx->WpaUnwrapStatus = 2;
                    Ctx->WpaResult = 5;
                    Ctx->WpaState = 4;
                    return;
                }
                Ctx->WpaUnwrapStatus = 1;
                Ctx->WpaUnwrapLen = outLen;
                kd = plain;
                kdl = outLen;
            } else {
                Ctx->WpaUnwrapStatus = 3;
                Ctx->WpaUnwrapLen = kdl;
            }
            gotGtk = 0;
            pos = 0;
            while (pos + 2 <= kdl) {
                ULONG id = kd[pos];
                ULONG elen = kd[pos + 1];

                if (pos + 2 + elen > kdl) {
                    break;
                }
                if (id == 0xDD && elen >= 4 && kd[pos + 2] == 0x00 &&
                    kd[pos + 3] == 0x0F && kd[pos + 4] == 0xAC && elen >= 6) {
                    ULONG copy = (2 + elen) < sizeof(Ctx->WpaKdeHead) ?
                                 (2 + elen) : sizeof(Ctx->WpaKdeHead);

                    Ctx->WpaKdeCount++;
                    Ctx->WpaKdeType = kd[pos + 5];
                    RtlZeroMemory(Ctx->WpaKdeHead, sizeof(Ctx->WpaKdeHead));
                    RtlCopyMemory(Ctx->WpaKdeHead, kd + pos, copy);
                    if (kd[pos + 5] == 1 && elen >= 6 + 8) {
                        ULONG gl = elen - 6;

                        Ctx->WpaGtkKdeLen = elen;
                        Ctx->WpaGtkKeyId = kd[pos + 6] & 3;
                        Ctx->WpaGtkLen = gl;
                        RtlZeroMemory(Ctx->WpaGtk, sizeof(Ctx->WpaGtk));
                        RtlCopyMemory(Ctx->WpaGtk, kd + pos + 8, gl < 16 ? gl : 16);
                        gotGtk = 1;
                    }
                }
                pos += 2 + elen;
            }
            if (!gotGtk) {
                Ctx->WpaResult = 6;
                Ctx->WpaState = 4;
                return;
            }
            {
                /* WIFI_CMD_KEY ADD PTK: sub_cmd 3 + sprdwl_cmd_add_key. */
                UCHAR keybuf[27 + 16];

                RtlZeroMemory(keybuf, sizeof(keybuf));
                keybuf[0] = 3; /* SPRDWL_SUBCMD_ADD */
                keybuf[1] = 0; /* key_index */
                keybuf[2] = 1; /* pairwise */
                RtlCopyMemory(keybuf + 3, Ctx->WpaAp, 6);
                keybuf[25] = 4; /* SPRDWL_CIPHER_CCMP */
                keybuf[26] = 16;
                RtlCopyMemory(keybuf + 27, Ctx->WpaTk, 16);
                rp = Gta8WpaKeyCmd(Ctx, keybuf, sizeof(keybuf));
                Ctx->WpaKeyPtStatus = (ULONG)rp;
            }
            {
                /* WIFI_CMD_KEY ADD GTK: sub_cmd 3, pairwise 0, keyseq = RSC. */
                UCHAR keybuf[27 + 16];
                ULONG gl = Ctx->WpaGtkLen;

                if (gl > 16) {
                    gl = 16;
                }
                RtlZeroMemory(keybuf, sizeof(keybuf));
                keybuf[0] = 3; /* SPRDWL_SUBCMD_ADD */
                keybuf[1] = (UCHAR)Ctx->WpaGtkKeyId;
                keybuf[2] = 0; /* group */
                RtlCopyMemory(keybuf + 9, Frame + 79, 8); /* key RSC */
                keybuf[25] = 4; /* SPRDWL_CIPHER_CCMP */
                keybuf[26] = (UCHAR)gl;
                RtlCopyMemory(keybuf + 27, Ctx->WpaGtk, gl);
                rg = Gta8WpaKeyCmd(Ctx, keybuf, 27 + gl);
                Ctx->WpaKeyGtStatus = (ULONG)rg;
            }
            {
                /* WIFI_CMD_KEY SET def key: sub_cmd 2 + key_index. */
                UCHAR keybuf[2];

                keybuf[0] = 2; /* SPRDWL_SUBCMD_SET */
                keybuf[1] = (UCHAR)Ctx->WpaGtkKeyId;
                rd = Gta8WpaKeyCmd(Ctx, keybuf, 2);
                Ctx->WpaKeyDefStatus = (ULONG)rd;
            }
        }

        /* Message 4 (STA -> AP): pairwise + MIC + secure, no key data. */
        info = (USHORT)((kid & 7) | 0x0308);
        total = Gta8WpaBuildFrame(Ctx, msg4, info, Frame + 23, NULL, NULL, 0);
        RtlZeroMemory(Ctx->WpaMsg4Mic, sizeof(Ctx->WpaMsg4Mic));
        RtlCopyMemory(Ctx->WpaMsg4Mic, msg4 + 95, 16);
        Ctx->WpaMsg4Len = total;
        Ctx->WpaMsg4Count++;
        Gta8Crumb(Ctx, "stage 9: wpa tx msg4");
        rt = Gta8WpaTxEapol(Ctx, msg4, total);
        Ctx->WpaMsg4TxStatus = (ULONG)rt;
        if (rt != 0) {
            Ctx->WpaResult = 8;
            Ctx->WpaState = 4;
            return;
        }
        if (Ctx->WpaState == 2) {
            if (rp != 0 || rg != 0 || rd != 0) {
                Ctx->WpaResult = 7;
                Ctx->WpaState = 4;
                return;
            }
            Ctx->WpaResult = 0;
            Ctx->WpaState = 3;
        }
    }
}

static VOID
Gta8WpaProcessQueue(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    if (Ctx->WpaBusy != 0) {
        return;
    }
    Ctx->WpaBusy = 1;
    while (Ctx->WpaQueueHead != Ctx->WpaQueueTail) {
        ULONG slot = Ctx->WpaQueueHead % RTL_NUMBER_OF(Ctx->WpaQueue);
        UCHAR frame[240];
        ULONG flen = Ctx->WpaQueueLen[slot];

        if (flen == 0 || flen > sizeof(frame)) {
            Ctx->WpaQueueHead++;
            continue;
        }
        RtlCopyMemory(frame, Ctx->WpaQueue[slot], flen);
        Ctx->WpaQueueHead++;
        Gta8WpaHandleFrame(Ctx, frame, flen);
    }
    Ctx->WpaBusy = 0;
}

/* Run the host-side 4-way handshake after CONNECT. The passphrase never
 * reaches the firmware (ConnPsk=0): we answer msg1 with msg2, verify msg3,
 * install PTK/GTK via WIFI_CMD_KEY and send msg4. */
static VOID
Gta8WpaHandshake(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    ULONG zero = 0;
    ULONGLONG start = KeQueryInterruptTime();
    ULONGLONG deadline = start + (ULONGLONG)GTA8_WPA_HANDSHAKE_MS * 10000ULL;

    Ctx->WpaStartMs = (ULONG)(start / 10000ULL);
    Ctx->WpaState = 1;
    Ctx->WpaResult = 0;
    if (!Gta8WpaComputePmk(Ctx)) {
        Ctx->WpaResult = 1;
        Ctx->WpaState = 4;
        Gta8Crumb(Ctx, "stage 9: wpa no psk");
        return;
    }
    Gta8WpaMakeSNonce(Ctx, Ctx->WpaSNonce);
    Ctx->WpaActive = 1;
    Gta8Crumb(Ctx, "stage 9: wpa wait msg1");
    if (Ctx->WpaQueueHead != Ctx->WpaQueueTail) {
        Gta8WpaProcessQueue(Ctx);
    }
    while (KeQueryInterruptTime() < deadline && Ctx->WpaState < 3) {
        Gta8RxPumpEvents(Ctx, 250, &zero);
        if (Ctx->WpaQueueHead != Ctx->WpaQueueTail && Ctx->WpaBusy == 0) {
            Gta8WpaProcessQueue(Ctx);
        }
    }
    if (Ctx->WpaState == 3) {
        Ctx->WpaLut = (Ctx->LutValid != 0 && Ctx->LutIndex < 32) ? Ctx->LutIndex : 0;
        Gta8Crumb(Ctx, "stage 9: wpa done");
    } else {
        if (Ctx->WpaState != 4) {
            Ctx->WpaState = 4;
            if (Ctx->WpaResult == 0) {
                Ctx->WpaResult = 0x100; /* timeout */
            }
        }
        Ctx->WpaActive = 0;
        Gta8Crumb(Ctx, "stage 9: wpa failed");
    }
    Ctx->WpaHandshakeMs = (ULONG)((KeQueryInterruptTime() - start) / 10000ULL);
}

static VOID
Gta8WifiData(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    static const UCHAR bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const UCHAR fallbackMac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    UCHAR arp[GTA8_DATA_ARP_LEN];
    UCHAR mac[6];
    PUCHAR f;
    ULONG lut, zero = 0;
    ULONGLONG start, deadline;
    int r;

    Ctx->Rx24AtStage9 = Ctx->Rx24Pkts;
    Ctx->Rx24SpecAtStage9 = Ctx->Rx24SpecPkts;
    Ctx->Rx24EapolAtStage9 = Ctx->Rx24Eapol;
    Ctx->DataTxCnt = 0;
    Ctx->DataTxOk = 0;
    Ctx->DataTxErr = 0;
    Ctx->DataTxStatus = 0xFFFFFFFFUL;
    Ctx->DataTxLen = 0;
    Ctx->DataTxLut = 0;
    Ctx->DataRxPkts = 0;
    Ctx->DataRxBad = 0;
    Ctx->DataRxFirstWord = 0;
    Ctx->DataRxCtx = 0;
    Ctx->DataRxOff = 0;
    Ctx->DataRxLen = 0;
    Ctx->DataRxProto = 0;
    Ctx->DataRxDone = 0;
    Ctx->ArpReplySeen = 0;
    Ctx->ArpReplyIp = 0;
    RtlZeroMemory(Ctx->DataRxDst, sizeof(Ctx->DataRxDst));
    RtlZeroMemory(Ctx->DataRxSrc, sizeof(Ctx->DataRxSrc));
    RtlZeroMemory(Ctx->DataRxRaw, sizeof(Ctx->DataRxRaw));
    RtlZeroMemory(Ctx->DataRxFrame, sizeof(Ctx->DataRxFrame));
    Gta8WpaResetDiag(Ctx);

    if (!(Ctx->ConnDoneSeen && (Ctx->ConnEvtStatus == 0 || Ctx->ConnEvtStatus == 2))) {
        Gta8PutString(Ctx, L"FwState", "wifi-data-not-connected");
        Gta8Crumb(Ctx, "stage 9: not connected");
        return;
    }

    Gta8Crumb(Ctx, "stage 9: data pre-pump");
    Gta8RxPumpEvents(Ctx, GTA8_DATA_PUMP_PRE_MS, &zero);
    Ctx->DataRxDone = 0;

    if (Ctx->ConnSecUsed == GTA8_CONN_SEC_WPA2PSK && Ctx->ConnPsk == 0) {
        Gta8WpaHandshake(Ctx);
        if (Ctx->WpaState != 3) {
            /* Keep processing EAPOL during the ARP wait only if not failed. */
        }
    }

    if (Ctx->LutValid == 0) {
        start = KeQueryInterruptTime();
        deadline = start + 1000ULL * 10000ULL;
        while (KeQueryInterruptTime() < deadline && Ctx->LutValid == 0) {
            Gta8RxPumpEvents(Ctx, 150, &zero);
        }
    }

    RtlCopyMemory(mac, Ctx->OpenMac, sizeof(mac));
    if (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
        mac[3] == 0 && mac[4] == 0 && mac[5] == 0) {
        RtlCopyMemory(mac, fallbackMac, sizeof(mac));
    }
    lut = (Ctx->LutValid != 0 && Ctx->LutIndex < 32) ? Ctx->LutIndex : 0;
    Ctx->DataTxLut = lut;

    {
        static const UCHAR targets[5][4] = {
            { 192, 168, 1, 1 },  /* Keenetic default LAN */
            { 192, 168, 2, 1 },  /* TP-Link LAN */
            { 192, 168, 0, 1 },
            { 10, 0, 0, 1 },
            { 172, 16, 0, 1 }
        };
        ULONG k, okCount = 0;

        Ctx->DataTxLen = sizeof(arp);
        Gta8Crumb(Ctx, "stage 9: data tx arp");
        for (k = 0; k < 5; k++) {
            RtlZeroMemory(arp, sizeof(arp));
            f = arp;
            RtlCopyMemory(f + 0, bcast, 6);
            RtlCopyMemory(f + 6, mac, 6);
            f[12] = 0x08; /* EtherType = ARP (0x0806, big endian) */
            f[13] = 0x06;
            f[14] = 0x00; /* htype = 1 */
            f[15] = 0x01;
            f[16] = 0x08; /* ptype = 0x0800 */
            f[17] = 0x00;
            f[18] = 6; /* hlen */
            f[19] = 4; /* plen */
            f[20] = 0x00; /* op = 1 (request) */
            f[21] = 0x01;
            RtlCopyMemory(f + 22, mac, 6); /* sender hardware address */
            f[28] = targets[k][0]; /* sender protocol address */
            f[29] = targets[k][1];
            f[30] = targets[k][2];
            f[31] = 222;
            /* f[32..37] target hardware address = 0 */
            f[38] = targets[k][0]; /* target protocol address */
            f[39] = targets[k][1];
            f[40] = targets[k][2];
            f[41] = targets[k][3];
            /* Linux sprdwl_tx_filter_packet: ARP goes through WIFI_CMD_TX_DATA
             * with sw_rate=1 (special data), not the normal TX data channel. */
            r = Gta8WpaTxFrameCmd(Ctx, arp, sizeof(arp), 1);
            Ctx->DataTxCnt++;
            if (r == 0) {
                Ctx->DataTxOk++;
                okCount++;
            } else {
                Ctx->DataTxErr++;
            }
        }
        if (okCount != 0) {
            Ctx->DataTxStatus = 0;
            Gta8Crumb(Ctx, "stage 9: data rx pump");
            start = KeQueryInterruptTime();
            deadline = start + (ULONGLONG)GTA8_DATA_PUMP_RX_MS * 10000ULL;
            while (KeQueryInterruptTime() < deadline && Ctx->ArpReplySeen == 0) {
                Gta8RxPumpEvents(Ctx, 200, &zero);
            }
            Ctx->WpaActive = 0;
            if (Ctx->WpaState == 4) {
                Gta8PutString(Ctx, L"FwState", "wifi-wpa-fail");
                Gta8Crumb(Ctx, "stage 9: wpa failed");
            } else if (Ctx->ArpReplySeen != 0) {
                Gta8PutString(Ctx, L"FwState", "wifi-data");
                Gta8Crumb(Ctx, "stage 9: data rx ok");
            } else if (Ctx->DataRxDone != 0) {
                Gta8PutString(Ctx, L"FwState", "wifi-data-tx-only");
                Gta8Crumb(Ctx, "stage 9: data rx no arp");
            } else {
                Gta8PutString(Ctx, L"FwState", "wifi-data-tx-only");
                Gta8Crumb(Ctx, "stage 9: data rx timeout");
            }
        } else {
            Ctx->WpaActive = 0;
            Ctx->DataTxStatus = 2;
            Gta8PutString(Ctx, L"FwState", "wifi-data-tx-failed");
            Gta8Crumb(Ctx, "stage 9: data tx failed");
        }
    }
}

static VOID
Gta8ReadSyncBlock(_In_ PGTA8_DEVICE_CONTEXT Ctx, _Out_writes_(80) UCHAR Out[80])
{
    UCHAR a[64], b[64];

    RtlZeroMemory(Out, 80);
    Ctx->SyncBlockReads++;
    if (Gta8DtRead64(Ctx, GTA8_SYNC_ADDR, a) != 0) {
        return;
    }
    RtlCopyMemory(Out, a, 64);
    if (Gta8DtRead64(Ctx, GTA8_SYNC_ADDR + 0x40, b) == 0) {
        RtlCopyMemory(Out + 64, b, 16);
    }
}

static VOID
Gta8Body(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    ULONG fwLen = 0;
    PUCHAR fw = NULL;
    int error = 0;
    ULONG i;
    USHORT blk = (USHORT)Ctx->BlockSize;

    Gta8PutString(Ctx, L"FwState", "starting");
    Gta8Crumb(Ctx, "bring-up start");
    Gta8RecordBus(Ctx);

    /* Stage 0: read CCCR 0x00..0x0F and FBR 0x110/0x111, no writes.
     * CCCR 0x10 (Power Control) is not readable on this card (CMD52 error). */
    for (i = 0; i < 0x10; i++) {
        UCHAR v = 0;

        if (Gta8ReadCccr(Ctx, i, &v) != 0) {
            break;
        }
        Ctx->Cccr[i] = v;
    }
    (VOID)Gta8ReadFn0U16(Ctx, 0x110, (PUSHORT)&Ctx->F1BlockReg);
    Gta8Crumb(Ctx, "stage 0: CCCR read");
    if (Ctx->Function != 1) {
        Gta8PutString(Ctx, L"FunctionNote", "PDO function is not 1; using explicit function 1 for CMD53");
    }
    if (Ctx->Stage < 1) {
        Gta8PutString(Ctx, L"FwState", "stage 0 done");
        Gta8Crumb(Ctx, "stage 0 done");
        return;
    }

    /* Stage 1: enable F1, set its block size, raise the clock, chip ID. */
    {
        UCHAR v = 0;
        ULONG clock = 0;
        USHORT fbr = 0;

        Gta8Crumb(Ctx, "stage 1: enable F1");
        if (Gta8ReadCccr(Ctx, 0x02, &v) == 0) {
            UCHAR want = (UCHAR)(v | 0x02);

            if (Gta8WriteCccr(Ctx, 0x02, want) == 0) {
                if (Gta8ReadCccr(Ctx, 0x02, &v) == 0 && (v & 0x02) != 0) {
                    Ctx->F1Ready = 1;
                }
            }
        }
        Ctx->SetBlockLengthStatus = Gta8SdSetProperty(Ctx, SDP_FUNCTION_BLOCK_LENGTH, &blk, sizeof(blk));
        {
            USHORT after = 0;

            if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_FUNCTION_BLOCK_LENGTH, &after, sizeof(after)))) {
                Ctx->FunctionBlockLengthAfter = after;
            }
        }
        if (Gta8ReadFn0U16(Ctx, 0x110, &fbr) == 0 && fbr != blk) {
            UCHAR lo = (UCHAR)(blk & 0xFF), hi = (UCHAR)(blk >> 8);

            (VOID)Gta8Cmd52(Ctx, 0, 0x110, TRUE, &lo);
            (VOID)Gta8Cmd52(Ctx, 0, 0x111, TRUE, &hi);
        }
        (VOID)Gta8ReadFn0U16(Ctx, 0x110, &Ctx->F1BlockRegAfter);
        if (Ctx->F1BlockRegAfter != blk) {
            Ctx->F1Ready = 0;
        }

        if (Ctx->ClockKhz > 0) {
            clock = Ctx->ClockKhz;
            Gta8Crumb(Ctx, "stage 1: set bus clock");
            Ctx->BusClockStatus = Gta8SdSetProperty(Ctx, SDP_BUS_CLOCK, &clock, sizeof(clock));
            if (NT_SUCCESS(Gta8SdGetProperty(Ctx, SDP_BUS_CLOCK, &clock, sizeof(clock)))) {
                Ctx->BusClockAfter = clock;
            }
        } else {
            Ctx->BusClockStatus = STATUS_SUCCESS;
            Ctx->BusClockAfter = Ctx->BusClock;
        }

        Gta8Crumb(Ctx, "stage 1: chip id");
        Ctx->ChipIdM3e = 0;
        Ctx->ChipIdM3l = 0;
        Ctx->ChipId = 0;
        Ctx->ChipIdFound = 0;
        if (Gta8Readl(Ctx, 0x4082C208, &Ctx->ChipIdM3e) == 0 &&
            (Ctx->ChipIdM3e & 0xFFFFF000UL) == 0x56630000UL) {
            Ctx->ChipId = Ctx->ChipIdM3e;
            Ctx->ChipIdReg = 0x4082C208;
            Ctx->ChipIdFound = 1;
        } else {
            (VOID)Gta8Readl(Ctx, 0x4083C208, &Ctx->ChipIdM3l);
            if ((Ctx->ChipIdM3l & 0xFFFFF000UL) == 0x2355B000UL) {
                Ctx->ChipId = Ctx->ChipIdM3l;
                Ctx->ChipIdReg = 0x4083C208;
                Ctx->ChipIdFound = 1;
            }
        }
        Gta8Crumb(Ctx, "stage 1: chip id read");
    }
    if (!Ctx->ChipIdFound) {
        Gta8Fail(Ctx, "chip id", -1);
        return;
    }
    Gta8PutString(Ctx, L"FwState", "identified");
    if (Ctx->Stage < 2) {
        Gta8PutString(Ctx, L"FwState", "stage 1 done");
        Gta8Crumb(Ctx, "stage 1 done");
        return;
    }

    /* Stage 2: firmware download. */
    Gta8Crumb(Ctx, "stage 2: load firmware file");
    Ctx->FileStatus = Gta8LoadFile(Ctx, L"wcnmodem.bin", GTA8_FW_MAX, &fw, &fwLen);
    Ctx->FileSize = fwLen;
    if (!NT_SUCCESS(Ctx->FileStatus) || fw == NULL || fwLen < 4) {
        Gta8Fail(Ctx, "firmware file", (LONG)Ctx->FileStatus);
        if (fw != NULL) {
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
        }
        return;
    }
    Ctx->FwFileMagic = GTA8_LE32(fw);
    if ((fw[0] == 'W' && fw[1] == 'C' && fw[2] == 'N' && (fw[3] == 'M' || fw[3] == 'E'))) {
        Gta8Fail(Ctx, "firmware pack format not supported", -2);
        ExFreePoolWithTag(fw, GTA8_POOL_TAG);
        return;
    }
    Ctx->FwLimitUsed = fwLen;
    if (Ctx->FwLimit != 0 && Ctx->FwLimit < Ctx->FwLimitUsed) {
        Ctx->FwLimitUsed = Ctx->FwLimit;
    }

    if (!Ctx->F1Ready) {
        Gta8Fail(Ctx, "F1 not ready", -3);
        ExFreePoolWithTag(fw, GTA8_POOL_TAG);
        return;
    }

    Gta8PutString(Ctx, L"FwState", "uploading firmware");
    error = Gta8UploadFirmware(Ctx, fw, Ctx->FwLimitUsed);
    if (error != 0) {
        ExFreePoolWithTag(fw, GTA8_POOL_TAG);
        Gta8Fail(Ctx, "firmware upload", (LONG)Ctx->FwWriteErrors);
        return;
    }
    /* Keep fw alive until MEM_PD save so it can serve as cold-boot fallback. */
    Gta8PutString(Ctx, L"FwState", "firmware uploaded");
    Gta8Crumb(Ctx, "stage 2: firmware uploaded");

    /* Enable the public interrupt sources (memory save bin, Wi-Fi/BT
     * open/close, sleep request) like Linux's sdio_pub_int_btwf_en0(). */
    {
        UCHAR en = 0;

        if (Gta8ReadCccr(Ctx, GTA8_FN0_PUB_INT_EN0, &en) == 0) {
            Ctx->PubIntEnBefore = en;
            en |= 0x7D;
            Ctx->PubIntEnStatus = (Gta8WriteCccr(Ctx, GTA8_FN0_PUB_INT_EN0, en) == 0) ? 0 : 1;
            if (Gta8ReadCccr(Ctx, GTA8_FN0_PUB_INT_EN0, &en) == 0) {
                Ctx->PubIntEnAfter = en;
            }
        } else {
            Ctx->PubIntEnStatus = 2;
        }
    }

    /* Release the CP CPU: clear bit 0 of 0x40088288. */
    {
        ULONG before = 0, after = 0;

        (VOID)Gta8Readl(Ctx, 0x40088288, &before);
        Ctx->CpResetBefore = before;
        if (Gta8Writel(Ctx, 0x40088288, before & ~1UL) != 0) {
            Gta8Fail(Ctx, "cp reset write", -4);
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
            return;
        }
        (VOID)Gta8Readl(Ctx, 0x40088288, &after);
        Ctx->CpResetAfter = after;
    }
    Gta8Crumb(Ctx, "stage 2: cp released");

    /* Handshake part 1: wait 0xF0F0F0F1, write config, write 0xF0F0F0F2. */
    {
        ULONG v = 0;
        int got = 0;

        for (i = 0; i < 200; i++) {
            v = 0;
            (VOID)Gta8Readl(Ctx, GTA8_SYNC_ADDR, &v);
            if (i == 0) {
                Ctx->Sync0First = v;
            }
            Ctx->Sync0Last = v;
            Ctx->Sync0Tries = i + 1;
            if (v == 0xF0F0F0F1UL) {
                got = 1;
                break;
            }
            Gta8DelayMs(20);
        }
        if (!got) {
            Gta8Fail(Ctx, "sync wait F0F0F0F1", -5);
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
            return;
        }
        Gta8Crumb(Ctx, "stage 2: write sdio config");
        if (Gta8Writel(Ctx, GTA8_SYNC_ADDR + 0x1C, Ctx->SdioConfig) != 0) {
            Gta8Fail(Ctx, "sync config write", -6);
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
            return;
        }
        Ctx->ConfigWritten = 1;
        if (Gta8Writel(Ctx, GTA8_SYNC_ADDR, 0xF0F0F0F2UL) != 0) {
            Gta8Fail(Ctx, "sync write F0F0F0F2", -7);
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
            return;
        }
    }

    /* Handshake part 2: wait for 0xF0F0F0FF, answer bind-verify. */
    {
        UCHAR blk80[80];
        int ready = 0;

        for (i = 0; i < 300; i++) {
            ULONG w;

            Gta8ReadSyncBlock(Ctx, blk80);
            w = GTA8_LE32(blk80);
            Ctx->SyncStateLast = w;
            Ctx->Sync2Tries = i + 1;
            if (w == 0xF0F0F0FFUL) {
                RtlCopyMemory(Ctx->SyncFinal, blk80, 80);
                Ctx->SyncFinalWord = w;
                ready = 1;
                break;
            }
            if (w == 0xF0F0F0F6UL) {
                UCHAR resp[16];

                Gta8BindVerify(blk80 + 0x40, resp);
                if (Gta8DtWrite(Ctx, GTA8_SYNC_ADDR + 0x40, resp, 16) == 0 &&
                    Gta8Writel(Ctx, GTA8_SYNC_ADDR, 0xF0F0F0F7UL) == 0) {
                    Ctx->BindCount++;
                }
                Gta8DelayMs(20);
                continue;
            }
            Gta8DelayMs(20);
        }
        if (!ready) {
            Gta8Fail(Ctx, "sync ready F0F0F0FF", -8);
            ExFreePoolWithTag(fw, GTA8_POOL_TAG);
            return;
        }
    }
    Gta8PutString(Ctx, L"FwState", "handshake done");
    Gta8Crumb(Ctx, "stage 2: sync all finished");

    /* Stock Samsung wcnmodem.bin: save and power down the BT/Wi-Fi RAMs
     * before the CP will service AT. */
    Gta8MemPdSave(Ctx, fw, fwLen);
    ExFreePoolWithTag(fw, GTA8_POOL_TAG);
    fw = NULL;

    /* In-band interrupt enable in CCCR (master + function 1). */
    {
        UCHAR v = 0, after = 0;

        Ctx->Cccr04WriteStatus = 0xFFFFFFFF;
        if (Gta8ReadCccr(Ctx, 0x04, &v) == 0) {
            Ctx->Cccr04Before = v;
            if (Gta8WriteCccr(Ctx, 0x04, (UCHAR)(v | 0x03)) == 0) {
                Ctx->Cccr04WriteStatus = 0;
            } else {
                Ctx->Cccr04WriteStatus = 1;
            }
            if (Gta8ReadCccr(Ctx, 0x04, &after) == 0) {
                Ctx->Cccr04After = after;
            }
        }
    }

    /* AT: CP2 version query. */
    {
        static const UCHAR at1[] = "at+spatgetcp2info\r\n";

        /* The payload is 20 bytes including the terminator (sizeof(at1)). */
        Gta8Crumb(Ctx, "stage 2: AT spatgetcp2info");
        (VOID)Gta8TxRx(Ctx, 0, at1, sizeof(at1), 13, 3000,
                       Ctx->At1Reply, sizeof(Ctx->At1Reply), &Ctx->At1Len, &Ctx->At1Status);
    }
    /* AT: firmware log on (probe: if TX reaches the CP, log packets should
     * start arriving on channel 15). Fixed 32-byte payload. */
    {
        static const UCHAR at3[] = "at+armlog=1\r\n";
        UCHAR payload[32];

        RtlZeroMemory(payload, sizeof(payload));
        RtlCopyMemory(payload, at3, sizeof(at3) - 1);
        Gta8Crumb(Ctx, "stage 2: AT armlog=1");
        (VOID)Gta8TxRx(Ctx, 0, payload, sizeof(payload), 13, 1500,
                       Ctx->At3Reply, sizeof(Ctx->At3Reply), &Ctx->At3Len, &Ctx->At3Status);
    }
    /* AT: firmware log off (fixed 32-byte payload, 18 trailing zeros). */
    {
        static const UCHAR at2[] = "at+armlog=0\r\n";
        UCHAR payload[32];

        RtlZeroMemory(payload, sizeof(payload));
        RtlCopyMemory(payload, at2, sizeof(at2) - 1);
        Gta8Crumb(Ctx, "stage 2: AT armlog=0");
        (VOID)Gta8TxRx(Ctx, 0, payload, sizeof(payload), 13, 3000,
                       Ctx->At2Reply, sizeof(Ctx->At2Reply), &Ctx->At2Len, &Ctx->At2Status);
    }
    Gta8PutString(Ctx, L"FwState", "ready");
    Gta8Crumb(Ctx, "stage 2 done");
    if (Ctx->Stage < 3) {
        return;
    }

    /* Stage 3: loopcheck (reply on RX channel 12; Linux sends sizeof(a),
     * i.e. 15 bytes including the terminating NUL). */
    {
        static const UCHAR loop[] = "at+loopcheck\r\n";

        Gta8Crumb(Ctx, "stage 3: loopcheck");
        (VOID)Gta8TxRx(Ctx, 0, loop, sizeof(loop), 12, 3000,
                       Ctx->LoopReply, sizeof(Ctx->LoopReply), &Ctx->LoopLen, &Ctx->LoopStatus);
    }
    if (Ctx->RestoreWifi) {
        Gta8Crumb(Ctx, "stage 3: restore wifi mem");
        Gta8MemPdRestoreWifi(Ctx);
        Gta8Crumb(Ctx, "stage 3: restore wifi done");
    }
    Gta8PutString(Ctx, L"FwState", "running");
    Gta8Crumb(Ctx, "stage 3 done");
    if (Ctx->Stage < 4) {
        return;
    }
    if (Ctx->WifiMstime == 0) {
        Ctx->WifiMstime = 0x20000001UL;
    }
    Gta8WifiSyncVersion(Ctx);
    if (Ctx->Stage < 5) {
        return;
    }
    Gta8WifiDownloadIni(Ctx);
    Gta8WifiGetInfo(Ctx);
    if (Ctx->Stage < 6) {
        return;
    }
    Gta8WifiOpen(Ctx);
    if (Ctx->Stage < 7) {
        return;
    }
    Gta8WifiScan(Ctx);
    if (Ctx->Stage < 8) {
        return;
    }
    Gta8WifiConnect(Ctx);
    if (Ctx->Stage < 9) {
        return;
    }
    Gta8WifiData(Ctx);
}

/* ------------------------------------------------------------ work item */

static VOID
Gta8EvtBringUp(_In_ WDFWORKITEM WorkItem)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));

    (VOID)ExSetTimerResolution(10000, TRUE);
    ctx->FlushThread = KeGetCurrentThread();
    Gta8Body(ctx);
    Gta8PutAll(ctx);
    Gta8FlushDeviceKey(ctx);
    /* Re-issue the current bus clock so the miniport flushes its EventRing
     * (it refreshes registry diagnostics at the end of each bus operation). */
    if (ctx->Stopping == 0 && ctx->SdOpen) {
        ULONG clock = ctx->BusClock;

        if (clock == 0) {
            clock = 100000;
        }
        (VOID)Gta8SdSetProperty(ctx, SDP_BUS_CLOCK, &clock, sizeof(clock));
    }
    ctx->FlushThread = NULL;
    (VOID)ExSetTimerResolution(0, FALSE);
}

/* ------------------------------------------------------------ PnP */

static VOID
Gta8Stop(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    InterlockedExchange(&Ctx->Stopping, 1);
    if (Ctx->BringUp != NULL) {
        WdfWorkItemFlush(Ctx->BringUp);
    }
}

static NTSTATUS
Gta8EvtPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    EarlyCrumb("PrepareHardware");
    InterlockedExchange(&ctx->Stopping, 0);
    InterlockedExchange(&ctx->Gone, 0);

    ctx->Stage = Gta8GetULong(ctx, L"Stage", 0);
    ctx->ClockKhz = Gta8GetULong(ctx, L"ClockKhz", 0);
    ctx->Verify = Gta8GetULong(ctx, L"Verify", 1);
    ctx->SdioConfig = Gta8GetULong(ctx, L"SdioConfig", GTA8_DEFAULT_SDIOCFG);
    ctx->FwLimit = Gta8GetULong(ctx, L"FwLimit", GTA8_FW_LIMIT);
    ctx->BlockSize = Gta8GetULong(ctx, L"BlockSize", GTA8_BLOCK_SIZE);
    ctx->MemPd = Gta8GetULong(ctx, L"MemPd", 1);
    ctx->RestoreWifi = Gta8GetULong(ctx, L"RestoreWifi", 1);
    ctx->IniVariant = Gta8GetULong(ctx, L"IniVariant", 0);
    ctx->ConnPsk = Gta8GetULong(ctx, L"ConnPsk", 1);
    ctx->SecMode = Gta8GetULong(ctx, L"SecMode", GTA8_CONN_SEC_AUTO);
    if (Gta8QueryServiceString(L"Ssid", ctx->Ssid, sizeof(ctx->Ssid))) {
        ULONG sl = 0;

        while (sl < 32 && ctx->Ssid[sl] != 0) {
            sl++;
        }
        ctx->SsidLen = sl;
    } else {
        ctx->SsidLen = 0;
    }
    if (Gta8QueryServiceString(L"Psk", ctx->Psk, sizeof(ctx->Psk))) {
        ULONG pl = 0;

        while (pl < 64 && ctx->Psk[pl] != 0) {
            pl++;
        }
        ctx->PskLen = pl;
    } else {
        ctx->PskLen = 0;
    }
    Gta8PutString(ctx, L"SsidCfg", ctx->SsidLen ? ctx->Ssid : "(none)");
    Gta8PutULong(ctx, L"SsidCfgLen", ctx->SsidLen);
    Gta8PutULong(ctx, L"PskCfgLen", ctx->PskLen);
    Gta8PutULong(ctx, L"SecModeCfg", ctx->SecMode);
    Gta8PutULong(ctx, L"ConnPskCfg", ctx->ConnPsk);
    if (ctx->BlockSize != GTA8_BLOCK_SIZE) {
        ctx->BlockSize = GTA8_BLOCK_SIZE;
    }
    if (ctx->FwLimit == 0 || ctx->FwLimit > GTA8_FW_MAX) {
        ctx->FwLimit = GTA8_FW_LIMIT;
    }

    ctx->SdOpenStatus = Gta8SdOpen(ctx);
    if (NT_SUCCESS(ctx->SdOpenStatus)) {
        UCHAR fn = 0;

        ctx->FunctionStatus = Gta8SdGetProperty(ctx, SDP_FUNCTION_NUMBER, &fn, sizeof(fn));
        ctx->Function = (UCHAR)(NT_SUCCESS(ctx->FunctionStatus) ? fn : 0xFF);
    } else {
        ctx->Function = 0xFF;
    }
    Gta8PutULong(ctx, L"SdOpenStatus", (ULONG)ctx->SdOpenStatus);
    Gta8PutULong(ctx, L"FunctionNumber", ctx->Function);
    Gta8PutULong(ctx, L"StageSeen", ctx->Stage);
    EarlyCrumb(NT_SUCCESS(ctx->SdOpenStatus) ? "PrepareHardware: SDBUS open" : "PrepareHardware: SDBUS open failed");
    status = STATUS_SUCCESS;
    return status;
}

static NTSTATUS
Gta8EvtReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    Gta8Stop(ctx);
    Gta8SdClose(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS
Gta8EvtSelfManagedIoInit(_In_ WDFDEVICE Device)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);

    if (ctx->SdOpen && ctx->BringUp != NULL) {
        WdfWorkItemEnqueue(ctx->BringUp);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
Gta8EvtSelfManagedIoSuspend(_In_ WDFDEVICE Device)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);

    Gta8Stop(ctx);
    return STATUS_SUCCESS;
}

static VOID
Gta8EvtSelfManagedIoCleanup(_In_ WDFDEVICE Device)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);

    Gta8Stop(ctx);
}

static VOID
Gta8EvtSurpriseRemoval(_In_ WDFDEVICE Device)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext(Device);

    InterlockedExchange(&ctx->Gone, 1);
}

static VOID
Gta8EvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    PGTA8_DEVICE_CONTEXT ctx = Gta8GetContext((WDFDEVICE)Object);

    Gta8Stop(ctx);
    Gta8SdClose(ctx);
    if (ctx->WifiMem != NULL) {
        ExFreePoolWithTag(ctx->WifiMem, GTA8_POOL_TAG);
        ctx->WifiMem = NULL;
    }
    if (ctx->BtMem != NULL) {
        ExFreePoolWithTag(ctx->BtMem, GTA8_POOL_TAG);
        ctx->BtMem = NULL;
    }
    if (ctx->IoBufRaw != NULL) {
        ExFreePoolWithTag(ctx->IoBufRaw, GTA8_POOL_TAG);
        ctx->IoBufRaw = NULL;
        ctx->IoBuf = NULL;
    }
}

/* ------------------------------------------------------------ early crumbs */

#define EARLY_MAX 3000
static CHAR g_Early[EARLY_MAX];
static ULONG g_EarlyLen, g_AddSeq;
static FAST_MUTEX g_EarlyLock;

static VOID
EarlyCrumb(_In_ PCSTR Step)
{
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    PWCHAR w;
    ULONG i, n = 0;

    if (!g_EarlyReady || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    KeEnterCriticalRegion();
    ExAcquireFastMutexUnsafe(&g_EarlyLock);
    while (Step[n] && n < 200) {
        n++;
    }
    if (g_EarlyLen + n + 2 < EARLY_MAX) {
        RtlCopyMemory(g_Early + g_EarlyLen, Step, n);
        g_EarlyLen += n;
        g_Early[g_EarlyLen++] = '\n';
        g_Early[g_EarlyLen] = 0;
    }
    w = (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED, (g_EarlyLen + 1) * sizeof(WCHAR), GTA8_POOL_TAG);
    if (w != NULL) {
        for (i = 0; i < g_EarlyLen; i++) {
            w[i] = (WCHAR)(UCHAR)g_Early[i];
        }
        w[g_EarlyLen] = 0;
        RtlInitUnicodeString(&path, g_ParamsPath);
        InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateKey(&key, KEY_WRITE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL))) {
            RtlInitUnicodeString(&name, L"EarlyTrace");
            (VOID)ZwSetValueKey(key, &name, 0, REG_SZ, w, (g_EarlyLen + 1) * sizeof(WCHAR));
            ZwClose(key);
        }
        ExFreePoolWithTag(w, GTA8_POOL_TAG);
    }
    ExReleaseFastMutexUnsafe(&g_EarlyLock);
    KeLeaveCriticalRegion();
    GTA8_LOG("early: %s", Step);
}

static VOID
EarlyCrumbF(_In_ PCSTR Fmt, _In_ ULONG A, _In_ ULONG B)
{
    CHAR t[96];

    if (NT_SUCCESS(RtlStringCbPrintfA(t, sizeof(t), Fmt, A, B))) {
        EarlyCrumb(t);
    }
}

/* ------------------------------------------------------------ DeviceAdd */

/* Stage from Device Parameters, read before WdfDeviceCreate through the
 * FDO init (the service Parameters override is applied later in
 * PrepareHardware by Gta8GetULong). */
static ULONG
Gta8ReadStageFromInit(_In_ PWDFDEVICE_INIT DeviceInit)
{
    DECLARE_CONST_UNICODE_STRING(name, L"Stage");
    WDFKEY key;
    ULONG v = 0;

    if (NT_SUCCESS(WdfFdoInitOpenRegistryKey(DeviceInit, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &v))) {
            v = 0;
        }
        WdfRegistryClose(key);
    }
    return v;
}

static NTSTATUS
Gta8EvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_WORKITEM_CONFIG wic;
    PGTA8_DEVICE_CONTEXT ctx;
    WDFDEVICE device;
    ULONG stage;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    EarlyCrumbF("DeviceAdd #%u (IRQL %u)", (ULONG)InterlockedIncrement((volatile LONG *)&g_AddSeq),
                (ULONG)KeGetCurrentIrql());
    stage = Gta8ReadStageFromInit(DeviceInit);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Gta8EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = Gta8EvtReleaseHardware;
    pnp.EvtDeviceSelfManagedIoInit = Gta8EvtSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoSuspend = Gta8EvtSelfManagedIoSuspend;
    pnp.EvtDeviceSelfManagedIoCleanup = Gta8EvtSelfManagedIoCleanup;
    pnp.EvtDeviceSurpriseRemoval = Gta8EvtSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, GTA8_DEVICE_CONTEXT);
    attr.EvtCleanupCallback = Gta8EvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    EarlyCrumbF("DeviceAdd: WdfDeviceCreate 0x%08x", (ULONG)status, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ctx = Gta8GetContext(device);
    /* WDF zero-initializes the context memory. */
    ctx->Device = device;
    ctx->Stage = stage;
    ctx->Function = 0xFF;
    ctx->BlockSize = GTA8_BLOCK_SIZE;
    ctx->SdioConfig = GTA8_DEFAULT_SDIOCFG;
    ctx->FwLimit = GTA8_FW_LIMIT;

    ctx->IoBufRaw = ExAllocatePool2(POOL_FLAG_NON_PAGED, GTA8_IOBUF_SIZE + GTA8_IOBUF_ALIGN, GTA8_POOL_TAG);
    if (ctx->IoBufRaw == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->IoBuf = (PUCHAR)(((ULONG_PTR)ctx->IoBufRaw + GTA8_IOBUF_ALIGN - 1) & ~(ULONG_PTR)(GTA8_IOBUF_ALIGN - 1));
    ctx->IoBufSize = GTA8_IOBUF_SIZE;

    WDF_WORKITEM_CONFIG_INIT(&wic, Gta8EvtBringUp);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWorkItemCreate(&wic, &attr, &ctx->BringUp);
    EarlyCrumbF("DeviceAdd: done 0x%08x", (ULONG)status, 0);
    return status;
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    ExInitializeFastMutex(&g_EarlyLock);
    if (NT_SUCCESS(RtlStringCchCopyNW(g_ParamsPath, RTL_NUMBER_OF(g_ParamsPath), RegistryPath->Buffer,
                                      RegistryPath->Length / sizeof(WCHAR))) &&
        NT_SUCCESS(RtlStringCchCatW(g_ParamsPath, RTL_NUMBER_OF(g_ParamsPath), L"\\Parameters"))) {
        g_EarlyReady = TRUE;
    }
    EarlyCrumb("DriverEntry");
    WDF_DRIVER_CONFIG_INIT(&config, Gta8EvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    EarlyCrumbF("WdfDriverCreate 0x%08x", (ULONG)status, 0);
    return status;
}
