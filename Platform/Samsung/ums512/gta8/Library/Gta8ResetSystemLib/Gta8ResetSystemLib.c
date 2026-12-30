/** @file
  ResetSystemLib for Samsung Galaxy Tab A8 (gta8 / UMS512 + SC2730).

  Linux on this board does not rely on PSCI SYSTEM_RESET: reboot and
  power off go through the SC2730 PMIC soft-reset/power-off registers
  accessed over the AP ADI controller.  Windows on ARM64 (Hal.dll /
  ntoskrnl) issues PSCI SYSTEM_RESET (SMC 0x84000009) first; when LK
  returns without resetting, Windows' HAL falls back to the UEFI
  ResetSystem runtime service.  Implement the PMIC sequence here so
  both the SimpleInit reboot action and Windows reboot/shutdown reset
  the board reliably.

  Runtime access to the ADI window:
    - PlatformMemoryMapLib describes ADI (0x32100000..0x32200000) as
      EFI_RESOURCE_MEMORY_MAPPED_IO, which DXE puts in the GCD as
      EfiGcdMemoryTypeMemoryMappedIo.
    - The constructor marks that GCD range with EFI_MEMORY_UC |
      EFI_MEMORY_RUNTIME, so GetMemoryMap() reports it as
      EfiMemoryMappedIO with EFI_MEMORY_RUNTIME.  Windows then maps the
      window as device memory and passes a virtual address for it to
      SetVirtualAddressMap().
    - The virtual-address-change notification converts the two MMIO
      base addresses with ConvertPointer(), and all accesses go through
      those converted globals.

  Diagnostic marker: before touching the reset registers the library
  stores a small tag in the RTC auxiliary alarm day register (always-on
  RTC domain).  SimpleInit reads and clears that register on the next
  boot and writes it into S:\wdtlog.txt, so we can tell whether Windows
  reached the UEFI ResetSystem handler.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/DebugLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>

#define GTA8_ADI_BASE            0x32100000U
#define GTA8_ADI_SIZE            0x00100000U
#define GTA8_ADI_SLAVE_BASE      0x32120000U
#define GTA8_ADI_RD_CMD          0x28U
#define GTA8_ADI_RD_DATA         0x2cU
#define GTA8_ADI_RD_BUSY         BIT31
#define GTA8_ADI_FIFO_STS        0x30U
#define GTA8_ADI_FIFO_FULL       BIT11
#define GTA8_ADI_FIFO_EMPTY      BIT10

#define SC2730_PWR_PD_HW         0x1820U
#define SC2730_SOFT_RST_HW       0x1824U
#define SC2730_SLP_CTRL          0x1a48U
#define SC2730_RST_STATUS        0x1bacU
#define SC2730_SWRST_CTRL0       0x1bf8U
#define SC2730_RTC_DAY_AUXALM    0x26cU

#define SC2730_LDO_XTL_EN        BIT2
#define SC27XX_PWR_OFF_EN        BIT0
#define SC27XX_SOFT_RST_EN       BIT4
#define SC27XX_RESET             BIT0
#define SC27XX_HWRST_STATUS_MASK 0x00f0U
#define SC27XX_HWRST_STATUS_NORMAL 0x0040U

#define GTA8_MARKER_COLD         0x434fU  /* "CO" */
#define GTA8_MARKER_WARM         0x5741U  /* "WA" */
#define GTA8_MARKER_SHUTDOWN     0x5344U  /* "SD" */
#define GTA8_MARKER_PLATFORM     0x5046U  /* "PF" */

/*
 * MMIO base addresses as seen by the firmware.  Before SetVirtualAddressMap
 * these are the flat physical addresses; the notification below converts
 * them to the virtual addresses assigned by the OS.
 */
STATIC UINTN mAdiBase      = GTA8_ADI_BASE;
STATIC UINTN mAdiSlaveBase = GTA8_ADI_SLAVE_BASE;
STATIC EFI_EVENT mVirtualAddressChangeEvent = NULL;

/*
 * Runtime-safe small delay: no boot services (gBS->Stall is gone once
 * Windows is running) and no timer interrupts required.
 */
STATIC
VOID
AdiDelay (
  VOID
  )
{
  volatile UINTN  Index;

  for (Index = 0; Index < 2000; Index++) {
    MemoryFence ();
  }
}

STATIC
UINT16
AdiRead16 (
  IN UINT32  Reg
  )
{
  UINT32  Data;
  UINTN   Count;

  MmioWrite32 ((UINTN)mAdiBase + GTA8_ADI_RD_CMD, (UINT32)mAdiSlaveBase + Reg);
  MemoryFence ();
  for (Count = 0; Count < 2000; Count++) {
    Data = MmioRead32 ((UINTN)mAdiBase + GTA8_ADI_RD_DATA);
    if ((Data & GTA8_ADI_RD_BUSY) == 0U) {
      return (UINT16)Data;
    }
    AdiDelay ();
  }
  return 0xffffU;
}

STATIC
VOID
AdiWrite16 (
  IN UINT32  Reg,
  IN UINT16  Value
  )
{
  UINTN  Count;

  /* Wait for the ADI write FIFO to drain (matches sprd-adi.c). */
  for (Count = 0; Count < 100000; Count++) {
    if ((MmioRead32 ((UINTN)mAdiBase + GTA8_ADI_FIFO_STS) &
         GTA8_ADI_FIFO_EMPTY) != 0U) {
      break;
    }

    AdiDelay ();
  }

  /* Wait until the FIFO is not full, then push the slave write. */
  for (Count = 0; Count < 100000; Count++) {
    if ((MmioRead32 ((UINTN)mAdiBase + GTA8_ADI_FIFO_STS) &
         GTA8_ADI_FIFO_FULL) == 0U) {
      break;
    }

    AdiDelay ();
  }

  MmioWrite32 (mAdiSlaveBase + Reg, Value);
  MemoryFence ();
  AdiDelay ();

  /* Wait for the write to leave the FIFO and reach the PMIC. */
  for (Count = 0; Count < 100000; Count++) {
    if ((MmioRead32 ((UINTN)mAdiBase + GTA8_ADI_FIFO_STS) &
         GTA8_ADI_FIFO_EMPTY) != 0U) {
      break;
    }

    AdiDelay ();
  }
}

/*
 * Persist a 16-bit tag in the always-on RTC domain before we touch the reset
 * registers.  SimpleInit clears it on the next boot after logging it.
 */
STATIC
VOID
PmicSetMarker (
  IN UINT16  Marker
  )
{
  /* SPRD_RTC_DAY_AUXALM register (always-on VDDRTC domain). */
  AdiWrite16 (SC2730_RTC_DAY_AUXALM, Marker);
}

STATIC
VOID
PmicSoftReset (
  IN UINT16  Marker
  )
{
  UINT16  Value;

  PmicSetMarker (Marker);

  /* Set the hardware reset status to "normal reboot" (0x40). */
  Value = AdiRead16 (SC2730_RST_STATUS);
  AdiWrite16 (
    SC2730_RST_STATUS,
    (UINT16)((Value & (UINT16)~SC27XX_HWRST_STATUS_MASK) |
             SC27XX_HWRST_STATUS_NORMAL)
    );

  /* Enable PMIC soft reset. */
  Value = AdiRead16 (SC2730_SWRST_CTRL0);
  AdiWrite16 (SC2730_SWRST_CTRL0, (UINT16)(Value | SC27XX_SOFT_RST_EN));

  /* Trigger the reset.  The PMIC should reset the SoC shortly after. */
  AdiWrite16 (SC2730_SOFT_RST_HW, SC27XX_RESET);

  for ( ; ; ) {
    AdiDelay ();
  }
}

STATIC
VOID
PmicPowerOff (
  VOID
  )
{
  PmicSetMarker (GTA8_MARKER_SHUTDOWN);

  /* Match Linux sc27xx_poweroff_do_poweroff(). */
  AdiWrite16 (SC2730_SLP_CTRL, SC2730_LDO_XTL_EN);
  AdiWrite16 (SC2730_PWR_PD_HW, SC27XX_PWR_OFF_EN);

  for ( ; ; ) {
    AdiDelay ();
  }
}

STATIC
VOID
EFIAPI
Gta8VirtualAddressChangeNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EfiConvertPointer (0, (VOID **)&mAdiBase);
  EfiConvertPointer (0, (VOID **)&mAdiSlaveBase);
}

EFI_STATUS
EFIAPI
Gta8ResetSystemLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;

  if (gDS != NULL) {
    Status = gDS->GetMemorySpaceDescriptor (GTA8_ADI_BASE, &Desc);
    if (!EFI_ERROR (Status) &&
        (Desc.GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo)) {
      Status = gDS->SetMemorySpaceAttributes (
                       GTA8_ADI_BASE,
                       GTA8_ADI_SIZE,
                       (Desc.Attributes &
                        ~(EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT |
                          EFI_MEMORY_WB | EFI_MEMORY_UCE)) |
                       EFI_MEMORY_UC | EFI_MEMORY_RUNTIME
                       );
      DEBUG ((DEBUG_INFO, "Gta8Reset: ADI runtime MMIO attrs %r\n", Status));
    } else {
      DEBUG ((DEBUG_WARN, "Gta8Reset: ADI descriptor %r type %d\n", Status, Desc.GcdMemoryType));
    }
  }

  if (gBS != NULL) {
    Status = gBS->CreateEventEx (
                    EVT_NOTIFY_SIGNAL,
                    TPL_NOTIFY,
                    Gta8VirtualAddressChangeNotify,
                    NULL,
                    &gEfiEventVirtualAddressChangeGuid,
                    &mVirtualAddressChangeEvent
                    );
    DEBUG ((DEBUG_INFO, "Gta8Reset: CreateEventEx %r\n", Status));
  }

  return EFI_SUCCESS;
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  PmicSoftReset (GTA8_MARKER_COLD);
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  PmicSoftReset (GTA8_MARKER_WARM);
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  PmicPowerOff ();
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  (VOID)DataSize;
  (VOID)ResetData;
  PmicSoftReset (GTA8_MARKER_PLATFORM);
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  (VOID)ResetStatus;

  switch (ResetType) {
    case EfiResetWarm:
      ResetWarm ();
      break;

    case EfiResetCold:
      ResetCold ();
      break;

    case EfiResetShutdown:
      ResetShutdown ();
      return;

    case EfiResetPlatformSpecific:
      ResetPlatformSpecific (DataSize, ResetData);
      return;

    default:
      return;
  }
}
