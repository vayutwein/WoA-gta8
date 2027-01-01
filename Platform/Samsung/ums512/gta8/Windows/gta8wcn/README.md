# gta8wcn — Unisoc UWE5622 (SC2355 / Marlin3-Lite) SDIO bring-up driver

Windows ARM64 bring-up and diagnostics driver for the UWE5622 Wi‑Fi/BT combo
on the Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8 / UMS512/T618). It is **not**
a Wi‑Fi adapter: there is no Native 802.11 / WiFiCx / NDIS miniport and no
network interface in Windows. Its purpose is to prove the SDIO1 path, upload
the firmware, boot the CP, and exercise the vendor command channel
(including a host-side WPA2‑PSK 4-way handshake and ARP reply).

## Components

| File | Role |
|---|---|
| `gta8wcn.c` / `gta8wcn.h` | KMDF function driver on the SDIO card PDO `SD\VID_0000&PID_0000` (Class System). Stages 0–9: bus/CCCR, F1/block size, firmware download, CP sync, AT/loopcheck, Wi‑Fi commands (`OPEN`, `DOWNLOAD_INI`, `CONNECT`, `KEY`, scan), WPA2‑PSK host handshake, ARP test. |
| `gta8wcnflt.c` | Plain WDM lower filter between the FDO and the sdport PDO. Refuses `GUID_REENUMERATE_SELF_INTERFACE_STANDARD` and `GUID_DEVICE_RESET_INTERFACE_STANDARD` queries (sdport's release routines free the wrong pool address). Must **not** be KMDF. |
| `wpa.c` / `wpa.h` | Portable WPA2‑PSK helpers: PBKDF2‑HMAC‑SHA1 (PMK), PRF‑512 (PTK), AES Key Wrap (RFC 3394), EAPOL MIC. Also built as host tests. |
| `sha256.c`, `sdbus.c`, `files.c` | SHA‑256/HMAC, SD bus helpers, file reading (firmware from disk). |
| `gta8_ini_main.h`, `gta8_ini_aa.h` | Generated Wi‑Fi INI blobs sent to the CP via `WIFI_CMD_DOWNLOAD_INI`. |
| `gta8wcn.inf` | Driver INF: Class System, `SD\VID_0000&PID_0000`, KMDF 1.15, lower filter `gta8wcnflt`. |

## Requirements

- Firmware `wcnmodem.bin` (proprietary Samsung/UWE5622 blob, ~10 MB) must be
  extracted from the stock firmware and placed at:
  `C:\Windows\System32\drivers\gcn\wcnmodem.bin`.
  It is **not** part of this repository. The bring-up scripts expect a copy at
  `out/firmware/wcnmodem.bin` in the repo and deploy it offline.
- `gta8sdio` SDIO1 host miniport (ACPI `GTA8002`) installed and working so
  `sdbus.sys` enumerates the card.
- ACPI `WIFI` device in the DSDT (`Silicon/Spreadtrum/ums512/AcpiTables/DSDT/sdio.asl`).

## Build

Requires WDK 10.0.26100.0 headers/libs (ARM64 KM + KMDF 1.15), `clang-15`
with `--driver-mode=cl --target=aarch64-pc-windows-msvc`, and `lld-link-15`.
In WSL:

```sh
WDK=/path/to/wdk ./build.sh
```

Outputs `build/gta8wcn.sys` (KMDF, `/entry:FxDriverEntry`) and
`build/gta8wcnflt.sys` (WDM, `/entry:DriverEntry`).

## Sign and package

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Outputs `signed/gta8wcn.{sys,inf,cat}`, `signed/gta8wcnflt.sys` and
`signed/gta8_test.cer`. The certificate subject is `CN=GTA8 WoA Test`.

## Install

Install offline on the mounted Windows partition (see
`../tools/README.md`, `gta8_ums_offline_driver_wcn.ps1`):

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\gta8wcn.inf /ForceUnsigned
```

The driver and its filter are test-signed; the tablet has test signing enabled
and the test certificate installed in the offline image.

## Runtime configuration / diagnostics

Configuration is read from `HKLM\SYSTEM\CurrentControlSet\Services\gta8wcn\Parameters`
(also set in the INF): `Stage`, `BlockSize` (840), `ClockKhz`, `SdioConfig`
(`0x80811`), `FwLimit` (`0xE73B0`), `Verify`, `FirmwareDir`
(`\SystemRoot\System32\drivers\gcn`), plus optional `ConnSsid`, `ConnPass`,
`ConnSecurity`, `ConnBssid`, `ConnPsk`, `ConnChannel` for the WPA2 test path.
Values can be changed offline with `tools/gta8_ums_set_params.ps1`.

Results are written under `HKLM\SYSTEM\CurrentControlSet\Services\gta8wcn\Diag`
and the device's Parameters key, and dumped at boot by `tools/gta8_diag.ps1`.
`tools/decode_sdio_log.py` summarises a `gta8_diag*.log`.

Status (1.0.0.17): Stage 9 reached — firmware upload, CP sync, `OPEN`,
host-side WPA2‑PSK 4-way handshake (PMK/PTK/GTK installed) and ARP reply from
the gateway received over SDIO RX. A full Wi‑Fi driver (WiFiCx/WDI miniport)
was not implemented; development is paused.

## Known limitations

- Diagnostic/bring-up only; no NDIS/WiFiCx interface, no DHCP, no throughput.
- `gta8wcn` expects a warm boot after the CP was booted by Android (or the
  MEM_PD restore path); cold boot without the Samsung firmware's PMIC/MEM_PD
  state was not fully verified (fallback path `MemPdFallback` exists).
- `gta8wcn.c` contains the 1.0.0.17 build; hashes of the reference signed
  binaries are recorded in `../tools/README.md`.
