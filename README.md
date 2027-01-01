# Project Silicium — Windows on ARM для Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8)

Форк [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd) (ветка `gta8`) с портом
UEFI (EDK2) для планшета **Samsung Galaxy Tab A8 10.5 (2021), SM-X200** на
**Unisoc UMS512 / Tiger T618** и набором драйверов **Windows 11 ARM64** для голого железа.

Цель проекта — загрузить Windows 11 ARM64 на планшет без Android. В репозитории лежат:
UEFI-порт, драйверы Windows (исходники, скрипты сборки/подписи/установки), скрипты
отладочного цикла и документация. Wi‑Fi-разработка приостановлена (см. ниже).

## Что работает

| Компонент | Статус |
|---|---|
| UEFI EDK2 (`boot-gta8.img`, 64 МиБ, раздел `boot` / `mmcblk0p37`) | Загружается, меню SimpleInit, дисплей 1200×1920, аппаратные кнопки |
| Windows 11 ARM64 25H2 | Установлена и загружается с eMMC (4 ГиБ RAM) |
| eMMC / накопитель — [`sprdsdhc`](Platform/Samsung/ums512/gta8/Windows/sprdsdhc/README.md) | Storport-минипорт SDHCI-R11, загрузочный диск Windows |
| Тачскрин Himax HX83102E — [`gta8himax`](Platform/Samsung/ums512/gta8/Windows/gta8himax/README.md) | VHF HID multi-touch, 10 пальцев, r5 |
| Батарея/зарядка BQ25890 — [`gta8batt`](Platform/Samsung/ums512/gta8/Windows/gta8batt/README.md) | KMDF battery miniport, r4; состояние заряда/питания видно в Windows |
| CPU DVFS / CPPC до 2002 МГц — [`gta8ppm`](Platform/Samsung/ums512/gta8/Windows/gta8ppm/README.md) | Аппаратный DVFS (2×A75 + 6×A55) + счётчики CPPC, r3 |
| SDIO1 хост — [`gta8sdio`](Platform/Samsung/ums512/gta8/Windows/gta8sdio/README.md) | SDHost-минипорт, High Speed 50 МГц, ACPI `GTA8002` |
| UWE5622 bring-up — [`gta8wcn`](Platform/Samsung/ums512/gta8/Windows/gta8wcn/README.md) | Достигнута **Stage 9**: загрузка прошивки, синхронизация CP, `OPEN`, host-side WPA2‑PSK 4-way handshake, ARP-ответ шлюза. Это диагностический драйвер, **не** сетевой адаптер |
| Цикл разработки | TWRP → UMS (pmOS boot) → offline DISM/rawflash (`tools/`) → Windows → логи через TWRP (см. [`tools/README.md`](Platform/Samsung/ums512/gta8/Windows/tools/README.md)) |

## Что не работает / не реализовано

- **Wi‑Fi как сетевой интерфейс и Bluetooth** — нет WiFiCx/WDI/NDIS-министра,
  DHCP и передачи данных. Нет публичного драйвера UWE5622 для Windows; прогресс
  только в bring-up (`gta8wcn`, Stage 9). Разработка **остановлена**.
  Недоделано/не проверено: холодный старт без состояния CP от Android
  (fallback `wcnmodem.bin`), DHCP/credit flow control.
- **Type‑C / PD / зарядный контроллер SC2730** (`typec@380`, `pd@e00`,
  `fchg@400`) — драйвера нет, PD-негоциации нет; зарядка ограничена ~5 В / ~1.2 А
  (Xiaomi 67W в базовом режиме).
- **Big-кластер (2×A75), управление напряжением FAN53555 (I2C TOP_DVFS)** —
  handshake не завершается (`st9c=0x40`), big-рейл залипает на высоком напряжении.
- **USB/MUSB host (OTG)** — не начат; клавиатура/мышь/флешка в Windows не работают.
  Сетевого драйвера в Windows нет, логи забираются только через TWRP/UMS.
- **Подсветка** — управление яркостью не реализовано; **аудио, датчики, камеры,
  модем/сотовая связь, GPU-ускорение** — отсутствуют (Microsoft Basic Display).
- **`powercfg /batteryreport` / `BatteryStaticData`** — ошибка `0x10d2`
  (полные статические данные батареи не отдаются).
- **Ограничения upstream edk2-sprd** — в upstream README указана рекомендация
  `numproc 1` в BCD из-за ограничений управления питанием Windows; проверяйте на
  своей конфигурации.

## Структура репозитория

```
Platform/Samsung/ums512/gta8/          UEFI-порт платы (DSC/FDF, DXE-драйверы, Firmware)
  Windows/
    sprdsdhc/                          eMMC Storport miniport
    gta8himax/                         тачскрин Himax HX83102E (VHF HID)
    gta8batt/                          батарея/зарядка BQ25890
    gta8ppm/                           CPPC/DVFS helper
    gta8sdio/                          SDIO1 SDHost miniport
    gta8wcn/                           UWE5622 Wi‑Fi bring-up + WPA2 host handshake
    tools/                             скрипты цикла TWRP/UMS/деплой/диагностика/декодер логов
Silicon/Spreadtrum/ums512/AcpiTables/DSDT/
                                       ACPI-таблицы; sdio.asl: WIFI = GTA8002 (_UID 2)
configs/devices/gta8.conf              конфиг сборки
tools/pack-bootimg-gta8.sh             упаковка boot-gta8.img (Android boot + AVB hash footer)
docs/PORTING-gta8.md                   аппаратные заметки и план портирования (рус.)
out/                                   артефакты сборки, логи, прошивки — в git не входит
```

Каталог каждого драйвера содержит `README.md`, `build.sh`, `sign.ps1`,
исходники и `.gitignore` (папки `build/` и `signed/` не коммитятся).

## Сборка UEFI

Зависимости (WSL Ubuntu 22.04): `clang lld llvm acpica-tools nasm abootimg
uuid-dev gettext python3-pil python3-git libssl-dev e2fsprogs mtools dosfstools
zstd xz-utils qemu-utils parted gdisk` и подмодули (EDK2, edk2-platforms,
SimpleInit, freetype и др.).

```bash
cd /mnt/d/Silicium-x200
./build.sh --device gta8              # -> workspace/uefi-gta8-kernel (+ .gz)
./tools/pack-bootimg-gta8.sh          # -> boot-gta8.img (64 MiB, AVB hash footer)
```

Подробнее: [`docs/PORTING-gta8.md`](docs/PORTING-gta8.md). При проблемах с clang:
`--fixclang`; отладочный вывод на экран/UART: `-r DEBUG -u`.

## Сборка и подпись драйверов Windows

Нужны WDK 10.0.26100.0 (заголовки/библиотеки ARM64 KM; для `gta8himax`/`gta8wcn`
— KMDF 1.15), `clang-15` с `--driver-mode=cl --target=aarch64-pc-windows-msvc`
и `lld-link-15` (WSL). Путь к WDK передаётся переменной `WDK` (в скриптах есть
значение по умолчанию). Подпись — самоподписанным сертификатом
`CN=GTA8 WoA Test` через `Inf2Cat` + `signtool`.

```sh
cd Platform/Samsung/ums512/gta8/Windows/<driver>
WDK=/mnt/c/path/to/wdk ./build.sh
```

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Драйверы:
[`sprdsdhc`](Platform/Samsung/ums512/gta8/Windows/sprdsdhc/README.md) (Storport, `storport.lib`),
[`gta8himax`](Platform/Samsung/ums512/gta8/Windows/gta8himax/README.md) (KMDF 1.15, `vhfkm.lib`),
[`gta8batt`](Platform/Samsung/ums512/gta8/Windows/gta8batt/README.md) (KMDF battery miniport),
[`gta8ppm`](Platform/Samsung/ums512/gta8/Windows/gta8ppm/README.md) (WDM helper),
[`gta8sdio`](Platform/Samsung/ums512/gta8/Windows/gta8sdio/README.md) (SDHost, `sdport.lib`),
[`gta8wcn`](Platform/Samsung/ums512/gta8/Windows/gta8wcn/README.md) (KMDF 1.15 + WDM lower filter, `sdbus.lib`).

## Установка

Windows-образ должен иметь включённую проверку тестовых подписей
(`bcdedit /set testsigning on`, `nointegritychecks on`), сертификат
`CN=GTA8 WoA Test` в хранилищах `Root`, `TrustedPublisher` и `AuthRoot`, а часы
системы — установленными на дату после начала действия сертификата (отладочный
агент выставляет 2027‑01‑01).

1. **UEFI**: записать `boot-gta8.img` в раздел `boot` (`mmcblk0p37`) — Heimdall
   из Download mode или `dd` из TWRP/root. Оригинальный `boot` сохранить в бэкап.
2. **Драйверы** устанавливаются офлайн через DISM с размонтированного NTFS-раздела
   (`W:`), пока планшет загружен в Linux UMS-образ (`GTA8EMMC0001`):

   ```powershell
   dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\<driver>.inf /ForceUnsigned
   ```

   Автоматизированный цикл (TWRP → UMS → DISM + rawflash образа UEFI → Windows)
   описан в [`Platform/Samsung/ums512/gta8/Windows/tools/README.md`](Platform/Samsung/ums512/gta8/Windows/tools/README.md)
   (`gta8_cycle.ps1` и скрипты `gta8_ums_*.ps1`).
3. **Прошивка Wi‑Fi/UWE5622**: файл `wcnmodem.bin` (~10 МБ, проприетарная
   прошивка Samsung/UWE5622) в репозиторий **не входит**. Его нужно извлечь из
   стоковой прошивки планшета, положить в `out/firmware/wcnmodem.bin`;
   скрипт `gta8_ums_offline_driver_wcn.ps1` копирует его в
   `C:\Windows\System32\drivers\gcn\wcnmodem.bin` на планшете.
4. **Диагностика**: `gta8_diag.ps1` + `gta8_run.cmd` на ESP выполняются при
   загрузке Windows и пишут `C:\esp\logs\gta8_diag.log`; после возврата в TWRP
   `gta8_cycle.ps1` забирает лог и запускает `decode_sdio_log.py`.

> Скрипты `gta8_ums_setup.ps1` / `gta8_agent.cmd` отключают UAC, включают
> авто-логин с пустым паролем и меняют раздел `boot` — используйте их только на
> выделенном тестовом устройстве.

## Wi‑Fi / UWE5622: текущее состояние

Разработка остановлена на этапе bring-up. Драйвер `gta8wcn` 1.0.0.17 умеет:
инициализировать SDIO-карту, загрузить прошивку и INI, синхронизироваться с CP,
отправить `OPEN`/`SCAN`/`CONNECT`, выполнить WPA2‑PSK 4-way handshake на стороне
хоста (PMK PBKDF2‑HMAC‑SHA1, PTK PRF‑512, MIC msg3, AES Key Wrap, `KEY ADD`
PTK/GTK), отправить ARP и принять ответ от шлюза (эталонные логи `diag38`/`diag39`).
Следующий шаг для полноценного Wi‑Fi — минимальный **WiFiCx/WDI**-минипорт поверх
этого транспорта (не начат). Технические детали (SDHCI/квирки, MEM_PD save/restore,
команды/каналы, WPA2) сохранены в исходниках `gta8sdio`/`gta8wcn` и README.

## Лицензии и благодарности

База — [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd), которая в свою
очередь основана на [edk2-msm](https://github.com/edk2-porting/edk2-msm) (Renegade
Project), [SimpleInit](https://github.com/BigfootACA/simple-init) и других
проектах; см. исходный README edk2-sprd и заголовки файлов. Код `GPLDrivers` и
драйверы с `SPDX-License-Identifier: GPL-2.0-only` распространяются под GPLv2;
остальной код — под лицензиями из заголовков файлов (`gta8sdio` основан на
Microsoft SDHC sample).
