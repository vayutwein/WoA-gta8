/*
 * sdbus.c - CMD52/CMD53 and bus properties through sdbus.sys
 * (ntddsd.h). Synchronous, PASSIVE_LEVEL, from the bring-up work item.
 */

/* sdbus.lib refers to GUID_SDBUS_INTERFACE_STANDARD; define it here, once. */
#include <ntddk.h>
#include <initguid.h>
#include <ntddsd.h>

#include "gta8wcn.h"

#define R5_ERRORS   0xCBu

NTSTATUS
Gta8SdOpen(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    SDBUS_INTERFACE_PARAMETERS p;
    NTSTATUS status;

    RtlZeroMemory(&Ctx->Sd, sizeof(Ctx->Sd));
    status = SdBusOpenInterface(WdfDeviceWdmGetPhysicalDevice(Ctx->Device), &Ctx->Sd,
                                sizeof(SDBUS_INTERFACE_STANDARD), SDBUS_INTERFACE_VERSION);
    if (!NT_SUCCESS(status)) {
        GTA8_LOG("SdBusOpenInterface failed 0x%08X", status);
        return status;
    }
    Ctx->SdOpen = TRUE;

    RtlZeroMemory(&p, sizeof(p));
    p.Size = sizeof(p);
    p.TargetObject = WdfDeviceWdmGetAttachedDevice(Ctx->Device);
    p.DeviceGeneratesInterrupts = FALSE;
    p.CallbackAtDpcLevel = FALSE;
    p.CallbackRoutine = NULL;
    p.CallbackRoutineContext = Ctx;
#ifdef SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE
    p.SdioFlags = SDIO_FLAG_DO_NOT_MANAGE_IO_ENABLE;
#endif
    status = Ctx->Sd.InitializeInterface(Ctx->Sd.Context, &p);
    if (!NT_SUCCESS(status)) {
        GTA8_LOG("SDBUS InitializeInterface failed 0x%08X", status);
        Gta8SdClose(Ctx);
    }
    return status;
}

VOID
Gta8SdClose(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    if (Ctx->SdOpen) {
        Ctx->SdOpen = FALSE;
        if (Ctx->Sd.InterfaceDereference != NULL) {
            Ctx->Sd.InterfaceDereference(Ctx->Sd.Context);
        }
    }
}

static NTSTATUS
Property(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ SD_REQUEST_FUNCTION Fn, _In_ SDBUS_PROPERTY Prop,
         _Inout_updates_bytes_(Length) PVOID Buffer, _In_ ULONG Length)
{
    SDBUS_REQUEST_PACKET pkt;

    if (!Ctx->SdOpen) {
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.RequestFunction = Fn;
    pkt.Parameters.GetSetProperty.Property = Prop;
    pkt.Parameters.GetSetProperty.Buffer = Buffer;
    pkt.Parameters.GetSetProperty.Length = Length;
    return SdBusSubmitRequest(Ctx->Sd.Context, &pkt);
}

NTSTATUS
Gta8SdGetProperty(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ SDBUS_PROPERTY Prop,
                  _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length)
{
    RtlZeroMemory(Buffer, Length);
    return Property(Ctx, SDRF_GET_PROPERTY, Prop, Buffer, Length);
}

NTSTATUS
Gta8SdSetProperty(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ SDBUS_PROPERTY Prop,
                  _In_reads_bytes_(Length) PVOID Buffer, _In_ ULONG Length)
{
    return Property(Ctx, SDRF_SET_PROPERTY, Prop, Buffer, Length);
}

static BOOLEAN
IoAllowed(_In_ PGTA8_DEVICE_CONTEXT Ctx)
{
    return Ctx->SdOpen && !Ctx->Gone && (Ctx->Stopping == 0 || Ctx->Stopping == 2);
}

int
Gta8Cmd52(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Fn, _In_ ULONG Addr, _In_ BOOLEAN Write,
          _Inout_ UCHAR *Val)
{
    static const SDCMD_DESCRIPTOR rd = { SDCMD_IO_RW_DIRECT, SDCC_STANDARD, SDTD_READ, SDTT_CMD_ONLY, SDRT_5 };
    static const SDCMD_DESCRIPTOR wr = { SDCMD_IO_RW_DIRECT, SDCC_STANDARD, SDTD_WRITE, SDTT_CMD_ONLY, SDRT_5 };
    SDBUS_REQUEST_PACKET pkt;
    ULONG arg;
    NTSTATUS status;

    if (!IoAllowed(Ctx)) {
        return -1;
    }
    arg = ((ULONG)(Fn & 7) << 28) | ((Addr & 0x1FFFF) << 9);
    if (Write) {
        arg |= (1UL << 31) | (ULONG)*Val;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.RequestFunction = SDRF_DEVICE_COMMAND;
    pkt.Parameters.DeviceCommand.CmdDesc = Write ? wr : rd;
    pkt.Parameters.DeviceCommand.Argument = arg;
    status = SdBusSubmitRequest(Ctx->Sd.Context, &pkt);
    Ctx->Cmd52++;
    Ctx->LastSdArg = arg;
    if (!NT_SUCCESS(status)) {
        Ctx->Cmd52Errors++;
        Ctx->LastSdStatus = status;
        return -1;
    }
    if (pkt.ResponseData.AsUCHAR[1] & R5_ERRORS) {
        Ctx->Cmd52Errors++;
        Ctx->LastR5Flags = pkt.ResponseData.AsUCHAR[1];
        return -1;
    }
    if (!Write) {
        *Val = pkt.ResponseData.AsUCHAR[0];
    }
    return 0;
}

int
Gta8Cmd53(_In_ PGTA8_DEVICE_CONTEXT Ctx, _In_ UCHAR Fn, _In_ ULONG Addr, _In_ BOOLEAN Incr,
          _In_ BOOLEAN Write, _In_ BOOLEAN Block, _Inout_updates_(Len) PUCHAR Buf, _In_ ULONG Len)
{
    SDBUS_REQUEST_PACKET pkt;
    SDCMD_DESCRIPTOR desc;
    ULONG arg, count, bs;
    PMDL mdl;
    NTSTATUS status;

    if (!IoAllowed(Ctx) || Len == 0) {
        return -1;
    }
    if (Ctx->IoBuf == NULL || Buf < Ctx->IoBuf || Len > Ctx->IoBufSize ||
        (SIZE_T)(Buf - Ctx->IoBuf) > Ctx->IoBufSize - Len) {
        Ctx->Cmd53Errors++;
        return -1;
    }
    bs = Ctx->BlockSize;
    if (Block) {
        if (bs == 0 || Len % bs != 0 || Len / bs > 511) {
            Ctx->Cmd53Errors++;
            return -1;
        }
        count = Len / bs;
    } else {
        if (Len > 512) {
            Ctx->Cmd53Errors++;
            return -1;
        }
        count = Len == 512 ? 0 : Len;
    }
    arg = ((ULONG)(Fn & 7) << 28) | ((Addr & 0x1FFFF) << 9) | (count & 0x1FF);
    if (Write) {
        arg |= 1UL << 31;
    }
    if (Block) {
        arg |= 1UL << 27;
    }
    if (Incr) {
        arg |= 1UL << 26;
    }

    mdl = IoAllocateMdl(Buf, Len, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        Ctx->Cmd53Errors++;
        Ctx->LastSdStatus = STATUS_INSUFFICIENT_RESOURCES;
        return -1;
    }
    MmBuildMdlForNonPagedPool(mdl);

    desc.Cmd = SDCMD_IO_RW_EXTENDED;
    desc.CmdClass = SDCC_STANDARD;
    desc.TransferDirection = Write ? SDTD_WRITE : SDTD_READ;
    desc.TransferType = Block ? SDTT_MULTI_BLOCK_NO_CMD12 : SDTT_SINGLE_BLOCK;
    desc.ResponseType = SDRT_5;

    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.RequestFunction = SDRF_DEVICE_COMMAND;
    pkt.Parameters.DeviceCommand.CmdDesc = desc;
    pkt.Parameters.DeviceCommand.Argument = arg;
    pkt.Parameters.DeviceCommand.Mdl = mdl;
    pkt.Parameters.DeviceCommand.Length = Len;
    status = SdBusSubmitRequest(Ctx->Sd.Context, &pkt);
    IoFreeMdl(mdl);

    Ctx->Cmd53++;
    Ctx->LastSdArg = arg;
    if (!NT_SUCCESS(status)) {
        Ctx->Cmd53Errors++;
        Ctx->LastSdStatus = status;
        return -1;
    }
    if (pkt.ResponseData.AsUCHAR[1] & R5_ERRORS) {
        Ctx->Cmd53Errors++;
        Ctx->LastR5Flags = pkt.ResponseData.AsUCHAR[1];
        return -1;
    }
    return 0;
}
