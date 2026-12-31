// per-device BSP DXEs

// ACPI Tables
// TODO(gta8): provide a gta8-specific DSDT (buttons, touch, charger, PMIC)
// instead of the generic UMS512 reference tables.
FILE FREEFORM = 7E374E25-8E01-4FEE-87F2-390C23C606CD {
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/DSDT/DSDT.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/CSRT.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/DBG2.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/FACS.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/FADT.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/GTDT.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/MADT.aml
  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/PPTT.aml
//  SECTION RAW = Silicon/Spreadtrum/ums512/AcpiTables/BuiltIn/SPCR.aml
  SECTION UI = "AcpiTables"
}

// Mainline device tree blob (not yet used: DTB is supplied via the boot image)

// gta8 Himax HX83102E touchscreen driver (SPI2) and its SRAM firmware
INF Platform/Samsung/ums512/gta8/Drivers/SprdHimaxTouchDxe/SprdHimaxTouchDxe.inf

// UMS512 hardware CPU DVFS init (both clusters to their highest OPP)
INF Silicon/Spreadtrum/ums512/Drivers/SprdCpuDvfsDxe/SprdCpuDvfsDxe.inf

FILE FREEFORM = 6E2A2F0B-5D0E-4E4C-9B6B-2F0A6B4D9E11 {
  SECTION RAW = Platform/Samsung/ums512/gta8/Firmware/hx83102e_xy_inx_firmware.bin
  SECTION UI = "HimaxHX83102EFirmware"
}
