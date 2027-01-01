/*++

Copyright (c) 2002-2014  Microsoft Corporation

Module Name:

    sdhc.c

Abstract:

    This file contains the code that interfaces with standard host controller
    implementations.

Author:

    Greg Garbern (greggar) 01-May-2014

Environment:

    Kernel mode only.

Revision History:

    Greg Garbern (greggar) 12-June-2014

--*/

#include <ntddk.h>
#include <sdport.h>
#include "gta8sdio.h"

#ifdef ALLOC_PRAGMA
    #pragma alloc_text(INIT, DriverEntry)
#endif

/* ---------- Registry Diagnostics (PASSIVE_LEVEL only) ---------- */

static VOID
DiagWrite(
    _In_ PCWSTR ValueName,
    _In_ ULONG Value
    )
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    (VOID)RtlCreateRegistryKey(RTL_REGISTRY_SERVICES, L"gta8sdio\\Diag");
    (VOID)RtlWriteRegistryValue(
        RTL_REGISTRY_SERVICES,
        L"gta8sdio\\Diag",
        (PWSTR)ValueName,
        REG_DWORD,
        &Value,
        sizeof(Value)
        );
}

static VOID
DiagWriteBinary(
    _In_ PCWSTR ValueName,
    _In_ PVOID Data,
    _In_ ULONG Length
    )
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    (VOID)RtlCreateRegistryKey(RTL_REGISTRY_SERVICES, L"gta8sdio\\Diag");
    (VOID)RtlWriteRegistryValue(
        RTL_REGISTRY_SERVICES,
        L"gta8sdio\\Diag",
        (PWSTR)ValueName,
        REG_BINARY,
        Data,
        Length
        );
}

static VOID
DiagEvent(
    _In_ PSDHC_EXTENSION Ext,
    _In_ ULONG Kind,
    _In_ ULONG A,
    _In_ ULONG B,
    _In_ ULONG C,
    _In_ ULONG D,
    _In_ ULONG E,
    _In_ ULONG F,
    _In_ ULONG G
    )
{
    LONG Seq;
    PSDHC_DIAG_EVENT Ev;

    Seq = InterlockedIncrement(&Ext->DiagSeq) - 1;
    Ev = &Ext->DiagRing[(ULONG)Seq & (SDHC_DIAG_RING_SIZE - 1)];
    Ev->Kind = Kind;
    Ev->A = A;
    Ev->B = B;
    Ev->C = C;
    Ev->D = D;
    Ev->E = E;
    Ev->F = F;
    Ev->G = G;
    KeMemoryBarrier();
}

static PSDHC_EXTENSION g_DiagExt = NULL;

/*
 * Flush the in-memory diagnostic ring to the registry.  Only call at
 * PASSIVE_LEVEL.  We deliberately avoid a persistent system thread here:
 * a thread still touching the registry while Windows shuts down caused a
 * PAGE_FAULT_IN_NONPAGED_AREA (0x50) bugcheck on shutdown.
 */
static VOID
DiagFlushNow(
    _In_ PSDHC_EXTENSION Ext
    )
{
    if ((Ext == NULL) || (KeGetCurrentIrql() != PASSIVE_LEVEL)) {
        return;
    }

    DiagWrite(L"IssueCount", (ULONG)Ext->DiagIssueCount);
    DiagWrite(L"CompleteCount", (ULONG)Ext->DiagCompleteCount);
    DiagWrite(L"ErrCount", (ULONG)Ext->DiagErrCount);
    DiagWrite(L"IsrCount", (ULONG)Ext->DiagIsrCount);
    DiagWrite(L"DpcCount", (ULONG)Ext->DiagDpcCount);
    DiagWrite(L"BusOpCount", (ULONG)Ext->DiagBusOpCount);
    DiagWrite(L"DiagSeq", (ULONG)Ext->DiagSeq);
    DiagWrite(L"SdmaBounceSize", Ext->SdmaBounceSize);
    DiagWrite(L"SdmaBouncePhys", Ext->SdmaBouncePhys.LowPart);
    DiagWrite(L"SdmaBounceFail", Ext->DiagSdmaBounceFail);
    DiagWriteBinary(L"EventRing", Ext->DiagRing, sizeof(Ext->DiagRing));
}

/* ---------- SPRD SDHCI-R11 glue (SDIO1 @ 0x71200000) ---------- */

/*
 * UWE5622 (Marlin3-Lite) power-up.  Mirrors Linux
 * chip_power_on()/marlin_analog_power_enable()/wifipa_enable():
 *   1. VDDSIM2 1.8 V + 32 kHz AUX0 clock
 *   2. CHIP_EN (GPIO143) low->high pulse, 20 ms
 *   3. RST_N  (GPIO95)  high (release)
 *   4. VDDWCN 1.2 V + VDDKPLED 2.8 V, 20 ms
 *   5. VDDWIFIPA 3.3 V
 *   6. PMIC WCN bound registers
 */

#define GTA8_ADI_BASE           0x32100000U
#define GTA8_ADI_SIZE           0x00100000UL
#define GTA8_ADI_SLAVE_BASE     0x32120000U
#define GTA8_ADI_RD_CMD         0x28UL
#define GTA8_ADI_RD_DATA        0x2CUL
#define GTA8_ADI_FIFO_STS       0x30UL
#define GTA8_ADI_RD_BUSY        (1UL << 31)
#define GTA8_ADI_FIFO_FULL      (1UL << 11)
#define GTA8_ADI_FIFO_EMPTY     (1UL << 10)

#define GTA8_AP_GPIO_BASE       0x32070000ULL
#define GTA8_AON_CLK_BASE       0x32080000ULL
#define GTA8_AON_GATE_BASE      0x327D0000ULL
#define GTA8_GPIO_GROUP_OFFSET  0x80UL
#define GTA8_GPIO_DATA          0x00UL
#define GTA8_GPIO_DMSK          0x04UL
#define GTA8_GPIO_DIR           0x08UL
#define GTA8_GPIO_INEN          0x28UL

#define GTA8_WCN_RESET_GPIO     95UL
#define GTA8_WCN_ENABLE_GPIO    143UL

#define GTA8_SC2730_REG_BASE    0x1800UL
#define GTA8_SC2730_WR_PROT     (GTA8_SC2730_REG_BASE + 0x3D0UL)
#define GTA8_SC2730_WR_UNLOCK   0x6E7FUL

static ULONG
PwrRd32(
    _In_ PUCHAR Base,
    _In_ ULONG Off
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static VOID
PwrWr32(
    _In_ PUCHAR Base,
    _In_ ULONG Off,
    _In_ ULONG Val
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static NTSTATUS
PwrAdiRead16(
    _In_ PSDHC_EXTENSION Ext,
    _In_ UINT32 Addr,
    _Out_ UINT16 *Value
    )
{
    PUCHAR Base = (PUCHAR)Ext->PwrAdiBase;
    ULONG Data;
    ULONG Count;

    if (Base == NULL) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    PwrWr32(Base, GTA8_ADI_RD_CMD, Addr);
    KeMemoryBarrier();
    for (Count = 0; Count < 2000UL; Count++) {
        Data = PwrRd32(Base, GTA8_ADI_RD_DATA);
        if ((Data & GTA8_ADI_RD_BUSY) == 0UL) {
            *Value = (UINT16)Data;
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_TIMEOUT;
}

static NTSTATUS
PwrAdiWrite16(
    _In_ PSDHC_EXTENSION Ext,
    _In_ UINT32 Addr,
    _In_ UINT16 Value
    )
{
    PUCHAR Base = (PUCHAR)Ext->PwrAdiBase;
    ULONG Count;
    ULONG Off;

    if (Base == NULL) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    for (Count = 0; Count < 100000UL; Count++) {
        if ((PwrRd32(Base, GTA8_ADI_FIFO_STS) & GTA8_ADI_FIFO_EMPTY) != 0UL) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    for (Count = 0; Count < 100000UL; Count++) {
        if ((PwrRd32(Base, GTA8_ADI_FIFO_STS) & GTA8_ADI_FIFO_FULL) == 0UL) {
            break;
        }
        KeStallExecutionProcessor(1);
    }

    Off = Addr - GTA8_ADI_BASE;
    if ((Off + sizeof(ULONG)) <= GTA8_ADI_SIZE) {
        PwrWr32(Base, Off, (ULONG)Value);
        KeMemoryBarrier();
    }

    for (Count = 0; Count < 100000UL; Count++) {
        if ((PwrRd32(Base, GTA8_ADI_FIFO_STS) & GTA8_ADI_FIFO_EMPTY) != 0UL) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
PwrPmicRead(
    _In_ PSDHC_EXTENSION Ext,
    _In_ UINT32 Reg,
    _Out_ UINT16 *Value
    )
{
    return PwrAdiRead16(Ext, GTA8_ADI_SLAVE_BASE + Reg, Value);
}

static NTSTATUS
PwrPmicWrite(
    _In_ PSDHC_EXTENSION Ext,
    _In_ UINT32 Reg,
    _In_ UINT16 Value
    )
{
    return PwrAdiWrite16(Ext, GTA8_ADI_SLAVE_BASE + Reg, Value);
}

static VOID
PwrPmicUpdate(
    _In_ PSDHC_EXTENSION Ext,
    _In_ UINT32 Reg,
    _In_ UINT16 Mask,
    _In_ UINT16 Value
    )
{
    UINT16 Old = 0;
    UINT16 NewValue;

    if (!NT_SUCCESS(PwrPmicRead(Ext, Reg, &Old))) {
        return;
    }
    NewValue = (UINT16)((Old & (UINT16)~Mask) | (Value & Mask));
    if (NewValue != Old) {
        (VOID)PwrPmicWrite(Ext, Reg, NewValue);
    }
}

static VOID
PwrGpioSetOutput(
    _In_ PSDHC_EXTENSION Ext,
    _In_ ULONG Gpio,
    _In_ BOOLEAN High
    )
{
    PUCHAR Base = (PUCHAR)Ext->PwrGpioBase;
    ULONG Group = Gpio / 16UL;
    ULONG Bit = 1UL << (Gpio % 16UL);
    ULONG Off;
    ULONG Val;

    if (Base == NULL) {
        return;
    }
    Off = Group * GTA8_GPIO_GROUP_OFFSET;

    PwrWr32(Base, Off + GTA8_GPIO_DMSK, PwrRd32(Base, Off + GTA8_GPIO_DMSK) | Bit);
    Val = PwrRd32(Base, Off + GTA8_GPIO_DATA);
    if (High) {
        Val |= Bit;
    } else {
        Val &= ~Bit;
    }
    PwrWr32(Base, Off + GTA8_GPIO_DATA, Val);
    PwrWr32(Base, Off + GTA8_GPIO_INEN, PwrRd32(Base, Off + GTA8_GPIO_INEN) & ~Bit);
    PwrWr32(Base, Off + GTA8_GPIO_DIR, PwrRd32(Base, Off + GTA8_GPIO_DIR) | Bit);
}

static VOID
PwrEnableWcn32k(
    _In_ PSDHC_EXTENSION Ext
    )
{
    PUCHAR Base;
    ULONG Val;

    Base = (PUCHAR)Ext->PwrAonClkBase;
    if (Base != NULL) {
        /* AUX0: parent = ext-32k (mux 0), divider = 0 (reg 0x228) */
        Val = PwrRd32(Base, 0x228UL);
        Val &= ~((0x1FUL << 0) | (0xFUL << 8));
        PwrWr32(Base, 0x228UL, Val);
    }

    Base = (PUCHAR)Ext->PwrAonGateBase;
    if (Base != NULL) {
        /* aux0_eb gate: offset 0x00 bit 4, set register at +0x1000 */
        PwrWr32(Base, SDHC_SPRD_GATE_SET_OFFSET + 0x00UL, (1UL << 4));
    }
}

static VOID
SprdWcnUnmap(
    _In_ PSDHC_EXTENSION Ext
    )
{
    if (Ext->PwrAdiBase != NULL) {
        MmUnmapIoSpace(Ext->PwrAdiBase, GTA8_ADI_SIZE);
        Ext->PwrAdiBase = NULL;
    }
    if (Ext->PwrGpioBase != NULL) {
        MmUnmapIoSpace(Ext->PwrGpioBase, 0x1000UL);
        Ext->PwrGpioBase = NULL;
    }
    if (Ext->PwrAonClkBase != NULL) {
        MmUnmapIoSpace(Ext->PwrAonClkBase, 0x1000UL);
        Ext->PwrAonClkBase = NULL;
    }
    if (Ext->PwrAonGateBase != NULL) {
        MmUnmapIoSpace(Ext->PwrAonGateBase, 0x2000UL);
        Ext->PwrAonGateBase = NULL;
    }
}

static VOID
SprdWcnPowerOn(
    _In_ PSDHC_EXTENSION Ext
    )
{
    PHYSICAL_ADDRESS Pa;
    UINT16 V;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    Pa.QuadPart = GTA8_ADI_BASE;
    Ext->PwrAdiBase = MmMapIoSpaceEx(Pa, GTA8_ADI_SIZE,
                                     PAGE_READWRITE | PAGE_NOCACHE);
    Pa.QuadPart = GTA8_AP_GPIO_BASE;
    Ext->PwrGpioBase = MmMapIoSpaceEx(Pa, 0x1000UL,
                                      PAGE_READWRITE | PAGE_NOCACHE);
    Pa.QuadPart = GTA8_AON_CLK_BASE;
    Ext->PwrAonClkBase = MmMapIoSpaceEx(Pa, 0x1000UL,
                                        PAGE_READWRITE | PAGE_NOCACHE);
    Pa.QuadPart = GTA8_AON_GATE_BASE;
    Ext->PwrAonGateBase = MmMapIoSpaceEx(Pa, 0x2000UL,
                                         PAGE_READWRITE | PAGE_NOCACHE);

    DiagWrite(L"WcnMap",
              (Ext->PwrAdiBase != NULL ? 1UL : 0UL) |
              (Ext->PwrGpioBase != NULL ? 2UL : 0UL) |
              (Ext->PwrAonClkBase != NULL ? 4UL : 0UL) |
              (Ext->PwrAonGateBase != NULL ? 8UL : 0UL));

    if ((Ext->PwrAdiBase == NULL) || (Ext->PwrGpioBase == NULL)) {
        return;
    }

    /* Initial state: reset asserted, chip disabled. */
    PwrGpioSetOutput(Ext, GTA8_WCN_RESET_GPIO, FALSE);
    PwrGpioSetOutput(Ext, GTA8_WCN_ENABLE_GPIO, FALSE);

    /* Unlock SC2730 regulator registers. */
    (VOID)PwrPmicWrite(Ext, GTA8_SC2730_WR_PROT, GTA8_SC2730_WR_UNLOCK);

    /* VDDSIM2 / DCXO18 = 1.8 V (step 10 mV, base 1.2 V -> 60 = 0x3c). */
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x198UL, 0x00FF, 0x003C);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x194UL, 0x0001, 0x0000);

    /* 32 kHz AUX0 clock. */
    PwrEnableWcn32k(Ext);
    KeStallExecutionProcessor(2000);

    /* CHIP_EN low 1 ms -> high 1 ms, then 20 ms. */
    PwrGpioSetOutput(Ext, GTA8_WCN_ENABLE_GPIO, FALSE);
    KeStallExecutionProcessor(1000);
    PwrGpioSetOutput(Ext, GTA8_WCN_ENABLE_GPIO, TRUE);
    KeStallExecutionProcessor(1000);
    KeStallExecutionProcessor(20000);

    /* Release RST_N. */
    PwrGpioSetOutput(Ext, GTA8_WCN_RESET_GPIO, TRUE);

    /* avdd12-parent-bound-chip = 0 (bit 0 of 0x1a4c). */
    PwrPmicUpdate(Ext, 0x1A4CUL, 0x0001, 0x0000);

    /* VDDWCN / AVDD12 = 1.2 V (step 15 mV, base 0.9 V -> 20 = 0x14). */
    KeStallExecutionProcessor(20000);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x120UL, 0x003F, 0x0014);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x11CUL, 0x0001, 0x0000);

    /* VDDKPLED / RFCUSTOM = 2.8 V: 0x38c bits 14:7, PD bit 15. */
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x38CUL, 0x7F80, 0x5000);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x38CUL, 0x8000, 0x0000);

    /* VDDWIFIPA / AVDD33 = 3.3 V (step 10 mV, base 1.2 V -> 210 = 0xd2). */
    KeStallExecutionProcessor(20000);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x1D4UL, 0x00FF, 0x00D2);
    PwrPmicUpdate(Ext, GTA8_SC2730_REG_BASE + 0x1D0UL, 0x0001, 0x0000);

    /* avdd12-bound-wbreq (0x1ac8 bit 12), avdd33-bound-wbreq (0x1acc bit 2). */
    PwrPmicUpdate(Ext, 0x1AC8UL, 0x1000, 0x1000);
    PwrPmicUpdate(Ext, 0x1ACCUL, 0x0004, 0x0004);

    KeStallExecutionProcessor(50000);

    /* Snapshot key PMIC registers for diagnostics. */
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x11CUL, &V))) {
        DiagWrite(L"WcnWcnPd", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x120UL, &V))) {
        DiagWrite(L"WcnWcnVol", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x194UL, &V))) {
        DiagWrite(L"WcnSim2Pd", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x198UL, &V))) {
        DiagWrite(L"WcnSim2Vol", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x1D0UL, &V))) {
        DiagWrite(L"WcnPaPd", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x1D4UL, &V))) {
        DiagWrite(L"WcnPaVol", (ULONG)V);
    }
    if (NT_SUCCESS(PwrPmicRead(Ext, GTA8_SC2730_REG_BASE + 0x38CUL, &V))) {
        DiagWrite(L"WcnKpled", (ULONG)V);
    }

    if (Ext->PwrAonClkBase != NULL) {
        DiagWrite(L"WcnAux0", PwrRd32((PUCHAR)Ext->PwrAonClkBase, 0x228UL));
    }
    if (Ext->PwrAonGateBase != NULL) {
        DiagWrite(L"WcnAux0Gate",
                  PwrRd32((PUCHAR)Ext->PwrAonGateBase, 0x00UL));
    }
    if (Ext->PwrGpioBase != NULL) {
        DiagWrite(L"WcnEnGpio",
                  PwrRd32((PUCHAR)Ext->PwrGpioBase,
                          (GTA8_WCN_ENABLE_GPIO / 16UL) * GTA8_GPIO_GROUP_OFFSET +
                              GTA8_GPIO_DATA));
        DiagWrite(L"WcnRstGpio",
                  PwrRd32((PUCHAR)Ext->PwrGpioBase,
                          (GTA8_WCN_RESET_GPIO / 16UL) * GTA8_GPIO_GROUP_OFFSET +
                              GTA8_GPIO_DATA));
    }

    Ext->WcnPowerOn = TRUE;
    DiagWrite(L"WcnPower", 1UL);
}

static VOID
SprdEnableClocks(VOID)
{
    PHYSICAL_ADDRESS Pa;
    PUCHAR Base;
    ULONG Val;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    /* PMU gate: offset 0xA0 bit 0 (lpll_gate) - must be on before muxing to LPLL */
    Pa.QuadPart = SDHC_SPRD_PMU_APB_BASE;
    Base = (PUCHAR)MmMapIoSpaceEx(Pa, 0x2000UL, PAGE_READWRITE | PAGE_NOCACHE);
    if (Base != NULL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + SDHC_SPRD_GATE_SET_OFFSET + 0xA0UL),
            SDHC_SPRD_PMU_SDIO1_LPLL_GATE);
        MmUnmapIoSpace(Base, 0x2000UL);
    }
    SdPortWait(100);

    /* AP clock mux: sdio1 parent = LPLL_409M6 (value 5, mask 0x7) */
    Pa.QuadPart = SDHC_SPRD_AP_CLK_BASE;
    Base = (PUCHAR)MmMapIoSpaceEx(Pa, 0x1000UL, PAGE_READWRITE | PAGE_NOCACHE);
    if (Base != NULL) {
        Val = READ_REGISTER_ULONG((volatile ULONG *)(Base + SDHC_SPRD_AP_CLK_MUX));
        Val = (Val & ~(ULONG)SDHC_SPRD_AP_CLK_MUX_MASK) |
              (ULONG)SDHC_SPRD_AP_CLK_MUX_SDIO1;
        WRITE_REGISTER_ULONG((volatile ULONG *)(Base + SDHC_SPRD_AP_CLK_MUX), Val);
        MmUnmapIoSpace(Base, 0x1000UL);
    }

    /* APAPB gate: offset 0x00, bits 23 (sdio1_eb) | 27 (sdio1_32k_eb) */
    Pa.QuadPart = SDHC_SPRD_APAPB_BASE;
    Base = (PUCHAR)MmMapIoSpaceEx(Pa, 0x2000UL, PAGE_READWRITE | PAGE_NOCACHE);
    if (Base != NULL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + SDHC_SPRD_GATE_SET_OFFSET + 0x00UL),
            SDHC_SPRD_AP_SDIO1_EB);
        MmUnmapIoSpace(Base, 0x2000UL);
    }

    /* AON gate: offset 0x13C bits 4|5 (2x/1x), offset 0x18 bit 16 (rtc_eb) */
    Pa.QuadPart = SDHC_SPRD_AON_APB_BASE;
    Base = (PUCHAR)MmMapIoSpaceEx(Pa, 0x2000UL, PAGE_READWRITE | PAGE_NOCACHE);
    if (Base != NULL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + SDHC_SPRD_GATE_SET_OFFSET + 0x13CUL),
            SDHC_SPRD_AON_SDIO1_2X_1X);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + SDHC_SPRD_GATE_SET_OFFSET + 0x18UL),
            SDHC_SPRD_AON_SDIO1_RTC_EB);
        MmUnmapIoSpace(Base, 0x2000UL);
    }

    SdPortWait(1000);
}

static BOOLEAN
SprdResetHardware(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ UCHAR Mask
    )
{
    UCHAR Reset;
    ULONG Retries;
    UCHAR WaitMask;

    WaitMask = (UCHAR)(Mask & (UCHAR)~SDHC_SPRD_HW_RESET_CARD);
    SdhcWriteRegisterUchar(SdhcExtension, SDHC_RESET, Mask);

    Retries = 100;
    do {
        Reset = SdhcReadRegisterUchar(SdhcExtension, SDHC_RESET);
        if ((Reset & WaitMask) == 0) {
            return TRUE;
        }
        Retries -= 1;
        if (Retries == 0) {
            return FALSE;
        }
        SdPortWait(1000);
    } while (TRUE);
}

static VOID
SprdEnsureV4(
    _In_ PSDHC_EXTENSION SdhcExtension
    )
{
    USHORT Ctrl2;
    USHORT Want;

    Ctrl2 = SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2);
    Want = (USHORT)(Ctrl2 | SDHC_HC2_V4_MODE);
    if (SdhcExtension->Capabilities.Supported.Address64Bit) {
        Want |= SDHC_HC2_64BIT_ADDR;
    } else {
        Want &= (USHORT)~SDHC_HC2_64BIT_ADDR;
    }
    if (Want != Ctrl2) {
        SdhcWriteRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2, Want);
    }
}

static VOID
SprdResetCmdDat(
    _In_ PSDHC_EXTENSION SdhcExtension
    )
{
    (VOID)SprdResetHardware(SdhcExtension, SDHC_RESET_CMD | SDHC_RESET_DAT);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);
    SprdEnsureV4(SdhcExtension);
}

static ULONG
SprdCalcDiv(
    _In_ ULONG BaseClk,
    _In_ ULONG Clk
    )
{
    ULONG Div;

    if (Clk == 0) {
        return SDHC_SPRD_CLK_MAX_DIV;
    }
    if (BaseClk <= Clk * 2UL) {
        return 0;
    }
    Div = BaseClk / (Clk * 2UL);
    if ((BaseClk / Div) > (Clk * 2UL)) {
        Div++;
    }
    if (Div & 1UL) {
        Div = (Div + 1UL) / 2UL;
    } else {
        Div = Div / 2UL;
    }
    if (Div > SDHC_SPRD_CLK_MAX_DIV) {
        Div = SDHC_SPRD_CLK_MAX_DIV;
    }
    return Div;
}

static BOOLEAN
SprdWaitClockStable(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG TimeoutUs
    )
{
    ULONG Elapsed;

    for (Elapsed = 0; Elapsed < TimeoutUs; Elapsed += 10) {
        if (SdhcReadRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL) &
            SDHC_CC_CLOCK_STABLE) {
            return TRUE;
        }
        SdPortWait(10);
    }
    return FALSE;
}

static VOID
SprdEnablePhyDll(
    _In_ PSDHC_EXTENSION SdhcExtension
    )
{
    ULONG Tmp;
    ULONG Elapsed;
    BOOLEAN Locked;

    Tmp = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG);
    Tmp &= ~(SDHC_SPRD_DLL_EN | SDHC_SPRD_DLL_ALL_CPST_EN);
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG, Tmp);
    SdPortWait(1000);

    Tmp = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG);
    Tmp |= SDHC_SPRD_DLL_ALL_CPST_EN |
           SDHC_SPRD_DLL_SEARCH_MODE |
           SDHC_SPRD_DLL_INIT_COUNT |
           SDHC_SPRD_DLL_PHASE_INTERNAL;
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG, Tmp);
    SdPortWait(1000);

    Tmp = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG);
    Tmp |= SDHC_SPRD_DLL_EN;
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG, Tmp);
    SdPortWait(1000);

    Locked = FALSE;
    for (Elapsed = 0; Elapsed < 1000000; Elapsed += 2000) {
        if (SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_STS0) &
            SDHC_SPRD_DLL_LOCKED) {
            Locked = TRUE;
            break;
        }
        SdPortWait(2000);
    }

    DiagWrite(L"DllLocked", Locked ? 1UL : 0UL);
    DiagWrite(L"DllSts", SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_STS0));
    DiagWrite(L"DllCfg", SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG));
}

static NTSTATUS
SprdSetClockInternal(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG ClockKhz
    )
{
    ULONG Div;
    USHORT Val;
    ULONG Busy;
    ULONG DllOffset;

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, 0);

    Div = SprdCalcDiv(409600UL, ClockKhz);
    Val = (USHORT)(((Div & 0x300UL) >> 2) | ((Div & 0xFFUL) << 8));
    Val |= SDHC_CC_INTERNAL_CLOCK_ENABLE;
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, Val);

    if (!SprdWaitClockStable(SdhcExtension, 150000)) {
        DiagWrite(L"ClkTimeout", 1UL);
        return STATUS_IO_TIMEOUT;
    }

    if (SdhcExtension->SpecVersion >= SDHC_SPEC_VERSION_410) {
        Val = SdhcReadRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL);
        Val |= SDHC_CC_PLL_EN;
        Val &= (USHORT)~SDHC_CC_CLOCK_STABLE;
        SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, Val);
        if (!SprdWaitClockStable(SdhcExtension, 150000)) {
            DiagWrite(L"PllTimeout", 1UL);
            return STATUS_IO_TIMEOUT;
        }
        Val = SdhcReadRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL);
    }

    Val |= SDHC_CC_CLOCK_ENABLE;
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, Val);

    /* CLK_AUTO (BUSY_POSI bits 24/25) above 400 kHz */
    Busy = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_BUSY_POSI);
    if (ClockKhz > 400) {
        Busy |= SDHC_SPRD_BUSY_POSI_MASK;
    } else {
        Busy &= ~SDHC_SPRD_BUSY_POSI_MASK;
    }
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_BUSY_POSI, Busy);

    /* Invert command/posrd sample delay at low speed */
    DllOffset = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_DLY_OFFSET);
    if (ClockKhz <= 400) {
        DllOffset |= SDHC_SPRD_DLL_INV_CMD_POSRD;
        SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_DLY, 0);
    } else {
        DllOffset &= ~SDHC_SPRD_DLL_INV_CMD_POSRD;
    }
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_DLY_OFFSET, DllOffset);

    return STATUS_SUCCESS;
}

static BOOLEAN
SprdSendTuningCmd(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ UCHAR Opcode,
    _In_ ULONG BlockSize
    )
{
    UCHAR Data[64];
    USHORT Cmd;
    USHORT Status;
    USHORT Error;
    USHORT TransferMode;
    ULONG Elapsed;
    BOOLEAN ReadDone;

    if (BlockSize > sizeof(Data)) {
        BlockSize = sizeof(Data);
    }

    /* Wait for CMD/DAT inhibit to clear */
    for (Elapsed = 0; Elapsed < 50000; Elapsed += 10) {
        if ((SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE) & 0x3UL) == 0) {
            break;
        }
        SdPortWait(10);
    }

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);

    SdhcWriteRegisterUlong(SdhcExtension, SDHC_ARGUMENT, 0);
    SdhcWriteRegisterUshort(
        SdhcExtension,
        SDHC_BLOCK_SIZE,
        (USHORT)(SDHC_SPRD_SDMA_BOUNDARY_BLKSZ | (BlockSize & 0xFFFUL)));
    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SYSADDR, 1);

    TransferMode = SDHC_TM_TRANSFER_READ;
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_TRANSFER_MODE, TransferMode);

    Cmd = (USHORT)(((USHORT)Opcode << 8) |
                   SDHC_CMD_RESPONSE_48BIT_NOBUSY |
                   SDHC_CMD_CRC_CHECK_ENABLE |
                   SDHC_CMD_INDEX_CHECK_ENABLE |
                   SDHC_CMD_DATA_PRESENT);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_COMMAND, Cmd);

    ReadDone = FALSE;
    for (Elapsed = 0; Elapsed < 20000; Elapsed += 10) {
        Status = SdhcReadRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS);
        Error = SdhcReadRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS);
        if (Status == 0xFFFF) {
            break;
        }
        if (Error != 0) {
            SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);
            SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
            return FALSE;
        }
        if (Status & SDHC_IS_BUFFER_READ_READY) {
            SdhcReadDataPort(SdhcExtension, Data, BlockSize);
            ReadDone = TRUE;
            SdhcWriteRegisterUshort(
                SdhcExtension,
                SDHC_INTERRUPT_STATUS,
                SDHC_IS_BUFFER_READ_READY);
        }
        if ((Status & SDHC_IS_TRANSFER_COMPLETE) && ReadDone) {
            SdhcWriteRegisterUshort(
                SdhcExtension,
                SDHC_INTERRUPT_STATUS,
                SDHC_IS_TRANSFER_COMPLETE | SDHC_IS_CMD_COMPLETE);
            return TRUE;
        }
        if (Status & SDHC_IS_ERROR_INTERRUPT) {
            SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);
            SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
            return FALSE;
        }
        SdPortWait(10);
    }

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
    return FALSE;
}

//-----------------------------------------------------------------------------
// SlotExtension routines.
//-----------------------------------------------------------------------------

NTSTATUS
DriverEntry(
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath
    )

/*++

Routine Description:

    This routine is the entry point for the standard sdhsot miniport driver.

Arguments:

    DriverObject - DriverObject for the standard host controller.

    RegistryPath - Registry path for this standard host controller.

Return Value:

    NTSTATUS

--*/

{

    SDPORT_INITIALIZATION_DATA InitializationData;

    RtlZeroMemory(&InitializationData, sizeof(InitializationData));
    InitializationData.StructureSize = sizeof(InitializationData);

    //
    // Initialize the entry points/callbacks for the miniport interface.
    //

    InitializationData.GetSlotCount = SdhcGetSlotCount;
    InitializationData.GetSlotCapabilities = SdhcGetSlotCapabilities;
    InitializationData.Initialize = SdhcSlotInitialize;
    InitializationData.IssueBusOperation = SdhcSlotIssueBusOperation;
    InitializationData.GetCardDetectState = SdhcSlotGetCardDetectState;
    InitializationData.GetWriteProtectState = SdhcSlotGetWriteProtectState;
    InitializationData.Interrupt = SdhcSlotInterrupt;
    InitializationData.IssueRequest = SdhcSlotIssueRequest;
    InitializationData.GetResponse = SdhcSlotGetResponse;
    InitializationData.ToggleEvents = SdhcSlotToggleEvents;
    InitializationData.ClearEvents = SdhcSlotClearEvents;
    InitializationData.RequestDpc = SdhcRequestDpc;
    InitializationData.SaveContext = SdhcSaveContext;
    InitializationData.RestoreContext = SdhcRestoreContext;
    InitializationData.PowerControlCallback = SdhcPoFxPowerControlCallback;
    InitializationData.Cleanup = SdhcCleanup;

    //
    // Provide the number of slots and their size.
    //

    InitializationData.PrivateExtensionSize = sizeof(SDHC_EXTENSION);
    InitializationData.CrashdumpSupported = TRUE;

    //
    // Hook up the IRP dispatch routines.
    //
    
    return SdPortInitialize(DriverObject, RegistryPath, &InitializationData);
}

NTSTATUS
SdhcGetSlotCount(
    _In_ PSD_MINIPORT Miniport,
    _Out_ PUCHAR SlotCount
    )

/*++

Routine Description:

    Return the number of slots present on this controller.

Arguments:

    Argument - Functional device object for this controller.

Return value:

    STATUS_UNSUCCESSFUL - PCI config space was unable to be queried.

    STATUS_INVALID_PARAMETER - Invalid underlying bus type for the miniport.

    STATUS_SUCCESS - SlotCount returned properly.

--*/

{

    SDPORT_BUS_TYPE BusType;
    UCHAR Data;
    NTSTATUS Status;

    *SlotCount = 0;
    BusType = Miniport->ConfigurationInfo.BusType;
    switch (BusType) {
    case SdBusTypeAcpi:

        //
        // We don't currently have a mechanism to query the slot count for ACPI
        // enumerated host controllers. Default to one slot.
        //

        *SlotCount = 1;
        Status = STATUS_SUCCESS;
        break;

    case SdBusTypePci:
        Data = 0;
        Status = SdPortGetPciConfigSpace(Miniport, 
                                         SDHC_PCICFG_SLOT_INFORMATION,
                                         &Data,
                                         sizeof(Data));

        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        *SlotCount = (Data >> 4) + 1;
        if ((*SlotCount) > 6) {

            NT_ASSERT((*SlotCount) <= 6);

            Status = STATUS_UNSUCCESSFUL;
        }

        SdhcInitializePciConfigSpace(Miniport);
        Status = STATUS_SUCCESS;
        break;

    default:

        NT_ASSERT((BusType == SdBusTypeAcpi) || (BusType == SdBusTypePci));

        *SlotCount = 1;
        Status = STATUS_INVALID_PARAMETER;
        break;
    }

    return Status;
}

VOID
SdhcGetSlotCapabilities(
    _In_ PVOID PrivateExtension,
    _Out_ PSDPORT_CAPABILITIES Capabilities
    )

/*++

Routine Description:

    Override for miniport to provide host register mapping information if the
    memory range provideed by the underlying bus isn't sufficient.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

    Capabilities - Miniport provided capabilities.

Return value:

    STATUS_SUCCESS - Capabilities returned successfully.

--*/

{

    PSDHC_EXTENSION SdhcExtension;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    RtlCopyMemory(Capabilities, 
                  &SdhcExtension->Capabilities,
                  sizeof(SdhcExtension->Capabilities));
}

NTSTATUS
SdhcSlotInitialize(
    _In_ PVOID PrivateExtension,
    _In_ PHYSICAL_ADDRESS PhysicalBase,
    _In_ PVOID VirtualBase,
    _In_ ULONG Length,
    _In_ BOOLEAN CrashdumpMode
    )

/*++

Routine Description:

    Initialize the miniport for standard host controllers.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

    PhysicalBase - Physical base address of the host controller register space.

    VirtualBase - Mapped register space.

    Length - Length of the host register set in bytes.

    CrashdumpMode - whether this miniport is being used for crashdump.

Return value:

    NTSTATUS

--*/

{

    PSDPORT_CAPABILITIES Capabilities;
    SDHC_CAPABILITIES_REGISTER CapabilitiesReg;
    SDHC_CAPABILITIES2_REGISTER Capabilities2Reg;
    ULONG CurrentLimits;
    ULONG CurrentLimitMax;
    ULONG CurrentLimitMask;
    ULONG CurrentLimitShift;
    UCHAR Index;
    PSDHC_EXTENSION SdhcExtension;
    USHORT SpecVersion;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;

    //
    // Initialize the SDHC_EXTENSION register space.
    //

    SdhcExtension->PhysicalBaseAddress = PhysicalBase;
    SdhcExtension->BaseAddress = VirtualBase;
    SdhcExtension->BaseAddressSpaceSize = Length;
    SdhcExtension->BaseAddressDebug = 
        (PSD_HOST_CONTROLLER_REGISTERS) VirtualBase;

    //
    // Check whether the driver is in crashdump mode.
    //

    SdhcExtension->CrashdumpMode = CrashdumpMode;
    SdhcExtension->Removable = FALSE;
    SdhcExtension->LastClockKhz = 0;
    SdhcExtension->CurrentTiming = (UCHAR)SdhcSprdTimingLegacy;
    SdhcExtension->DiagSdmaCount = 0;
    SdhcExtension->DiagPioCount = 0;
    SdhcExtension->DiagErrorCount = 0;
    SdhcExtension->DiagSdmaBounceFail = 0;
    SdhcExtension->SdmaBounceAlloc = NULL;
    SdhcExtension->SdmaBounce = NULL;
    SdhcExtension->SdmaBouncePhys.QuadPart = 0;
    SdhcExtension->SdmaBounceSize = 0;
    SdhcExtension->DiagSeq = 0;
    SdhcExtension->DiagStop = 0;
    RtlZeroMemory(SdhcExtension->DiagRing, sizeof(SdhcExtension->DiagRing));
    SdhcExtension->DiagIssueCount = 0;
    SdhcExtension->DiagCompleteCount = 0;
    SdhcExtension->DiagErrCount = 0;
    SdhcExtension->DiagIsrCount = 0;
    SdhcExtension->DiagDpcCount = 0;
    SdhcExtension->DiagBusOpCount = 0;
    RtlZeroMemory(SdhcExtension->PhyDelay, sizeof(SdhcExtension->PhyDelay));
    SdhcExtension->PhyDelay[SdhcSprdTimingUhsSdr50] = SDHC_SPRD_PHY_DELAY_SDR50;
    SdhcExtension->PhyDelay[SdhcSprdTimingUhsSdr104] = SDHC_SPRD_PHY_DELAY_SDR104;

    g_DiagExt = SdhcExtension;
    SdhcExtension->PwrAdiBase = NULL;
    SdhcExtension->PwrGpioBase = NULL;
    SdhcExtension->PwrAonClkBase = NULL;
    SdhcExtension->PwrAonGateBase = NULL;
    SdhcExtension->WcnPowerOn = FALSE;

    //
    // Bring up SPRD SDIO1 clocks / gates before touching the controller.
    //

    SprdEnableClocks();

    //
    // Power up the UWE5622 Wi-Fi/BT combo (SDIO card on SDIO1) and enable
    // its 32 kHz clock before SdPort probes the bus.
    //

    SprdWcnPowerOn(SdhcExtension);

    //
    // Initialize host capabilities.
    //

    Capabilities = (PSDPORT_CAPABILITIES) &SdhcExtension->Capabilities;
    CapabilitiesReg.AsUlong =
        SdhcReadRegisterUlong(SdhcExtension, SDHC_CAPABILITIES);

    Capabilities2Reg.AsUlong =
        SdhcReadRegisterUlong(SdhcExtension, SDHC_CAPABILITIES2);

    SpecVersion = SdhcReadRegisterUshort(SdhcExtension, SDHC_VERSION);
    SdhcExtension->SpecVersion = (UCHAR)(SpecVersion & 0xFF);
    Capabilities->SpecVersion = SpecVersion & 0xFF;
    Capabilities->MaximumOutstandingRequests = SDHC_MAX_OUTSTANDING_REQUESTS;

    //
    // SPRD SDHCI-R11: the clock mux for SDIO1 is fed from LPLL_409M6 (409.6 MHz)
    // and the CAPABILITIES base clock field does not reflect it; the Linux
    // glue hardcodes base_rate = clk_get_rate(clk_sdio).
    //

    Capabilities->BaseClockFrequencyKhz = 409600;
    Capabilities->MaximumBlockSize = 2048;
    Capabilities->MaximumBlockCount = 0xFFFF;

    Capabilities->DmaDescriptorSize =
        sizeof(SDHC_ADMA2_DESCRIPTOR_TABLE_ENTRY) +
        (CapabilitiesReg.SystemBus64Support ?
        sizeof(ULONGLONG) : sizeof(ULONG));

    Capabilities->AlignmentRequirement = 
        (CapabilitiesReg.SystemBus64Support ? 
            sizeof(ULONGLONG) : sizeof(ULONG)) - 1;

    //
    // SPRD SDHCI-R11 does not deliver BUFFER_READ_READY / BRR in the
    // port-driven PIO path, so force every data transfer through SgDma
    // (which we implement as SDMA through our own bounce buffer).
    //

    Capabilities->PioTransferMaxThreshold = 0;
    Capabilities->Flags.UsePioForRead = FALSE;
    Capabilities->Flags.UsePioForWrite = FALSE;

    //
    // We use the controller in SDMA (single contiguous bounce buffer) mode
    // for SgDma transfers, so advertise ScatterGatherDma unconditionally.
    //

    Capabilities->Supported.ScatterGatherDma = 1;

    //
    // Allocate the physically contiguous SDMA bounce buffer.  Allocate
    // 512 KiB and carve out an aligned >=256 KiB window that does not cross
    // the 512 KiB SDMA boundary programmed in BLOCK_SIZE.
    //

    {
        PHYSICAL_ADDRESS LowAddress;
        PHYSICAL_ADDRESS HighAddress;
        PHYSICAL_ADDRESS Boundary;
        PVOID Alloc;
        PHYSICAL_ADDRESS Phys;
        ULONG PhysMod;
        ULONG Offset;
        ULONG Usable;

        LowAddress.QuadPart = 0;
        HighAddress.QuadPart = 0xFFFFFFFFULL;
        Boundary.QuadPart = 0;

        Alloc = MmAllocateContiguousMemorySpecifyCache(
                    SDHC_SDMA_BOUNCE_ALLOC_SIZE,
                    LowAddress,
                    HighAddress,
                    Boundary,
                    MmNonCached);
        if (Alloc != NULL) {
            Phys = MmGetPhysicalAddress(Alloc);
            PhysMod = (ULONG)(Phys.QuadPart & (SDHC_SDMA_BOUNDARY - 1));
            if (PhysMod <= (SDHC_SDMA_BOUNDARY - SDHC_SDMA_BOUNCE_SIZE)) {
                Offset = 0;
                Usable = SDHC_SDMA_BOUNDARY - PhysMod;
            } else {
                Offset = SDHC_SDMA_BOUNDARY - PhysMod;
                Usable = PhysMod;
            }
            if (Usable > SDHC_SDMA_BOUNCE_SIZE) {
                Usable = SDHC_SDMA_BOUNCE_SIZE;
            }
            SdhcExtension->SdmaBounceAlloc = Alloc;
            SdhcExtension->SdmaBounce = (PUCHAR)Alloc + Offset;
            SdhcExtension->SdmaBouncePhys = Phys;
            SdhcExtension->SdmaBouncePhys.QuadPart += Offset;
            SdhcExtension->SdmaBounceSize = Usable;
        } else {
            SdhcExtension->DiagSdmaBounceFail = 1;
        }
    }

    if (CapabilitiesReg.SystemBus64Support) {
        Capabilities->Supported.Address64Bit = 1;
    }

    if (CapabilitiesReg.Support8BitBus) {
        Capabilities->Supported.BusWidth8Bit = 1;
    }

    if (CapabilitiesReg.HighSpeedSupport) {
        Capabilities->Supported.HighSpeed = 1;
    }

    //
    // Do not advertise UHS-I modes (SDR50/DDR50/SDR104) yet: Windows sdbus
    // never issues SdExecuteTuning for the SDIO function here, and at 100 MHz
    // without a tuned PHY DLL delay the link drops CMD52 responses (CRC +
    // Index errors).  Stay on High Speed (50 MHz), which does not need the
    // PHY DLL, until the Stage 2/3 bring-up is verified.
    //

    (VOID)Capabilities2Reg;

    Capabilities->Supported.HS200 = 0;
    Capabilities->Supported.HS400 = 0;

    if (Capabilities2Reg.DriverTypeA) {
        Capabilities->Supported.DriverTypeA = 1;
    }

    if (Capabilities2Reg.DriverTypeC) {
        Capabilities->Supported.DriverTypeC = 1;
    }

    if (Capabilities2Reg.DriverTypeD) {
        Capabilities->Supported.DriverTypeD = 1;
    }

    Capabilities->Supported.DriverTypeB = 1;

    if (Capabilities2Reg.UseTuningForSDR50) {
        Capabilities->Supported.TuningForSDR50 = 1;
    }

    if (Capabilities2Reg.RetuningTimerCount != 0) {
        Capabilities->TuningTimerCountInSeconds =
            (1 << (Capabilities2Reg.RetuningTimerCount - 1));
    }

    if (Capabilities2Reg.RetuningModes == 0) {
        Capabilities->Supported.SoftwareTuning = 1;
    }

    Capabilities->Supported.AutoCmd12 = 1;
    Capabilities->Supported.AutoCmd23 = 0;

    //
    // SPRD SDHCI-R11 always reports fixed 3.3V I/O plus 1.8V UHS signaling.
    //

    Capabilities->Supported.Voltage18V = 1;
    Capabilities->Supported.Voltage30V = 1;
    Capabilities->Supported.Voltage33V = 1;
    Capabilities->Supported.SignalingVoltage18V = 1;

    //
    // Find the current limits suppported by the controller.
    //

    CurrentLimitMask = 0;
    CurrentLimitShift = 0;
    if (Capabilities->Supported.Voltage33V) {
        CurrentLimitMask = 0xFF;
        CurrentLimitShift = 0;

    } else if (Capabilities->Supported.Voltage30V) {
        CurrentLimitMask = 0xFF00;
        CurrentLimitShift = 8;

    } else if (Capabilities->Supported.Voltage18V) {
        CurrentLimitMask = 0xFF0000;
        CurrentLimitShift = 16;
    }

    CurrentLimits = SdhcReadRegisterUlong(SdhcExtension, SDHC_MAXIMUM_CURRENT);
    CurrentLimitMax = 
        ((CurrentLimits & CurrentLimitMask) >> CurrentLimitShift) * 4;

    if (CurrentLimitMax >= 800) {
        Capabilities->Supported.Limit800mA;
    }

    if (CurrentLimitMax >= 600) {
        Capabilities->Supported.Limit600mA;
    }

    if (CurrentLimitMax >= 400) {
        Capabilities->Supported.Limit400mA;
    }

    if (CurrentLimitMax >= 200) {
        Capabilities->Supported.Limit200mA;
    }

    //
    // Initialize our array of outstanding requests to keep track
    // of what operations are in flight.
    //

    for (Index = 0; 
         Index < Capabilities->MaximumOutstandingRequests;
         Index += 1) {

        RtlZeroMemory(&SdhcExtension->OutstandingRequests[Index], 
                      sizeof(PSDPORT_REQUEST));
    }

    //
    // SPRD SDHCI-R11 hardware init.
    //

    if (!SprdResetHardware(SdhcExtension, SDHC_RESET_ALL)) {
        DiagWrite(L"ResetAllTimeout", 1UL);
    }
    SdhcWriteRegisterUchar(SdhcExtension,
                           SDHC_TIMEOUT_CONTROL,
                           SDHC_TC_MAX_DATA_TIMEOUT);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, 0xFFFF);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);

    /* DEBOUNCE: keep BIT(0)|BIT(1) (DLL_BAK|DLL_VAL) set as Linux does */
    {
        ULONG Debounce;
        Debounce = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DEBOUNCE);
        Debounce |= 0x3UL;
        SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DEBOUNCE, Debounce);
    }

    SprdEnsureV4(SdhcExtension);

    DiagWrite(L"Init", 1UL);
    DiagWrite(L"SpecVersion", (ULONG)Capabilities->SpecVersion);
    DiagWrite(L"Caps", CapabilitiesReg.AsUlong);
    DiagWrite(L"Caps2", Capabilities2Reg.AsUlong);
    DiagWrite(L"BaseClockKhz", Capabilities->BaseClockFrequencyKhz);
    DiagWrite(L"Hc2", (ULONG)SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2));
    DiagFlushNow(SdhcExtension);

    return STATUS_SUCCESS;
}

NTSTATUS
SdhcSlotIssueBusOperation(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_BUS_OPERATION BusOperation
    )

/*++

Routine Description:

    Issue host bus operation specified by BusOperation.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

    BusOperation - Bus operation to perform.

Return value:

    NTSTATUS - Return value of the bus operation performed.

--*/

{

    PSDHC_EXTENSION SdhcExtension;
    NTSTATUS Status;

    Status = STATUS_INVALID_PARAMETER;
    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    DiagWrite(L"BusOpType", (ULONG)BusOperation->Type);
    {
        ULONG Param = 0;
        RtlCopyMemory(&Param, &BusOperation->Parameters, sizeof(Param));
        InterlockedIncrement(&SdhcExtension->DiagBusOpCount);
        DiagEvent(SdhcExtension, 4, (ULONG)BusOperation->Type, Param, 0, 0, 0, 0, 0);
    }
    switch (BusOperation->Type) {
    case SdResetHost:
        Status = SdhcResetHost(SdhcExtension, 
                               BusOperation->Parameters.ResetType);

        break;

    case SdSetClock:
        Status = SdhcSetClock(SdhcExtension,
                              BusOperation->Parameters.FrequencyKhz);

        break;

    case SdSetVoltage:
        Status = SdhcSetVoltage(SdhcExtension,
                                BusOperation->Parameters.Voltage);

        break;

    case SdSetBusWidth:
        Status = SdhcSetBusWidth(SdhcExtension,
                                 BusOperation->Parameters.BusWidth);

        break;

    case SdSetBusSpeed:
        Status = SdhcSetSpeed(SdhcExtension, BusOperation->Parameters.BusSpeed);
        break;

    case SdSetSignalingVoltage:
        Status = 
            SdhcSetSignaling(
                SdhcExtension, 
                (BOOLEAN)(BusOperation->Parameters.SignalingVoltage == 
                          SdSignalingVoltage18));

        break;

    case SdSetDriveStrength:
        //Status = SdhcSetDriveStrength(SdhcExtension,
        //                            BusOperation->Parameters.DriveStrength);
        break;

    case SdSetDriverType:
        //Status = SdhcSetDriverType(SdhcExtension,
        //                         BusOperation->Parameters.DriverType);

        break;

    case SdSetPresetValue:
        Status = SdhcSetPresetValue(
                    SdhcExtension,
                    BusOperation->Parameters.PresetValueEnabled);

        break;

    case SdSetBlockGapInterrupt:
        Status = SdhcEnableBlockGapInterrupt(
                    SdhcExtension,
                    BusOperation->Parameters.BlockGapIntEnabled);

        break;

    case SdExecuteTuning:
        Status = SdhcExecuteTuning(SdhcExtension);
        break;

    default:
        Status = STATUS_INVALID_PARAMETER;
        break; 
    }

    DiagWrite(L"BusOpStatus", (ULONG)Status);
    DiagEvent(SdhcExtension, 5, (ULONG)BusOperation->Type, (ULONG)Status, 0, 0, 0, 0, 0);
    DiagFlushNow(SdhcExtension);
    return Status;
}

BOOLEAN
SdhcSlotGetCardDetectState(
    _In_ PVOID PrivateExtension
    )

/*++

Routine Description:

    Determine whether a card is inserted in the slot.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

Return value:

    TRUE - Card is inserted.

    FALSE - Slot is empty.

--*/

{

    PSDHC_EXTENSION SdhcExtension;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    return SdhcIsCardInserted(SdhcExtension);
}

BOOLEAN
SdhcSlotGetWriteProtectState(
    _In_ PVOID PrivateExtension
    )

/*++

Routine Description:

    Determine whether the slot write protection is engaged.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

Return value:

    TRUE - Slot is write protected.

    FALSE - Slot is writable.

--*/

{

    PSDHC_EXTENSION SdhcExtension;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    return SdhcIsWriteProtected(SdhcExtension);
}

BOOLEAN
SdhcSlotInterrupt(
    _In_ PVOID PrivateExtension,
    _Out_ PULONG Events,
    _Out_ PULONG Errors,
    _Out_ PBOOLEAN CardChange,
    _Out_ PBOOLEAN SdioInterrupt,
    _Out_ PBOOLEAN Tuning
    )

/*++

Routine Description:

    Level triggered DIRQL interrupt handler (ISR) for this controller.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

Return value:

    Whether the interrupt is handled.

--*/

{

    PSDHC_EXTENSION SdhcExtension;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    *Events = (ULONG) SdhcGetInterruptStatus(SdhcExtension);

    InterlockedIncrement(&SdhcExtension->DiagIsrCount);

    //
    // If there aren't any events to handle, then we don't need to
    // process anything.
    //

    if (*Events == 0) {
        return FALSE;
    }

    if (*Events & SDHC_IS_ERROR_INTERRUPT) {
        *Errors = (ULONG) SdhcGetErrorStatus(SdhcExtension);
    }

    //
    // If a card has changed, notify the port driver.
    //

    if (*Events & SDHC_IS_CARD_DETECT) {
        *CardChange = TRUE;
    }

    //
    // If we have an external SDIO interrupt, notify the port driver.
    //
    
    if (*Events & SDHC_IS_CARD_INTERRUPT) {
        *SdioInterrupt = TRUE; 
    }

    //
    // If there's a tuning request, notify the port driver.
    //

    if (*Events & SDHC_IS_TUNING_INTERRUPT) {
        *Tuning = TRUE;
    }

    //
    // Acknowledge/clear interrupt status. Request completions will occur in
    // the port driver's slot completion DPC. We need to make the members of 
    // SDPORT_REQUEST that only the port driver uses opaque to the miniport.
    // See how Storport does this (if it does).
    //

    DiagEvent(SdhcExtension, 2, (ULONG)Events[0], (ULONG)Errors[0],
              (ULONG)CardChange[0], (ULONG)SdioInterrupt[0], (ULONG)Tuning[0],
              SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE),
              (ULONG)SdhcReadRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS));

    SdhcAcknowledgeInterrupts(SdhcExtension, (USHORT) *Events);
    *Events &= ~(SDHC_IS_CARD_DETECT |
                 SDHC_IS_CARD_INTERRUPT |
                 SDHC_IS_TUNING_INTERRUPT);

    return (*Events != 0) || (*CardChange) || (*SdioInterrupt) || (*Tuning);
}

NTSTATUS
SdhcSlotIssueRequest(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Issue hardware request specified by Request.

Arguments:

    PrivateExtension - This driver's device extension (SdhcExtension).

    Request - Request operation to perform.

Return value:

    NTSTATUS - Return value of the request performed.

--*/

{

    ULONG Index;
    PSDHC_EXTENSION SdhcExtension;
    NTSTATUS Status;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;

    InterlockedIncrement(&SdhcExtension->DiagIssueCount);
    DiagEvent(SdhcExtension,
              1,
              (ULONG)Request->Type,
              (ULONG)Request->Command.Index,
              Request->Command.Argument,
              ((ULONG)Request->Command.ResponseType) |
                  ((ULONG)Request->Command.TransferType << 8) |
                  ((ULONG)Request->Command.TransferMethod << 16) |
                  ((ULONG)Request->Command.TransferDirection << 24),
              ((ULONG)Request->Command.BlockSize) |
                  ((ULONG)Request->Command.BlockCount << 16),
              0,
              SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE));

    //
    // Insert the request onto the outstanding requests list.
    //

    for (Index = 0;
         Index < SdhcExtension->Capabilities.MaximumOutstandingRequests;
         Index += 1) {

        if (SdhcExtension->OutstandingRequests[Index] == NULL) {
            SdhcExtension->OutstandingRequests[Index] = Request;
            break;
        }
    }

    //
    // Dispatch the request based off of the request type.
    //

    switch (Request->Type) {
    case SdRequestTypeCommandNoTransfer:
    case SdRequestTypeCommandWithTransfer:
        Status = SdhcSendCommand(SdhcExtension, Request);
        break;

    case SdRequestTypeStartTransfer:
        Status = SdhcStartTransfer(SdhcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    DiagEvent(SdhcExtension, 6, (ULONG)Request->Type,
              (ULONG)Request->Command.Index, (ULONG)Status,
              Request->RequiredEvents, 0, 0,
              SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE));
    if (!NT_SUCCESS(Status) &&
        (Index < SdhcExtension->Capabilities.MaximumOutstandingRequests) &&
        (SdhcExtension->OutstandingRequests[Index] == Request)) {
        SdhcExtension->OutstandingRequests[Index] = NULL;
    }
    return Status;
}

VOID
SdhcSlotGetResponse(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_COMMAND Command,
    _Out_ PVOID ResponseBuffer
    )

/*++

Routine Description:

    Return the response data for a given command back to the port driver.

Arguments:

    PrivateExtension - This driver's device extension (SdhcExtension).

    Command - Command for which we're getting the response.

    ResponseBuffer - Response data for the given command.

Return value:

    None.

--*/

{

    PSDHC_EXTENSION SdhcExtension;
    NTSTATUS Status;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    Status = SdhcGetResponse(SdhcExtension, Command, ResponseBuffer);
    NT_ASSERT(NT_SUCCESS(Status));
}

VOID
SdhcRequestDpc(
    _In_ PVOID PrivateExtension,
    _Inout_ PSDPORT_REQUEST Request,
    _In_ ULONG Events,
    _In_ ULONG Errors
    )

/*++

Routine Description:

    DPC for interrupts associated with the given request.

Arguments:

    PrivateExtension - This driver's device extension (SdhcExtension).

    Request - Request operation to perform.

Return value:

    NTSTATUS - Return value of the request performed.

--*/

{

    ULONG Index;
    PSDHC_EXTENSION SdhcExtension;
    NTSTATUS Status;
    ULONG BlockCount;
    ULONG TransferLength;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    InterlockedIncrement(&SdhcExtension->DiagDpcCount);

    //
    // Clear the request's required events if they have completed.
    //

    Request->RequiredEvents &= ~Events;
    DiagEvent(SdhcExtension, 3, Events, Errors,
              Request->RequiredEvents, (ULONG)Request->Status,
              (ULONG)Request->Command.Index,
              (ULONG)Request->Command.TransferMethod,
              SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE));

    //
    // Find the index of the request in the outstanding request list.
    //

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    for (Index = 0; Index < SDHC_MAX_OUTSTANDING_REQUESTS; Index += 1) {
        if (SdhcExtension->OutstandingRequests[Index] == Request) {
            break;
        }
    }

    //
    // If there are errors, we need to fail whatever outstanding request
    // was on the bus. Otherwise, the request succeeded.
    // 
    // TODO: There's a race condition here--it's possible for a request
    // to get a transfer complete interrupt and then later receive an
    // error interrupt for the same transfer. It might be mitigated by
    // handling request completion in a DPC for ISR.
    //

    if (Errors) {
        SdhcExtension->DiagErrorCount += 1;
        InterlockedIncrement(&SdhcExtension->DiagErrCount);
        Request->RequiredEvents = 0;
        SdhcExtension->OutstandingRequests[Index] = NULL;
        Status = SdhcConvertErrorToStatus((USHORT) Errors);
        DiagEvent(SdhcExtension, 7, Errors, (ULONG)Status,
                  (ULONG)Request->Command.Index,
                  SdhcReadRegisterUlong(SdhcExtension, SDHC_RESPONSE),
                  0, 0, 0);
        SdPortCompleteRequest(Request, Status);

    } else if (Request->RequiredEvents == 0) {
        if (Request->Status != STATUS_MORE_PROCESSING_REQUIRED) {
            Request->Status = STATUS_SUCCESS;
        }

        if ((Request->Status == STATUS_SUCCESS) &&
            (Request->Command.TransferMethod == SdTransferMethodSgDma) &&
            (Request->Command.TransferDirection == SdTransferDirectionRead) &&
            (SdhcExtension->SdmaBounce != NULL) &&
            (Request->Command.DataBuffer != NULL)) {

            BlockCount = Request->Command.BlockCount;
            if (BlockCount == 0) {
                BlockCount = 1;
            }
            TransferLength = BlockCount * (ULONG)Request->Command.BlockSize;
            if ((TransferLength != 0) &&
                (TransferLength <= SdhcExtension->SdmaBounceSize)) {
                KeMemoryBarrier();
                RtlCopyMemory(Request->Command.DataBuffer,
                              SdhcExtension->SdmaBounce,
                              TransferLength);
            } else {
                SdhcExtension->DiagErrorCount += 1;
                SdhcExtension->DiagSdmaBounceFail += 1;
            }
        }

        SdhcExtension->OutstandingRequests[Index] = NULL;
        InterlockedIncrement(&SdhcExtension->DiagCompleteCount);
        DiagEvent(SdhcExtension, 8, (ULONG)Request->Status,
                  (ULONG)Request->Command.Index,
                  SdhcReadRegisterUlong(SdhcExtension, SDHC_RESPONSE),
                  0, 0, 0, 0);
        SdPortCompleteRequest(Request, Request->Status);
    }
}

VOID
SdhcSlotToggleEvents(
    _In_ PVOID PrivateExtension,
    _In_ ULONG EventMask,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Enable or disable the given event mask.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

    Events - The event mask to toggle.

    Enable - TRUE to enable, FALSE to disable.

Return value:

    None.

--*/

{

    USHORT InterruptMask;
    PSDHC_EXTENSION SdhcExtension;

    InterruptMask = SdhcConvertEventsToHwMask(EventMask);
    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    if (Enable) {
        SdhcEnableInterrupt(SdhcExtension, 
                            InterruptMask);

    } else {
        SdhcDisableInterrupt(SdhcExtension, 
                             InterruptMask);
    }
}

VOID
SdhcSlotClearEvents(
    _In_ PVOID PrivateExtension,
    _In_ ULONG EventMask
    )

{

    USHORT Interrupts;
    PSDHC_EXTENSION SdhcExtension;

    SdhcExtension = (PSDHC_EXTENSION) PrivateExtension;
    Interrupts = SdhcConvertEventsToHwMask(EventMask);
    SdhcAcknowledgeInterrupts(SdhcExtension, Interrupts);
}

VOID
SdhcSaveContext(
    _In_ PVOID PrivateExtension
    )

/*++

Routine Description:

    Save slot register context.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

Return value:

    None.

--*/

{
    UNREFERENCED_PARAMETER(PrivateExtension);
}

VOID
SdhcRestoreContext(
    _In_ PVOID PrivateExtension
    )

/*++

Routine Description:

    Restore slot register context from a previously saved context.

Arguments:

    SlotExtension - SlotExtension interface between sdhost and this miniport.

Return value:

    None.

--*/

{
    UNREFERENCED_PARAMETER(PrivateExtension);
}

NTSTATUS
SdhcPoFxPowerControlCallback(
    _In_ PSD_MINIPORT Miniport,
    _In_ LPCGUID PowerControlCode,
    _In_reads_bytes_opt_(InputBufferSize) PVOID InputBuffer,
    _In_ SIZE_T InputBufferSize,
    _Out_writes_bytes_opt_(OutputBufferSize) PVOID OutputBuffer,
    _In_ SIZE_T OutputBufferSize,
    _Out_opt_ PSIZE_T BytesReturned
    )

/*++

Routine Description:

    Handle any PoFxPowerControl callbacks.

Arguments:

    Miniport - Miniport interface for the controller.

    PowerControlCode - GUID defining a platform-specific PoFxPowerControl
                       method.

    InputBuffer - Buffer containing any input arguments.

    InputBufferSize - Size of InputBuffer in bytes.

    OutputBuffer - Buffer containing any output results.

    OutputBufferSize - Size of OutputBuffer in bytes.

    BytesReturned - Number of bytes returned.

Return value:

    NTSTATUS

--*/

{

    UNREFERENCED_PARAMETER(Miniport);
    UNREFERENCED_PARAMETER(PowerControlCode);
    UNREFERENCED_PARAMETER(InputBuffer);
    UNREFERENCED_PARAMETER(InputBufferSize);
    UNREFERENCED_PARAMETER(OutputBuffer);
    UNREFERENCED_PARAMETER(OutputBufferSize);
    UNREFERENCED_PARAMETER(BytesReturned);

    return STATUS_NOT_IMPLEMENTED;
}

VOID
SdhcCleanup(
    _In_ PSD_MINIPORT Miniport
    )

/*++

Routine Description:

    Cleanup any memory allocations done during the lifetime of the driver.

Arguments:

    Miniport - Miniport interface for the controller.

Return value:

    NTSTATUS

--*/

{

    UNREFERENCED_PARAMETER(Miniport);

    if (g_DiagExt != NULL) {
        DiagFlushNow(g_DiagExt);
        if (g_DiagExt->SdmaBounceAlloc != NULL) {
            MmFreeContiguousMemory(g_DiagExt->SdmaBounceAlloc);
            g_DiagExt->SdmaBounceAlloc = NULL;
            g_DiagExt->SdmaBounce = NULL;
            g_DiagExt->SdmaBounceSize = 0;
            g_DiagExt->SdmaBouncePhys.QuadPart = 0;
        }
        SprdWcnUnmap(g_DiagExt);
        g_DiagExt = NULL;
    }
}

//-----------------------------------------------------------------------------
// Host routine implementations.
//-----------------------------------------------------------------------------

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcResetHost(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ UCHAR ResetType
    )

/*++

Routine Description:

    Execute a soft reset to the socket specified.

Arguments:

    SdhcExtension - Host controller specific driver context.

    ResetType - Either full, CMD, or DAT reset.

Return value:

    STATUS_SUCCESS - Reset succeeded.

    STATUS_INVALID_PARAMETER - Invalid reset type chosen.

--*/

{

    UCHAR HostControl;
    UCHAR Mask;

    switch (ResetType) {
    case SdResetTypeAll:
        Mask = SDHC_RESET_ALL;
        break;

    case SdResetTypeCmd:
        Mask = SDHC_RESET_CMD;
        break;

    case SdResetTypeDat:
        Mask = SDHC_RESET_DAT;
        break;

    default:
        return STATUS_INVALID_PARAMETER;
    }

    //
    // Reset the host controller (SPRD RESET workaround preserves BIT(3)).
    //

    if (!SprdResetHardware(SdhcExtension, Mask)) {
        DiagWrite(L"ResetTimeout", (ULONG)ResetType);
        return STATUS_IO_TIMEOUT;
    }

    //
    // Set the max HW timeout for bus operations.
    //

    SdhcWriteRegisterUchar(SdhcExtension,
                           SDHC_TIMEOUT_CONTROL,
                           SDHC_TC_MAX_DATA_TIMEOUT);

    //
    // Clear detection interrupt after reset, we will pick up the
    // status from the present state register
    //

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_INTERRUPT_STATUS,
                            0xFFFF);
    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_ERROR_STATUS,
                            0xFFFF);

    if (ResetType == SdResetTypeAll) {
        //
        // We use SDMA (single bounce buffer) for SgDma; never ADMA.
        //

        HostControl = SdhcReadRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL);
        HostControl &= ~SDHC_HC_DMA_SELECT_MASK;
        HostControl |= SDHC_HC_DMA_SELECT_SDMA;
        SdhcWriteRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL, HostControl);

        SprdEnsureV4(SdhcExtension);
    }

    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetClock(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG Frequency
    )

/*++

Routine Description:

    Set the clock to a given frequency.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Frequency - The target frequency.

Return value:

    STATUS_SUCCESS - The clock was successfuly set.

    STATUS_IO_TIMEOUT - The clock did not stabilize in time.

--*/

{

    NTSTATUS Status;
    BOOLEAN ClockChanged;
    ULONG Delay;

    if (Frequency == 0) {
        SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, 0);
        SdhcExtension->LastClockKhz = 0;
        return STATUS_SUCCESS;
    }

    ClockChanged = (Frequency != SdhcExtension->LastClockKhz);

    //
    // SPRD SDHCI-R11 clock generator: div = calc_div(409.6 MHz, freq),
    // internal clock + PLL enable, then card clock enable.
    //

    Status = SprdSetClockInternal(SdhcExtension, Frequency);
    if (!NT_SUCCESS(Status)) {
        DiagWrite(L"SetClockFailKhz", Frequency);
        return Status;
    }

    if (ClockChanged) {
        SdhcExtension->LastClockKhz = Frequency;
    }

    //
    // Per SPRD SD host spec, when the clock is changed to > 52 MHz,
    // enable and lock the PHY DLL.
    //

    if (ClockChanged && (Frequency > SDHC_SPRD_PHY_DLL_CLK_KHZ)) {
        SprdEnablePhyDll(SdhcExtension);
    }

    Delay = (SdhcExtension->Removable) ? (10 * 1000) : 50;
    SdPortWait(Delay);

    if (ClockChanged) {
        DiagWrite(L"ClockKhz", Frequency);
        DiagWrite(L"Div", (ULONG)SprdCalcDiv(409600UL, Frequency));
        DiagWrite(L"ClockCc", (ULONG)SdhcReadRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL));
        DiagWrite(L"Timeout", (ULONG)SdhcReadRegisterUchar(SdhcExtension, SDHC_TIMEOUT_CONTROL));
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetVoltage(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ SDPORT_BUS_VOLTAGE Voltage
    )

/*++

Routine Description:

    Set the slot's voltage profile.

Arguments:

    SdhcExtension - Host controller specific driver context.

    VoltageProfile - Indicates which power voltage to use. If 0, turn off the
                     power

Return value:

    STATUS_SUCCESS - The bus voltage was successfully switched.

    STATUS_INVALID_PARAMETER - The voltage profile provided was invalid.

    STATUS_IO_TIMEOUT - The bus voltage did not stabilize in time.

--*/

{
    //
    // SPRD SDHCI-R11: slot power is fixed and managed by board regulators;
    // the vendor glue overrides set_power and never touches SDHCI POWER_CONTROL
    // (the generic voltage-select/poll loop times out and aborts bring-up).
    //
    UNREFERENCED_PARAMETER(SdhcExtension);
    SdPortWait(100);
    DiagWrite(L"VoltageSet", (ULONG)Voltage);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetBusWidth(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ UCHAR Width
    )

/*++

Routine Description:

    Set bus width for host controller.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Width - The data bus width of the slot.

Return value:

    STATUS_SUCCESS - The bus width was properly changed.

--*/

{

    UCHAR HostControl;

    HostControl = SdhcReadRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL);
    HostControl &= ~(SDHC_HC_DATA_WIDTH_4BIT | SDHC_HC_DATA_WIDTH_8BIT);
    switch (Width) {
    case 1:
        break;

    case 4:
        HostControl |= SDHC_HC_DATA_WIDTH_4BIT;
        break;
    case 8:
        HostControl |= SDHC_HC_DATA_WIDTH_8BIT;
        break;

    default:

        NT_ASSERTMSG("SDHC - Provided bus width is invalid", FALSE);

        break;
    }

    SdhcWriteRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL, HostControl);
    return STATUS_SUCCESS;
}

static
VOID
SprdApplyTiming(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ UCHAR Timing
    )
{
    USHORT HostControl2;
    UCHAR HostControl;
    UCHAR UhsBits;
    BOOLEAN HighSpeed;

    if (Timing == SdhcExtension->CurrentTiming) {
        return;
    }

    switch (Timing) {
    case SdhcSprdTimingLegacy:
        UhsBits = SDHC_HC2_SDR12;
        HighSpeed = FALSE;
        SdhcExtension->SpeedMode = SdhcSpeedModeNormal;
        break;
    case SdhcSprdTimingSdHs:
        // SPRD maps SD HS to UHS SDR25 bits (as Linux does).
        UhsBits = SDHC_HC2_SDR25;
        HighSpeed = TRUE;
        SdhcExtension->SpeedMode = SdhcSpeedModeHigh;
        break;
    case SdhcSprdTimingUhsSdr12:
        UhsBits = SDHC_HC2_SDR12;
        HighSpeed = FALSE;
        SdhcExtension->SpeedMode = SdhcSpeedModeNormal;
        break;
    case SdhcSprdTimingUhsSdr25:
        UhsBits = SDHC_HC2_SDR25;
        HighSpeed = TRUE;
        SdhcExtension->SpeedMode = SdhcSpeedModeHigh;
        break;
    case SdhcSprdTimingUhsSdr50:
        UhsBits = SDHC_HC2_SDR50;
        HighSpeed = TRUE;
        SdhcExtension->SpeedMode = SdhcSpeedModeSDR50;
        break;
    case SdhcSprdTimingUhsDdr50:
        UhsBits = SDHC_HC2_DDR50;
        HighSpeed = TRUE;
        SdhcExtension->SpeedMode = SdhcSpeedModeDDR50;
        break;
    case SdhcSprdTimingUhsSdr104:
        UhsBits = SDHC_HC2_SDR104;
        HighSpeed = TRUE;
        SdhcExtension->SpeedMode = SdhcSpeedModeSDR104;
        break;
    default:
        return;
    }

    HostControl2 = SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2);
    HostControl2 &= (USHORT)~SDHC_HC2_UHS_MODES;
    HostControl2 |= UhsBits;
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2, HostControl2);

    HostControl = SdhcReadRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL);
    if (HighSpeed) {
        HostControl |= SDHC_HC_ENABLE_HIGH_SPEED;
    } else {
        HostControl &= (UCHAR)~SDHC_HC_ENABLE_HIGH_SPEED;
    }
    SdhcWriteRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL, HostControl);

    //
    // SPRD: the PHY sampling delay lives in DLL_DLY and is per-timing.
    // Write it whenever the timing changes (Linux sdhci_sprd_set_uhs_signaling).
    //

    SdhcWriteRegisterUlong(SdhcExtension,
                           SDHC_SPRD_DLL_DLY,
                           SdhcExtension->PhyDelay[Timing]);
    SdhcExtension->CurrentTiming = Timing;

    DiagWrite(L"Timing", (ULONG)Timing);
    DiagWrite(L"DllDly", SdhcExtension->PhyDelay[Timing]);
}

NTSTATUS
SdhcSetSpeed(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ SDPORT_BUS_SPEED Speed
    )

/*++

Routine Description:

    Based on the capabilities of card and host, turns on the maximum performing
    speed mode for the host. Caller is expected to know the capabilities of the
    card before setting the speed mode.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Speed - Bus speed to set.

Return value:

    STATUS_SUCCESS - The selected speed mode was successfully set.

    STATUS_INVALID_PARAMETER - The speed mode selected is not valid.

--*/

{

    NTSTATUS Status;
    USHORT UhsMode;

    switch (Speed) {
    case SdBusSpeedNormal:
        Status = SdhcSetHighSpeed(SdhcExtension, FALSE);
        break;

    case SdBusSpeedHigh:
        Status = SdhcSetHighSpeed(SdhcExtension, TRUE);
        break;

    case SdBusSpeedSDR12:
    case SdBusSpeedSDR25:
    case SdBusSpeedSDR50:
    case SdBusSpeedDDR50:
    case SdBusSpeedSDR104:
    case SdBusSpeedHS200:
    case SdBusSpeedHS400:
        UhsMode = SdhcGetHwUhsMode(Speed);
        Status = SdhcSetUhsMode(SdhcExtension, UhsMode);
        break;

    default:

        NT_ASSERTMSG("SDHC - Invalid speed mode selected.", FALSE);

        Status = STATUS_INVALID_PARAMETER;
        break;
    }

    return Status;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetHighSpeed(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Based on the capabilities of card and host, enables or disables high speed.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Enable - TRUE to enable high speed, FALSE to disable.

Return value:

    STATUS_SUCCESS - High speed was successfully enabled.

--*/

{

    SprdApplyTiming(SdhcExtension,
                    Enable ? (UCHAR)SdhcSprdTimingSdHs
                           : (UCHAR)SdhcSprdTimingLegacy);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetUhsMode(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ USHORT Mode
    )

/*++

Routine Description:

    Based on the capabilities of card and host, turns on the maximum performing
    speed mode for the host. Caller is expected to know the capabilities of the
    card before setting the speed mode.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Mode - UHS mode to set.

Return value:

    STATUS_SUCCESS - Mode requested is set on the controller.

    STATUS_INVALID_PARAMETER - The mode selected is not a UHS mode.

--*/

{
    
    UCHAR Timing;

    switch (Mode & SDHC_HC2_UHS_MODES) {
    case SDHC_HC2_SDR12:
        Timing = SdhcSprdTimingUhsSdr12;
        break;
    case SDHC_HC2_SDR25:
        Timing = SdhcSprdTimingUhsSdr25;
        break;
    case SDHC_HC2_SDR50:
        Timing = SdhcSprdTimingUhsSdr50;
        break;
    case SDHC_HC2_DDR50:
        Timing = SdhcSprdTimingUhsDdr50;
        break;
    case SDHC_HC2_SDR104:
        Timing = SdhcSprdTimingUhsSdr104;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    SprdApplyTiming(SdhcExtension, Timing);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcSetSignaling(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Set signaling voltage (1.8V or 3.3V).

Arguments:

    SdhcExtension - Host controller specific driver context.

    Enable - TRUE for 1.8V signaling, FALSE for default 3.3V.

Return value:

    STATUS_SUCCESS - Signaling voltage switch successful.

    STATUS_UNSUCCESSFUL - Signaling voltage switch unsuccessful.

--*/

{

    USHORT HostControl2;
    USHORT Mask;
    USHORT ClockControl;
    ULONG PresentState;
    ULONG Elapsed;
    NTSTATUS Status = STATUS_SUCCESS;

    //
    // Signal Voltage Switch Procedure (SD Host Controller Simplified Spec,
    // section 3.6.1 / Figure 3-10).  After CMD11 the card drives CMD and
    // DAT[3:0] low.  The host must stop SDCLK for >= 5 ms, change the
    // signaling voltage, restart SDCLK and verify that the card releases
    // DAT[3:0] high within ~1 ms.  Skipping the clock stop leaves the card
    // stuck driving the lines low (next CMD3 gets a zero response ->
    // Command End Bit + Command Index error).
    //

    ClockControl = SdhcReadRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL);
    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_CLOCK_CONTROL,
                            (USHORT)(ClockControl & ~SDHC_CC_CLOCK_ENABLE));
    SdPortWait(5000);

    HostControl2 = SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2);
    Mask = SDHC_HC2_1_8V_SIGNALING;
    if (Enable) {
        HostControl2 |= Mask;
    } else {
        HostControl2 &= (USHORT)~Mask;
    }
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2, HostControl2);

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_CLOCK_CONTROL, ClockControl);
    SdPortWait(1000);

    PresentState = SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE);
    if (Enable) {
        for (Elapsed = 0; Elapsed < 10000UL; Elapsed += 100UL) {
            if ((PresentState & SDHC_PS_DAT_3_0) == SDHC_PS_DAT_3_0) {
                break;
            }
            SdPortWait(100);
            PresentState =
                SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE);
        }
        if ((PresentState & SDHC_PS_DAT_3_0) != SDHC_PS_DAT_3_0) {
            Status = STATUS_UNSUCCESSFUL;
        }
    }

    if (NT_SUCCESS(Status)) {
        SprdResetCmdDat(SdhcExtension);
    }

    DiagWrite(L"Signal18", Enable ? 1UL : 0UL);
    DiagWrite(L"SignalPs", PresentState);
    DiagWrite(L"SignalSt", (ULONG)Status);
    DiagWrite(L"Hc2Sig",
              (ULONG)SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2));
    return Status;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
SdhcExecuteTuning(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    Tune the bus sampling point due to variations in voltage,
    temperature, and time.

    Caller guarantees that the bus is in a UHS mode that
    requires tuning.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    STATUS_SUCCESS - Tuning successful.

--*/

{

    UCHAR Values[256];
    UCHAR Timing;
    UCHAR Opcode;
    ULONG DllCfg;
    ULONG DllDly;
    ULONG i;
    int RangeEnd;
    int RangeLength;
    int Count;
    int Middle;

    Timing = SdhcExtension->CurrentTiming;

    //
    // SPRD tuning sweeps the PHY DLL delay (DLL_DLY bits 8..15 = CMD delay,
    // bits 16..23 = POSRD delay) from 0..255 and sends a 64-byte tuning block
    // (CMD19 for SD/SDIO SDR50/SDR104) at each step.
    //

    (VOID)SprdResetHardware(SdhcExtension, SDHC_RESET_CMD | SDHC_RESET_DAT);

    if ((Timing != SdhcSprdTimingUhsSdr50) &&
        (Timing != SdhcSprdTimingUhsSdr104)) {
        DllCfg = SdhcReadRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG);
        DllCfg &= ~(ULONG)SDHC_SPRD_CPST_EN;
        SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_CFG, DllCfg);
    }

    Opcode = 19;    // CMD19: SD/SDIO tuning block (64 bytes, 4-bit)

    DllDly = SdhcExtension->PhyDelay[Timing];
    for (i = 0; i < 256; i++) {
        DllDly &= ~(ULONG)SDHC_SPRD_CMD_DLY_MASK;
        DllDly |= (((ULONG)i << 8) & SDHC_SPRD_CMD_DLY_MASK);
        DllDly &= ~(ULONG)SDHC_SPRD_POSRD_DLY_MASK;
        DllDly |= (((ULONG)i << 16) & SDHC_SPRD_POSRD_DLY_MASK);
        SdhcWriteRegisterUlong(SdhcExtension, SDHC_SPRD_DLL_DLY, DllDly);

        Values[i] = SprdSendTuningCmd(SdhcExtension, Opcode, 64) ? 1 : 0;
    }

    //
    // Pick the middle of the longest successful range.
    // (mirrors sdhci_sprd_get_best_clk_sample)
    //

    RangeEnd = 255;
    RangeLength = 0;
    Count = 0;
    for (i = 0; i <= 255; i++) {
        if (Values[i]) {
            Count += 1;
        } else {
            if (RangeLength < Count) {
                RangeLength = Count;
                RangeEnd = (int)i - 1;
            }
            Count = 0;
        }
    }

    if ((Count == 0) && (RangeLength == 0)) {
        DiagWrite(L"TuneFail", 1UL);
        SdhcWriteRegisterUlong(SdhcExtension,
                               SDHC_SPRD_DLL_DLY,
                               SdhcExtension->PhyDelay[Timing]);
        return STATUS_IO_TIMEOUT;
    }

    if (Count > RangeLength) {
        RangeLength = Count;
        RangeEnd = 255;
    }

    Middle = RangeEnd - (RangeLength - 1) / 2;

    SdhcExtension->PhyDelay[Timing] &=
        ~((ULONG)SDHC_SPRD_CMD_DLY_MASK | (ULONG)SDHC_SPRD_POSRD_DLY_MASK);
    SdhcExtension->PhyDelay[Timing] |=
        (((ULONG)Middle << 8) & SDHC_SPRD_CMD_DLY_MASK) |
        (((ULONG)Middle << 16) & SDHC_SPRD_POSRD_DLY_MASK);

    SdhcWriteRegisterUlong(SdhcExtension,
                           SDHC_SPRD_DLL_DLY,
                           SdhcExtension->PhyDelay[Timing]);

    DiagWrite(L"TuneOk", (ULONG)Middle);
    DiagWrite(L"TuneLen", (ULONG)RangeLength);
    DiagWrite(L"TuneDelay", SdhcExtension->PhyDelay[Timing]);

    return STATUS_SUCCESS;
}

VOID
SdhcSetLed(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Turn the controller activity LED on/off.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Enable - Indicate whether to enable or disable the LED.

Return value:

    None.

--*/

{

    UCHAR HostControl;

    HostControl = SdhcReadRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL);
    if (Enable) {
        HostControl |= SDHC_HC_LED_POWER;

    } else {
        HostControl &= ~SDHC_HC_LED_POWER;
    }

    SdhcWriteRegisterUchar(SdhcExtension, SDHC_HOST_CONTROL, HostControl);
}

NTSTATUS
SdhcSetPresetValue(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Enable or disable setting of preset values. Caller must
    ensure that the controller supports preset value.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Enable - Indicate whether to enable or disable preset values.

Return value:

    None.

--*/

{

    USHORT HostControl2;

    HostControl2 = SdhcReadRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2);

    NT_ASSERT((HostControl2 & SDHC_HC2_ENABLE_PRESET_VALUE) != 0);

    HostControl2 &= ~SDHC_HC2_ENABLE_PRESET_VALUE;
    if (Enable) {
        HostControl2 |= SDHC_HC2_ENABLE_PRESET_VALUE;
    }

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_HOST_CONTROL2, HostControl2);
    return STATUS_SUCCESS;
}

NTSTATUS
SdhcEnableBlockGapInterrupt(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Enable
    )

/*++

Routine Description:

    Enables block gap interrupts for SDIO cards in 4-bit mode.
    Caller has responsibility to make sure this is only called for
    appropriate devices.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Enable - Enable or disable block gap interrupts.

Return value:

    None.

--*/

{

    UCHAR Control;

    Control = SdhcReadRegisterUchar(SdhcExtension, SDHC_BLOCKGAP_CONTROL);
    if (Enable) {
        Control |= SDHC_BGC_INTERRUPT_ENABLE;

    } else {
        Control &= ~SDHC_BGC_INTERRUPT_ENABLE;
    }

    SdhcWriteRegisterUchar(SdhcExtension, SDHC_BLOCKGAP_CONTROL, Control);
    return STATUS_SUCCESS;
}

VOID
SdhcSetBlockGapControl(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ BOOLEAN Continue,
    _In_ BOOLEAN RequestStop
    )

/*++

Routine Description:

    Enable block gap interrupt requests.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Continue - Continue after the next block gap.

    RequestStop - Request the block gap interrupt request.

Return value:

    None.

--*/

{

    UCHAR BlockGapControl;

    BlockGapControl = SdhcReadRegisterUchar(SdhcExtension,
                                            SDHC_BLOCKGAP_CONTROL);

    BlockGapControl &= ~SDHC_BGC_CONTINUE;
    BlockGapControl &= ~SDHC_BGC_STOP_NEXT_GAP;  
    if (Continue) {
        BlockGapControl |= SDHC_BGC_CONTINUE;
    }

    if (RequestStop) {
        BlockGapControl |= SDHC_BGC_STOP_NEXT_GAP;
    }
}

VOID
SdhcEnableInterrupt(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG NormalInterruptMask
    )

/*++

Routine Description:

    Set the host event mask to the new value specified.

Arguments:

    SdhcExtension - Host controller specific driver context.

    NormalInterruptMask - The new normal events to set.

Return value:

    None.

--*/

{

    USHORT InterruptEnable;

    InterruptEnable =
        SdhcReadRegisterUshort(SdhcExtension, SDHC_INTERRUPT_SIGNAL_ENABLE);

    InterruptEnable |= NormalInterruptMask;

    //
    // Enable the interrupt signals from controller to OS.
    //

    if (!SdhcExtension->CrashdumpMode) {
        SdhcWriteRegisterUshort(SdhcExtension,
                                SDHC_INTERRUPT_SIGNAL_ENABLE,
                                InterruptEnable);

        SdhcWriteRegisterUshort(SdhcExtension,
                                SDHC_ERROR_SIGNAL_ENABLE,
                                0xFFFF);
    }

    //
    // Enable the interrupt signals on the controller.
    //

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_INTERRUPT_STATUS_ENABLE,
                            InterruptEnable);

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_ERROR_STATUS_ENABLE,
                            0xFFFF);
}

VOID
SdhcDisableInterrupt(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG NormalInterruptMask
    )

/*++

Routine Description:

    Set the host event mask to the new value specified.

Arguments:

    SdhcExtension - Host controller specific driver context.

    NormalInterruptMask - Normal Interrupts to disable.

Return value:

    None.

--*/

{

    USHORT InterruptDisable;

    InterruptDisable =
        SdhcReadRegisterUshort(SdhcExtension, SDHC_INTERRUPT_SIGNAL_ENABLE);

    InterruptDisable &= ~NormalInterruptMask;

    //
    // Disable the interrupt signals on the controller.
    //
    
    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_INTERRUPT_STATUS_ENABLE,
                            InterruptDisable);

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_ERROR_STATUS_ENABLE,
                            0);

    //
    // Disable the interrupt signals from controller to OS.
    //

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_INTERRUPT_SIGNAL_ENABLE,
                            InterruptDisable);

    SdhcWriteRegisterUshort(SdhcExtension,
                            SDHC_ERROR_SIGNAL_ENABLE,
                            0);
}

__forceinline
USHORT
SdhcGetInterruptStatus(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    Get current pending events from the interrupt status. This function does
    not acknowledge the interrupt. The caller should acknowledge or disable
    the corresponding events.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    The event mask.

--*/

{

    USHORT InterruptStatus;

    InterruptStatus = 
        SdhcReadRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS);

    //
    // 0xFFFF means HC is no longer accessible. This interrupt does not belong
    // to us.
    //

    if (InterruptStatus == 0xFFFF) {
        return 0;
    }

    return InterruptStatus;
}

__forceinline
USHORT
SdhcGetErrorStatus(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    This routine returns the current error status, if any.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    The error interrupt status.

--*/

{

    return SdhcReadRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS);
}

__forceinline
USHORT
SdhcGetAutoCmd12ErrorStatus(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    This routine returns the current Auto CMD12 error status, if any.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    The Auto CMD12 error status.

--*/

{

    return SdhcReadRegisterUshort(SdhcExtension, SDHC_AUTO_CMD12_ERROR_STATUS);
}

USHORT
SdhcGetAdmaErrorStatus(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    This routine returns the current ADMA error status, if any.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    The ADMA error status.

--*/

{

    return SdhcReadRegisterUshort(SdhcExtension, SDHC_ADMA_ERROR_STATUS);
}

VOID
SdhcAcknowledgeInterrupts(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ USHORT Interrupts
    )

/*++

Routine Description:

    Acknowlege the interrupts specified.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Interrupts - event mask to acknowledge (single event only)

Return value:

    None.

--*/

{

    if ((Interrupts & SDHC_IS_ERROR_INTERRUPT) != 0) {

        //
        // The Auto CMD12 error interrupt status bit of some Ricoh controllers
        // can't get cleared by writing to the error status register alone.
        // Write all-ones and all-zeroes to the Auto CMD12 error status register
        // first to work around this issue. This write should have no effect on
        // other types of controllers since the register should be read-only
        // according to the spec.
        //

        SdhcWriteRegisterUshort(SdhcExtension, 
                                SDHC_AUTO_CMD12_ERROR_STATUS,
                                0xFFFF);

        SdhcWriteRegisterUshort(SdhcExtension,
                                SDHC_AUTO_CMD12_ERROR_STATUS,
                                0x0);

        //
        // Clear the error interrupt by writing all-ones.
        //

        SdhcWriteRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS, 0xFFFF);
        Interrupts &= ~SDHC_IS_ERROR_INTERRUPT;
    }

    //
    // Clear other interrupts in the interrupt status register.
    //

    SdhcWriteRegisterUshort(SdhcExtension, SDHC_INTERRUPT_STATUS, Interrupts);
}

BOOLEAN
SdhcIsCardInserted(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    To detect whether there is a card in the socket.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    BOOLEAN value to indicate whether there is a card in the socket.

--*/

{

    ULONG PresentState;

    //
    // SDIO1 (UWE5622) is hard-wired on the board: non-removable.
    //

    if (!SdhcExtension->Removable) {
        return TRUE;
    }

    PresentState = SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE);
    return (BOOLEAN) ((PresentState & SDHC_PS_CARD_INSERTED) != 0);
}

BOOLEAN
SdhcIsWriteProtected(
    _In_ PSDHC_EXTENSION SdhcExtension
    )

/*++

Routine Description:

    To detect whether the card is write protected.

Arguments:

    SdhcExtension - Host controller specific driver context.

Return value:

    BOOLEAN value to indicate whether the card is write protected.

--*/

{

    ULONG PresentState;
    BOOLEAN WriteProtected;

    if (!SdhcExtension->Removable) {
        return FALSE;
    }

    //
    // Write protect is active low.
    //

    PresentState = SdhcReadRegisterUlong(SdhcExtension, SDHC_PRESENT_STATE);
    WriteProtected = (BOOLEAN) ((PresentState & SDHC_PS_WRITE_PROTECT) == 0);
    return WriteProtected;
}

NTSTATUS
SdhcSendCommand(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    This routine takes the SD command package and writes it to the appropriate
    registers on the host controller. It also computes the proper flag
    settings.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - Supplies the descriptor for this SD command

Return value:

    STATUS_SUCCESS - Command successfully sent.

    STATUS_INVALID_PARAMETER - Invalid command response type specified.

--*/

{

    PSDPORT_COMMAND Command;
    USHORT CommandType;
    USHORT CommandReg;
    NTSTATUS Status;
    USHORT TransferMode;

    //
    // Initialize transfer parameters if this command is a data command.
    //

    Command = &Request->Command;
    if ((Command->TransferType != SdTransferTypeNone) &&
        (Command->TransferType != SdTransferTypeUndefined)) {

        Status = SdhcBuildTransfer(SdhcExtension, Request);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    //
    // Set the response parameters based off the given response type.
    //

    SdhcWriteRegisterUlong(SdhcExtension, SDHC_ARGUMENT, Command->Argument);

    CommandReg = Command->Index << 8;
    switch (Command->ResponseType) {
    case SdResponseTypeNone:
        break;

    case SdResponseTypeR1:
    case SdResponseTypeR5:
    case SdResponseTypeR6:
        CommandReg |= SDHC_CMD_RESPONSE_48BIT_NOBUSY | 
                      SDHC_CMD_CRC_CHECK_ENABLE | 
                      SDHC_CMD_INDEX_CHECK_ENABLE;
        break;

    case SdResponseTypeR1B:
    case SdResponseTypeR5B:
        CommandReg |= SDHC_CMD_RESPONSE_48BIT_WBUSY |
                      SDHC_CMD_CRC_CHECK_ENABLE | 
                      SDHC_CMD_INDEX_CHECK_ENABLE;
        break;

    case SdResponseTypeR2:
        CommandReg |= SDHC_CMD_RESPONSE_136BIT | 
                      SDHC_CMD_CRC_CHECK_ENABLE;
        break;

    case SdResponseTypeR3:
    case SdResponseTypeR4:
        CommandReg |= SDHC_CMD_RESPONSE_48BIT_NOBUSY;
        break;
    
    default:

        NT_ASSERTMSG("SDHC - Invalid response type", FALSE);

        return STATUS_INVALID_PARAMETER;
    }

    if (Request->Command.TransferType != SdTransferTypeNone) {
        TransferMode = 0;
        CommandReg |= SDHC_CMD_DATA_PRESENT;

    } else {
        TransferMode = 
            SdhcReadRegisterUshort(SdhcExtension, SDHC_TRANSFER_MODE);

        TransferMode &= ~SDHC_TM_DMA_ENABLE;
        TransferMode &= ~SDHC_TM_AUTO_CMD12_ENABLE;
        TransferMode &= ~SDHC_TM_AUTO_CMD23_ENABLE;
        SdhcWriteRegisterUshort(SdhcExtension,
                                SDHC_TRANSFER_MODE,
                                TransferMode);
    }

    switch (Command->Type) {
    case SdCommandTypeSuspend:
        CommandType = SDHC_CMD_TYPE_SUSPEND;
        break;

    case SdCommandTypeResume:
        CommandType = SDHC_CMD_TYPE_RESUME;
        break;

    case SdCommandTypeAbort:
        CommandType = SDHC_CMD_TYPE_ABORT;
        break;

    default:
        CommandType = 0;
        break;
    }

    //
    // Set the bitmask for the required events that will fire after
    // writing to the command register. Depending on the response
    // type or whether the command involves data transfer, we will need
    // to wait on a number of different events.
    //
    
    Request->RequiredEvents = SDHC_IS_CMD_COMPLETE;
    if ((Command->ResponseType == SdResponseTypeR1B) ||
        (Command->ResponseType == SdResponseTypeR5B)) {

        Request->RequiredEvents |= SDHC_IS_TRANSFER_COMPLETE;
    }

    if (Request->Command.TransferMethod == SdTransferMethodSgDma) {
        Request->RequiredEvents |= SDHC_IS_TRANSFER_COMPLETE;

    } else if (Request->Command.TransferMethod == SdTransferMethodPio) {
        if (Request->Command.TransferDirection == SdTransferDirectionRead) {
            Request->RequiredEvents |= SDHC_IS_BUFFER_READ_READY;

        } else {
            Request->RequiredEvents |= SDHC_IS_BUFFER_WRITE_READY;
        }
    }

    //
    // Issue the actual command.
    //

    CommandReg |= CommandType;
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_COMMAND, CommandReg);

    //
    // We must wait until the request completes.
    //

    return STATUS_PENDING;
}

NTSTATUS
SdhcGetResponse(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_COMMAND Command,
    _Out_ PVOID ResponseBuffer
    )

/*++

Routine Description:

    This routine reads the response of the SD card which is sent over
    the command line, and stores it in the specified buffer

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - Supplies the descriptor for this SD command.

Return value:

    STATUS_SUCCESS - Response successfully returned.

    STATUS_INVALID_PARAMETER - Invalid response length.

--*/

{

    UCHAR Index;
    PUCHAR Response;
    UCHAR ResponseLength;

    ResponseLength = SdhcGetResponseLength(Command);
    if (ResponseLength > 16) {
        return STATUS_INVALID_PARAMETER;
    }

    Response = (PUCHAR) ResponseBuffer;
    for (Index = 0; Index < ResponseLength; Index += 1) {

#pragma prefast(suppress: 22103, "Response length is guaranteed to be <= ResponseLength.")

        Response[Index] = 
            SdhcReadRegisterUchar(SdhcExtension, SDHC_RESPONSE + Index);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
SdhcSetTransferMode(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    This routine sets up the host for a data transfer.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Command - Supplies the descriptor for this SD command.

Return value:

    STATUS_SUCCESS - Transfer mode successfully set.

    STATUS_INVALID_PARAMETER - Invalid command transfer parameters.

--*/

{

    ULONG BlockCount;
    USHORT BlockSize;
    USHORT TransferMode;
    BOOLEAN IsSdioCmd53;
    BOOLEAN MultiBlock;

    NT_ASSERT(Request->Command.TransferMethod != SdTransferMethodUndefined);

    BlockCount = Request->Command.BlockCount;
    BlockSize = Request->Command.BlockSize;

    if ((BlockSize == 0) ||
        (BlockSize > SdhcExtension->Capabilities.MaximumBlockSize)) {

        NT_ASSERTMSG("SDHC - Invalid block size for command", FALSE);
        DiagWrite(L"BadBlockSize", BlockSize);
        return STATUS_INVALID_PARAMETER;
    }

    if ((Request->Command.TransferDirection != SdTransferDirectionRead) &&
        (Request->Command.TransferDirection != SdTransferDirectionWrite)) {

        return STATUS_INVALID_PARAMETER;
    }

    if (BlockCount == 0) {
        BlockCount = 1;
    }

    IsSdioCmd53 = (Request->Command.Index == 53) ? TRUE : FALSE;
    // Match Linux sdhci_set_transfer_mode and the Windows sample: MULTI only
    // when the block count exceeds one. A one-block CMD53 block-mode transfer
    // (SDTT_MULTI_BLOCK_NO_CMD12 with bc=1) is programmed as single-block
    // (BLK_CNT_EN without MULTI).
    MultiBlock = (BlockCount > 1) ? TRUE : FALSE;

    TransferMode = 0;

    //
    // SPRD quirks2 has USE_32BIT_BLK_CNT and no SUPPORT_SINGLE, so
    // BLK_CNT_ENABLE is set for both single and multi block transfers.
    //

    TransferMode |= SDHC_TM_BLKCNT_ENABLE;
    if (MultiBlock) {
        TransferMode |= SDHC_TM_MULTIBLOCK;
    }

    //
    // Do not use Auto CMD12 for SDIO CMD53 (SDIO handles its own abort;
    // Linux excludes SD_IO_RW_EXTENDED from Auto CMD12 as well).
    //

    if (MultiBlock && Request->Command.UseAutoCmd12 && !IsSdioCmd53) {
        TransferMode |= SDHC_TM_AUTO_CMD12_ENABLE;
    }

    if (Request->Command.TransferMethod == SdTransferMethodSgDma) {
        TransferMode |= SDHC_TM_DMA_ENABLE;
        SdhcExtension->DiagSdmaCount += 1;

    } else {

        NT_ASSERT(Request->Command.TransferMethod == SdTransferMethodPio);
        SdhcExtension->DiagPioCount += 1;

    }

    if (Request->Command.TransferDirection == SdTransferDirectionRead) {
        TransferMode |= SDHC_TM_TRANSFER_READ;
    }

    //
    // V4 mode: 32-bit block count lives in SYSADDR (0x00); the 16-bit
    // BLOCK_COUNT (0x06) is read-only on SPRD and writes are dropped.
    // BLOCK_SIZE also carries the SDMA boundary (512 KiB -> 0x7 << 12).
    //

    SdhcWriteRegisterUlong(SdhcExtension, SDHC_SYSADDR, BlockCount);
    SdhcWriteRegisterUshort(
        SdhcExtension,
        SDHC_BLOCK_SIZE,
        (USHORT)(SDHC_SPRD_SDMA_BOUNDARY_BLKSZ | (BlockSize & 0xFFFUL)));
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_BLOCK_COUNT, 0);
    SdhcWriteRegisterUshort(SdhcExtension, SDHC_TRANSFER_MODE, TransferMode);
    return STATUS_SUCCESS;
}

VOID
SdhcReadDataPort(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _Out_writes_all_(Length) PUCHAR Buffer,
    _In_ SIZE_T Length
    )

/*++

Routine Description:

    The data port must be accessed maintaining DWORD alignment. So for example:

        IN DWORD 130
        IN DWORD 130

    is the same as

        IN USHORT 130
        IN USHORT 132
        IN UCHAR  130
        IN UCHAR  131
        IN UCHAR  132
        IN UCHAR  133

Arguments:

    SdhcExtension - Host controller specific driver context.

    Buffer - Data buffer to read.

    Length - Length of the data buffer in bytes.

Return value:

    None.

--*/

{

    PUCHAR Port;

    Port = (PUCHAR) SdhcExtension->BaseAddress + SDHC_DATA_PORT;
    while (Length >= sizeof(ULONG)) {
        SdhcReadRegisterBufferUlong(SdhcExtension,
                                    SDHC_DATA_PORT,
                                    (PULONG) Buffer,
                                    1);

        Buffer += sizeof(ULONG);
        Length -= sizeof(ULONG);
    }

    if (Length >= sizeof(USHORT)) {
        SdhcReadRegisterBufferUshort(SdhcExtension,
                                     SDHC_DATA_PORT,
                                     (PUSHORT) Buffer,
                                     1);

        Buffer += sizeof(USHORT);
        Length -= sizeof(USHORT);
    }

    if (Length >= sizeof(UCHAR)) {
        SdhcReadRegisterBufferUchar(SdhcExtension, 
                                    SDHC_DATA_PORT + sizeof(USHORT),
                                    Buffer,
                                    1);
    }
}

VOID
SdhcWriteDataPort(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_reads_(Length) PUCHAR Buffer,
    _In_ ULONG Length
    )

/*++

Routine Description:

    The data port must be accessed maintaining DWORD alignment. So for example:

        IN DWORD 130
        IN DWORD 130

    is the same as

        IN USHORT 130
        IN USHORT 132
        IN UCHAR  130
        IN UCHAR  131
        IN UCHAR  132
        IN UCHAR  133

Arguments:

    SdhcExtension - Host controller specific driver context.

    Buffer - Data buffer to write.

    Length - Length of the data buffer in bytes.

Return value:

    None.

--*/

{

    while (Length >= sizeof(ULONG)) {
        SdhcWriteRegisterBufferUlong(SdhcExtension,
                                     SDHC_DATA_PORT,
                                     (PULONG) Buffer,
                                     1);

        Buffer += sizeof(ULONG);
        Length -= sizeof(ULONG);
    }

    if (Length >= sizeof(USHORT)) {
        SdhcWriteRegisterBufferUshort(SdhcExtension,
                                      SDHC_DATA_PORT,
                                      (PUSHORT) Buffer,
                                      1);

        Buffer += sizeof(USHORT);
        Length -= sizeof(USHORT);
    }

    if (Length >= sizeof(UCHAR)) {
        SdhcWriteRegisterBufferUchar(SdhcExtension,
                                     SDHC_DATA_PORT + sizeof(USHORT),
                                     Buffer,
                                     1);
    }

    NT_ASSERT((SdhcReadRegisterUshort(SdhcExtension, SDHC_ERROR_STATUS) & 
              SDHC_ES_BAD_DATA_SPACE_ACCESS) == 0);
}

NTSTATUS
SdhcBuildTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Prepare the transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Command - The command for which we're building the transfer request.

Return value:

    NTSTATUS

--*/

{

    NTSTATUS Status;

    NT_ASSERT(Request->Command.TransferType != SdTransferTypeNone);

    NT_ASSERT(Request->Command.TransferMethod != SdTransferMethodUndefined);

    switch (Request->Command.TransferMethod) {
    case SdTransferMethodPio:
        Status = SdhcBuildPioTransfer(SdhcExtension, Request);
        break;

    case SdTransferMethodSgDma:
        Status = SdhcBuildAdmaTransfer(SdhcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    return Status;
}

NTSTATUS
SdhcStartTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Execute the transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - The command for which we're building the transfer request.

Return value:

    NTSTATUS

--*/

{

    NTSTATUS Status;

    NT_ASSERT(Request->Command.TransferType != SdTransferTypeNone);

    switch (Request->Command.TransferMethod) {
    case SdTransferMethodPio:
        Status = SdhcStartPioTransfer(SdhcExtension, Request);
        break;

    case SdTransferMethodSgDma:
        Status = SdhcStartAdmaTransfer(SdhcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    return Status;
}

NTSTATUS
SdhcBuildPioTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Prepare the PIO transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - The command for which we're building the transfer.

Return value:

    NTSTATUS

--*/

{

    return SdhcSetTransferMode(SdhcExtension, Request);
}


NTSTATUS
SdhcBuildAdmaTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Prepare the ADMA2 transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - The command for which we're building the transfer.

Return value:

    NTSTATUS

--*/

{
    NTSTATUS Status;
    ULONG BlockCount;
    ULONG TransferLength;
    PSCATTER_GATHER_LIST SgList;
    ULONG SgTotal;
    ULONG SgIndex;
    BOOLEAN IsWrite;

    Status = SdhcSetTransferMode(SdhcExtension, Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    //
    // SPRD SDHCI-R11 runs in SDMA mode (single contiguous system address),
    // not ADMA2.  The port-provided DmaVirtualAddress/DmaPhysicalAddress is
    // the ADMA descriptor-table buffer, not a data bounce buffer, so move all
    // payload through our own contiguous bounce buffer (64-bit capable).
    //

    BlockCount = Request->Command.BlockCount;
    if (BlockCount == 0) {
        BlockCount = 1;
    }

    TransferLength = BlockCount * (ULONG)Request->Command.BlockSize;
    IsWrite = (Request->Command.TransferDirection == SdTransferDirectionWrite) ?
              TRUE : FALSE;

    if ((SdhcExtension->SdmaBounce == NULL) ||
        (Request->Command.DataBuffer == NULL) ||
        (TransferLength == 0) ||
        (TransferLength > SdhcExtension->SdmaBounceSize) ||
        (TransferLength > SDHC_SDMA_BOUNCE_SIZE)) {

        SdhcExtension->DiagErrorCount += 1;
        SdhcExtension->DiagSdmaBounceFail += 1;
        DiagEvent(SdhcExtension, 9,
                  TransferLength,
                  BlockCount,
                  (ULONG)Request->Command.BlockSize,
                  Request->Command.Length,
                  (ULONG)(ULONG_PTR)Request->Command.DataBuffer,
                  SdhcExtension->SdmaBounceSize,
                  ((ULONG)Request->Command.TransferDirection << 8) |
                      (ULONG)Request->Command.Index);
        return STATUS_INVALID_PARAMETER;
    }

    //
    // Sanity check the port-provided SG list. It must describe at least the
    // transfer length; SDMA uses the contiguous bounce buffer regardless.
    //

    SgList = Request->Command.ScatterGatherList;
    if (SgList != NULL) {
        SgTotal = 0;
        for (SgIndex = 0; SgIndex < SgList->NumberOfElements; SgIndex += 1) {
            SgTotal += SgList->Elements[SgIndex].Length;
        }
        if ((SgList->NumberOfElements != 1) || (SgTotal < TransferLength)) {
            DiagEvent(SdhcExtension, 10,
                      SgList->NumberOfElements, SgTotal, TransferLength,
                      0, 0, 0, 0);
        }
    }

    if (IsWrite) {
        RtlCopyMemory(SdhcExtension->SdmaBounce,
                      Request->Command.DataBuffer,
                      TransferLength);
        KeMemoryBarrier();
    } else {
        //
        // Diagnostic: poison the bounce buffer before a read so a transfer
        // that completes without the card writing anything shows up as 0xA5
        // in the caller's buffer.
        //
        RtlFillMemory(SdhcExtension->SdmaBounce, TransferLength, 0xA5);
        KeMemoryBarrier();
    }

    //
    // V4 mode: the SDMA address lives in the ADMA system address registers
    // (0x58 low / 0x5C high).
    //

    SdhcWriteRegisterUlong(SdhcExtension,
                           SDHC_ADMA_SYSADDR_LOW,
                           SdhcExtension->SdmaBouncePhys.LowPart);

    if (SdhcExtension->Capabilities.Supported.Address64Bit) {
        SdhcWriteRegisterUlong(SdhcExtension,
                               SDHC_ADMA_SYSADDR_HIGH,
                               SdhcExtension->SdmaBouncePhys.HighPart);
    } else {
        NT_ASSERT(SdhcExtension->SdmaBouncePhys.HighPart == 0);
    }

    DiagEvent(SdhcExtension, 11,
              TransferLength,
              BlockCount,
              (ULONG)Request->Command.BlockSize,
              Request->Command.Length,
              (ULONG)(ULONG_PTR)Request->Command.DataBuffer,
              SdhcExtension->SdmaBouncePhys.LowPart,
              ((ULONG)Request->Command.TransferDirection << 8) |
                  (ULONG)Request->Command.Index |
                  (IsWrite ? 0x80000000UL : 0UL));

    return STATUS_SUCCESS;
}

NTSTATUS
SdhcStartPioTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Execute the PIO transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - The command for which we're building the transfer.

Return value:

    NTSTATUS

--*/

{

    NT_ASSERT((Request->Command.TransferDirection == SdTransferDirectionRead) ||
              (Request->Command.TransferDirection == SdTransferDirectionWrite));

    if (Request->Command.TransferDirection == SdTransferDirectionRead) {
        SdhcReadDataPort(SdhcExtension,
                         Request->Command.DataBuffer,
                         Request->Command.BlockSize);

    } else {
        SdhcWriteDataPort(SdhcExtension,
                          Request->Command.DataBuffer,
                          Request->Command.BlockSize);
    }

    Request->Command.BlockCount -= 1;
    if (Request->Command.BlockCount >= 1) {
        Request->Command.DataBuffer += Request->Command.BlockSize;
        if (Request->Command.TransferDirection == SdTransferDirectionRead) {
            Request->RequiredEvents |= SDHC_IS_BUFFER_READ_READY;

        } else {
            Request->RequiredEvents |= SDHC_IS_BUFFER_WRITE_READY;
        }

        Request->Status = STATUS_MORE_PROCESSING_REQUIRED;

    } else {

        NT_ASSERT(Request->Command.BlockCount == 0);

        Request->RequiredEvents |= SDHC_IS_TRANSFER_COMPLETE;
        Request->Status = STATUS_SUCCESS;
    }

    return STATUS_PENDING;
}

NTSTATUS
SdhcStartAdmaTransfer(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ PSDPORT_REQUEST Request
    )

/*++

Routine Description:

    Execute the ADMA2 transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    Request - The command for which we're building the transfer.

Return value:

    NTSTATUS

--*/

{

    UNREFERENCED_PARAMETER(SdhcExtension);

    Request->Status = STATUS_SUCCESS;
    SdPortCompleteRequest(Request, Request->Status);
    return STATUS_SUCCESS;
}

USHORT
SdhcCalcClockFrequency(
    _In_ PSDHC_EXTENSION SdhcExtension,
    _In_ ULONG TargetFrequency,
    _Out_opt_ PULONG ActualFrequency
    )

/*++

Routine Description:

    Execute the ADMA2 transfer request.

Arguments:

    SdhcExtension - Host controller specific driver context.

    TargetFrequency - The frequency in kHz to which we want to set the bus.

    ActualFrequency - The actual frequency to which the bus is set.

Return value:

    ClockControl - The value of the Clock Control register to be written.

--*/

{
    ULONG BaseFrequency;
    ULONG Divisor;
    USHORT ClockControl;

    BaseFrequency = SdhcExtension->Capabilities.BaseClockFrequencyKhz;
    Divisor = 0;
    ClockControl = 0;

    if (TargetFrequency != 0) {
        //
        // SPRD SDHCI-R11 divider: div = calc_div(409.6 MHz, freq), packed
        // as ((div & 0x300) >> 2) | ((div & 0xFF) << 8).
        //

        Divisor = SprdCalcDiv(BaseFrequency, TargetFrequency);
        ClockControl = (USHORT)(((Divisor & 0x300UL) >> 2) |
                                ((Divisor & 0xFFUL) << 8));
    }

    if (ActualFrequency != NULL) {
        if (TargetFrequency == 0) {
            *ActualFrequency = 0;
        } else if (Divisor == 0) {
            *ActualFrequency = BaseFrequency / 2;
        } else {
            *ActualFrequency = BaseFrequency / (2 * Divisor);
        }
    }

    return ClockControl;
}

NTSTATUS
SdhcCreateAdmaDescriptorTable(
    _In_ PSDPORT_REQUEST Request,
    _In_ BOOLEAN Use64BitDescriptor,
    _Out_ PULONG TotalTransferLength
    )

/*++

Routine Description:

    This routine creates a ADMA descriptor table based on scattor gatther list
    given by Sglist.

Arguments:

    Socket - Supplies the pointer to the socket

    Request - Data transfer request for which to build the descriptor table.

    TotalTransferLength - Supplies the pointer to return the total transfer 
                          length of the descriptor table

Return value:

    Whether the table was successfully created.

--*/

{

    PUCHAR Buffer;
    PSDHC_ADMA2_DESCRIPTOR_TABLE_ENTRY Descriptor;
    ULONG NumberOfElements;
    PHYSICAL_ADDRESS NextAddress;
    ULONG NextLength;
    ULONG RemainingLength;
    PSCATTER_GATHER_ELEMENT SglistElement;
    
    Buffer = Request->Command.DmaVirtualAddress;
    Descriptor = NULL;
    NumberOfElements = Request->Command.ScatterGatherList->NumberOfElements;
    SglistElement = &Request->Command.ScatterGatherList->Elements[0];
    *TotalTransferLength = 0;

    NT_ASSERT(NumberOfElements > 0);

    //
    // Iterate through each element in the SG list and convert it into the
    // descriptor table required by the controller.
    //

    while (NumberOfElements > 0) {
        RemainingLength = SglistElement->Length;
        NextAddress.QuadPart = SglistElement->Address.QuadPart;

        NT_ASSERT(RemainingLength > 0);

        while (RemainingLength > 0) {
            Descriptor = (PSDHC_ADMA2_DESCRIPTOR_TABLE_ENTRY) Buffer;
            Buffer += sizeof(SDHC_ADMA2_DESCRIPTOR_TABLE_ENTRY);

            NT_ASSERT((ULONG_PTR) Buffer <
                      (ULONG_PTR) Request->Command.DmaVirtualAddress + 
                                  Request->Command.Length);

            NextLength = MIN(SDHC_ADMA2_MAX_LENGTH_PER_ENTRY, RemainingLength);
            RemainingLength -= NextLength;

            //
            // Set the entry attributes and length.
            //

            Descriptor->AsUlong = 0;
            Descriptor->Action = SDHC_ADMA2_ACTION_TRAN;
            Descriptor->Attribute = SDHC_ADMA2_ATTRIBUTE_VALID;
            Descriptor->Length = NextLength;
            *TotalTransferLength += NextLength;

            //
            // Set the address field.
            //

            if (Use64BitDescriptor) {
                *((PULONGLONG) Buffer) = NextAddress.QuadPart;
                Buffer += sizeof(LONGLONG);

            } else {

                //
                // The HighPart should not be a non-zero value, since in the
                // DMA adapter object, we declared that this device only
                // supports 32-bit addressing.
                //

                NT_ASSERT(NextAddress.HighPart == 0);

                *((PULONG) Buffer) = NextAddress.LowPart;
                Buffer += sizeof(ULONG);
            }

            NextAddress.QuadPart += NextLength;
        }

        SglistElement += 1;
        NumberOfElements -= 1;

        //
        // Set the END bit if we're at the last element.
        //

        if (NumberOfElements == 0) {
            Descriptor->Attribute |= SDHC_ADMA2_ATTRIBUTE_END;
        }
    }

    return STATUS_SUCCESS;
}

VOID
SdhcInitializePciConfigSpace(
    _In_ PSD_MINIPORT Miniport
    )

/*++

Routine Description:

    This routine updates the PCI configuration space.

Arguments:

    Argument - Pointer to the functional device object extension for the SD host controller

Return value:

    None.

--*/

{








    if (Miniport->ConfigurationInfo.BusType != SdBusTypePci) {
        return;
    }

    //
    // Some PCI based controllers require access to PCI configuration
    // space to enable certain features. In order to do this, sdport
    // provides two APIs, SdPortGetPciConfigSpace and 
    // SdPortSetPciConfigSpace to access various PCI configuration 
    // registers. For example, to access offset 0xA0 and unset bit
    // 31 (hypothetically to turn on or off a feature):
    //  
    // ULONG PciConfig;
    //
    // PciConfig = 0;
    // SdPortGetPciConfigSpace(Miniport,
    //                         0xA0,
    //                         (PUCHAR)&PciConfig,
    //                         sizeof(PciConfig));
    //
    // PciConfig &= ~(1 << 31);
    // SdPortSetPciConfigSpace(Miniport,
    //                         0xA0,
    //                         (PUCHAR)&PciConfig,
    //                         sizeof(PciConfig));
    //
    























































































































}

