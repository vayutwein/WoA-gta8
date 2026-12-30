# gta8himax — Windows ARM64 touchscreen driver for Samsung Galaxy Tab A8 (gta8)

KMDF driver exposing the Himax HX83102E SPI touchscreen as a VHF virtual HID
multi-touch screen (10 fingers, Windows Touch HID descriptor).

- ACPI device: `ACPI\GTA8001` (DSDT device `HXTS`, see
  `Silicon/Spreadtrum/ums512/AcpiTables/DSDT/touch.asl`)
- Hardware: SPI2 at `0x70A00000` (mode 3, 8-bit, ~6.5 MHz SCK), reset on AP
  GPIO145 (active low), IRQ unused (10 ms polling of the EVENT_STACK)
- Firmware: `Platform/Samsung/ums512/gta8/Firmware/hx83102e_xy_inx_firmware.bin`,
  embedded in the driver by `gen_fw.py`
- Lower filter `vhf` (inbox `vhf.sys`) creates the virtual HID device
- Driver log: `C:\gta8_touch.log` (opened via `\??\C:\gta8_touch.log`)

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM + KMDF 1.15), `clang-15`
with `--driver-mode=cl --target=aarch64-pc-windows-msvc`, and `lld-link-15`.
In WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

`build.sh` generates `build/himax_fw.c` from the firmware blob and links
`build/gta8himax.sys`. `/entry:FxDriverEntry` is mandatory (from
`WdfDriverEntry.lib`); with `/entry:DriverEntry` WDF never binds and Windows
bugchecks (BSOD).

## Sign and package

The driver is test-signed with the local `CN=GTA8 WoA Test` code-signing
certificate (`sign.ps1`, uses `Inf2Cat /os:10_VB_ARM64` and `signtool`):

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Outputs `signed/gta8himax.{sys,inf,cat}` and `signed/gta8_test.cer`.

## Install

The tablet has test signing enabled (`bcdedit /set testsigning on`,
`nointegritychecks on`), the test certificate is installed in the offline
Windows image (`Root`, `TrustedPublisher`, `AuthRoot`) and the system clock is
set past the certificate start date at boot.

Install offline on the NTFS partition while booted from a Linux UMS image
(no runtime signature prompt, which cannot be confirmed without touch/USB):

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\gta8himax.inf /ForceUnsigned
```

At next boot PnP binds the driver to `ACPI\GTA8001` from the DriverStore.
Runtime `pnputil /add-driver ... /install` also works but may show a signature
confirmation dialog on the desktop.
