/** @file
  PlatformMemoryMapLib for Samsung Galaxy Tab A8 10.5 (2021) - gta8 / SM-X200
  SoC: Unisoc UMS512 (Tiger T618), 4 GiB RAM (2 GiB below + 2 GiB above 4 GiB).

  Derived from Silicon/Spreadtrum/ums512/Library/PlatformMemoryMapLib.

  The reserved regions below follow the mainline device tree
  (arch/arm64/boot/dts/sprd/ums512-samsung-gta8.dts):
    - ddrbist / sysdumpinfo / rebootescrow
    - audio DMA / dump / fixed pools, SIPC + PM sys (sensorhub), AudioDSP
    - CP modem, sec_debug, ss_plog, IQ (TEE), SML, TOS, SHM
    - LK splash framebuffer at 0x9E000000 (1200x1920x4 = 0x900000, carveout 0x9E4000)
    - TrustZone-firewalled SVP/DRM, FaceID and VDSP carveouts
    - display CMA framebuffer, writeback and ramoops carveouts
    - high-memory debug reservation at 0x1_0000_0000

  NOTE: keep in sync with the device tree / stock FDT when those change.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/PlatformMemoryMapLib.h>

static ARM_MEMORY_REGION_DESCRIPTOR_EX gDeviceMemoryDescriptorEx[] = {
    /* Name               Address     Length      HobOption  ResourceAttribute    ArmAttributes
                                                          ResourceType          MemoryType */

    /* Register regions */
    /* cache_efuse SRAM: CPU DVFS speed bins at 0x817 (scu), 0x81b (cluster0), 0x81f (cluster1). */
    {"EFUSE_CACHE",       0x00000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"GICD",              0x12000000, 0x00020000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"GICR",              0x12040000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"APMA_DMA",          0x20000000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_AHB",            0x20100000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_CLK_EXT",        0x20200000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"DPU",               0x20300000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"DSI",               0x20400000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_EIC",            0x32020000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_EIC_BANK1",      0x32030000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_GPIO",           0x32070000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AON_I2C",           0x32060000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    /* ADI: mapped as MMIO.  Gta8ResetSystemLib's constructor adds the
       EFI_MEMORY_RUNTIME attribute so Windows maps the whole 1 MiB window
       as device memory and calls UEFI ResetSystem with a valid mapping. */
    {"ADI",               0x32100000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_EIC_BANK2",      0x32230000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_EFUSE",          0x32240000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_EIC_BANK3",      0x32270000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"TOP_DVFS/CPUDVFS",  0x322A0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"WATCHDOG",          0x322F0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AON_CLK",           0x32080000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"ANA_G2",            0x323B0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"ANA_G3/RPLL",       0x323C0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AON_APB",           0x327D0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"PMU_APB",           0x327E0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"PINCTRL",           0x32450000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AGMA_DMA",          0x33580000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"USB",               0x5FFF0000, 0x00002000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"UART0/WCN",         0x70000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"UART1/DEBUG",       0x70100000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_I2C0",           0x70300000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_I2C1",           0x70400000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_I2C2",           0x70500000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_I2C3",           0x70600000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_I2C4",           0x70700000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"SPI2",              0x70A00000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"AP_APB",            0x71000000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"SDIO0/EMMC",        0x71400000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},

    /* ---- DDR below 4 GiB (0x80000000 - 0x1_00000000) ---- */

    /* Low RAM: ddrbist (4K) + sysdumpinfo (4K) reserved at 0x80000000 */
    {"DDRBist (FW)",      0x80000000, 0x00001000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"SysDumpInfo (FW)",  0x80001000, 0x00001000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Low RAM A",         0x80002000, 0x01FEE000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},
    {"RebootEscrow (FW)", 0x81FF0000, 0x00010000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Low RAM B",         0x82000000, 0x03700000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},

    /* UEFI runtime data/code (must stay at these addresses) */
    {"Runtime Data",      0x85700000, 0x00080000, AddMem, SYS_MEM, SYS_MEM_CAP, RtData, WRITE_BACK_XN},
    {"Runtime Code",      0x85780000, 0x00080000, AddMem, SYS_MEM, SYS_MEM_CAP, RtCode, WRITE_BACK_XN},
    {"Main RAM 0",        0x85800000, 0x01C00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* Audio DMA (0x87500000, 2M), dump (0x87700000) and fixed pool (0x87780000) */
    {"Audio reserved (FW)",    0x87400000, 0x00400000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"SIPC reserved (FW)",     0x87800000, 0x00800000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    /* PM system, SIPC PM/SS (0x88000000 - 0x88380000) within the sensorhub window */
    {"SensorHub reserved (FW)",0x88000000, 0x01000000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"AudioDSP reserved (FW)", 0x89000000, 0x00600000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    /* CP modem runs 0x89600000 - 0x8EB00000 (0x5500000) */
    {"CP reserved (FW)",       0x89600000, 0x05500000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 1A",            0x8EB00000, 0x00500000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},
    {"SecDebug reserved (FW)", 0x8F000000, 0x00900000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"SS Plog reserved (FW)",  0x8F900000, 0x00200000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 1B",            0x8FB00000, 0x00500000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},

    {"IQ reserved (FW)",     0x90000000, 0x04000000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"SML reserved (FW)",    0x94000000, 0x00040000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"TOS reserved (FW)",    0x94040000, 0x05FC0000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"SHM reserved (FW)",    0x9A000000, 0x00100000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 2",           0x9A100000, 0x03F00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},

    /* LK splash framebuffer: 1200x1920 ARGB8888 at 0x9E000000 (0x9E4000 carveout) */
    {"FrameBuffer",          0x9E000000, 0x01000000, AddMem, MEM_RES, WRITE_COMBINEABLE, Reserv, WRITE_THROUGH_XN},

    /* UEFI firmware private region 0x9F000000 - 0xA0000000 */
    {"Pre-FV RAM",           0x9F000000, 0x00800000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"FV Region",            0x9F800000, 0x00400000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"UEFI FD",              0x9FC00000, 0x00300000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
    {"SEC Heap",             0x9FF00000, 0x0008C000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"CPU Vectors",          0x9FF8C000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
    {"MMU PageTables",       0x9FF8D000, 0x00003000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"UEFI Stack",           0x9FF90000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"Free RSRV1",           0x9FFD0000, 0x00012000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    /* CPPC scratch page: exposed as MMIO (not RAM) so Windows ARM64 can map
       it uncached via MmMapIoSpaceEx for the _CPC SystemMemory registers. */
    {"CPPC Scratch",         0x9FFE2000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
    {"Free RSRV2",           0x9FFE3000, 0x0001C000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"Info Blk",             0x9FFFF000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},

    /* DXE heap 0xA0000000 - 0xCE000000, UEFI FD at 0xCE000000 (16 MiB for gta8) */
    {"DXE Heap",             0xA0000000, 0x2E000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"UEFI FD (High)",       0xCE000000, 0x01000000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
    {"Main RAM 2C",          0xCF000000, 0x01000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* ---- RAM 0xD0000000 - 0x1_00000000 with gta8 TZ/display carveouts ---- */
    {"Main RAM 3A",          0xD0000000, 0x132AE000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    /* SVP/DRM TrustZone-firewalled carveout 0xE32AE000 - 0xEFAAE000 */
    {"SVP/DRM reserved (FW)",0xE32AE000, 0x0C800000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    /* FaceID TrustZone-firewalled carveout 0xEFAAE000 - 0xEFFAE000 */
    {"FaceID reserved (FW)", 0xEFAAE000, 0x00500000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 3B",          0xEFFAE000, 0x00A00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    /* VDSP TrustZone-firewalled carveout 0xF09AE000 - 0xF40AE000 */
    {"VDSP reserved (FW)",   0xF09AE000, 0x03700000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 3C",          0xF40AE000, 0x0965A000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    /* Display CMA framebuffer 0xFD708000 - 0xFF562000 */
    {"Display FB reserved (FW)", 0xFD708000, 0x01E5A000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    /* Display writeback 0xFF562000 - 0xFFF80000 */
    {"Display WB reserved (FW)", 0xFF562000, 0x00A1E000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Ramoops reserved (FW)", 0xFFF80000, 0x00040000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"Main RAM 3D",          0xFFFC0000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* ---- DDR above 4 GiB (0x1_00000000 - 0x1_7FFFF000), Mem4G profile ---- */
    {"Debug reserved (FW)",  0x100000000, 0x00001000, NoHob, MEM_RES, 0, Conv, UNCACHEABLE},
    {"RAM 4G",               0x100001000, 0x7FFFE000, Mem4G, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"RAM 6G",               0x100001000, 0xFDFFE000, Mem6G, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"RAM 8G",               0x100001000, 0x17DFFE000, Mem8G, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"RAM 10G",              0x100001000, 0x1FDFFE000, Mem10G, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"RAM 12G",              0x100001000, 0x27DFFE000, Mem12G, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* Terminator */
    {"Terminator", 0, 0, 0, 0, 0, 0, 0}
};

ARM_MEMORY_REGION_DESCRIPTOR_EX *GetPlatformMemoryMap()
{
  return gDeviceMemoryDescriptorEx;
}
