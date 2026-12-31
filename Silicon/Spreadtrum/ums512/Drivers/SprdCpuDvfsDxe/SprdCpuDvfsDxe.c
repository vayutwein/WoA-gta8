/** @file
  SprdCpuDvfsDxe.c

  UMS512 / T618 hardware CPU DVFS initializer for Project Silicium.

  Ported from the mainline Linux sprd-ums512-cpufreq driver.  Programs the
  APCPU DVFS tables, MPLL tuning, PMIC voltage grades and DCDC delays, then
  requests the highest OPP for both CPU clusters.  Windows on this platform
  has no CPPC/PEP clock driver, so the frequencies left by the bootloader
  (1536 MHz A55 / 1228.8 MHz A75) otherwise stay fixed forever.

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/SimpleFileSystem.h>

#define DVFS_BUILD_ID   "SprdCpuDvfsDxe 20261231"
#define DVFS_LOG_SIZE   32768U
#define DVFS_TARGET_LIT_IDX 10U
#define DVFS_TARGET_BIG_IDX 6U
#define DVFS_SEED_LIT_IDX   2U
#define DVFS_SEED_BIG_IDX   1U
#define DVFS_SEED_SCU_IDX   3U

STATIC CHAR8 mDvfsLogBuf[DVFS_LOG_SIZE];
STATIC UINTN mDvfsLogLen;

STATIC
EFI_STATUS
DvfsWriteLogFile (
  IN CONST CHAR8  *Data,
  IN UINTN        Len
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            HandleCount;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  UINTN                            WriteLen;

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
                     )) || Fs == NULL)
    {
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
                     L"gta8_dvfs.log",
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
                     0
                     );
    if (!EFI_ERROR (Status) && File != NULL) {
      File->Delete (File);
    }

    Status = Root->Open (
                     Root,
                     &File,
                     L"gta8_dvfs.log",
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
DvfsFlushLog (
  VOID
  )
{
  if (mDvfsLogLen == 0U) {
    return;
  }
  DvfsWriteLogFile (mDvfsLogBuf, mDvfsLogLen);
}

STATIC
VOID
DvfsLog (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  UINTN    Space;
  UINTN    Printed;

  if (mDvfsLogLen + 1U >= DVFS_LOG_SIZE) {
    return;
  }
  Space = DVFS_LOG_SIZE - mDvfsLogLen - 1U;
  VA_START (Marker, Format);
  Printed = AsciiVSPrint (mDvfsLogBuf + mDvfsLogLen, Space, Format, Marker);
  VA_END (Marker);
  if (Printed >= Space) {
    mDvfsLogLen = DVFS_LOG_SIZE - 1U;
  } else {
    mDvfsLogLen += Printed;
  }
  mDvfsLogBuf[mDvfsLogLen] = '\0';
  DvfsFlushLog ();
}

/* Read test mode (0..9) from \gta8_dvfs.cfg on the Windows ESP. Default 5: both clusters max. */
STATIC
UINTN
DvfsReadCfgMode (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            HandleCount;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  CHAR8                            Buf[16];
  UINTN                            Len;
  UINTN                            Mode;

  Mode = 5;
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
    return Mode;
  }
  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL;
    Root = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (
                     Handles[Index],
                     &gEfiSimpleFileSystemProtocolGuid,
                     (VOID **)&Fs
                     )) || Fs == NULL)
    {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL) {
      continue;
    }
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

    Status = Root->Open (Root, &File, L"gta8_dvfs.cfg", EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (Status) && File != NULL) {
      Len = sizeof (Buf) - 1U;
      Status = File->Read (File, &Len, Buf);
      File->Close (File);
      if (!EFI_ERROR (Status) && Len > 0U) {
        Buf[Len] = '\0';
        if (Buf[0] >= '0' && Buf[0] <= '9') {
          Mode = (UINTN)(Buf[0] - '0');
        }
      }
    }
    Root->Close (Root);
    break;
  }
  FreePool (Handles);
  return Mode;
}

/* SoC register bases (UMS512). */
#define CPUDVFS_BASE        0x322A8000U
#define TOP_DVFS_BASE       0x322A0000U
/* Scratch page (former Capsule Header slot) backing the mandatory CPPC
   Reference/Delivered performance counters and PerformanceLimited register.
   Exposed as MMIO in PlatformMemoryMapLib so Windows ARM64 can map it with
   MmMapIoSpaceEx (a cached RAM mapping would make the non-cached mapping
   fail and InitAcpiCpc would abort).  The OS only reads these (always 0). */
#define CPPC_SCRATCH_BASE   0x9FFE2000U
#define ANLG_G2_BASE        0x323B0000U
#define ANLG_G3_BASE        0x323C0000U
#define AON_APB_BASE        0x327D0000U
#define PMU_APB_BASE        0x327E0000U
#define AON_CLK_BASE        0x32080000U

/* cache_efuse SRAM (nvmem@804): scu@0x817, cluster0@0x81b, cluster1@0x81f. */
#define EFUSE_SCU_BIN       0x817U
#define EFUSE_CLUSTER0_BIN  0x81BU
#define EFUSE_CLUSTER1_BIN  0x81FU

/* ADI controller (S-prd ADI, 0x32100000) */
#define SPRD_ADI_BASE          0x32100000U
#define ADI_REG_CHN_PRIL       0x0008U
#define ADI_REG_CHN_PRIH       0x000CU
#define ADI_REG_GSSI_CFG0      0x0020U
#define ADI_REG_CHN_EN         0x0040U
#define ADI_REG_CHN_ADDR(id)   (0x0044U + ((UINT32)(id) - 2U) * 4U)
#define ADI_REG_CHN_EN1        0x020CU
#define ADI_BIT_CLK_ALL_ON     BIT30

typedef struct {
  UINT32 Channel;
  UINT32 Config;
} ADI_HW_CHANNEL;

/* gta8 (UMS512 wifionly overlay) sprd,hw-channels list. */
STATIC CONST ADI_HW_CHANNEL mAdiHwChannels[] = {
  { 2,  0x18CCU }, { 3,  0x18CCU }, { 13, 0x1854U }, { 15, 0x1874U },
  { 17, 0x1844U }, { 19, 0x1844U }, { 21, 0x1864U }, { 30, 0x1820U },
  { 35, 0x19B8U }, { 39, 0x19ACU },
};

/* AON APB registers */
#define AON_APB_DVFS_EB_REG 0x0004U
#define AON_APB_DVFS_EB     BIT7

/* PMU APB registers */
#define PMU_DVFS_BLK_SD_REG 0x04FCU
#define PMU_DVFS_BLK_CPU0   BIT0
#define PMU_DVFS_BLK_CPU1   BIT1

/* ANLG PHY G2 / G3 registers for MPLL tuning */
#define ANLG_G2_MPLL1_CTRL0 0x002CU
#define ANLG_G2_MPLL1_RST   0x0044U
#define ANLG_G3_MPLL0_CTRL0 0x008CU
#define ANLG_G3_MPLL0_RST   0x0098U
#define ANLG_G3_MPLL2_CTRL0 0x00C8U
#define ANLG_G3_MPLL2_RST   0x00DCU

#define MPLL_RST_MASK_G23_01 (BIT4 | BIT6 | BIT7)
#define MPLL_RST_MASK_MPLL2  (BIT3 | BIT5 | BIT6)
#define MPLL_ENTRY_MASK      0x7FFFU

/* TOP DVFS APB registers (0x322a0000) */
#define TOP_DVFS_CPU0_UP_DLY2   0x0050U
#define TOP_DVFS_CPU0_UP_DLY1   0x0054U
#define TOP_DVFS_CPU0_UP_DLY0   0x0058U
#define TOP_DVFS_CPU0_DN_DLY2   0x005CU
#define TOP_DVFS_CPU0_DN_DLY1   0x0060U
#define TOP_DVFS_CPU0_DN_DLY0   0x0064U
#define TOP_DVFS_CPU0_CTL       0x0068U
#define TOP_DVFS_CPU0_EN_N      BIT20
#define TOP_DVFS_CPU0_JUDGE_MASK 0x0000000EU

#define TOP_DVFS_CPU1_UP_DLY2   0x007CU
#define TOP_DVFS_CPU1_UP_DLY1   0x0080U
#define TOP_DVFS_CPU1_UP_DLY0   0x0084U
#define TOP_DVFS_CPU1_DN_DLY2   0x0088U
#define TOP_DVFS_CPU1_DN_DLY1   0x008CU
#define TOP_DVFS_CPU1_DN_DLY0   0x0090U
#define TOP_DVFS_CPU1_CTL       0x0094U
#define TOP_DVFS_CPU1_EN_N      BIT0
/* DCDC_CPU1_VOLTAGE_JUDGE_BYPASS / PROMETHEUS_VOLTAGE_MEET_BYP */
#define TOP_DVFS_CPU1_VOL_MEET_BYP     0x0098U
#define TOP_DVFS_CPU1_VOL_MEET_BYP_EN  BIT0

#define TOP_DVFS_CPU0_VOL_GRADE0 0x00F4U
#define TOP_DVFS_CPU0_VOL_GRADE1 0x00F8U
#define TOP_DVFS_CPU0_VOL_GRADE2 0x00FCU
#define TOP_DVFS_CPU0_UP_DLY3    0x0110U
#define TOP_DVFS_CPU0_DN_DLY3    0x0114U
#define TOP_DVFS_CPU1_UP_DLY3    0x0118U
#define TOP_DVFS_CPU1_DN_DLY3    0x011CU
#define TOP_DVFS_CPU1_SUPPLY_SEL 0x0120U
#define TOP_DVFS_CPU1_I2C_SEL    BIT0
#define TOP_DVFS_CPU1_I2C_GRADE0 0x012CU
#define TOP_DVFS_CPU1_I2C_GRADE1 0x0130U
#define TOP_DVFS_CPU1_JUDGE_REG  0x0138U
#define TOP_DVFS_CPU1_JUDGE_MASK 0x00038000U

#define TOP_DVFS_SUBSYS_TUNE_CTL 0x0150U
#define TOP_DVFS_SUBSYS_CPU0_EN_N BIT6
#define TOP_DVFS_SUBSYS_CPU1_EN_N BIT7

#define TOP_DVFS_IDLE_VOL_REG    0x016CU
#define TOP_DVFS_CPU0_IDLE_VOL_SHIFT 3
#define TOP_DVFS_CPU1_IDLE_VOL_SHIFT 0
#define TOP_DVFS_IDLE_VOL_MASK   0x0000003FU

/* Hardware completion/state registers (read-only status). */
#define TOP_DVFS_CPU0_SUBSYS_STATE 0x0044U
#define TOP_DVFS_CPU1_SUBSYS_STATE 0x004CU
#define TOP_DVFS_CPU0_ADI_STATE    0x0070U
#define TOP_DVFS_CPU1_I2C_STATE    0x009CU

/* APCPU DVFS registers (0x322a8000) */
#define CPUDVFS_AUTO_TUNE_EN       0x0018U
#define CPUDVFS_DFS_IDLE_DISABLE   0x001CU
#define CPUDVFS_CPU0_VOL_SW        0x0020U
#define CPUDVFS_CPU1_VOL_SW        0x0024U
#define CPUDVFS_VOL_SW_SHIFT       4
#define CPUDVFS_VOL_SW_MASK        0x00000070U

#define CPUDVFS_LIT_TBL_BASE       0x0060U
#define CPUDVFS_BIG_TBL_BASE       0x00A0U
#define CPUDVFS_SCU_TBL_BASE       0x0180U
#define CPUDVFS_PERI_TBL_BASE      0x01F4U
#define CPUDVFS_GIC_TBL_BASE       0x0280U
#define CPUDVFS_LIT_WORK_IDX       0x0214U
#define CPUDVFS_BIG_WORK_IDX       0x0224U
#define CPUDVFS_SCU_WORK_IDX       0x022CU
#define CPUDVFS_MPLL0_CTL          0x0244U
#define CPUDVFS_MPLL1_CTL          0x0258U
#define CPUDVFS_MPLL2_CTL          0x026CU

#define CPUDVFS_DFS_IDLE_DIS_MASK  0x0FDFU
#define CPUDVFS_SLAVE_AUTO_TUNE_MASK 0x00000007U
#define CPUDVFS_WORK_IDX_MASK      0x0000000FU
#define CPUDVFS_MPLL_RELOCK_PD_EN  0x00000003U

/* top-dvfs module clock mux: parent 3 = twpll-128m */
#define AON_CLK_TOP_DVFS_MUX       0x02D8U
#define AON_CLK_TOP_DVFS_MUX_MASK  0x00000003U
#define AON_CLK_TOP_DVFS_TWPLL128  3U

#define UMS512_DEFAULT_MOD_CLK_KHZ 128000U

#define CPU0_PMIC_BASE_UV  0U
#define CPU0_PMIC_STEP_UV  3125U
#define CPU0_PMIC_SLEW_UV_US 9375U
#define CPU0_PMIC_MARGIN_US  40U

#define CPU1_PMIC_BASE_UV  600000U
#define CPU1_PMIC_STEP_UV  10000U
#define CPU1_PMIC_SLEW_UV_US 4000U
#define CPU1_PMIC_MARGIN_US  20U
#define FAN53555_VSEL_FORCE_PWM BIT6

#define UMS512_MAX_VOLT_GRADES 7
#define UMS512_LIT_OPPS 10
#define UMS512_BIG_OPPS 6
#define UMS512_LIT_ROWS 11
#define UMS512_BIG_ROWS 7
#define UMS512_SCU_ROWS 10
#define UMS512_PERI_ROWS 6
#define UMS512_GIC_ROWS 6

typedef struct {
  UINT32 FreqKhz;
  UINT32 VoltUv;
} UMS512_OPP;

typedef struct {
  UINT8 Icp;
  UINT8 PostDiv;
  UINT16 N;
} UMS512_MPLL_ENTRY;

typedef struct {
  UINT32 Reg;
  UINT8  Shift;
  UINT32 Mask;
} UMS512_REG_FIELD;

typedef struct {
  UINT8 Sel;
  UINT8 Div;
  UINT8 Vol;
  UINT8 Scu;
  UINT8 Peri;
  UINT8 Gic;
  UINT8 Mpll;
} UMS512_HOST_ROW;

typedef struct {
  UINT8 Sel;
  UINT8 Div;
  UINT8 Vol;
  UINT8 DivAce;
  UINT8 Mpll;
} UMS512_SCU_ROW;

typedef struct {
  UINT8 Sel;
  UINT8 Div;
  UINT8 Vol;
} UMS512_SLAVE_ROW;

STATIC CONST UMS512_OPP T618LitBin1[UMS512_LIT_OPPS] = {
  {  614400,  750000 },
  {  768000,  750000 },
  {  962000,  750000 },
  { 1144000,  750000 },
  { 1228800,  750000 },
  { 1482000,  825000 },
  { 1536000,  840625 },
  { 1716000,  903125 },
  { 1820000,  940625 },
  { 2002000, 1000000 },
};

STATIC CONST UMS512_OPP T618LitBin2[UMS512_LIT_OPPS] = {
  {  614400,  756250 },
  {  768000,  756250 },
  {  962000,  756250 },
  { 1144000,  756250 },
  { 1228800,  787500 },
  { 1482000,  875000 },
  { 1536000,  890625 },
  { 1716000,  953125 },
  { 1820000,  990625 },
  { 2002000, 1050000 },
};

STATIC CONST UMS512_OPP T618BigBin1[UMS512_BIG_OPPS] = {
  { 1228800,  750000 },
  { 1482000,  800000 },
  { 1536000,  820000 },
  { 1742000,  900000 },
  { 1872000,  950000 },
  { 2002000, 1000000 },
};

STATIC CONST UMS512_OPP T618BigBin2[UMS512_BIG_OPPS] = {
  { 1228800,  750000 },
  { 1482000,  850000 },
  { 1536000,  870000 },
  { 1742000,  950000 },
  { 1872000, 1000000 },
  { 2002000, 1050000 },
};

/* MPLL tuning tables (icp, postdiv, n). */
STATIC CONST UMS512_MPLL_ENTRY Mpll0Tbl[] = {
  { 5, 0, 0x4D },
  { 5, 0, 0x4D },
  { 5, 0, 0x4D },
};

STATIC CONST UMS512_MPLL_ENTRY Mpll1Tbl[] = {
  { 4, 0, 0x46 },
  { 4, 0, 0x48 },
  { 5, 0, 0x4D },
  { 5, 0, 0x4D },
  { 5, 0, 0x4D },
  { 5, 0, 0x4D },
};

STATIC CONST UMS512_MPLL_ENTRY Mpll2Tbl[] = {
  { 0, 0, 0x27 },
  { 0, 0, 0x2B },
  { 1, 0, 0x2F },
  { 1, 0, 0x33 },
  { 2, 0, 0x36 },
};

/* Host frequency map tables. */
STATIC CONST UMS512_HOST_ROW T618LitRowsBin1[UMS512_LIT_ROWS] = {
  { 0, 0, 0, 0, 0, 0, 0 },
  { 1, 1, 0, 1, 1, 1, 0 },
  { 2, 1, 0, 2, 1, 1, 0 },
  { 3, 0, 0, 2, 1, 1, 0 },
  { 3, 0, 0, 3, 1, 1, 1 },
  { 1, 0, 0, 4, 1, 1, 0 },
  { 3, 0, 1, 5, 4, 4, 2 },
  { 2, 0, 2, 6, 4, 4, 0 },
  { 3, 0, 3, 7, 4, 5, 3 },
  { 3, 0, 4, 8, 4, 5, 4 },
  { 3, 0, 5, 9, 5, 5, 5 },
};

STATIC CONST UMS512_HOST_ROW T618LitRowsBin2[UMS512_LIT_ROWS] = {
  { 0, 0, 0, 0, 0, 0, 0 },
  { 1, 1, 0, 1, 1, 1, 0 },
  { 2, 1, 0, 2, 1, 1, 0 },
  { 3, 0, 0, 2, 1, 1, 0 },
  { 3, 0, 0, 3, 1, 1, 1 },
  { 1, 0, 1, 4, 1, 1, 0 },
  { 3, 0, 2, 5, 4, 4, 2 },
  { 2, 0, 3, 6, 4, 4, 0 },
  { 3, 0, 4, 7, 4, 5, 3 },
  { 3, 0, 5, 8, 4, 5, 4 },
  { 3, 0, 6, 9, 5, 5, 5 },
};

STATIC CONST UMS512_HOST_ROW T618BigRows[UMS512_BIG_ROWS] = {
  { 0, 0, 0, 0, 0, 0, 0 },
  { 1, 0, 0, 3, 1, 1, 0 },
  { 3, 0, 1, 5, 4, 4, 0 },
  { 2, 0, 2, 6, 4, 4, 0 },
  { 3, 0, 3, 7, 4, 5, 1 },
  { 3, 0, 4, 8, 4, 5, 3 },
  { 3, 0, 5, 9, 5, 5, 4 },
};

STATIC CONST UMS512_SCU_ROW T618ScuRowsBin1[UMS512_SCU_ROWS] = {
  { 0, 0, 0, 0, 0 },
  { 3, 0, 0, 1, 0 },
  { 3, 0, 0, 1, 1 },
  { 1, 0, 0, 1, 0 },
  { 3, 0, 0, 1, 2 },
  { 3, 0, 1, 1, 3 },
  { 3, 0, 2, 1, 4 },
  { 3, 0, 3, 1, 5 },
  { 3, 0, 4, 1, 6 },
  { 3, 0, 5, 1, 7 },
};

STATIC CONST UMS512_SCU_ROW T618ScuRowsBin2[UMS512_SCU_ROWS] = {
  { 0, 0, 0, 0, 0 },
  { 3, 0, 0, 1, 0 },
  { 3, 0, 0, 1, 1 },
  { 1, 0, 0, 1, 0 },
  { 3, 0, 1, 1, 2 },
  { 3, 0, 2, 1, 3 },
  { 3, 0, 3, 1, 4 },
  { 3, 0, 4, 1, 5 },
  { 3, 0, 5, 1, 6 },
  { 3, 0, 6, 1, 7 },
};

STATIC CONST UMS512_SLAVE_ROW T618PeriRowsBin1[UMS512_PERI_ROWS] = {
  { 0, 0, 0 },
  { 1, 0, 0 },
  { 2, 1, 1 },
  { 3, 1, 1 },
  { 2, 0, 1 },
  { 3, 0, 5 },
};

STATIC CONST UMS512_SLAVE_ROW T618PeriRowsBin2[UMS512_PERI_ROWS] = {
  { 0, 0, 0 },
  { 1, 0, 0 },
  { 2, 1, 2 },
  { 3, 1, 2 },
  { 2, 0, 2 },
  { 3, 0, 6 },
};

STATIC CONST UMS512_SLAVE_ROW T618GicRowsBin1[UMS512_GIC_ROWS] = {
  { 0, 0, 0 },
  { 1, 0, 0 },
  { 2, 1, 1 },
  { 3, 1, 1 },
  { 2, 0, 1 },
  { 3, 0, 1 },
};

STATIC CONST UMS512_SLAVE_ROW T618GicRowsBin2[UMS512_GIC_ROWS] = {
  { 0, 0, 0 },
  { 1, 0, 0 },
  { 2, 1, 2 },
  { 3, 1, 2 },
  { 2, 0, 2 },
  { 3, 0, 2 },
};

STATIC CONST UMS512_REG_FIELD Cpu0GradeFields[UMS512_MAX_VOLT_GRADES] = {
  { TOP_DVFS_CPU0_VOL_GRADE0,  0, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE0,  9, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE0, 18, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE1,  0, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE1,  9, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE1, 18, 0x1FF },
  { TOP_DVFS_CPU0_VOL_GRADE2,  0, 0x1FF },
};

STATIC CONST UMS512_REG_FIELD Cpu1GradeFields[UMS512_BIG_OPPS] = {
  { TOP_DVFS_CPU1_I2C_GRADE0,  0, 0x7F },
  { TOP_DVFS_CPU1_I2C_GRADE0,  7, 0x7F },
  { TOP_DVFS_CPU1_I2C_GRADE0, 14, 0x7F },
  { TOP_DVFS_CPU1_I2C_GRADE0, 21, 0x7F },
  { TOP_DVFS_CPU1_I2C_GRADE1,  0, 0x7F },
  { TOP_DVFS_CPU1_I2C_GRADE1,  7, 0x7F },
};

STATIC CONST UMS512_REG_FIELD Cpu0UpDlyFields[UMS512_MAX_VOLT_GRADES] = {
  { TOP_DVFS_CPU0_UP_DLY0,  0, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY0, 16, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY1,  0, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY1, 16, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY2,  0, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY2, 16, 0xFFFF },
  { TOP_DVFS_CPU0_UP_DLY3,  0, 0xFFFF },
};

STATIC CONST UMS512_REG_FIELD Cpu0DnDlyFields[UMS512_MAX_VOLT_GRADES] = {
  { TOP_DVFS_CPU0_DN_DLY0,  0, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY0, 16, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY1,  0, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY1, 16, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY2,  0, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY2, 16, 0xFFFF },
  { TOP_DVFS_CPU0_DN_DLY3,  0, 0xFFFF },
};

STATIC CONST UMS512_REG_FIELD Cpu1UpDlyFields[UMS512_MAX_VOLT_GRADES] = {
  { TOP_DVFS_CPU1_UP_DLY0,  0, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY0, 16, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY1,  0, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY1, 16, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY2,  0, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY2, 16, 0xFFFF },
  { TOP_DVFS_CPU1_UP_DLY3,  0, 0xFFFF },
};

STATIC CONST UMS512_REG_FIELD Cpu1DnDlyFields[UMS512_MAX_VOLT_GRADES] = {
  { TOP_DVFS_CPU1_DN_DLY0,  0, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY0, 16, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY1,  0, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY1, 16, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY2,  0, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY2, 16, 0xFFFF },
  { TOP_DVFS_CPU1_DN_DLY3,  0, 0xFFFF },
};

STATIC VOID
DvfsUpdateBits (
  IN UINTN  Base,
  IN UINT32 Offset,
  IN UINT32 Mask,
  IN UINT32 Value
  )
{
  UINT32 Reg;

  Reg  = MmioRead32 (Base + Offset);
  Reg  = (Reg & ~Mask) | (Value & Mask);
  MmioWrite32 (Base + Offset, Reg);
}

STATIC VOID
WriteMpllTable (
  IN UINTN              Base,
  IN UINT32             Ctrl0,
  IN CONST UMS512_MPLL_ENTRY *Tbl,
  IN UINTN              Count
  )
{
  UINTN  Index;
  UINT32 Val;

  for (Index = 0; Index < Count; Index++) {
    Val = (Tbl[Index].Icp & 0x7U) |
          ((UINT32)(Tbl[Index].PostDiv & 0x1U) << 3) |
          ((UINT32)(Tbl[Index].N & 0x7FFU) << 4);
    DvfsUpdateBits (Base, Ctrl0 + (UINT32)(Index * 4), MPLL_ENTRY_MASK, Val);
  }
}

STATIC UINTN
CollectUniqueGrades (
  IN CONST UMS512_OPP *Opps,
  IN UINTN             NOpps,
  OUT UINT32           *Grades,
  IN UINTN             MaxGrades
  )
{
  UINTN Index;
  UINTN Count;

  Count = 0;
  for (Index = 0; Index < NOpps; Index++) {
    if (Count == 0 || Grades[Count - 1] != Opps[Index].VoltUv) {
      if (Count >= MaxGrades) {
        break;
      }
      Grades[Count++] = Opps[Index].VoltUv;
    }
  }
  return Count;
}

STATIC VOID
WriteDelayFields (
  IN UINTN                  Base,
  IN CONST UMS512_REG_FIELD *UpFields,
  IN CONST UMS512_REG_FIELD *DnFields,
  IN CONST UINT16           *StaticUp,
  IN CONST UINT16           *StaticDn,
  IN UINTN                  NFields
  )
{
  UINTN Index;

  for (Index = 0; Index < NFields; Index++) {
    DvfsUpdateBits (
      Base, UpFields[Index].Reg,
      UpFields[Index].Mask << UpFields[Index].Shift,
      (UINT32)StaticUp[Index] << UpFields[Index].Shift
      );
    DvfsUpdateBits (
      Base, DnFields[Index].Reg,
      DnFields[Index].Mask << DnFields[Index].Shift,
      (UINT32)StaticDn[Index] << DnFields[Index].Shift
      );
  }
}

STATIC VOID
WriteDcdcDelays (
  IN UINTN                  Base,
  IN CONST UMS512_REG_FIELD *UpFields,
  IN CONST UMS512_REG_FIELD *DnFields,
  IN CONST UINT32           *Grades,
  IN UINTN                  NGrades,
  IN UINT32                 SlewUvUs,
  IN UINT32                 MarginUs,
  IN UINT32                 ModClkKhz
  )
{
  UINTN  Index;
  UINTN  J;
  UINTN  Span;
  UINT32 MaxDiff;
  UINT32 Diff;
  UINT64 Cycles;
  UINT32 Val;

  for (Index = 0; Index < NGrades; Index++) {
    if (Index == (NGrades - 1U)) {
      MaxDiff = 0;
    } else {
      Span = Index + 1U;
      MaxDiff = 0;
      for (J = 0; J + Span < NGrades; J++) {
        Diff = Grades[J + Span] - Grades[J];
        if (Diff > MaxDiff) {
          MaxDiff = Diff;
        }
      }
    }

    Cycles = ((UINT64)(MaxDiff / SlewUvUs + MarginUs) * ModClkKhz) / 1000;
    Val    = (UINT32)MIN (Cycles, 0xFFFFULL);

    DvfsUpdateBits (
      Base,
      UpFields[Index].Reg,
      UpFields[Index].Mask << UpFields[Index].Shift,
      (Val & UpFields[Index].Mask) << UpFields[Index].Shift
      );
    DvfsUpdateBits (
      Base,
      DnFields[Index].Reg,
      DnFields[Index].Mask << DnFields[Index].Shift,
      (Val & DnFields[Index].Mask) << DnFields[Index].Shift
      );
  }
}

STATIC CONST UINT16 Cpu0StaticUp[UMS512_MAX_VOLT_GRADES] = {
  0x0600, 0x0A00, 0x0F00, 0x1400, 0x1900, 0x1E00, 0x2300
};
STATIC CONST UINT16 Cpu0StaticDn[UMS512_MAX_VOLT_GRADES] = {
  0x0600, 0x0A00, 0x0F00, 0x1400, 0x1900, 0x1E00, 0x2300
};
STATIC CONST UINT16 Cpu1StaticUp[UMS512_MAX_VOLT_GRADES] = {
  0x1600, 0x1A00, 0x1F00, 0x2400, 0x2900, 0x2E00, 0x3300
};
STATIC CONST UINT16 Cpu1StaticDn[UMS512_MAX_VOLT_GRADES] = {
  0x0600, 0x0A00, 0x0F00, 0x1400, 0x1900, 0x1E00, 0x2300
};

STATIC VOID
WriteMapTables (
  IN BOOLEAN LitBin1
  )
{
  CONST UMS512_HOST_ROW  *LitRows;
  CONST UMS512_SCU_ROW   *ScuRows;
  CONST UMS512_SLAVE_ROW *PeriRows;
  CONST UMS512_SLAVE_ROW *GicRows;
  UINTN                  Index;
  UINT32                 Val;

  if (LitBin1) {
    LitRows  = T618LitRowsBin1;
    ScuRows  = T618ScuRowsBin1;
    PeriRows = T618PeriRowsBin1;
    GicRows  = T618GicRowsBin1;
  } else {
    LitRows  = T618LitRowsBin2;
    ScuRows  = T618ScuRowsBin2;
    PeriRows = T618PeriRowsBin2;
    GicRows  = T618GicRowsBin2;
  }

  for (Index = 0; Index < UMS512_LIT_ROWS; Index++) {
    Val = (UINT32)(LitRows[Index].Sel & 0x3U) |
          ((UINT32)(LitRows[Index].Div & 0x7U) << 2) |
          ((UINT32)(LitRows[Index].Scu & 0xFU) << 5) |
          ((UINT32)(LitRows[Index].Peri & 0x7U) << 9) |
          ((UINT32)(LitRows[Index].Mpll & 0x7U) << 12) |
          ((UINT32)(LitRows[Index].Vol & 0x7U) << 15) |
          ((UINT32)(LitRows[Index].Gic & 0x7U) << 18);
    MmioWrite32 (CPUDVFS_BASE + CPUDVFS_LIT_TBL_BASE + (UINT32)(Index * 4), Val);
  }

  for (Index = 0; Index < UMS512_BIG_ROWS; Index++) {
    Val = (UINT32)(T618BigRows[Index].Sel & 0x3U) |
          ((UINT32)(T618BigRows[Index].Div & 0x7U) << 2) |
          ((UINT32)(T618BigRows[Index].Scu & 0xFU) << 5) |
          ((UINT32)(T618BigRows[Index].Peri & 0x7U) << 9) |
          ((UINT32)(T618BigRows[Index].Mpll & 0x7U) << 12) |
          ((UINT32)(T618BigRows[Index].Vol & 0x7U) << 15) |
          ((UINT32)(T618BigRows[Index].Gic & 0x7U) << 21);
    MmioWrite32 (CPUDVFS_BASE + CPUDVFS_BIG_TBL_BASE + (UINT32)(Index * 4), Val);
  }

  for (Index = 0; Index < UMS512_SCU_ROWS; Index++) {
    Val = (UINT32)(ScuRows[Index].Sel & 0x3U) |
          ((UINT32)(ScuRows[Index].Div & 0x7U) << 2) |
          ((UINT32)(ScuRows[Index].DivAce & 0x7U) << 5) |
          ((UINT32)(ScuRows[Index].Mpll & 0x7U) << 8) |
          ((UINT32)(ScuRows[Index].Vol & 0x7U) << 11);
    MmioWrite32 (CPUDVFS_BASE + CPUDVFS_SCU_TBL_BASE + (UINT32)(Index * 4), Val);
  }

  for (Index = 0; Index < UMS512_PERI_ROWS; Index++) {
    Val = (UINT32)(PeriRows[Index].Sel & 0x3U) |
          ((UINT32)(PeriRows[Index].Div & 0x7U) << 2) |
          ((UINT32)(PeriRows[Index].Vol & 0x7U) << 5);
    MmioWrite32 (CPUDVFS_BASE + CPUDVFS_PERI_TBL_BASE + (UINT32)(Index * 4), Val);
  }

  for (Index = 0; Index < UMS512_GIC_ROWS; Index++) {
    Val = (UINT32)(GicRows[Index].Sel & 0x3U) |
          ((UINT32)(GicRows[Index].Div & 0x7U) << 2) |
          ((UINT32)(GicRows[Index].Vol & 0x7U) << 5);
    MmioWrite32 (CPUDVFS_BASE + CPUDVFS_GIC_TBL_BASE + (UINT32)(Index * 4), Val);
  }
}

STATIC VOID
InitDcdcs (
  IN CONST UMS512_OPP *LitOpps,
  IN UINTN             NLitOpps,
  IN CONST UMS512_OPP *BigOpps,
  IN UINTN             NBigOpps
  )
{
  UINT32 Cpu0Grades[UMS512_MAX_VOLT_GRADES];
  UINT32 Cpu1Grades[UMS512_BIG_OPPS];
  UINTN  NCpu0;
  UINTN  NCpu1;
  UINTN  Index;
  UINT32 VoltUv;
  UINT32 Code;

  NCpu0 = CollectUniqueGrades (LitOpps, NLitOpps, Cpu0Grades, ARRAY_SIZE (Cpu0Grades));
  NCpu1 = CollectUniqueGrades (BigOpps, NBigOpps, Cpu1Grades, ARRAY_SIZE (Cpu1Grades));
  ASSERT (NCpu0 != 0 && NCpu1 != 0);
  DvfsLog ("dcdc: grades cpu0=%u cpu1=%u\r\n", NCpu0, NCpu1);

  /* Select external I2C regulator (FAN53555) for DCDC_CPU1. */
  DvfsLog ("dcdc: supply_sel\r\n");
  DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU1_SUPPLY_SEL,
                  TOP_DVFS_CPU1_I2C_SEL, TOP_DVFS_CPU1_I2C_SEL);

  /*
   * The DCDC_CPU1 I2C channel never completes its handshake (STATE_I2C
   * parks at 4 = V_UP_HDSK_0), which stalls the big-cluster frequency
   * transition.  Bypass the voltage-meet wait: the FAN53555 rail powers
   * up at its top voltage grade, enough for 2002 MHz.  Confirmed working
   * on the external gta8 Linux port (beebono/rg-rotate-linux).
   */
  DvfsLog ("dcdc: cpu1 vol_meet_byp\r\n");
  DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU1_VOL_MEET_BYP,
                  TOP_DVFS_CPU1_VOL_MEET_BYP_EN, TOP_DVFS_CPU1_VOL_MEET_BYP_EN);

  DvfsLog ("dcdc: cpu0 grades\r\n");
  for (Index = 0; Index < ARRAY_SIZE (Cpu0GradeFields); Index++) {
    VoltUv = Cpu0Grades[MIN (Index, NCpu0 - 1)];
    Code   = (VoltUv - CPU0_PMIC_BASE_UV + CPU0_PMIC_STEP_UV - 1) / CPU0_PMIC_STEP_UV;
    DvfsUpdateBits (
      TOP_DVFS_BASE,
      Cpu0GradeFields[Index].Reg,
      Cpu0GradeFields[Index].Mask << Cpu0GradeFields[Index].Shift,
      (Code & Cpu0GradeFields[Index].Mask) << Cpu0GradeFields[Index].Shift
      );
  }

  DvfsLog ("dcdc: cpu1 grades\r\n");
  for (Index = 0; Index < ARRAY_SIZE (Cpu1GradeFields); Index++) {
    VoltUv = Cpu1Grades[MIN (Index, NCpu1 - 1)];
    Code   = (VoltUv - CPU1_PMIC_BASE_UV + CPU1_PMIC_STEP_UV - 1) / CPU1_PMIC_STEP_UV;
    Code  |= FAN53555_VSEL_FORCE_PWM;
    DvfsUpdateBits (
      TOP_DVFS_BASE,
      Cpu1GradeFields[Index].Reg,
      Cpu1GradeFields[Index].Mask << Cpu1GradeFields[Index].Shift,
      (Code & Cpu1GradeFields[Index].Mask) << Cpu1GradeFields[Index].Shift
      );
  }

  /* Coordinate initial DCDC voltage state with HW DVFS controller. */
  DvfsLog ("dcdc: judge/vol_sw\r\n");
  DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU0_CTL, TOP_DVFS_CPU0_JUDGE_MASK, 0);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_CPU0_VOL_SW, CPUDVFS_VOL_SW_MASK,
                  6U << CPUDVFS_VOL_SW_SHIFT);

  DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU1_JUDGE_REG, TOP_DVFS_CPU1_JUDGE_MASK, 0);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_CPU1_VOL_SW, CPUDVFS_VOL_SW_MASK,
                  5U << CPUDVFS_VOL_SW_SHIFT);

  DvfsLog ("dcdc: delays cpu0\r\n");
  WriteDelayFields (
    TOP_DVFS_BASE, Cpu0UpDlyFields, Cpu0DnDlyFields,
    Cpu0StaticUp, Cpu0StaticDn, ARRAY_SIZE (Cpu0UpDlyFields)
    );
  WriteDcdcDelays (
    TOP_DVFS_BASE, Cpu0UpDlyFields, Cpu0DnDlyFields,
    Cpu0Grades, NCpu0,
    CPU0_PMIC_SLEW_UV_US, CPU0_PMIC_MARGIN_US,
    UMS512_DEFAULT_MOD_CLK_KHZ
    );
  DvfsLog ("dcdc: delays cpu1\r\n");
  WriteDelayFields (
    TOP_DVFS_BASE, Cpu1UpDlyFields, Cpu1DnDlyFields,
    Cpu1StaticUp, Cpu1StaticDn, ARRAY_SIZE (Cpu1UpDlyFields)
    );
  WriteDcdcDelays (
    TOP_DVFS_BASE, Cpu1UpDlyFields, Cpu1DnDlyFields,
    Cpu1Grades, NCpu1,
    CPU1_PMIC_SLEW_UV_US, CPU1_PMIC_MARGIN_US,
    UMS512_DEFAULT_MOD_CLK_KHZ
    );

  /* Block DCDC power-down until DVFS finishes voltage transitions. */
  DvfsLog ("dcdc: pmu block + idle vol\r\n");
  DvfsUpdateBits (PMU_APB_BASE, PMU_DVFS_BLK_SD_REG,
                  PMU_DVFS_BLK_CPU0 | PMU_DVFS_BLK_CPU1,
                  PMU_DVFS_BLK_CPU0 | PMU_DVFS_BLK_CPU1);

  /* Idle voltage must be max grade when DFS idle is disabled. */
  DvfsUpdateBits (
    TOP_DVFS_BASE, TOP_DVFS_IDLE_VOL_REG, TOP_DVFS_IDLE_VOL_MASK,
    (((UINT32)(NCpu0 - 1)) << TOP_DVFS_CPU0_IDLE_VOL_SHIFT) |
    (((UINT32)(NCpu1 - 1)) << TOP_DVFS_CPU1_IDLE_VOL_SHIFT)
    );
}

STATIC VOID
DvfsDumpState (
  IN CONST CHAR8 *Tag
  )
{
  DvfsLog (
    "%a: aonclk=%08x aonapb=%08x top68=%08x top94=%08x top98=%08x top150=%08x top120=%08x top16c=%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (AON_CLK_BASE + 0x2D8U),
    (UINTN)MmioRead32 (AON_APB_BASE + 0x0004U),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_CTL),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_CTL),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_VOL_MEET_BYP),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_SUBSYS_TUNE_CTL),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_SUPPLY_SEL),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_IDLE_VOL_REG)
    );
  DvfsLog (
    "%a: cpu0vol=%08x cpu1vol=%08x litidx=%08x bigidx=%08x scuidx=%08x auto=%08x idle=%08x mpll=%08x/%08x/%08x pmu4fc=%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_CPU0_VOL_SW),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_CPU1_VOL_SW),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_LIT_WORK_IDX),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_BIG_WORK_IDX),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_SCU_WORK_IDX),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_AUTO_TUNE_EN),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_DFS_IDLE_DISABLE),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_MPLL0_CTL),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_MPLL1_CTL),
    (UINTN)MmioRead32 (CPUDVFS_BASE + CPUDVFS_MPLL2_CTL),
    (UINTN)MmioRead32 (PMU_APB_BASE + PMU_DVFS_BLK_SD_REG)
    );
  DvfsLog (
    "%a: aoneb2=%08x i2cmux=%08x i2c_ctl=%08x st=%08x hwctl=%08x chnl0=%08x dbg1=%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (AON_APB_BASE + 0x0008U),
    (UINTN)MmioRead32 (AON_CLK_BASE + 0x027CU),
    (UINTN)MmioRead32 (0x32060000U + 0x0000U),
    (UINTN)MmioRead32 (0x32060000U + 0x0014U),
    (UINTN)MmioRead32 (0x32060000U + 0x0030U),
    (UINTN)MmioRead32 (0x32060000U + 0x0060U),
    (UINTN)MmioRead32 (0x32060000U + 0x0148U)
    );
  DvfsLog (
    "%a: g0=%08x g1=%08x g2=%08x g3=%08x g4=%08x g5=%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_VOL_GRADE0),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_VOL_GRADE1),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_VOL_GRADE2),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_I2C_GRADE0),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_I2C_GRADE1),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_JUDGE_REG)
    );
  DvfsLog (
    "%a: st70=%08x st9c=%08x st44=%08x st4c=%08x top138=%08x c38=%08x c3c=%08x c40=%08x c30=%08x c34=%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_ADI_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_I2C_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_SUBSYS_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_SUBSYS_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_JUDGE_REG),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x38U),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x3CU),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x40U),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x30U),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x34U)
    );
  DvfsLog (
    "%a: adi_en=%08x adi_en1=%08x adi_a2=%08x adi_a3=%08x adi_sts=%08x gssi=%08x i2c_dvd=%08x/%08x/%08x\r\n",
    Tag,
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN1),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (2)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (3)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + 0x34U),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_GSSI_CFG0),
    (UINTN)MmioRead32 (0x32060000U + 0x20U),
    (UINTN)MmioRead32 (0x32060000U + 0x24U),
    (UINTN)MmioRead32 (0x32060000U + 0x28U)
    );
}

STATIC VOID
DvfsDumpBrief (
  IN CONST CHAR8 *Tag,
  IN UINTN       Iter
  )
{
  DvfsLog (
    "%a[%u]: t68=%08x t138=%08x st70=%08x st9c=%08x st44=%08x st4c=%08x lit=%02x big=%02x scu=%02x c38=%08x c3c=%08x c40=%08x\r\n",
    Tag,
    Iter,
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_CTL),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_JUDGE_REG),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_ADI_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_I2C_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU0_SUBSYS_STATE),
    (UINTN)MmioRead32 (TOP_DVFS_BASE + TOP_DVFS_CPU1_SUBSYS_STATE),
    (UINTN)(MmioRead32 (CPUDVFS_BASE + CPUDVFS_LIT_WORK_IDX) & 0xFU),
    (UINTN)(MmioRead32 (CPUDVFS_BASE + CPUDVFS_BIG_WORK_IDX) & 0xFU),
    (UINTN)(MmioRead32 (CPUDVFS_BASE + CPUDVFS_SCU_WORK_IDX) & 0xFU),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x38U),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x3CU),
    (UINTN)MmioRead32 (CPUDVFS_BASE + 0x40U)
    );
}

STATIC VOID
InitAdiHwChannels (
  VOID
  )
{
  UINTN  Index;
  UINT32 Val;
  UINT32 En;
  UINT32 En1;
  UINT32 Channel;

  DvfsLog (
    "adi: pre pril=%08x prih=%08x cfg0=%08x en=%08x en1=%08x a2=%08x a3=%08x sts=%08x\r\n",
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_PRIL),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_PRIH),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_GSSI_CFG0),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN1),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (2)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (3)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + 0x34U)
    );

  MmioWrite32 (SPRD_ADI_BASE + ADI_REG_CHN_PRIL, 0);
  MmioWrite32 (SPRD_ADI_BASE + ADI_REG_CHN_PRIH, 0);

  Val = MmioRead32 (SPRD_ADI_BASE + ADI_REG_GSSI_CFG0);
  Val &= ~ADI_BIT_CLK_ALL_ON;
  MmioWrite32 (SPRD_ADI_BASE + ADI_REG_GSSI_CFG0, Val);

  En  = MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN);
  En1 = MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN1);
  for (Index = 0; Index < ARRAY_SIZE (mAdiHwChannels); Index++) {
    Channel = mAdiHwChannels[Index].Channel;
    if (Channel < 2U) {
      continue;
    }
    MmioWrite32 (
      SPRD_ADI_BASE + ADI_REG_CHN_ADDR (Channel),
      mAdiHwChannels[Index].Config
      );
    if (Channel < 32U) {
      En |= (1U << Channel);
    } else {
      En1 |= (1U << (Channel - 32U));
    }
  }
  MmioWrite32 (SPRD_ADI_BASE + ADI_REG_CHN_EN, En);
  MmioWrite32 (SPRD_ADI_BASE + ADI_REG_CHN_EN1, En1);

  DvfsLog (
    "adi: post cfg0=%08x en=%08x en1=%08x a2=%08x a3=%08x sts=%08x\r\n",
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_GSSI_CFG0),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_EN1),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (2)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + ADI_REG_CHN_ADDR (3)),
    (UINTN)MmioRead32 (SPRD_ADI_BASE + 0x34U)
    );
}

STATIC VOID
InitMplls (
  VOID
  )
{
  UINTN  Index;
  UINT32 Ctrl0;
  UINT32 Reg;

  DvfsLog ("mpll: relock_pd\r\n");
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_MPLL0_CTL,
                  CPUDVFS_MPLL_RELOCK_PD_EN, CPUDVFS_MPLL_RELOCK_PD_EN);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_MPLL1_CTL,
                  CPUDVFS_MPLL_RELOCK_PD_EN, CPUDVFS_MPLL_RELOCK_PD_EN);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_MPLL2_CTL,
                  CPUDVFS_MPLL_RELOCK_PD_EN, CPUDVFS_MPLL_RELOCK_PD_EN);

  /* Hand MPLL POST_DIV/ICP/N tuning over to hardware DVFS. */
  DvfsLog ("mpll: reset masks\r\n");
  DvfsUpdateBits (ANLG_G3_BASE, ANLG_G3_MPLL0_RST, MPLL_RST_MASK_G23_01, 0);
  DvfsUpdateBits (ANLG_G2_BASE, ANLG_G2_MPLL1_RST, MPLL_RST_MASK_G23_01, 0);
  DvfsUpdateBits (ANLG_G3_BASE, ANLG_G3_MPLL2_RST, MPLL_RST_MASK_MPLL2, 0);

  DvfsLog ("mpll: tables\r\n");
  WriteMpllTable (ANLG_G3_BASE, ANLG_G3_MPLL0_CTRL0,
                  Mpll0Tbl, ARRAY_SIZE (Mpll0Tbl));
  WriteMpllTable (ANLG_G2_BASE, ANLG_G2_MPLL1_CTRL0,
                  Mpll1Tbl, ARRAY_SIZE (Mpll1Tbl));
  WriteMpllTable (ANLG_G3_BASE, ANLG_G3_MPLL2_CTRL0,
                  Mpll2Tbl, ARRAY_SIZE (Mpll2Tbl));
  DvfsLog ("mpll: done\r\n");
  for (Index = 0; Index < 3; Index++) {
    if (Index == 0) {
      Ctrl0 = ANLG_G3_MPLL0_CTRL0;
      Reg   = (UINT32)ANLG_G3_BASE;
    } else if (Index == 1) {
      Ctrl0 = ANLG_G2_MPLL1_CTRL0;
      Reg   = (UINT32)ANLG_G2_BASE;
    } else {
      Ctrl0 = ANLG_G3_MPLL2_CTRL0;
      Reg   = (UINT32)ANLG_G3_BASE;
    }
    DvfsLog (
      "mpll: tbl%u[0..2]=%08x %08x %08x\r\n",
      (UINTN)Index,
      (UINTN)MmioRead32 (Reg + Ctrl0),
      (UINTN)MmioRead32 (Reg + Ctrl0 + 4U),
      (UINTN)MmioRead32 (Reg + Ctrl0 + 8U)
      );
  }
}

STATIC VOID
InitHardwareDvfs (
  IN CONST UMS512_OPP *LitOpps,
  IN UINTN             NLitOpps,
  IN CONST UMS512_OPP *BigOpps,
  IN UINTN             NBigOpps,
  IN BOOLEAN           LitBin1
  )
{
  InitAdiHwChannels ();

  /* Select twpll-128m as the top-dvfs module clock source. */
  DvfsLog ("hw: set top_dvfs mux\r\n");
  DvfsUpdateBits (AON_CLK_BASE, AON_CLK_TOP_DVFS_MUX,
                  AON_CLK_TOP_DVFS_MUX_MASK, AON_CLK_TOP_DVFS_TWPLL128);

  /* Enable the hardware DVFS block. */
  DvfsLog ("hw: enable dvfs block\r\n");
  DvfsUpdateBits (AON_APB_BASE, AON_APB_DVFS_EB_REG, AON_APB_DVFS_EB, AON_APB_DVFS_EB);

  InitMplls ();
  InitDcdcs (LitOpps, NLitOpps, BigOpps, NBigOpps);

  DvfsLog ("hw: dfs_idle_disable\r\n");
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_DFS_IDLE_DISABLE,
                  CPUDVFS_DFS_IDLE_DIS_MASK, CPUDVFS_DFS_IDLE_DIS_MASK);

  DvfsLog ("hw: map tables\r\n");
  WriteMapTables (LitBin1);

  /* Seed initial valid HW work indices before enabling auto-tuning. */
  DvfsLog ("hw: seed indices\r\n");
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_LIT_WORK_IDX, CPUDVFS_WORK_IDX_MASK, DVFS_SEED_LIT_IDX);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_BIG_WORK_IDX, CPUDVFS_WORK_IDX_MASK, DVFS_SEED_BIG_IDX);
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_SCU_WORK_IDX, CPUDVFS_WORK_IDX_MASK, DVFS_SEED_SCU_IDX);

  /* Enable slave clusters (periph, scu, gic) auto-tuning. */
  DvfsLog ("hw: auto_tune_en\r\n");
  DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_AUTO_TUNE_EN,
                  CPUDVFS_SLAVE_AUTO_TUNE_MASK, CPUDVFS_SLAVE_AUTO_TUNE_MASK);
  DvfsLog ("hw: done\r\n");
}

STATIC VOID
EnableClusterDvfs (
  IN UINTN Cluster
  )
{
  if (Cluster == 0) {
    DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU0_CTL, TOP_DVFS_CPU0_EN_N, 0);
    DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_SUBSYS_TUNE_CTL,
                    TOP_DVFS_SUBSYS_CPU0_EN_N, 0);
  } else {
    DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_CPU1_CTL, TOP_DVFS_CPU1_EN_N, 0);
    DvfsUpdateBits (TOP_DVFS_BASE, TOP_DVFS_SUBSYS_TUNE_CTL,
                    TOP_DVFS_SUBSYS_CPU1_EN_N, 0);
  }
}

EFI_STATUS
EFIAPI
SprdCpuDvfsDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINT8              LitBin;
  UINT8              BigBin;
  BOOLEAN            LitBin1;
  CONST UMS512_OPP *LitOpps;
  CONST UMS512_OPP *BigOpps;
  UINTN              NLitOpps;
  UINTN              NBigOpps;
  UINTN              Mode;
  UINTN              Index;

  mDvfsLogLen = 0;
  DvfsLog ("cppc scratch pre: %08x %08x %08x %08x %08x\r\n",
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x00U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x04U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x08U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x0CU),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x10U));
  MmioWrite32 (CPPC_SCRATCH_BASE + 0x00U, 0);
  MmioWrite32 (CPPC_SCRATCH_BASE + 0x04U, 0);
  MmioWrite32 (CPPC_SCRATCH_BASE + 0x08U, 0);
  MmioWrite32 (CPPC_SCRATCH_BASE + 0x0CU, 0);
  MmioWrite32 (CPPC_SCRATCH_BASE + 0x10U, 0);
  DvfsLog ("cppc scratch post: %08x %08x %08x %08x %08x\r\n",
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x00U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x04U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x08U),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x0CU),
           (UINTN)MmioRead32 (CPPC_SCRATCH_BASE + 0x10U));
  Mode = DvfsReadCfgMode ();
  DvfsLog ("%a mode=%u\r\n", DVFS_BUILD_ID, Mode);
  DvfsLog ("init: enter\r\n");
  DvfsDumpState ("pre");
  if (Mode == 0U) {
    DvfsLog ("init: mode 0 dry run - no register writes\r\n");
    return EFI_SUCCESS;
  }

  /* cache_efuse bytes: scu/scu-sku at 0x817, cluster0 bin at 0x81b, cluster1 at 0x81f. */
  DvfsLog ("init: reading efuse\r\n");
  LitBin = MmioRead8 (EFUSE_CLUSTER0_BIN) & 0x7U;
  BigBin = MmioRead8 (EFUSE_CLUSTER1_BIN) & 0x7U;
  DvfsLog ("init: efuse lit=%u big=%u (raw 817=%02x 81b=%02x 81f=%02x)\r\n",
           (UINTN)LitBin, (UINTN)BigBin,
           (UINTN)MmioRead8 (EFUSE_SCU_BIN),
           (UINTN)MmioRead8 (EFUSE_CLUSTER0_BIN),
           (UINTN)MmioRead8 (EFUSE_CLUSTER1_BIN));

  LitBin1  = (LitBin == 1);
  LitOpps  = LitBin1 ? T618LitBin1 : T618LitBin2;
  NLitOpps = UMS512_LIT_OPPS;
  BigOpps  = (BigBin == 1) ? T618BigBin1 : T618BigBin2;
  NBigOpps = UMS512_BIG_OPPS;

  DEBUG ((
    DEBUG_INFO,
    "SprdCpuDvfs: mode=%u bins lit=%u big=%u\n",
    Mode,
    LitBin,
    BigBin
    ));

  InitHardwareDvfs (LitOpps, NLitOpps, BigOpps, NBigOpps, LitBin1);
  DvfsDumpState ("post-hwinit");
  if (Mode == 1U) {
    DvfsLog ("init: mode 1 setup only - clusters stay disabled\r\n");
    return EFI_SUCCESS;
  }

  DvfsLog ("init: enabling cluster 0\r\n");
  EnableClusterDvfs (0);
  DvfsDumpState ("post-en0");
  DvfsLog ("init: enabling cluster 1\r\n");
  EnableClusterDvfs (1);
  DvfsDumpState ("post-en1");
  if (Mode == 2U) {
    DvfsLog ("init: mode 2 clusters enabled, seed indices only\r\n");
    gBS->Stall (10000);
    DvfsDumpState ("done");
    return EFI_SUCCESS;
  }

  if (Mode == 6U) {
    DvfsLog ("init: mode 6 lit idx -> %u, poll\r\n", DVFS_TARGET_LIT_IDX);
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_LIT_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_TARGET_LIT_IDX);
    DvfsDumpBrief ("mode6", 0);
    for (Index = 1; Index <= 30; Index++) {
      gBS->Stall (100000);
      DvfsDumpBrief ("mode6", Index);
    }
    return EFI_SUCCESS;
  }

  if (Mode == 7U) {
    DvfsLog ("init: mode 7 big idx -> %u, poll\r\n", DVFS_TARGET_BIG_IDX);
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_BIG_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_TARGET_BIG_IDX);
    DvfsDumpBrief ("mode7", 0);
    for (Index = 1; Index <= 30; Index++) {
      gBS->Stall (100000);
      DvfsDumpBrief ("mode7", Index);
    }
    return EFI_SUCCESS;
  }

  if (Mode == 8U) {
    DvfsLog ("init: mode 8 lit sweep\r\n");
    for (Index = 3; Index <= DVFS_TARGET_LIT_IDX; Index++) {
      DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_LIT_WORK_IDX,
                      CPUDVFS_WORK_IDX_MASK, Index);
      gBS->Stall (20000);
      DvfsDumpBrief ("mode8_lit", Index);
    }
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_LIT_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_SEED_LIT_IDX);
    gBS->Stall (20000);
    DvfsDumpBrief ("mode8_back", DVFS_SEED_LIT_IDX);
    return EFI_SUCCESS;
  }

  if (Mode == 9U) {
    DvfsLog ("init: mode 9 big sweep\r\n");
    for (Index = 2; Index <= DVFS_TARGET_BIG_IDX; Index++) {
      DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_BIG_WORK_IDX,
                      CPUDVFS_WORK_IDX_MASK, Index);
      gBS->Stall (20000);
      DvfsDumpBrief ("mode9_big", Index);
    }
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_BIG_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_SEED_BIG_IDX);
    gBS->Stall (20000);
    DvfsDumpBrief ("mode9_back", DVFS_SEED_BIG_IDX);
    return EFI_SUCCESS;
  }

  if (Mode == 3U || Mode == 5U) {
    DvfsLog ("init: lit work idx -> %u\r\n", DVFS_TARGET_LIT_IDX);
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_LIT_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_TARGET_LIT_IDX);
    DvfsDumpState ("post-litmax");
    gBS->Stall (1000);
  }
  if (Mode == 4U || Mode == 5U) {
    DvfsLog ("init: big work idx -> %u\r\n", DVFS_TARGET_BIG_IDX);
    DvfsUpdateBits (CPUDVFS_BASE, CPUDVFS_BIG_WORK_IDX,
                    CPUDVFS_WORK_IDX_MASK, DVFS_TARGET_BIG_IDX);
    DvfsDumpState ("post-bigmax");
    gBS->Stall (1000);
  }

  /* Let the hardware complete the first voltage/frequency transition. */
  gBS->Stall (10000);
  DvfsDumpState ("done");
  DvfsDumpBrief ("done2", Mode);
  DvfsLog ("init: complete mode=%u\r\n", Mode);

  return EFI_SUCCESS;
}
