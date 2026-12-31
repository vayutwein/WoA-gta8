## @file
#  Project Silicium - Samsung Galaxy Tab A8 10.5 (2021) gta8 / SM-X200
#
#  Platform description for the UMS512 (Tiger T618) based Samsung gta8.
#  Base SoC support comes from Platform/Spreadtrum/ums512/ums512.dsc.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  VENDOR_NAME                    = Samsung
  PLATFORM_NAME                  = gta8
  PLATFORM_GUID                  = 5e0a1c3d-7b42-4f0e-a1d2-9c8b7e6f5a01
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010019
  OUTPUT_DIRECTORY               = Build/$(PLATFORM_NAME)
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = Platform/Samsung/ums512/gta8/gta8.fdf
  DEVICE_DXE_FV_COMPONENTS       = Platform/Samsung/ums512/gta8/gta8.fdf.inc

!include Platform/Spreadtrum/ums512/ums512.dsc

[BuildOptions.common]
  GCC:*_*_AARCH64_CC_FLAGS = -DENABLE_SIMPLE_INIT -DLOW_RAM

[LibraryClasses.common]
  # gta8-specific memory map: carves out SVP/DRM, FaceID, VDSP, display CMA,
  # writeback, ramoops, sec_debug and other bootloader/TZ reservations taken
  # from the mainline ums512-samsung-gta8 device tree.
  PlatformMemoryMapLib|Platform/Samsung/ums512/gta8/Library/PlatformMemoryMapLib/PlatformMemoryMapLib.inf

  # SC2730 PMIC reset/poweroff over ADI instead of PSCI SMC, which LK
  # leaves ineffective on UMS512 (Linux also resets via the PMIC).
  ResetSystemLib|Platform/Samsung/ums512/gta8/Library/Gta8ResetSystemLib/Gta8ResetSystemLib.inf

[PcdsFixedAtBuild.common]
  # LK leaves the panel initialized in 1200x1920 (portrait) with a 32bpp
  # splash framebuffer at 0x9E000000 (see framebuffer_region in the mainline DTS).
  gSprdTokenSpaceGuid.PcdMipiFrameBufferWidth|1200
  gSprdTokenSpaceGuid.PcdMipiFrameBufferHeight|1920

  gRenegadePkgTokenSpaceGuid.PcdDeviceVendor|"Samsung"
  gRenegadePkgTokenSpaceGuid.PcdDeviceProduct|"SM-X200"
  gRenegadePkgTokenSpaceGuid.PcdDeviceCodeName|"gta8"

  gSprdTokenSpaceGuid.PcdMipiDisplayInitialized|TRUE

[Components.common]
  # Himax HX83102E SPI touchscreen (SPI2 CS0, AP GPIO145 reset)
  Platform/Samsung/ums512/gta8/Drivers/SprdHimaxTouchDxe/SprdHimaxTouchDxe.inf

  # UMS512 hardware CPU DVFS init (runs both clusters at their highest OPP)
  Silicon/Spreadtrum/ums512/Drivers/SprdCpuDvfsDxe/SprdCpuDvfsDxe.inf
