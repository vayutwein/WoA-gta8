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
Discharging / Critical), absolute capacity in mWh (0..26195 mWh, scaled from
the fuel gauge percentage; `DesignedCapacity`/`FullChargedCapacity` = 26195
mWh), mV, mW rate (positive while charging, negative while discharging),
battery temperature (tenths of Kelvin, from the BQ25890 TSPCT NTC reading).

Charging input limit: on gta8 the BQ25890 D+/D- pins are not driven by the
connector (Type-C/PD detection lives in the SC2730 PMIC, which has no Windows
driver yet).  With `AUTO_DPDM_EN=1` (reset default) a plugged-in charger is
detected as "Unknown Adapter" (`VBUS_STAT=101`), the chip loads `IINLIM=0x08`
(500 mA) and enters IINDPM (`IDPM_LIM=0x08`), limiting charging to about 1 W.
The driver therefore clears `AUTO_DPDM_EN` (and `ICO_EN`) during init, sets
`IINLIM=0x3f` (3.25 A) and enables continuous ADC conversions while VBUS is
present.  Without automatic D+/D- detection the chip does not overwrite the
input limit on plug-in; the VINDPM loop (4.6 V) folds the input current back
if the adapter cannot deliver 3.25 A.  ICHG stays at 2880 mA (0.4 C).

Verified with a 5 V-only charger (Xiaomi 67 W, `VBUS` ~4.7 V):
`reg00=0x3f`, `reg02=0x4c` (AUTO_DPDM=0, ICO=0, CONV_RATE=1),
`reg13=0x3f` (IDPM_LIM=3.25 A, no IDPM/VDPM), BQ25890 `ICHGR` ~1.2 A,
FGU rate ~5.5 W into the battery; capacity rose 85% -> 87%.  A USB-C PD/QC
source would allow 9 V and more power once a Type-C driver exists.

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
