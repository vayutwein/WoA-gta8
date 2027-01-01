# gta8ppm — CPPC helper and DVFS diagnostic driver

Windows ARM64 WDM kernel helper for CPU frequency scaling on the Samsung
Galaxy Tab A8 10.5 (SM-X200 / gta8 / UMS512/T618).

The firmware ACPI table advertises CPPC (`_CPC`) with performance counters
backed by a scratch MMIO page (`0x9FFE2000`). Nothing in the hardware updates
those counters, so Windows reports `% Processor Performance = 0` and never
scales the CPUs. `gta8ppm` (r3, build `GTA8-PPM-WIN-r3-20261231`):

- reads the hardware DVFS work indices (LIT/BIG WORK_IDX registers, real OPP
  table up to 2002 MHz),
- synthesises the CPPC Reference/Delivered counters in the scratch page at a
  100 kHz reference rate, clearing `PerformanceLimited`,
- exposes `IOCTL_GTA8PPM_GET_STATE`, `IOCTL_GTA8PPM_READ_REG`,
  `IOCTL_GTA8PPM_WRITE_REG` on `\Device\Gta8Ppm` for diagnostics/register dumps,
- writes a ring buffer log to `C:\gta8_ppm.log` (`\??\C:\gta8_ppm.log`).

Related ACPI: `pep_lpi.asl` (`_CPC` / scratch page layout).

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM) and `clang-15` +
`lld-link-15` in WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

Output: `build/gta8ppm.sys` (`/entry:DriverEntry`, WDM).

## Sign

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Output: `signed/gta8ppm.sys` (test-signed with `CN=GTA8 WoA Test`). There is no
INF/catalog in the repo; the driver is installed as a test-signed kernel
service `gta8ppm` in the offline Windows image.

## Status

Working: CPU DVFS/CPPC is active, Windows sees real frequencies up to
2002 MHz on the small cluster (r3). The big cluster's voltage rail
(FAN53555 via I2C TOP_DVFS) is not controlled yet — the handshake does not
complete (`st9c=0x40`) and the big rail stays at its upper voltage. See the
project root `README.md`.
