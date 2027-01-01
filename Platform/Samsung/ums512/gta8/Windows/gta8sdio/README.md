# gta8sdio — SDHCI-R11 SDIO1 host miniport (UWE5622 Wi‑Fi slot)

Windows ARM64 `SDHost` miniport for the Unisoc UMS512 SDHCI controller at
`0x71200000` (ACPI device `WIFI`, `_HID GTA8002`, `_UID 2`, IRQ `0x34`) on the
Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8). It lets the inbox SD stack
(`sdport.sys` + `sdbus.sys`) enumerate the UWE5622 card as
`SD\VID_0000&PID_0000`, which `gta8wcn` then drives.

The microSD slot (`SDIO`, `SPRD0002`, `_UID 1`, `0x71100000`) is intentionally
not matched: the ACPI HID was changed to `GTA8002` in
`Silicon/Spreadtrum/ums512/AcpiTables/DSDT/sdio.asl` so only the Wi‑Fi
controller binds to this driver.

## Hardware notes

- Controller: SPRD SDHCI-R11, SDIO1 @ `0x71200000`.
- Clock mux: `0x20200000 + 0x88` → LPLL_409M6 (`base_rate = 409600000`).
- Bus: High Speed 50 MHz, 4-bit, no UHS‑I.
- Data path: SDMA with a 512 KiB bounce buffer; PIO disabled.
- UWE5622 quirks: block size 840, vendor CCCR configuration, clock/power
  sequencing via the SC2730 PMIC (see `gta8sdio.c`).
- IRQ: OOB via GPIO32 (`m2-wakeup-ap`) is used by the Wi‑Fi driver; in-band
  SDIO IRQ is not used.
- Registry diagnostics: `HKLM\SYSTEM\CurrentControlSet\Services\gta8sdio\Diag`
  (and the device Parameters key) with an event ring decoded by
  `tools/decode_sdio_log.py`.

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM) and `clang-15` +
`lld-link-15` in WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

Outputs `build/gta8sdio.sys` (links `sdport.lib`, `/entry:DriverEntry`).

## Sign and package

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Outputs `signed/gta8sdio.{sys,inf,cat}` and `signed/gta8_test.cer`.

## Install

Offline on the mounted Windows partition (from a Linux UMS boot):

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\gta8sdio.inf /ForceUnsigned
```

The driver is test-signed; test signing and the test certificate must already
be present in the offline image (see `../tools/README.md`). The INF registers
the service with `StartType = 3` and `BootFlags = 0x8` (System Bus Extender,
demand start) and supplies the SD command flag tables.

## Status

Working: enumerates the UWE5622 card as `SD\VID_0000&PID_0000`, enables High
Speed 50 MHz, passes block reads/writes to `gta8wcn` (firmware upload, command
channel, data RX/TX). Reference signed hash (1.0.0.1) is listed in
`../tools/README.md`.
