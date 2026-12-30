/** @file
  SprdHimaxTouchDxe.c

  Himax HX83102E SPI zero-flash touchscreen driver for the Samsung Galaxy
  Tab A8 10.5 (2021) gta8 / SM-X200.

  Hardware (mainline ums512-samsung-gta8 device tree):
    - SPI controller : sprd,sc9860-spi at 0x70A00000 (spi2), CS0
    - SPI mode       : mode 3 (CPOL=1, CPHA=1), 8 bit, requested 9.6 MHz
    - Touch reset    : AP GPIO145, active low
    - Touch IRQ      : AP EIC async 0 (not used; event stack is polled)
    - Panel touch FW : hx83102e_xy_inx_firmware.bin (embedded as a RAW
                       section in the firmware volume)

  The controller is driven in 4-wire PIO mode (TX + RX FIFO, 32 byte
  chunks).  The touch IC has no flash of its own: its SRAM firmware is
  downloaded on every boot and resumed from SRAM.

  An EFI_ABSOLUTE_POINTER_PROTOCOL instance is installed once the firmware
  is running (SimpleInit consumes it directly).  Diagnostics are written
  to himax_touch.log on the Windows ESP as soon as the ESP is mounted.

  Ported from the mainline Linux driver drivers/input/touchscreen/
  himax_hx83102e_spi.c and drivers/spi/spi-sprd.c (GPL-2.0-only).

  Copyright (c) 2026, Project Silicium contributors. All rights reserved.<BR>

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Pi/PiFirmwareFile.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SprdGpioProtocol.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#define HIMAX_BUILD_ID              "HX83102E-UEFI-r1-20261230"

#define HIMAX_FW_FILE_GUID \
  { 0x6E2A2F0B, 0x5D0E, 0x4E4C, { 0x9B, 0x6B, 0x2F, 0x0A, 0x6B, 0x4D, 0x9E, 0x11 } }

/* ------------------------------------------------------------------ */
/* Platform resources                                                  */
/* ------------------------------------------------------------------ */

#define HIMAX_SPI2_BASE             0x70A00000U
#define HIMAX_AP_APB_BASE           0x71000000U
#define HIMAX_AP_APB_GATE_SET       0x1000U
#define HIMAX_SPI2_GATE_BIT         BIT7
#define HIMAX_AP_CLK_EXT_BASE       0x20200000U
#define HIMAX_AP_SPI2_CLK_REG       0x50U
#define HIMAX_AP_CLK_MUX_MASK       0x00000003U
#define HIMAX_AP_CLK_DIV_MASK       0x00000700U
#define HIMAX_AP_CLK_DIV_SHIFT      8U
#define HIMAX_RESET_GPIO            145U

#define HIMAX_PANEL_MAX_X           1200U
#define HIMAX_PANEL_MAX_Y           1920U
#define HIMAX_TOUCH_MAX_X           (HIMAX_PANEL_MAX_X - 1U)
#define HIMAX_TOUCH_MAX_Y           (HIMAX_PANEL_MAX_Y - 1U)

/* ------------------------------------------------------------------ */
/* SPRD SPI controller registers (sc9860-spi)                          */
/* ------------------------------------------------------------------ */

#define SPRD_SPI_TXD                0x00U
#define SPRD_SPI_CLKD               0x04U
#define SPRD_SPI_CTL0               0x08U
#define SPRD_SPI_CTL1               0x0CU
#define SPRD_SPI_CTL2               0x10U
#define SPRD_SPI_CTL3               0x14U
#define SPRD_SPI_CTL4               0x18U
#define SPRD_SPI_CTL5               0x1CU
#define SPRD_SPI_INT_EN             0x20U
#define SPRD_SPI_INT_CLR            0x24U
#define SPRD_SPI_INT_RAW_STS        0x28U
#define SPRD_SPI_INT_MASK_STS       0x2CU
#define SPRD_SPI_STS1               0x30U
#define SPRD_SPI_STS2               0x34U
#define SPRD_SPI_DSP_WAIT           0x38U
#define SPRD_SPI_STS3               0x3CU
#define SPRD_SPI_CTL6               0x40U
#define SPRD_SPI_STS4               0x44U
#define SPRD_SPI_FIFO_RST           0x48U
#define SPRD_SPI_CTL7               0x4CU
#define SPRD_SPI_STS5               0x50U
#define SPRD_SPI_CTL8               0x54U
#define SPRD_SPI_CTL9               0x58U
#define SPRD_SPI_CTL10              0x5CU
#define SPRD_SPI_CTL11              0x60U
#define SPRD_SPI_CTL12              0x64U
#define SPRD_SPI_STS6               0x68U
#define SPRD_SPI_STS7               0x6CU
#define SPRD_SPI_STS8               0x70U
#define SPRD_SPI_STS9               0x74U

#define SPRD_SPI_SCK_REV            BIT13
#define SPRD_SPI_NG_TX              BIT1
#define SPRD_SPI_NG_RX              BIT0
#define SPRD_SPI_CHNL_LEN_MASK      (0x1FU << 2)
#define SPRD_SPI_CHNL_LEN           2U
#define SPRD_SPI_CSN_MASK           (0xFU << 8)
#define SPRD_SPI_CS0_VALID          BIT8

#define SPRD_SPI_RX_MODE            BIT12
#define SPRD_SPI_TX_MODE            BIT13
#define SPRD_SPI_RTX_MD_MASK        (BIT12 | BIT13)

#define SPRD_SPI_RX_END_IRQ         BIT9
#define SPRD_SPI_TX_END_IRQ         BIT8
#define SPRD_SPI_TX_END_CLR         BIT8
#define SPRD_SPI_RX_END_CLR         BIT9
#define SPRD_SPI_ALL_INT_CLR        0x33FU

#define SPRD_SPI_FIFO_RX_EMPTY      2U
#define SPRD_SPI_FIFO_RX_FULL       8U
#define SPRD_SPI_RXF_THLD_OFFSET    8U
#define SPRD_SPI_FIFO_TX_EMPTY      2U
#define SPRD_SPI_FIFO_TX_FULL       8U
#define SPRD_SPI_TXF_THLD_OFFSET    8U

#define SPRD_SPI_MODE_MASK          (0x7U << 3)
#define SPRD_SPI_DATA_LINE2_EN      BIT15
#define SPRD_SPI_ITVL_NUM           0x09U
#define SPRD_SPI_FIFO_SIZE          32U
#define SPRD_SPI_MAX_SPEED_HZ       9600000U
#define SPRD_SPI_SOURCE_HZ          (26000000U / 2U)

/* ------------------------------------------------------------------ */
/* Himax HX83102E protocol                                             */
/* ------------------------------------------------------------------ */

#define HX_MAX_POINTS               10U
#define HX_MAX_WRITE_SZ             4096U
#define HX_MAX_READ_SZ              256U
#define HX_BUS_RETRY_TIMES          3U
#define HX_REG_RETRY_TIMES          10U
#define HX_DSRAM_MAX_SZ             32768U
#define HX_FW_MAX_PARTITIONS        16U

#define HX_SPI_CMD_WRITE            0xF2U
#define HX_SPI_CMD_READ             0xF3U

#define HX_AHB_ADDR_BYTE_0          0x00U
#define HX_AHB_ADDR_RDATA_BYTE_0    0x08U
#define HX_AHB_ADDR_ACCESS_DIR      0x0CU
#define HX_AHB_ADDR_INCR4           0x0DU
#define HX_AHB_ADDR_CONTI           0x13U
#define HX_AHB_ADDR_EVENT_STACK     0x30U
#define HX_AHB_ADDR_PSW_LB          0x31U
#define HX_AHB_ADDR_PSW_UB          0x32U

#define HX_AHB_CMD_ACCESS_DIR_READ  0x00U
#define HX_AHB_CMD_INCR4_OFF        0x10U
#define HX_AHB_CMD_INCR4_ON         0x11U
#define HX_AHB_CMD_CONTI            0x31U
#define HX_AHB_CMD_PSW_LB           0x27U
#define HX_AHB_CMD_PSW_UB           0x95U

#define HX_REG_SYSTEM_RESET         0x90000018U
#define HX_REG_RELOAD_TO_ACTIVE     0x90000048U
#define HX_REG_CTRL_FW_ISR          0x9000005CU
#define HX_REG_CS_CENTRAL_STATE     0x900000A8U
#define HX_REG_ICID                 0x900000D0U

#define HX_REG_TCON_ON_RST          0x80020020U
#define HX_REG_RELOAD_STATUS        0x80050000U
#define HX_REG_RELOAD_CRC32         0x80050018U
#define HX_REG_RELOAD_ADDR_FROM     0x80050020U
#define HX_REG_RELOAD_CMD_BEAT      0x80050028U

#define HX_REG_FW_VENDOR            0x10007000U
#define HX_REG_FW_VER               0x10007004U
#define HX_REG_FW_CFG               0x10007084U
#define HX_REG_SET_FRAME            0x10007294U
#define HX_REG_2ND_FLASH_RELOAD     0x100072C0U
#define HX_REG_RAW_OUT_SEL          0x100072ECU
#define HX_REG_FLASH_RELOAD         0x10007F00U
#define HX_REG_SORTING_MODE         0x10007F04U
#define HX_REG_HAND_BLADE           0x10007F28U

#define HX_VAL_SYSTEM_RESET         0x00000055U
#define HX_VAL_FW_STOP              0x000000A5U
#define HX_VAL_DIS_FLASH_RELOAD     0x00009AA9U
#define HX_VAL_RELOAD_DONE          0x000072C0U
#define HX_VAL_HAND_BLADE_EN        0xA55AA55AU
#define HX_VAL_RELOAD_ACTIVE        0x000000ECU

#define HX_BIN_DESC_PAGE_SZ         1024U
#define HX_BIN_DESC_ENTRY_SZ        16U
#define HX_BIN_DESC_TP_CONFIG_TABLE 0x00000A00U
#define HX_FW_DEFAULT_TABLE_ADDR    0x10000U

#define HX_EVENT_BASE_LEN           56U
#define HX_EVENT_SEC_INFO_LEN       24U
#define HX_EVENT_READ_LEN           (HX_EVENT_BASE_LEN + HX_EVENT_SEC_INFO_LEN)
#define HX_EVENT_DRAIN_LEN          128U
#define HX_EVENT_POINT_CNT_OFF      52U
#define HX_INVALID_COORD            0xFFFFU

#define HIMAX_POLL_PERIOD_100NS     100000U     /* 10 ms */
#define HIMAX_LOG_SIZE              8192U

typedef struct {
  UINT32 SrAmAddr;
  UINT32 WriteSize;
  UINT32 FwAddr;
} HIMAX_FW_PART;

typedef struct {
  UINTN                        SpiBase;
  SPRD_GPIO_PROTOCOL           *Gpio;
  UINT8                        *FwData;
  UINTN                        FwSize;
  UINT8                        TxBuf[HX_MAX_WRITE_SZ + 8U];
  UINT8                        RxBuf[HX_MAX_READ_SZ + 8U];
  UINT8                        *CfgBuf;
  UINT32                       CfgCapacity;

  BOOLEAN                      Detected;
  BOOLEAN                      Ready;
  BOOLEAN                      ProtocolInstalled;
  BOOLEAN                      Exiting;
  UINT32                       BringupAttempts;
  UINT32                       SpiTimeouts;

  EFI_ABSOLUTE_POINTER_PROTOCOL AbsolutePointer;
  EFI_ABSOLUTE_POINTER_MODE    AbsolutePointerMode;
  EFI_ABSOLUTE_POINTER_STATE   State;
  BOOLEAN                      StateChanged;
  BOOLEAN                      TouchActive;
  UINT16                       LastX;
  UINT16                       LastY;
  UINT32                       PointerEvents;
  UINT32                       TouchLogCount;

  EFI_EVENT                    PollTimer;
  EFI_EVENT                    ExitBootServicesEvent;
  EFI_HANDLE                   Handle;

  UINT32                       Tick;
  CHAR8                        LogBuf[HIMAX_LOG_SIZE];
  UINTN                        LogLen;
  BOOLEAN                      LogDirty;
} HIMAX_CONTEXT;

STATIC HIMAX_CONTEXT *mHimax;

STATIC CONST EFI_GUID gHimaxFirmwareFileGuid = HIMAX_FW_FILE_GUID;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

STATIC
UINT32
HimaxLe32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] |
         ((UINT32)P[1] << 8) |
         ((UINT32)P[2] << 16) |
         ((UINT32)P[3] << 24);
}

STATIC
VOID
HimaxPutLe32 (
  OUT UINT8   *P,
  IN  UINT32  V
  )
{
  P[0] = (UINT8)(V & 0xFFU);
  P[1] = (UINT8)((V >> 8) & 0xFFU);
  P[2] = (UINT8)((V >> 16) & 0xFFU);
  P[3] = (UINT8)((V >> 24) & 0xFFU);
}

STATIC
UINT16
HimaxBe16 (
  IN CONST UINT8  *P
  )
{
  return (UINT16)(((UINT16)P[0] << 8) | (UINT16)P[1]);
}

STATIC
VOID
HimaxLog (
  IN HIMAX_CONTEXT *Ctx,
  IN CONST CHAR8   *Format,
  ...
  )
{
  VA_LIST Marker;
  UINTN   Space;
  UINTN   Printed;

  if (Ctx == NULL || Format == NULL) {
    return;
  }

  if (Ctx->LogLen + 1U >= HIMAX_LOG_SIZE) {
    return;
  }

  Space = HIMAX_LOG_SIZE - Ctx->LogLen - 1U;
  VA_START (Marker, Format);
  Printed = AsciiVSPrint (Ctx->LogBuf + Ctx->LogLen, Space, Format, Marker);
  VA_END (Marker);

  if (Printed > Space) {
    Ctx->LogLen = HIMAX_LOG_SIZE - 1U;
  } else {
    Ctx->LogLen += Printed;
  }

  Ctx->LogBuf[Ctx->LogLen] = '\0';
  Ctx->LogDirty = TRUE;
}

/* ------------------------------------------------------------------ */
/* ESP log file                                                        */
/* ------------------------------------------------------------------ */

STATIC
EFI_STATUS
HimaxWriteLogFile (
  IN CONST CHAR8  *Data,
  IN UINTN        Len
  )
{
  EFI_STATUS                        Status;
  EFI_HANDLE                        *Handles;
  UINTN                             HandleCount;
  UINTN                             Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL   *Fs;
  EFI_FILE_PROTOCOL                 *Root;
  EFI_FILE_PROTOCOL                 *File;
  UINTN                             WriteLen;

  Handles = NULL;
  HandleCount = 0;
  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || Handles == NULL) {
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL;
    Root = NULL;
    File = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (
                     Handles[Index],
                     &gEfiSimpleFileSystemProtocolGuid,
                     (VOID **)&Fs
                     )) || Fs == NULL) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL) {
      continue;
    }

    /* Only use the ESP that holds the Windows boot manager (S:). */
    Status = Root->Open (
                     Root,
                     &File,
                     L"EFI\\Microsoft\\Boot\\bootmgfw.efi",
                     EFI_FILE_MODE_READ,
                     0
                     );
    if (EFI_ERROR (Status) || File == NULL) {
      Root->Close (Root);
      continue;
    }
    File->Close (File);

    Status = Root->Open (
                     Root,
                     &File,
                     L"himax_touch.log",
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                     0
                     );
    if (!EFI_ERROR (Status) && File != NULL) {
      File->Delete (File);
    }

    Status = Root->Open (
                     Root,
                     &File,
                     L"himax_touch.log",
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     0
                     );
    if (!EFI_ERROR (Status) && File != NULL) {
      WriteLen = Len;
      Status = File->Write (File, &WriteLen, (VOID *)Data);
      File->Flush (File);
      File->Close (File);
      Root->Close (Root);
      FreePool (Handles);
      return Status;
    }

    Root->Close (Root);
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}

STATIC
VOID
HimaxFlushLog (
  IN HIMAX_CONTEXT *Ctx
  )
{
  if (Ctx == NULL || !Ctx->LogDirty || Ctx->LogLen == 0U) {
    return;
  }

  if (!EFI_ERROR (HimaxWriteLogFile (Ctx->LogBuf, Ctx->LogLen))) {
    Ctx->LogDirty = FALSE;
  }
}

/* ------------------------------------------------------------------ */
/* SPRD SPI2 PIO driver                                                */
/* ------------------------------------------------------------------ */

STATIC
VOID
HimaxSpiSetFormat (
  IN HIMAX_CONTEXT *Ctx
  )
{
  UINT32 Val;

  /* 8 bit words, mode 3 (CPOL=1 -> SCK_REV, CPHA=1 -> NG_RX). */
  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL0);
  Val &= ~(SPRD_SPI_SCK_REV | SPRD_SPI_NG_TX | SPRD_SPI_NG_RX | SPRD_SPI_CHNL_LEN_MASK);
  Val |= SPRD_SPI_SCK_REV | SPRD_SPI_NG_RX | (8U << SPRD_SPI_CHNL_LEN);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL0, Val);
}

STATIC
VOID
HimaxSpiInitHw (
  IN HIMAX_CONTEXT *Ctx
  )
{
  UINT32 Val;
  UINT32 ClkDiv;

  HimaxSpiSetFormat (Ctx);

  /* Default chip-select state: all CS lines masked (idle, deasserted). */
  MmioOr32 (Ctx->SpiBase + SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);

  /* prescale = ceil(source / (2 * speed)) - 1, source = 13 MHz. */
  ClkDiv = (SPRD_SPI_SOURCE_HZ + (2U * SPRD_SPI_MAX_SPEED_HZ) - 1U) /
           (2U * SPRD_SPI_MAX_SPEED_HZ);
  if (ClkDiv > 0U) {
    ClkDiv -= 1U;
  }

  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CLKD, ClkDiv);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL5, SPRD_SPI_ITVL_NUM);

  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_FIFO_RST, 1U);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_FIFO_RST, 0U);

  /* 4-wire mode, single data line. */
  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL7);
  Val &= ~(SPRD_SPI_MODE_MASK | SPRD_SPI_DATA_LINE2_EN);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL7, Val);

  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_INT_CLR, SPRD_SPI_ALL_INT_CLR);
  MmioWrite32 (
    Ctx->SpiBase + SPRD_SPI_CTL6,
    (SPRD_SPI_FIFO_TX_EMPTY << SPRD_SPI_TXF_THLD_OFFSET) | SPRD_SPI_FIFO_TX_FULL
    );
  MmioWrite32 (
    Ctx->SpiBase + SPRD_SPI_CTL3,
    (SPRD_SPI_FIFO_RX_EMPTY << SPRD_SPI_RXF_THLD_OFFSET) | SPRD_SPI_FIFO_RX_FULL
    );

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL1);
  Val &= ~SPRD_SPI_RTX_MD_MASK;
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL1, Val);
}

STATIC
VOID
HimaxSpiSetLengths (
  IN HIMAX_CONTEXT *Ctx,
  IN UINT32        Len
  )
{
  UINT32 Val;

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL8);
  Val &= ~(0xFU << 16);
  Val |= ((Len >> 16) & 0xFU);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL8, Val);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL9, Len & 0xFFFFU);

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL10);
  Val &= ~(0xFU << 16);
  Val |= ((Len >> 16) & 0xFU);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL10, Val);
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL11, Len & 0xFFFFU);
}

/**
  Full-duplex SPI transfer in 4-wire PIO mode.  Every chunk uses TX+RX
  mode (the UMS512 controller can stall on TX_END for short TX-only
  transfers); RX data is discarded when Rx is NULL.
**/
STATIC
EFI_STATUS
HimaxSpiXfer (
  IN  HIMAX_CONTEXT *Ctx,
  IN  CONST UINT8   *Tx,
  OUT UINT8         *Rx,
  IN  UINTN         Len
  )
{
  UINTN  Off;
  UINTN  Chunk;
  UINTN  Index;
  UINTN  Poll;
  UINT32 Val;

  if (Len == 0U) {
    return EFI_SUCCESS;
  }

  HimaxSpiInitHw (Ctx);

  /* Assert CS0 (active low): clear CS0_VALID. */
  MmioAnd32 (Ctx->SpiBase + SPRD_SPI_CTL0, ~SPRD_SPI_CS0_VALID);

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL1);
  Val &= ~SPRD_SPI_RTX_MD_MASK;
  Val |= SPRD_SPI_TX_MODE | SPRD_SPI_RX_MODE;
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL1, Val);

  Off = 0;
  while (Off < Len) {
    Chunk = Len - Off;
    if (Chunk > SPRD_SPI_FIFO_SIZE) {
      Chunk = SPRD_SPI_FIFO_SIZE;
    }

    HimaxSpiSetLengths (Ctx, (UINT32)Chunk);

    for (Index = 0; Index < Chunk; Index++) {
      MmioWrite8 (
        Ctx->SpiBase + SPRD_SPI_TXD,
        (Tx != NULL) ? Tx[Off + Index] : 0U
        );
    }

    for (Poll = 0; Poll < 5000U; Poll++) {
      if ((MmioRead32 (Ctx->SpiBase + SPRD_SPI_INT_RAW_STS) & SPRD_SPI_RX_END_IRQ) != 0U) {
        break;
      }
      gBS->Stall (10U);
    }
    if (Poll >= 5000U) {
      Ctx->SpiTimeouts++;
      MmioWrite32 (Ctx->SpiBase + SPRD_SPI_INT_CLR, SPRD_SPI_ALL_INT_CLR);
      Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL1);
      Val &= ~SPRD_SPI_RTX_MD_MASK;
      MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL1, Val);
      MmioOr32 (Ctx->SpiBase + SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);
      return EFI_TIMEOUT;
    }

    MmioWrite32 (
      Ctx->SpiBase + SPRD_SPI_INT_CLR,
      SPRD_SPI_TX_END_CLR | SPRD_SPI_RX_END_CLR
      );

    for (Index = 0; Index < Chunk; Index++) {
      Val = MmioRead8 (Ctx->SpiBase + SPRD_SPI_TXD);
      if (Rx != NULL) {
        Rx[Off + Index] = (UINT8)Val;
      }
    }

    Off += Chunk;
  }

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL1);
  Val &= ~SPRD_SPI_RTX_MD_MASK;
  MmioWrite32 (Ctx->SpiBase + SPRD_SPI_CTL1, Val);

  /* Deassert CS0. */
  MmioOr32 (Ctx->SpiBase + SPRD_SPI_CTL0, SPRD_SPI_CSN_MASK);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
HimaxBusWrite (
  IN HIMAX_CONTEXT *Ctx,
  IN UINT8         Cmd,
  IN CONST VOID    *Data,
  IN UINTN         Len
  )
{
  if (Len > HX_MAX_WRITE_SZ) {
    return EFI_INVALID_PARAMETER;
  }

  Ctx->TxBuf[0] = HX_SPI_CMD_WRITE;
  Ctx->TxBuf[1] = Cmd;
  if (Len != 0U && Data != NULL) {
    CopyMem (&Ctx->TxBuf[2], Data, Len);
  }

  return HimaxSpiXfer (Ctx, Ctx->TxBuf, NULL, 2U + Len);
}

STATIC
EFI_STATUS
HimaxBusRead (
  IN  HIMAX_CONTEXT *Ctx,
  IN  UINT8         Cmd,
  OUT VOID          *Data,
  IN  UINTN         Len
  )
{
  EFI_STATUS  Status;
  UINTN       Retry;

  if (Len > HX_MAX_READ_SZ) {
    return EFI_INVALID_PARAMETER;
  }

  Status = EFI_DEVICE_ERROR;
  for (Retry = 0; Retry < HX_BUS_RETRY_TIMES; Retry++) {
    ZeroMem (Ctx->TxBuf, 3U + Len);
    Ctx->TxBuf[0] = HX_SPI_CMD_READ;
    Ctx->TxBuf[1] = Cmd;
    Ctx->TxBuf[2] = 0x00;

    Status = HimaxSpiXfer (Ctx, Ctx->TxBuf, Ctx->RxBuf, 3U + Len);
    if (!EFI_ERROR (Status)) {
      CopyMem (Data, &Ctx->RxBuf[3], Len);
      return EFI_SUCCESS;
    }
  }

  return Status;
}

STATIC
EFI_STATUS
HimaxBurstEnable (
  IN HIMAX_CONTEXT *Ctx,
  IN BOOLEAN       AutoInc4
  )
{
  EFI_STATUS  Status;
  UINT8       Val;

  Val = HX_AHB_CMD_CONTI;
  Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_CONTI, &Val, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Val = AutoInc4 ? HX_AHB_CMD_INCR4_ON : HX_AHB_CMD_INCR4_OFF;
  return HimaxBusWrite (Ctx, HX_AHB_ADDR_INCR4, &Val, 1);
}

STATIC
EFI_STATUS
HimaxRegRead (
  IN  HIMAX_CONTEXT *Ctx,
  IN  UINT32        Addr,
  OUT VOID          *Buf,
  IN  UINTN         Len
  )
{
  EFI_STATUS  Status;
  UINT8       AddrLe[4];
  UINT8       Dir;

  if (Len == 0U || Len > HX_MAX_READ_SZ) {
    return EFI_INVALID_PARAMETER;
  }

  Status = HimaxBurstEnable (Ctx, (BOOLEAN)(Len > 4U));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  HimaxPutLe32 (AddrLe, Addr);
  Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_BYTE_0, AddrLe, sizeof (AddrLe));
  if (!EFI_ERROR (Status)) {
    Dir = HX_AHB_CMD_ACCESS_DIR_READ;
    Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_ACCESS_DIR, &Dir, 1);
  }
  if (!EFI_ERROR (Status)) {
    Status = HimaxBusRead (Ctx, HX_AHB_ADDR_RDATA_BYTE_0, Buf, Len);
  }

  if (Len > 4U) {
    (VOID)HimaxBurstEnable (Ctx, FALSE);
  }
  return Status;
}

STATIC
EFI_STATUS
HimaxRegWrite (
  IN HIMAX_CONTEXT *Ctx,
  IN UINT32        Addr,
  IN CONST VOID    *Data,
  IN UINTN         Len
  )
{
  EFI_STATUS        Status;
  CONST UINT8       *Src;
  UINTN             Off;
  UINTN             Chunk;

  if (Len == 0U) {
    return EFI_INVALID_PARAMETER;
  }

  Src = (CONST UINT8 *)Data;
  Status = HimaxBurstEnable (Ctx, (BOOLEAN)(Len > 4U));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Off = 0;
  while (Off < Len) {
    Chunk = Len - Off;
    if (Chunk > HX_MAX_WRITE_SZ) {
      Chunk = HX_MAX_WRITE_SZ;
    }

    Ctx->TxBuf[0] = HX_SPI_CMD_WRITE;
    Ctx->TxBuf[1] = HX_AHB_ADDR_BYTE_0;
    HimaxPutLe32 (&Ctx->TxBuf[2], Addr + (UINT32)Off);
    CopyMem (&Ctx->TxBuf[6], Src + Off, Chunk);

    Status = HimaxSpiXfer (Ctx, Ctx->TxBuf, NULL, 6U + Chunk);
    if (EFI_ERROR (Status)) {
      break;
    }

    Off += Chunk;
    if (Off < Len) {
      gBS->Stall (100U);
    }
  }

  if (Len > 4U) {
    (VOID)HimaxBurstEnable (Ctx, FALSE);
  }
  return Status;
}

STATIC
EFI_STATUS
HimaxRegReadU32 (
  IN  HIMAX_CONTEXT *Ctx,
  IN  UINT32        Addr,
  OUT UINT32        *Value
  )
{
  EFI_STATUS  Status;
  UINT8       Raw[4];

  Status = HimaxRegRead (Ctx, Addr, Raw, sizeof (Raw));
  if (!EFI_ERROR (Status)) {
    *Value = HimaxLe32 (Raw);
  }
  return Status;
}

STATIC
EFI_STATUS
HimaxRegWriteU32 (
  IN HIMAX_CONTEXT *Ctx,
  IN UINT32        Addr,
  IN UINT32        Value
  )
{
  UINT8  Raw[4];

  HimaxPutLe32 (Raw, Value);
  return HimaxRegWrite (Ctx, Addr, Raw, sizeof (Raw));
}

/* ------------------------------------------------------------------ */
/* Reset / detect / firmware download                                  */
/* ------------------------------------------------------------------ */

STATIC
VOID
HimaxPinReset (
  IN HIMAX_CONTEXT *Ctx
  )
{
  if (Ctx->Gpio == NULL) {
    return;
  }

  /* reset-gpios is GPIO_ACTIVE_LOW: logical 1 -> physical low. */
  (VOID)Ctx->Gpio->Set (HIMAX_RESET_GPIO, FALSE);
  gBS->Stall (3000U);
  (VOID)Ctx->Gpio->Set (HIMAX_RESET_GPIO, TRUE);
  gBS->Stall (2000U);
}

STATIC
EFI_STATUS
HimaxSenseOff (
  IN HIMAX_CONTEXT *Ctx,
  IN BOOLEAN       CheckEn
  )
{
  EFI_STATUS  Status;
  UINT32      Val;
  UINT8       Psw;
  UINTN       Cnt;

  Status = HimaxRegWriteU32 (Ctx, HX_REG_CTRL_FW_ISR, HX_VAL_FW_STOP);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  gBS->Stall (100U);

  if (CheckEn) {
    Status = HimaxRegReadU32 (Ctx, HX_REG_CS_CENTRAL_STATE, &Val);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((Val & 0xFFU) == 0x05U) {
      for (Cnt = 0; Cnt < 35U; Cnt++) {
        gBS->Stall (10000U);
        Status = HimaxRegReadU32 (Ctx, HX_REG_CTRL_FW_ISR, &Val);
        if (EFI_ERROR (Status)) {
          return Status;
        }
        if ((Val & 0xFFU) == 0x87U) {
          break;
        }
      }
    }
  }

  Val = 0xFFU;
  for (Cnt = 0; Cnt < 5U; Cnt++) {
    Psw = HX_AHB_CMD_PSW_LB;
    Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_PSW_LB, &Psw, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Psw = HX_AHB_CMD_PSW_UB;
    Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_PSW_UB, &Psw, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = HimaxRegReadU32 (Ctx, HX_REG_CS_CENTRAL_STATE, &Val);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if ((Val & 0xFFU) == 0x0CU) {
      return HimaxRegWriteU32 (Ctx, HX_REG_TCON_ON_RST, 0x00000000U);
    }

    gBS->Stall (5000U);
    if (Ctx->Gpio != NULL) {
      (VOID)Ctx->Gpio->Set (HIMAX_RESET_GPIO, FALSE);
      gBS->Stall (10000U);
      (VOID)Ctx->Gpio->Set (HIMAX_RESET_GPIO, TRUE);
      gBS->Stall (20000U);
    }
  }

  HimaxLog (
    Ctx,
    "sense_off failed (state=0x%08x)\r\n",
    (UINTN)Val
    );
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
HimaxDetect (
  IN HIMAX_CONTEXT *Ctx,
  IN BOOLEAN       Verbose
  )
{
  EFI_STATUS  Status;
  UINT8       Dummy;
  UINT8       Id[4];
  UINTN       Cnt;
  UINT32      Val;

  HimaxPinReset (Ctx);

  Status = HimaxBusRead (Ctx, HX_AHB_ADDR_CONTI, &Dummy, 1);
  if (EFI_ERROR (Status)) {
    if (Verbose) {
      HimaxLog (Ctx, "detect: AHB CONTI read failed: %r\r\n", Status);
    }
    return Status;
  }

  Status = HimaxSenseOff (Ctx, FALSE);
  if (EFI_ERROR (Status)) {
    if (Verbose) {
      HimaxLog (Ctx, "detect: sense_off failed: %r\r\n", Status);
    }
    return Status;
  }

  ZeroMem (Id, sizeof (Id));
  for (Cnt = 0; Cnt < 5U; Cnt++) {
    Status = HimaxRegRead (Ctx, HX_REG_ICID, Id, sizeof (Id));
    if (EFI_ERROR (Status)) {
      if (Verbose) {
        HimaxLog (Ctx, "detect: ICID read failed: %r\r\n", Status);
      }
      return Status;
    }
    if (Id[3] == 0x83U && Id[2] == 0x10U && Id[1] == 0x2EU) {
      HimaxLog (
        Ctx,
        "detected Himax IC %02x%02x%02x (rev %02x)\r\n",
        (UINTN)Id[3],
        (UINTN)Id[2],
        (UINTN)Id[1],
        (UINTN)Id[0]
        );
      return EFI_SUCCESS;
    }
  }

  Val = MmioRead32 (Ctx->SpiBase + SPRD_SPI_CTL0);
  HimaxLog (
    Ctx,
    "unexpected Himax IC ID %02x %02x %02x %02x (CTL0=0x%08x INT_RAW=0x%08x STS2=0x%08x spi_timeouts=%u)\r\n",
    (UINTN)Id[3],
    (UINTN)Id[2],
    (UINTN)Id[1],
    (UINTN)Id[0],
    (UINTN)Val,
    (UINTN)MmioRead32 (Ctx->SpiBase + SPRD_SPI_INT_RAW_STS),
    (UINTN)MmioRead32 (Ctx->SpiBase + SPRD_SPI_STS2),
    (UINTN)Ctx->SpiTimeouts
    );
  return EFI_DEVICE_ERROR;
}

STATIC
UINT32
HimaxCalcCrc (
  IN CONST UINT8  *Data,
  IN UINTN        Len
  )
{
  UINT32  Crc;
  UINTN   Index;
  UINTN   Bit;

  Crc = 0xFFFFFFFFU;
  for (Index = 0; Index + 4U <= Len; Index += 4U) {
    Crc ^= HimaxLe32 (Data + Index);
    for (Bit = 0; Bit < 32U; Bit++) {
      if ((Crc & 1U) != 0U) {
        Crc = (Crc >> 1) ^ 0x82F63B78U;
      } else {
        Crc >>= 1;
      }
    }
  }
  return Crc;
}

STATIC
EFI_STATUS
HimaxHwCrc (
  IN  HIMAX_CONTEXT *Ctx,
  IN  UINT32        Addr,
  IN  UINTN         Len,
  OUT UINT32        *CrcOut
  )
{
  EFI_STATUS  Status;
  UINT32      StatusVal;
  UINTN       Cnt;

  Status = HimaxRegWriteU32 (Ctx, HX_REG_RELOAD_ADDR_FROM, Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HimaxRegWriteU32 (
             Ctx,
             HX_REG_RELOAD_CMD_BEAT,
             0x00990000U | (UINT32)((Len / 4U) & 0xFFFFU)
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Cnt = 0; Cnt < 100U; Cnt++) {
    Status = HimaxRegReadU32 (Ctx, HX_REG_RELOAD_STATUS, &StatusVal);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((StatusVal & BIT0) == 0U) {
      return HimaxRegReadU32 (Ctx, HX_REG_RELOAD_CRC32, CrcOut);
    }
    gBS->Stall (1000U);
  }

  HimaxLog (Ctx, "HW CRC timeout at 0x%08x\r\n", (UINTN)Addr);
  return EFI_TIMEOUT;
}

STATIC
VOID
HimaxParseFwTable (
  IN  CONST UINT8 *Data,
  IN  UINTN       Size,
  OUT UINT32      *TableAddr
  )
{
  UINTN   Off;
  UINTN   J;
  UINT8   Sum;
  CONST UINT8 *Entry;
  BOOLEAN AllZero;

  *TableAddr = HX_FW_DEFAULT_TABLE_ADDR;
  if (Size < HX_BIN_DESC_PAGE_SZ) {
    return;
  }

  AllZero = TRUE;
  for (J = 0; J < 8U; J++) {
    if (Data[J] != 0U) {
      AllZero = FALSE;
      break;
    }
  }
  if (!AllZero || Data[14] != 0x87U) {
    return;
  }

  for (Off = 0; Off < HX_BIN_DESC_PAGE_SZ; Off += HX_BIN_DESC_ENTRY_SZ) {
    Entry = Data + Off;

    AllZero = TRUE;
    for (J = 0; J < HX_BIN_DESC_ENTRY_SZ; J++) {
      if (Entry[J] != 0U) {
        AllZero = FALSE;
        break;
      }
    }
    if (AllZero) {
      break;
    }

    Sum = 0;
    for (J = 0; J < HX_BIN_DESC_ENTRY_SZ; J++) {
      Sum = (UINT8)(Sum + Entry[J]);
    }
    if (Sum != 0U) {
      continue;
    }
    if (HimaxLe32 (Entry) == HX_BIN_DESC_TP_CONFIG_TABLE) {
      *TableAddr = HimaxLe32 (Entry + 4);
      return;
    }
  }
}

STATIC
EFI_STATUS
HimaxInterfaceOn (
  IN HIMAX_CONTEXT *Ctx
  )
{
  EFI_STATUS  Status;
  UINT8       Tmp[4];
  UINT8       Val;
  UINT8       Conti;
  UINT8       Incr4;
  UINTN       Cnt;

  Status = HimaxBusRead (Ctx, HX_AHB_ADDR_RDATA_BYTE_0, Tmp, sizeof (Tmp));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Cnt = 0; Cnt < 10U; Cnt++) {
    Val = HX_AHB_CMD_CONTI;
    Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_CONTI, &Val, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Val = HX_AHB_CMD_INCR4_OFF;
    Status = HimaxBusWrite (Ctx, HX_AHB_ADDR_INCR4, &Val, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = HimaxBusRead (Ctx, HX_AHB_ADDR_CONTI, &Conti, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Status = HimaxBusRead (Ctx, HX_AHB_ADDR_INCR4, &Incr4, 1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (Conti == HX_AHB_CMD_CONTI && Incr4 == HX_AHB_CMD_INCR4_OFF) {
      return EFI_SUCCESS;
    }
    gBS->Stall (1000U);
  }

  HimaxLog (Ctx, "interface_on failed\r\n");
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
HimaxReloadToActive (
  IN HIMAX_CONTEXT *Ctx
  )
{
  EFI_STATUS  Status;
  UINT8       Buf[4];
  UINTN       Retry;

  ZeroMem (Buf, sizeof (Buf));
  for (Retry = 0; Retry < HX_REG_RETRY_TIMES; Retry++) {
    Status = HimaxRegWriteU32 (Ctx, HX_REG_RELOAD_TO_ACTIVE, HX_VAL_RELOAD_ACTIVE);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    gBS->Stall (1000U);

    Status = HimaxRegRead (Ctx, HX_REG_RELOAD_TO_ACTIVE, Buf, sizeof (Buf));
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (Buf[0] == 0xECU && Buf[1] == 0x01U) {
      return EFI_SUCCESS;
    }
  }

  HimaxLog (
    Ctx,
    "reload_to_active timeout (reg=0x%02x%02x)\r\n",
    (UINTN)Buf[1],
    (UINTN)Buf[0]
    );
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
HimaxDownloadFw (
  IN HIMAX_CONTEXT *Ctx,
  IN CONST UINT8   *Data,
  IN UINTN         Size,
  IN BOOLEAN       Verbose
  )
{
  EFI_STATUS      Status;
  HIMAX_FW_PART   Parts[HX_FW_MAX_PARTITIONS];
  UINT32          TableAddr;
  UINT32          DsramBase;
  UINT32          DsramEnd;
  UINT32          CfgSz;
  UINT32          CfgCrcSw;
  UINT32          CrcHw;
  UINT32          Val;
  UINT32          FwVer;
  UINT32          FwCfg;
  UINT32          FwVendor;
  UINT8           Pnum;
  UINTN           Index;
  UINTN           Retry;
  UINT32          AlignedSram;
  UINT32          DstOff;
  CONST UINT8     *Entry;

  if (Data == NULL || Size == 0U || Ctx->CfgBuf == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  HimaxParseFwTable (Data, Size, &TableAddr);
  if (TableAddr > Size || (Size - TableAddr) < HX_BIN_DESC_ENTRY_SZ) {
    HimaxLog (Ctx, "FW table 0x%08x out of bounds (size=%u)\r\n", (UINTN)TableAddr, (UINTN)Size);
    return EFI_INVALID_PARAMETER;
  }

  Pnum = Data[TableAddr + 12U];
  if (Pnum < 2U || Pnum > HX_FW_MAX_PARTITIONS ||
      (Size - TableAddr) < (UINTN)Pnum * HX_BIN_DESC_ENTRY_SZ) {
    HimaxLog (Ctx, "invalid FW partition count %u\r\n", (UINTN)Pnum);
    return EFI_INVALID_PARAMETER;
  }

  DsramBase = 0xFFFFFFFFU;
  DsramEnd = 0U;
  for (Index = 0; Index < Pnum; Index++) {
    Entry = Data + TableAddr + Index * HX_BIN_DESC_ENTRY_SZ;
    Parts[Index].SrAmAddr = HimaxLe32 (Entry);
    Parts[Index].WriteSize = HimaxLe32 (Entry + 4);
    Parts[Index].FwAddr = HimaxLe32 (Entry + 8);

    if (Parts[Index].WriteSize == 0U ||
        (Parts[Index].WriteSize % 4U) != 0U ||
        Parts[Index].FwAddr > Size ||
        (Size - Parts[Index].FwAddr) < Parts[Index].WriteSize) {
      HimaxLog (
        Ctx,
        "invalid FW partition %u: sram=0x%08x size=%u off=0x%08x\r\n",
        (UINTN)Index,
        (UINTN)Parts[Index].SrAmAddr,
        (UINTN)Parts[Index].WriteSize,
        (UINTN)Parts[Index].FwAddr
        );
      return EFI_INVALID_PARAMETER;
    }

    if (Index >= 1U) {
      AlignedSram = Parts[Index].SrAmAddr & ~3U;
      if (AlignedSram < DsramBase) {
        DsramBase = AlignedSram;
      }
      if (AlignedSram + Parts[Index].WriteSize > DsramEnd) {
        DsramEnd = AlignedSram + Parts[Index].WriteSize;
      }
    }
  }

  if (DsramEnd <= DsramBase) {
    return EFI_INVALID_PARAMETER;
  }

  CfgSz = ALIGN_VALUE (DsramEnd - DsramBase, 16U);
  if (CfgSz > HX_DSRAM_MAX_SZ || CfgSz > Ctx->CfgCapacity) {
    HimaxLog (Ctx, "DSRAM config size %u too large\r\n", (UINTN)CfgSz);
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Ctx->CfgBuf, CfgSz);
  for (Index = 1; Index < Pnum; Index++) {
    DstOff = (Parts[Index].SrAmAddr & ~3U) - DsramBase;
    CopyMem (Ctx->CfgBuf + DstOff, Data + Parts[Index].FwAddr, Parts[Index].WriteSize);
  }

  if (Verbose) {
    HimaxLog (
      Ctx,
      "FW parts=%u ISRAM=0x%08x/%u DSRAM=0x%08x/%u table=0x%08x\r\n",
      (UINTN)Pnum,
      (UINTN)Parts[0].SrAmAddr,
      (UINTN)Parts[0].WriteSize,
      (UINTN)DsramBase,
      (UINTN)CfgSz,
      (UINTN)TableAddr
      );
  }

  Status = HimaxRegWriteU32 (Ctx, HX_REG_SYSTEM_RESET, HX_VAL_SYSTEM_RESET);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HimaxSenseOff (Ctx, FALSE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CrcHw = 0xFFFFFFFFU;
  for (Retry = 0; Retry < 3U; Retry++) {
    Status = HimaxRegWrite (Ctx, Parts[0].SrAmAddr, Data + Parts[0].FwAddr, Parts[0].WriteSize);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Status = HimaxHwCrc (Ctx, Parts[0].SrAmAddr, Parts[0].WriteSize, &CrcHw);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (CrcHw == 0U) {
      break;
    }
    if (Verbose) {
      HimaxLog (Ctx, "ISRAM CRC mismatch 0x%08x (retry %u)\r\n", (UINTN)CrcHw, (UINTN)(Retry + 1U));
    }
  }
  if (CrcHw != 0U) {
    HimaxLog (Ctx, "ISRAM CRC failed: 0x%08x\r\n", (UINTN)CrcHw);
    return EFI_DEVICE_ERROR;
  }

  CfgCrcSw = HimaxCalcCrc (Ctx->CfgBuf, CfgSz);
  CrcHw = 0xFFFFFFFFU;
  for (Retry = 0; Retry < 3U; Retry++) {
    Status = HimaxRegWrite (Ctx, DsramBase, Ctx->CfgBuf, CfgSz);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Status = HimaxHwCrc (Ctx, DsramBase, CfgSz, &CrcHw);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (CrcHw == CfgCrcSw) {
      break;
    }
    if (Verbose) {
      HimaxLog (
        Ctx,
        "DSRAM CRC mismatch hw=0x%08x sw=0x%08x (retry %u)\r\n",
        (UINTN)CrcHw,
        (UINTN)CfgCrcSw,
        (UINTN)(Retry + 1U)
        );
    }
  }
  if (CrcHw != CfgCrcSw) {
    return EFI_DEVICE_ERROR;
  }

  if (Verbose) {
    HimaxLog (Ctx, "SRAM CRC ok (cfg sw=0x%08x)\r\n", (UINTN)CfgCrcSw);
  }

  Status = HimaxRegWriteU32 (Ctx, HX_REG_FLASH_RELOAD, HX_VAL_DIS_FLASH_RELOAD);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = HimaxRegWriteU32 (Ctx, HX_REG_RAW_OUT_SEL, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Val = 0xFFFFFFFFU;
  for (Retry = 0; Retry < HX_REG_RETRY_TIMES; Retry++) {
    Status = HimaxRegWriteU32 (Ctx, HX_REG_SORTING_MODE, 0);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    gBS->Stall (1000U);
    Status = HimaxRegReadU32 (Ctx, HX_REG_SORTING_MODE, &Val);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if ((Val & 0xFFFFU) == 0U) {
      break;
    }
  }
  if ((Val & 0xFFFFU) != 0U) {
    HimaxLog (Ctx, "failed to clear sorting mode (0x%08x)\r\n", (UINTN)Val);
    return EFI_DEVICE_ERROR;
  }

  Status = HimaxRegWriteU32 (Ctx, HX_REG_SET_FRAME, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = HimaxRegWriteU32 (Ctx, HX_REG_2ND_FLASH_RELOAD, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = HimaxRegWriteU32 (Ctx, HX_REG_HAND_BLADE, HX_VAL_HAND_BLADE_EN);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HimaxInterfaceOn (Ctx);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HimaxRegWriteU32 (Ctx, HX_REG_CTRL_FW_ISR, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  gBS->Stall (100U);

  HimaxPinReset (Ctx);

  Status = HimaxReloadToActive (Ctx);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Val = 0;
  for (Retry = 0; Retry < 30U; Retry++) {
    Status = HimaxRegReadU32 (Ctx, HX_REG_2ND_FLASH_RELOAD, &Val);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (Val == HX_VAL_RELOAD_DONE) {
      break;
    }
    gBS->Stall (5000U);
  }
  if (Val != HX_VAL_RELOAD_DONE) {
    HimaxLog (Ctx, "FW reload done marker not set (0x%08x)\r\n", (UINTN)Val);
  }

  FwVer = 0;
  FwCfg = 0;
  FwVendor = 0;
  (VOID)HimaxRegReadU32 (Ctx, HX_REG_FW_VER, &FwVer);
  (VOID)HimaxRegReadU32 (Ctx, HX_REG_FW_CFG, &FwCfg);
  (VOID)HimaxRegReadU32 (Ctx, HX_REG_FW_VENDOR, &FwVendor);

  HimaxLog (
    Ctx,
    "FW loaded: ver=0x%08x (panel=0x%02x fw=0x%04x) cfg=0x%08x (0x%04x) vendor=0x%08x (0x%04x)\r\n",
    (UINTN)FwVer,
    (UINTN)(FwVer & 0xFFU),
    (UINTN)((((FwVer >> 8) & 0xFFU) << 8) | ((FwVer >> 16) & 0xFFU)),
    (UINTN)FwCfg,
    (UINTN)((((FwCfg >> 16) & 0xFFU) << 8) | ((FwCfg >> 24) & 0xFFU)),
    (UINTN)FwVendor,
    (UINTN)((((FwVendor >> 16) & 0xFFU) << 8) | ((FwVendor >> 24) & 0xFFU))
    );

  return EFI_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Firmware volume firmware blob                                       */
/* ------------------------------------------------------------------ */

STATIC
EFI_STATUS
HimaxLoadFwFromFv (
  IN HIMAX_CONTEXT *Ctx
  )
{
  EFI_STATUS                     Status;
  EFI_HANDLE                     *Handles;
  UINTN                          HandleCount;
  UINTN                          Index;
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *Fv;
  VOID                           *Buffer;
  UINTN                          BufferSize;
  UINT32                         AuthStatus;

  Handles = NULL;
  HandleCount = 0;
  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiFirmwareVolume2ProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || Handles == NULL) {
    return Status;
  }

  Status = EFI_NOT_FOUND;
  for (Index = 0; Index < HandleCount; Index++) {
    Fv = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (
                     Handles[Index],
                     &gEfiFirmwareVolume2ProtocolGuid,
                     (VOID **)&Fv
                     )) || Fv == NULL) {
      continue;
    }

    Buffer = NULL;
    BufferSize = 0;
    AuthStatus = 0;
    Status = Fv->ReadSection (
                   Fv,
                   &gHimaxFirmwareFileGuid,
                   EFI_SECTION_RAW,
                   0,
                   &Buffer,
                   &BufferSize,
                   &AuthStatus
                   );
    if (!EFI_ERROR (Status) && Buffer != NULL && BufferSize != 0U) {
      Ctx->FwData = (UINT8 *)Buffer;
      Ctx->FwSize = BufferSize;
      break;
    }
    if (Buffer != NULL) {
      FreePool (Buffer);
    }
  }

  FreePool (Handles);
  return Status;
}

/* ------------------------------------------------------------------ */
/* Absolute pointer protocol                                           */
/* ------------------------------------------------------------------ */

STATIC
EFI_STATUS
EFIAPI
HimaxAbsolutePointerReset (
  IN EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  IN BOOLEAN                        ExtendedVerification
  )
{
  HIMAX_CONTEXT  *Ctx;

  (VOID)ExtendedVerification;
  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Ctx = mHimax;
  if (Ctx == NULL || This != &Ctx->AbsolutePointer) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&Ctx->State, sizeof (Ctx->State));
  Ctx->StateChanged = FALSE;
  Ctx->TouchActive = FALSE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
HimaxAbsolutePointerGetState (
  IN  EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  OUT EFI_ABSOLUTE_POINTER_STATE     *State
  )
{
  HIMAX_CONTEXT  *Ctx;

  if (This == NULL || State == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Ctx = mHimax;
  if (Ctx == NULL || This != &Ctx->AbsolutePointer) {
    return EFI_INVALID_PARAMETER;
  }
  if (!Ctx->StateChanged) {
    return EFI_NOT_READY;
  }

  CopyMem (State, &Ctx->State, sizeof (*State));
  Ctx->StateChanged = FALSE;
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
HimaxWaitForInput (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  HIMAX_CONTEXT  *Ctx;

  Ctx = (HIMAX_CONTEXT *)Context;
  if (Ctx != NULL && Ctx->StateChanged) {
    gBS->SignalEvent (Event);
  }
}

STATIC
VOID
HimaxMaybeInstallPointer (
  IN HIMAX_CONTEXT *Ctx
  )
{
  EFI_STATUS  Status;

  if (Ctx->ProtocolInstalled || Ctx->AbsolutePointer.WaitForInput == NULL) {
    return;
  }

  Status = gBS->InstallProtocolInterface (
                  &Ctx->Handle,
                  &gEfiAbsolutePointerProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &Ctx->AbsolutePointer
                  );
  if (!EFI_ERROR (Status)) {
    Ctx->ProtocolInstalled = TRUE;
    HimaxLog (Ctx, "AbsolutePointer protocol installed\r\n");
  } else {
    HimaxLog (Ctx, "AbsolutePointer install failed: %r\r\n", Status);
  }
}

/* ------------------------------------------------------------------ */
/* Event stack polling                                                 */
/* ------------------------------------------------------------------ */

STATIC
BOOLEAN
HimaxBufAllEq (
  IN CONST UINT8  *Buf,
  IN UINTN        Len,
  IN UINT8        Val
  )
{
  UINTN  Index;

  for (Index = 0; Index < Len; Index++) {
    if (Buf[Index] != Val) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
VOID
HimaxReleaseTouches (
  IN HIMAX_CONTEXT *Ctx
  )
{
  if (Ctx->TouchActive) {
    Ctx->TouchActive = FALSE;
    Ctx->State.ActiveButtons = 0U;
  }
}

STATIC
VOID
HimaxPollEvents (
  IN HIMAX_CONTEXT *Ctx
  )
{
  EFI_STATUS  Status;
  UINT8       Buf[HX_EVENT_READ_LEN];
  UINT8       Drain[HX_EVENT_DRAIN_LEN - HX_EVENT_READ_LEN];
  UINTN       Index;
  UINTN       Sum;
  UINTN       ZeroCount;
  UINT8       RawDataSel;
  UINT8       NumPoints;
  UINT16      X;
  UINT16      Y;
  BOOLEAN     Found;

  Status = HimaxBusRead (Ctx, HX_AHB_ADDR_EVENT_STACK, Buf, sizeof (Buf));
  if (EFI_ERROR (Status)) {
    return;
  }

  Sum = 0;
  ZeroCount = 0;
  for (Index = 0; Index < HX_EVENT_BASE_LEN; Index++) {
    Sum += Buf[Index];
    if (Buf[Index] == 0U) {
      ZeroCount++;
    }
  }

  if (((Sum & 0xFFU) != 0U) || (ZeroCount == HX_EVENT_BASE_LEN)) {
    if (HimaxBufAllEq (Buf, HX_EVENT_BASE_LEN, 0xEDU)) {
      HimaxLog (Ctx, "ED event: reload_to_active\r\n");
      (VOID)HimaxReloadToActive (Ctx);
    } else if (HimaxBufAllEq (Buf, HX_EVENT_BASE_LEN, 0xEBU) ||
               HimaxBufAllEq (Buf, HX_EVENT_BASE_LEN, 0xECU) ||
               HimaxBufAllEq (Buf, HX_EVENT_BASE_LEN, 0xEEU)) {
      HimaxLog (Ctx, "exception event 0x%02x: re-downloading FW\r\n", (UINTN)Buf[0]);
      if (Ctx->FwData != NULL) {
        Status = HimaxDownloadFw (Ctx, Ctx->FwData, Ctx->FwSize, FALSE);
        if (EFI_ERROR (Status)) {
          HimaxLog (Ctx, "FW redownload failed: %r\r\n", Status);
        }
      }
      HimaxReleaseTouches (Ctx);
    }
    return;
  }

  RawDataSel = (UINT8)((Buf[HX_EVENT_POINT_CNT_OFF] >> 4) & 0x0FU);
  if (RawDataSel != 0x0FU && RawDataSel != 0x00U) {
    (VOID)HimaxBusRead (Ctx, HX_AHB_ADDR_EVENT_STACK, Drain, sizeof (Drain));
    return;
  }

  NumPoints = (Buf[HX_EVENT_POINT_CNT_OFF] == 0xFFU) ?
                0U : (UINT8)(Buf[HX_EVENT_POINT_CNT_OFF] & 0x0FU);

  Found = FALSE;
  X = 0;
  Y = 0;
  if (NumPoints > 0U) {
    for (Index = 0; Index < HX_MAX_POINTS; Index++) {
      X = HimaxBe16 (&Buf[Index * 4U]);
      Y = HimaxBe16 (&Buf[Index * 4U + 2U]);
      if (X == HX_INVALID_COORD || Y == HX_INVALID_COORD ||
          X >= HIMAX_PANEL_MAX_X || Y >= HIMAX_PANEL_MAX_Y) {
        continue;
      }
      Found = TRUE;
      break;
    }
  }

  if (Found) {
    Ctx->PointerEvents++;
    if (X != Ctx->LastX || Y != Ctx->LastY || !Ctx->TouchActive) {
      Ctx->LastX = X;
      Ctx->LastY = Y;
      Ctx->TouchActive = TRUE;
      Ctx->State.CurrentX = X;
      Ctx->State.CurrentY = Y;
      Ctx->State.CurrentZ = 0U;
      Ctx->State.ActiveButtons = EFI_ABSP_TouchActive;
      Ctx->StateChanged = TRUE;
      if (Ctx->TouchLogCount < 40U) {
        Ctx->TouchLogCount++;
        HimaxLog (Ctx, "touch x=%u y=%u points=%u\r\n", (UINTN)X, (UINTN)Y, (UINTN)NumPoints);
      }
    }
  } else {
    if (Ctx->TouchActive) {
      Ctx->TouchActive = FALSE;
      Ctx->State.ActiveButtons = 0U;
      /* Keep coordinates; SimpleInit derives release from EFI_NOT_READY. */
    }
  }
}

/* ------------------------------------------------------------------ */
/* Bring-up state machine and timer                                    */
/* ------------------------------------------------------------------ */

STATIC
EFI_STATUS
HimaxBringup (
  IN HIMAX_CONTEXT *Ctx,
  IN BOOLEAN       Initial
  )
{
  EFI_STATUS  Status;

  if (!Ctx->Detected) {
    Status = HimaxDetect (Ctx, Initial);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Ctx->Detected = TRUE;
  }

  if (Ctx->CfgBuf == NULL) {
    Ctx->CfgBuf = AllocateZeroPool (HX_DSRAM_MAX_SZ);
    if (Ctx->CfgBuf == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    Ctx->CfgCapacity = HX_DSRAM_MAX_SZ;
  }

  if (Ctx->FwData == NULL) {
    HimaxLog (Ctx, "no firmware image loaded\r\n");
    return EFI_NOT_FOUND;
  }

  Status = HimaxDownloadFw (Ctx, Ctx->FwData, Ctx->FwSize, Initial || (Ctx->BringupAttempts <= 3U));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ctx->Ready = TRUE;
  HimaxLog (Ctx, "HX83102E firmware ready (attempts=%u)\r\n", (UINTN)Ctx->BringupAttempts);
  HimaxMaybeInstallPointer (Ctx);
  return EFI_SUCCESS;
}

STATIC
VOID
HimaxExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  HIMAX_CONTEXT  *Ctx;

  (VOID)Event;
  Ctx = (HIMAX_CONTEXT *)Context;
  if (Ctx == NULL) {
    return;
  }
  Ctx->Exiting = TRUE;
  if (Ctx->PollTimer != NULL) {
    gBS->SetTimer (Ctx->PollTimer, TimerCancel, 0);
  }
  HimaxLog (Ctx, "ExitBootServices\r\n");
  HimaxFlushLog (Ctx);
}

STATIC
VOID
EFIAPI
HimaxPollTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  HIMAX_CONTEXT  *Ctx;
  EFI_STATUS     Status;

  (VOID)Event;
  Ctx = (HIMAX_CONTEXT *)Context;
  if (Ctx == NULL || Ctx->Exiting) {
    return;
  }

  if (!Ctx->Ready) {
    if ((Ctx->Tick % 300U) == 0U) {
      Ctx->BringupAttempts++;
      if (Ctx->BringupAttempts <= 3U || (Ctx->BringupAttempts % 10U) == 0U) {
        HimaxLog (Ctx, "bringup attempt %u\r\n", (UINTN)Ctx->BringupAttempts);
      }
      Status = HimaxBringup (Ctx, (BOOLEAN)(Ctx->BringupAttempts <= 3U));
      if (EFI_ERROR (Status) && (Ctx->BringupAttempts <= 3U || (Ctx->BringupAttempts % 10U) == 0U)) {
        HimaxLog (Ctx, "bringup failed: %r\r\n", Status);
      }
    }
  } else {
    HimaxMaybeInstallPointer (Ctx);
    HimaxPollEvents (Ctx);
  }

  if (Ctx->LogDirty && (Ctx->Tick % 30U) == 0U) {
    HimaxFlushLog (Ctx);
  }

  Ctx->Tick++;
}

/* ------------------------------------------------------------------ */
/* Driver entry point                                                  */
/* ------------------------------------------------------------------ */

EFI_STATUS
EFIAPI
SprdHimaxTouchDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS     Status;
  HIMAX_CONTEXT  *Ctx;
  UINT32         ClkReg;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  if (mHimax != NULL) {
    return EFI_ALREADY_STARTED;
  }

  Ctx = AllocateZeroPool (sizeof (*Ctx));
  if (Ctx == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  mHimax = Ctx;
  Ctx->SpiBase = HIMAX_SPI2_BASE;

  HimaxLog (Ctx, "SprdHimaxTouchDxe build %a\r\n", HIMAX_BUILD_ID);

  /* Ungate SPI2 on AP_APB (write-only set alias). */
  MmioWrite32 (HIMAX_AP_APB_BASE + HIMAX_AP_APB_GATE_SET, HIMAX_SPI2_GATE_BIT);

  /* AP SPI2 clock: parent ext-26m (mux 0), divider 2 (val 1) -> 13 MHz. */
  ClkReg = MmioRead32 (HIMAX_AP_CLK_EXT_BASE + HIMAX_AP_SPI2_CLK_REG);
  HimaxLog (Ctx, "ap_spi2_clk before=0x%08x\r\n", (UINTN)ClkReg);
  ClkReg &= ~(HIMAX_AP_CLK_MUX_MASK | HIMAX_AP_CLK_DIV_MASK);
  ClkReg |= (1U << HIMAX_AP_CLK_DIV_SHIFT);
  MmioWrite32 (HIMAX_AP_CLK_EXT_BASE + HIMAX_AP_SPI2_CLK_REG, ClkReg);
  HimaxLog (
    Ctx,
    "ap_spi2_clk after=0x%08x ap_apb_eb=0x%08x\r\n",
    (UINTN)MmioRead32 (HIMAX_AP_CLK_EXT_BASE + HIMAX_AP_SPI2_CLK_REG),
    (UINTN)MmioRead32 (HIMAX_AP_APB_BASE)
    );

  /* SPI2 register block sanity dump (also verifies the memory map). */
  HimaxLog (
    Ctx,
    "spi2 initial: CTL0=0x%08x CLKD=0x%08x CTL1=0x%08x CTL7=0x%08x\r\n",
    (UINTN)MmioRead32 (HIMAX_SPI2_BASE + SPRD_SPI_CTL0),
    (UINTN)MmioRead32 (HIMAX_SPI2_BASE + SPRD_SPI_CLKD),
    (UINTN)MmioRead32 (HIMAX_SPI2_BASE + SPRD_SPI_CTL1),
    (UINTN)MmioRead32 (HIMAX_SPI2_BASE + SPRD_SPI_CTL7)
    );

  Status = gBS->LocateProtocol (
                  &gSprdGpioProtocolGuid,
                  NULL,
                  (VOID **)&Ctx->Gpio
                  );
  if (EFI_ERROR (Status) || Ctx->Gpio == NULL) {
    HimaxLog (Ctx, "GPIO protocol not found: %r\r\n", Status);
    Ctx->Gpio = NULL;
  } else {
    /* Configure reset GPIO145 as output, deasserted (physical high). */
    Status = Ctx->Gpio->DirectionOutput (HIMAX_RESET_GPIO, TRUE);
    if (EFI_ERROR (Status)) {
      HimaxLog (Ctx, "reset GPIO145 output setup failed: %r\r\n", Status);
    } else {
      HimaxLog (Ctx, "reset GPIO145 configured (deasserted)\r\n");
    }

    Status = HimaxLoadFwFromFv (Ctx);
    if (EFI_ERROR (Status)) {
      HimaxLog (Ctx, "firmware load from FV failed: %r\r\n", Status);
    } else {
      HimaxLog (Ctx, "firmware loaded from FV: %u bytes\r\n", (UINTN)Ctx->FwSize);
      Status = HimaxBringup (Ctx, TRUE);
      if (EFI_ERROR (Status)) {
        HimaxLog (Ctx, "initial bringup failed: %r\r\n", Status);
        Ctx->BringupAttempts = 0;
      }
    }
  }

  /* Absolute pointer protocol plumbing (installed once FW is ready). */
  Ctx->AbsolutePointer.Reset = HimaxAbsolutePointerReset;
  Ctx->AbsolutePointer.GetState = HimaxAbsolutePointerGetState;
  Ctx->AbsolutePointer.WaitForInput = NULL;
  Ctx->AbsolutePointer.Mode = &Ctx->AbsolutePointerMode;
  Ctx->AbsolutePointerMode.AbsoluteMinX = 0U;
  Ctx->AbsolutePointerMode.AbsoluteMinY = 0U;
  Ctx->AbsolutePointerMode.AbsoluteMinZ = 0U;
  Ctx->AbsolutePointerMode.AbsoluteMaxX = HIMAX_TOUCH_MAX_X;
  Ctx->AbsolutePointerMode.AbsoluteMaxY = HIMAX_TOUCH_MAX_Y;
  Ctx->AbsolutePointerMode.AbsoluteMaxZ = 0U;
  Ctx->AbsolutePointerMode.Attributes = 0U;

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  HimaxWaitForInput,
                  Ctx,
                  &Ctx->AbsolutePointer.WaitForInput
                  );
  if (EFI_ERROR (Status)) {
    HimaxLog (Ctx, "wait event setup failed: %r\r\n", Status);
    Ctx->AbsolutePointer.WaitForInput = NULL;
  }

  /* Install the protocol now if the initial bring-up already succeeded;
     otherwise HimaxPollTimer will install it once the FW is ready. */
  if (Ctx->Ready) {
    HimaxMaybeInstallPointer (Ctx);
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  HimaxPollTimer,
                  Ctx,
                  &Ctx->PollTimer
                  );
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (Ctx->PollTimer, TimerPeriodic, HIMAX_POLL_PERIOD_100NS);
  }
  if (EFI_ERROR (Status)) {
    HimaxLog (Ctx, "poll timer setup failed: %r\r\n", Status);
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  HimaxExitBootServices,
                  Ctx,
                  &gEfiEventExitBootServicesGuid,
                  &Ctx->ExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    HimaxLog (Ctx, "exit boot services event setup failed: %r\r\n", Status);
  }

  return EFI_SUCCESS;
}
