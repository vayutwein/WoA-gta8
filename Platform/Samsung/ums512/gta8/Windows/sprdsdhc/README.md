# sprdsdhc — Unisoc UMS512 SDHCI-R11 eMMC Storport miniport

Windows ARM64 Storport miniport for the internal eMMC controller of the
Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8 / UMS512/T618), ACPI `SPRD7140`.
It is the boot storage driver for Windows on this device (basic eMMC
read/write; no SDIO/ Wi‑Fi function).

Ported from the Infinix Smart 8 (X6525 / UMS9230) port and adapted to the
UMS512 clock/power layout.

## Hardware notes

- eMMC SDHCI base: `0x71400000` (`mmc@1400000` on `apb@70000000`).
- AP clock mux: `0x20200000 + 0x90`, mask `0x7` → `0x4`.
- AP AHB gate: `0x71000000` + `0x00` bit 25 (set at `+0x1000`).
- AON gate: `0x327D0000` + `0x13C` bits 8|9 (set at `+0x1000`).
- PMU RPLL gate: `0x327E0000` + `0xAC` bit 0 (set at `+0x1000`).
- Base clock: 390 MHz; 128 KiB bounce buffer; 32/64-bit ADMA2 with PIO
  fallback; ACPI `SPRD7140`; `PNPBus` + `Internal` registration.
- Diagnostics: `HKLM\SYSTEM\CurrentControlSet\Services\sprdsdhc\Diag`.

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM) and `clang-15` +
`lld-link-15` in WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

Outputs `build/sprdsdhc.sys` (links `storport.lib`, `/entry:DriverEntry`).
The source file is `sprdsdhc.c` (not `sprdshdc.c`).

## Sign and package

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Outputs `signed/sprdsdhc.{sys,inf,cat}` and `signed/gta8_test.cer`.

## Install

Offline on the mounted Windows partition:

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\sprdsdhc.inf /ForceUnsigned
```

Service is `SERVICE_BOOT_START`, `LoadOrderGroup = SCSI Miniport`,
`BusType = 0xB` (eMMC). Test-signed with the project test certificate.
