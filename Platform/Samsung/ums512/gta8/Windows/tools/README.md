# gta8 Windows bring-up tools

PowerShell/cmd/Linux helper scripts used during the Windows on ARM bring-up
of the Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8 / UMS512). They are written
for the author's development setup and expect:

- a Windows host with `adb` (in TWRP), WSL Ubuntu, PowerShell, `sudo.exe`
  (Windows 11 elevated launcher) or an already elevated PowerShell;
- the repo at a working directory visible from WSL (paths are resolved from
  `$PSScriptRoot`, the repo root is six levels up);
- the tablet's eMMC exported as a USB mass-storage disk with serial
  `GTA8EMMC0001` on **disk 4** (`W:` = Windows, `S:` = ESP; adjust the
  scripts if your disk number/letters differ);
- `adb` device serial `R9JT403T5PM` in `gta8_cycle.ps1` (edit for another
  tablet);
- `images/boot-pmos-ums.img` (a postmarketOS/Linux UMS boot image used only to
  flash the test UEFI and expose the eMMC), `images/boot-gta8.img` (UEFI image)
  and `out/firmware/wcnmodem.bin` for the Wi‑Fi bring-up driver.
- The install scripts for a fresh Windows setup live in `tools/install/`
  (repo root, see `tools/install/README.md`).

All logs and temporary files go to `out/` (ignored by git), except
`ums_params.txt` in this directory (also ignored).

## Main loop (`gta8_cycle.ps1`)

Typical sequence: tablet is in **TWRP (adb)** → run the script → it pulls and
decodes the previous `gta8_diag*.log`, pushes `images/boot-pmos-ums.img` and
`twrp_flash_ums.sh`, writes partition `boot` (mmcblk0p37), reboots to UMS,
waits for disk `GTA8EMMC0001`, runs the offline deployment scripts elevated
(`gta8_ums_wcn_deploy.ps1`, optional `gta8_ums_sdio_deploy.ps1`), flashes
`images/boot-gta8.img` back to the boot partition, optionally sets driver parameters
(`-SetParam ConnSsid=...,ConnPass=...,ConnBssid=...`), then tells you to boot
Windows, test, and return to TWRP (`-WaitLogs` waits for TWRP and pulls logs).

Common switches: `-BuildWcn`, `-BuildSdio`, `-DeploySdio`, `-NoDeploy`,
`-LogsOnly`, `-SetParam`, `-WaitLogs [-WaitSec N]`, `-SkipPull`.

## Offline deployment scripts

| Script | Purpose |
|---|---|
| `gta8_ums_offline_driver_wcn.ps1` | DISM-add `gta8wcn` (and filter) from `gta8wcn/signed`, copy `out/firmware/wcnmodem.bin` → `W:\Windows\System32\drivers\gcn\wcnmodem.bin`, remove stale service/enum keys, report hashes. |
| `gta8_ums_offline_driver_sdio.ps1` | DISM-add `gta8sdio` from `gta8sdio/signed`, copy the `.sys` to `System32\drivers`, report hashes. |
| `gta8_ums_offline_driver_gpu.ps1` | DISM-add `gta8gpu` (WDDM display-only) from `gta8gpu/signed`, copy the `.sys` to `System32\drivers`, report hashes (requires UEFI DSDT with `ACPI\GTA8003`). |
| `gta8_ums_setup.ps1` | Stage agent (`gta8_agent.cmd`, `gta8_mount.ps1`) into the offline Windows image, auto-logon, disable UAC, install Himax touch driver package on ESP. Development convenience only. |
| `gta8_ums_set_params.ps1` | Write `HKLM\...\Services\gta8wcn\Parameters` values from `ums_params.txt` into the offline SYSTEM hive (`name=0x...` or `name=str:value`; strings are partially masked in the log, but the final `reg query` dump contains them in clear — do not publish `out/`). |
| `gta8_ums_wcn_deploy.ps1`, `gta8_ums_sdio_deploy.ps1`, `gta8_ums_gpu_deploy.ps1`, `gta8_ums_flash_boot.ps1` | Elevated wrappers: offline driver install + rawflash of `images/boot-gta8.img`, with `UMS_*_DEPLOY_DONE` markers. |
| `gta8_rawflash.ps1` | Safely write `images/boot-gta8.img` to the raw GPT `boot` partition of disk 4 (checks old/new SHA‑256, locks/dismounts volumes, reads back and verifies). `-DryRun`, `-ExpectedOld ''` override. |

## Device-side / diagnostics

| Script | Purpose |
|---|---|
| `gta8_diag.ps1` | Runs on Windows at boot: dumps BCD, CPU, PnP, battery/WMI, `gta8batt`, `gta8ppm`, `gta8sdio`, `gta8wcn` registry keys and recent event log to `C:\esp\logs\gta8_diag.log`. |
| `gta8_run.cmd` | Boot-time runner placed on the ESP (`C:\gta8_run.cmd`/`C:\esp\gta8_run.cmd`): runs `gta8_diag.ps1` and copies driver logs. |
| `gta8_agent.cmd`, `gta8_mount.ps1` | Development auto-run agent on Windows (sets clock to 2027, mounts ESP as `C:\esp`, runs `gta8_run.cmd`). |
| `twrp_stage_esp.sh` | In TWRP: mount `mmcblk0p53` (ESP), copy `/tmp/gta8_diag.ps1` and `/tmp/gta8_run.cmd`. |
| `twrp_flash_ums.sh` | In TWRP: write `/tmp/boot-pmos-ums.img` to `mmcblk0p37`, show before/after hashes. |
| `decode_sdio_log.py` | Decode a `gta8_diagN.log` (gta8wcn/gta8sdio diag registry dumps, event ring, EAPOL summary). Writes `<log>_chrono.txt`. Never prints PMK/PTK/GTK secrets if only logged fields are present, but logs may contain SSID/BSSID and EAPOL nonces/MICs — keep `out/` private. |

## Prerequisites / warnings

- These scripts install **test-signed** drivers. The Windows image must have
  test signing enabled (`bcdedit /set testsigning on`, `nointegritychecks on`)
  and the `CN=GTA8 WoA Test` certificate installed in `Root`,
  `TrustedPublisher` and `AuthRoot`, with the system clock set past the
  certificate start date (the dev agent sets 2027-01-01).
- `gta8_ums_rawflash.ps1`/`gta8_rawflash.ps1` writes the raw `boot` partition.
  Always keep a backup of the original `boot` image.
- `gta8_ums_setup.ps1` disables UAC and sets an empty-password auto-logon for
  the `gta8` user in the offline image; use only on a dedicated test device.
- `wcnmodem.bin` is proprietary Samsung firmware and is not included in this
  repository.

## Reference signed builds (1.0.0.17 / 1.0.0.1)

| File | SHA‑256 |
|---|---|
| `gta8wcn.sys` | `FE753569E56D62C39B743810289C099DFA4AFD686BA124564CFB05ADE18B2B92` |
| `gta8wcnflt.sys` | `622B85EA057949D50E8B334E4D7AD88044D2B6F35B68783C1291772F1E5D124E` |
| `gta8wcn.cat` | `E09D403F6EA9BB0A1A4F877B320DD13F98ABDF1CBAF7093ED05A0539808F3550` |
| `gta8sdio.sys` | `1A457D6F5499793CBA5727FA5412BA1127620D1C1F560C7E8DC710B80004551A` |
| `gta8sdio.cat` | `2BCFCA4CAA85D518B559FE62645FC326A79F460AF06123E6AB081ABA05485CE2` |
| `sprdsdhc.sys` | `D5F1798EADCEC83060C068F1171378A1D075689B5481E1D4A4B0E2886D0F2477` |
| `sprdsdhc.cat` | `95D2427363629E641E8C8917AC2CBD7CC13544DD32C7C7A7AA1899971F86E696` |
