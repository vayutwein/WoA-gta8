# Установка Windows 11 ARM64 на gta8 (SM-X200)

Скрипты выполняются **на ПК с Windows** в сеансе UMS: планшет загружен в
`images/boot-pmos-ums.img` и отдаёт eMMC как USB-диск `GTA8EMMC0001`.
Запускать из PowerShell с правами администратора (или через
`sudo.exe -N powershell -NoProfile -ExecutionPolicy Bypass -File <script>`).

Готовые собранные и подписанные драйверы уже лежат в репозитории в
`Platform/Samsung/ums512/gta8/Windows/<driver>/signed/` (`*.sys`, `*.inf`,
`*.cat`, `gta8_test.cer`), поэтому перед установкой пересобирать их не нужно.
Пересборка и подпись (`build.sh` + `sign.ps1`) требуются только после изменения
исходников. Для установки нужны как минимум `sprdsdhc`; `gta8himax`,
`gta8batt`, `gta8ppm`, `gta8sdio` ставятся из `signed/`. `gta8wcn` ставится
опционально (нужен `out/firmware/wcnmodem.bin`, в репозиторий не входит).

**TWRP обязателен** — он должен быть установлен в раздел `recovery`
(`mmcblk0p38`), иначе планшет уходит в бутлуп. Раздел `vbmeta` не трогайте:
самодельный `vbmeta-disabled` приводит к бутлупу.

Windows ISO (ARM64) в репозиторий не входит — укажите путь через `-Iso`.

## Порядок

1. Разметка eMMC (стирает `userdata` p53):

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/repartition-gta8.ps1
   ```

   Создаёт ESP 512 MiB (`S:`, FAT32 `SYSTEM`), MSR 16 MiB и NTFS `W:`
   (`Windows`). Бэкап GPT сохраняется в `out/gta8-gpt-backup.bin`.

2. Применение образа Windows:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-1-apply.ps1 `
       -Iso E:\ISO\win11-arm64-25h2-en-us.iso
   ```

   Для чистой переустановки поверх уже размеченного диска добавьте `-Format`
   (форматирует `S:` и `W:`, предварительно проверив, что они на диске
   `GTA8EMMC0001`). Ошибка загрузчика «The computer restarted unexpectedly»
   лечится повторной установкой с `-Format`.

3. Офлайн-настройка (драйверы, сертификат, реестр, unattend.xml):

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-2-configure.ps1
   ```

   Создаёт локального администратора `gta8` с пустым паролем и авто-логином —
   используйте только на тестовом устройстве.

4. Загрузочные файлы ESP и BCD:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-3-boot.ps1
   ```

5. После этого верните UEFI в раздел `boot` (`mmcblk0p37`):

   ```powershell
   powershell -ExecutionPolicy Bypass -File `
       Platform\Samsung\ums512\gta8\Windows\tools\gta8_rawflash.ps1
   ```

   Скрипт ожидает старый образ UMS с SHA-256
   `FD042D391C47A87CC9AB220FE2A5E3381452AD3EAC994170B8558324BB2BAC8C`
   (`images/boot-pmos-ums.img`). Если образ UMS другой — передайте
   `-ExpectedOld ''`. Альтернатива — `dd` из TWRP (см. корневой README).

## Параметры скриптов

- `repartition-gta8.ps1`: `-DiskSerial GTA8EMMC0001`, `-EspLetter S`,
  `-WinLetter W`, геометрия p53 (`-ExpectedOffset`, `-ExpectedSize`,
  `-UsableEnd`).
- `winprep-1-apply.ps1`: `-Iso`, `-ImageName 'Windows 11 Pro'` (или `-Index N`),
  `-ExpectedIsoSize`, `-Format`, `-WindowsDrive W:`, `-EspDrive S:`.
- `winprep-2-configure.ps1`: `-DriverNames 'sprdsdhc,gta8himax,gta8batt,gta8sdio,gta8wcn'`,
  `-WcnFirmware`, `-UserName gta8`, `-ComputerName GTA8-WIN11`, `-TimeZone UTC`.
- `winprep-3-boot.ps1`: `-WindowsDrive W:`, `-EspDrive S:`.
