# gta8batt - Windows ARM64 battery/charger driver for Samsung Galaxy Tab A8 (gta8)

KMDF battery miniport (battc.sys class driver) for the Samsung Galaxy Tab A8
10.5 (SM-X200, gta8 / UMS512). Talks to the hardware directly and reports
battery state to Windows:

- Charger: TI BQ25890 on AP I2C4 (`0x70700000`, addr `0x6a`), polled
  bit-banged register access through the SPRD I2C controller. I2C4 clock
  (`AP_CLK 0x20200000 + 0x44`: ext-26m, /1) and gate (`AP_APB set alias
  0x71001000`, bit 13) are enabled by the driver.
- Fuel gauge: SC2730 FGU (`0x32120c00`) over the PMIC ADI bus
  (`0x32100000`): boot capacity from POCV/QMAXL + OCV table, runtime
  capacity from the coulomb counter, voltage/current, user-area persistence.
- PMIC VBUS status (`CHARGER_STATUS 0x1b9c`) and power path
  (`CHARGER_PD 0x1b98` bit0 = 0).
- ACPI device: `ACPI\SPRD0033` (DSDT device `CHG0` under `I2C4`).
- Driver log: `C:\gta8_batt.log` (opened via `\??\C:\gta8_batt.log`).

Reported values: `BATTERY_STATUS.PowerState` (Charging / PowerOnLine /
Discharging / Critical), 0..100 % capacity (absolute), mV, mW rate (positive
while charging, negative while discharging), battery temperature (tenths of
Kelvin, from the BQ25890 TSPCT NTC reading).

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM + KMDF 1.15), `clang-15`
with `--driver-mode=cl --target=aarch64-pc-windows-msvc`, and `lld-link-15`.
In WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

`build.sh` links `build/gta8batt.sys` against `battc.lib` and `wmilib.lib`.
`/entry:FxDriverEntry` is mandatory (from `WdfDriverEntry.lib`).

## Sign and package

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Outputs `signed/gta8batt.{sys,inf,cat}` and `signed/gta8_test.cer`.

## Install

The tablet has test signing enabled (`bcdedit /set testsigning on`,
`nointegritychecks on`), the test certificate is installed in the offline
Windows image, and the system clock is set past the certificate start date at
boot. Install offline on the NTFS partition while booted from the Linux UMS
image (no runtime signature prompt):

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\gta8batt.inf /ForceUnsigned
```

At next boot PnP binds the driver to `ACPI\SPRD0033` from the DriverStore.
