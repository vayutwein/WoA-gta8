# Windows on ARM для Samsung Galaxy Tab A8 10.5 (SM-X200 / gta8)

Форк [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd) (ветка `gta8`) с портом
UEFI (EDK2) для планшета **Samsung Galaxy Tab A8 10.5 (2021), SM-X200** на
**Unisoc UMS512 / Tiger T618** и набором драйверов **Windows 11 ARM64** для голого железа.

Цель — загрузить Windows 11 ARM64 на планшет без Android. В репозитории лежат:
UEFI-порт, исходники и скрипты сборки/подписи драйверов Windows, готовые
загрузочные образы (`images/`), скрипты установки Windows и обслуживания
устройства, а также документация. Wi‑Fi-разработка приостановлена (см. ниже).

Отдельная благодарность **librehat** за порт Linux/postmarketOS для SM-X200/SM-X205:
[librehat/gta8-sm-x200-linux](https://github.com/librehat/gta8-sm-x200-linux) и ядро
[librehat/linux](https://github.com/librehat/linux). Из этого порта взяты pmOS-ядро и
исходный загрузочный образ, на базе которого собран UMS-образ, а также DTBO no-op и
аппаратная документация.

## Образы

| Файл | Размер | SHA‑256 | Назначение |
|---|---|---|---|
| [`images/boot-gta8.img`](images/boot-gta8.img) | 64 МиБ | `7BDEDD9995F3C31EA4E4DA023CD80FA2AFF07D5AA9FEF3D489A22E82E5F80C78` | UEFI EDK2 (BootShim + FD) для раздела `boot` / `mmcblk0p37` |
| [`images/boot-pmos-ums.img`](images/boot-pmos-ums.img) | 64 МиБ | `FD042D391C47A87CC9AB220FE2A5E3381452AD3EAC994170B8558324BB2BAC8C` | Linux/pmOS UMS-образ: экспортирует eMMC как USB Mass Storage `GTA8EMMC0001`; нужен для разметки, установки Windows, офлайн-драйверов и логов |
| [`images/dtbo-noop.img`](images/dtbo-noop.img) | 8 МиБ | `A588F14A22AD44928EE733E715AFD5AAD973A72CF966CA4871BE5C1CCD31CBCF` | Пустой DTBO overlay (`board_id 0x1100`) для `dtbo` / `mmcblk0p39`; без него LK подмешивает стоковый Android overlay и портит DT |

> **Обязательно должен быть установлен TWRP** (раздел `recovery`, `mmcblk0p38`).
> Без TWRP планшет уходит в бутлуп. Раздел `vbmeta` (`mmcblk0p26`) не трогайте:
> самодельный `vbmeta-disabled` (AVB flags=2) приводит к бутлупу.

`boot-pmos-ums.img` — служебный образ, а не полноценная Linux-система для
повседневной работы: он загружает initramfs pmOS с хуком `10-ums.sh`, который
отдаёт `/dev/mmcblk0` по USB и не монтирует rootfs. Исходный pmOS boot image взят
из порта librehat; скрипт пересборки — `tools/make-pmos-ums-gta8.sh`.

Windows ISO (ARM64) и проприетарная прошивка `wcnmodem.bin` в репозиторий не входят.

## Что работает

| Компонент | Статус |
|---|---|
| UEFI EDK2 (`images/boot-gta8.img`, 64 МиБ, раздел `boot` / `mmcblk0p37`) | Загружается, меню SimpleInit, дисплей 1200×1920, аппаратные кнопки |
| Windows 11 ARM64 25H2 | Установлена и загружается с eMMC (4 ГиБ RAM) |
| eMMC / накопитель — [`sprdsdhc`](Platform/Samsung/ums512/gta8/Windows/sprdsdhc/README.md) | Storport-минипорт SDHCI-R11, загрузочный диск Windows |
| Тачскрин Himax HX83102E — [`gta8himax`](Platform/Samsung/ums512/gta8/Windows/gta8himax/README.md) | VHF HID multi-touch, 10 пальцев, r5 |
| Батарея/зарядка BQ25890 — [`gta8batt`](Platform/Samsung/ums512/gta8/Windows/gta8batt/README.md) | KMDF battery miniport, r4; состояние заряда/питания видно в Windows |
| CPU DVFS / CPPC до 2002 МГц — [`gta8ppm`](Platform/Samsung/ums512/gta8/Windows/gta8ppm/README.md) | Аппаратный DVFS (2×A75 + 6×A55) + счётчики CPPC, r3 |
| Дисплей WDDM display-only — [`gta8gpu`](Platform/Samsung/ums512/gta8/Windows/gta8gpu/README.md) | KMDOD-адаптер на кадровом буфере LK/UEFI 1200×1920 (`ACPI\GTA8003`), работает (один дисплей, повороты 0/90/180/270°). Stage 2: GPU_TOP/клоки/reset Mali‑G52 поднимаются, читается `GPU_ID=0x7402` и фичи. Stage 3: MMU `ARM_MALI_LPAE` + `WRITE_VALUE` job на JS0 (`success=1`). Stage 4: первый рендер vertex/tiler/fragment job'ами — красный треугольник в 64×64 `R8G8B8A8_UNORM` RT (`good=4096/4096`, `success=1`); полноценного WDDM render KMD/UMD ещё нет |
| SDIO1 хост — [`gta8sdio`](Platform/Samsung/ums512/gta8/Windows/gta8sdio/README.md) | SDHost-минипорт, High Speed 50 МГц, ACPI `GTA8002` |
| UWE5622 bring-up — [`gta8wcn`](Platform/Samsung/ums512/gta8/Windows/gta8wcn/README.md) | Достигнута **Stage 9**: загрузка прошивки, синхронизация CP, `OPEN`, host-side WPA2‑PSK 4-way handshake, ARP-ответ шлюза. Это диагностический драйвер, **не** сетевой адаптер |
| Цикл разработки | TWRP → UMS (`images/boot-pmos-ums.img`) → offline DISM/rawflash (`tools/`) → Windows → логи через TWRP (см. [`tools/README.md`](Platform/Samsung/ums512/gta8/Windows/tools/README.md)) |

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
  модем/сотовая связь** — отсутствуют. **GPU-ускорение Mali‑G52** отсутствует:
  `gta8gpu` — display-only WDDM-адаптер (программный вывод в кадровый буфер
  LK/UEFI) плюс автономные bring-up/тесты Mali‑G52 (Stage 2: питание/клоки/reset
  и ID/фичи; Stage 3: MMU `ARM_MALI_LPAE` и `WRITE_VALUE` job на JS0; Stage 4:
  первый рендер vertex/tiler/fragment job'ами в 64×64 RT, `success=1`).
  Полноценного WDDM render KMD/UMD, видео-блоков, DPU-модсета и подсветки нет.
- **`powercfg /batteryreport` / `BatteryStaticData`** — ошибка `0x10d2`
  (полные статические данные батареи не отдаются).
- **Ограничения upstream edk2-sprd** — в upstream README указана рекомендация
  `numproc 1` в BCD из-за ограничений управления питанием Windows; проверяйте на
  своей конфигурации.

## Структура репозитория

```
images/                                готовые образы: UEFI, UMS, dtbo-noop
Platform/Samsung/ums512/gta8/          UEFI-порт платы (DSC/FDF, DXE-драйверы, Firmware)
  Windows/
    sprdsdhc/                          eMMC Storport miniport
    gta8himax/                         тачскрин Himax HX83102E (VHF HID)
    gta8batt/                          батарея/зарядка BQ25890
    gta8ppm/                           CPPC/DVFS helper
    gta8gpu/                           WDDM display-only (KMDOD), LK framebuffer
    gta8sdio/                          SDIO1 SDHost miniport
    gta8wcn/                           UWE5622 Wi‑Fi bring-up + WPA2 host handshake
    tools/                             скрипты цикла TWRP/UMS/деплой/диагностика/декодер логов
Silicon/Spreadtrum/ums512/AcpiTables/DSDT/
                                       ACPI-таблицы; sdio.asl: WIFI = GTA8002 (_UID 2)
configs/devices/gta8.conf              конфиг сборки
tools/pack-bootimg-gta8.sh             упаковка UEFI boot-образа (Android boot + AVB hash footer)
tools/make-pmos-ums-gta8.sh            пересборка UMS-образа из pmOS boot image
tools/make-dtbo-noop-gta8.sh           сборка dtbo-noop.img (dtbo-noop.dts + AVB)
tools/install/                         разметка eMMC, применение ISO Windows, offline-настройка, BCD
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
cd /path/to/repo
./build.sh --device gta8              # -> workspace/uefi-gta8-kernel (+ .gz)
./tools/pack-bootimg-gta8.sh          # -> images/boot-gta8.img (64 MiB, AVB hash footer)
```

Подробнее: [`docs/PORTING-gta8.md`](docs/PORTING-gta8.md). При проблемах с clang:
`--fixclang`; отладочный вывод на экран/UART: `-r DEBUG -u`. Для упаковки нужен
`avbtool.py`: положите его в `tools/avbtool.py` или укажите
`AVBTOOL=/path/to/avbtool.py` (можно взять из AOSP `external/avb`).

## Сборка и подпись драйверов Windows

Готовые собранные и подписанные драйверы уже лежат в репозитории в
`Platform/Samsung/ums512/gta8/Windows/<driver>/signed/` (с тестовым
сертификатом `gta8_test.cer`) — для установки пересобирать их не требуется,
`tools/install/winprep-2-configure.ps1` берёт их оттуда. Пересборка нужна
только после изменения исходников.

Нужны WDK 10.0.26100.0 (заголовки/библиотеки ARM64 KM; для `gta8himax`/`gta8wcn`
— KMDF 1.15), `clang-15` с `--driver-mode=cl --target=aarch64-pc-windows-msvc`
и `lld-link-15` (WSL). Путь к WDK передаётся переменной `WDK` (в скриптах есть
значение по умолчанию). Подпись — самоподписанным сертификатом
`CN=GTA8 WoA Test` через `Inf2Cat` + `signtool` (в `sign.ps1` путь к WDK задаётся
параметром `-Wdk`).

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
[`gta8gpu`](Platform/Samsung/ums512/gta8/Windows/gta8gpu/README.md) (WDDM display-only, `displib.lib`),
[`gta8sdio`](Platform/Samsung/ums512/gta8/Windows/gta8sdio/README.md) (SDHost, `sdport.lib`),
[`gta8wcn`](Platform/Samsung/ums512/gta8/Windows/gta8wcn/README.md) (KMDF 1.15 + WDM lower filter, `sdbus.lib`).

## Установка

Полная установка с нуля выполняется из UMS-сеанса (`images/boot-pmos-ums.img`):
планшет виден на ПК как USB-диск `GTA8EMMC0001`. Скрипты установки лежат в
[`tools/install/`](tools/install/README.md) и запускаются из PowerShell от
администратора. Windows-образ должен иметь включённую проверку тестовых подписей
(`testsigning on`, `nointegritychecks on`) и сертификат `CN=GTA8 WoA Test` в
хранилищах `Root`, `TrustedPublisher` и `AuthRoot` — это делает
`winprep-2-configure.ps1` / `winprep-3-boot.ps1`.

Что понадобится:

- разблокированный загрузчик и доступ к разделам (Heimdall из Download mode или
  TWRP с adb);
- **установленный TWRP** в разделе `recovery` (`mmcblk0p38`) — обязательное
  условие, без него планшет уходит в бутлуп;
- Windows 11 ARM64 ISO (например, 25H2 en-US) — в репозиторий не входит;
- собранные и подписанные драйверы в `signed/` (минимум `sprdsdhc`);
- `avbtool.py` — только если пересобираете образы;
- по желанию `out/firmware/wcnmodem.bin` (~10 МБ, проприетарная прошивка
  Samsung/UWE5622 из стоковой прошивки планшета) — только для bring-up `gta8wcn`.

Порядок:

1. **Бэкап стока.** Сохраните оригинальные `boot` (`mmcblk0p37`) и `dtbo`
   (`mmcblk0p39`), например через TWRP:
   `adb shell 'dd if=/dev/block/mmcblk0p37 of=/tmp/boot-stock.img'` + `adb pull`.

2. **Подготовка разделов загрузки.** Убедитесь, что **TWRP установлен** в
   `recovery` (`mmcblk0p38`) — без него бутлуп. Запишите `dtbo-noop.img` в
   `dtbo` (`mmcblk0p39`) и образ текущего режима в `boot` (`mmcblk0p37`). Для
   установки Windows в `boot` временно пишется `images/boot-pmos-ums.img`;
   после установки туда возвращается `images/boot-gta8.img`. Раздел `vbmeta`
   (`mmcblk0p26`) не трогайте.

   Из Download mode (Heimdall; после `--no-reboot` следующая команда требует
   `--resume` либо переподключения USB):

   ```
   heimdall print-pit --no-reboot
   heimdall flash --dtbo        images/dtbo-noop.img
   heimdall flash --boot        images/boot-pmos-ums.img
   ```

   Из TWRP с adb (альтернатива):

   ```
   adb push images/dtbo-noop.img /tmp/
   adb push images/boot-pmos-ums.img /tmp/
   adb shell 'dd if=/tmp/dtbo-noop.img of=/dev/block/mmcblk0p39 bs=1M && \
              dd if=/tmp/boot-pmos-ums.img of=/dev/block/mmcblk0p37 bs=1M && sync'
   ```

   **TWRP обязателен** — без установленного TWRP планшет уходит в бутлуп.
   **Не прошивайте самодельный `vbmeta-disabled`** (и тем более пустой/нулевой
   vbmeta) — это тоже приводит к бутлупу; стоковый `vbmeta` оставьте как есть.
   Если `dtbo` уже был заменён ранее, повторять не нужно.

3. **UMS-сеанс.** Перезагрузите планшет в загрузочный образ из `boot`
   (`boot-pmos-ums.img`). На ПК появится USB-диск `GTA8EMMC0001`. Если диск не
   появился — переподключите USB‑C. Все команды ниже — в этом сеансе.

4. **Разметка eMMC** (удаляет `userdata` p53, остальные разделы не трогает):

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/repartition-gta8.ps1
   ```

   Создаются ESP 512 МиБ (`S:`, FAT32, метка `SYSTEM`), MSR 16 МиБ и NTFS `W:`
   (`Windows`). Бэкап GPT пишется в `out/gta8-gpt-backup.bin`, списки разделов —
   в `out/gta8-partitions-*.txt`.

5. **Применение Windows ISO** (индекс Windows 11 Pro выбирается по имени; можно
   задать `-Index`):

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-1-apply.ps1 `
       -Iso E:\ISO\win11-arm64-25h2-en-us.iso
   ```

   Для чистой переустановки поверх уже размеченного диска используйте `-Format`
   (форматирует `S:` и `W:` на диске `GTA8EMMC0001`). Если при первой загрузке
   Windows появляется ошибка «The computer restarted unexpectedly...», начните
   установку заново с `-Format`.

6. **Offline-настройка:** DISM-инъекция подписанных драйверов
   (`sprdsdhc`, `gta8himax`, `gta8batt`, `gta8sdio`, `gta8wcn` — если есть в
   `signed/`), установка сервиса `gta8ppm`, тестовый сертификат, правки
   реестра и `unattend.xml` (локальный админ `gta8` с пустым паролем и
   авто-логином):

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-2-configure.ps1
   ```

7. **Загрузочные файлы ESP и BCD:** `bcdboot`, замена загрузчиков на ARM64
   (`bootmgfw.efi`, `bootmgr.efi`), `bootaa64.efi`/`bootx64.efi`, BCD с
   `numproc 1`, `testsigning on`, `nointegritychecks on`,
   `bootstatuspolicy IgnoreAllFailures`, `sos on`, `bootlog on`:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools/install/winprep-3-boot.ps1
   ```

8. **Возврат UEFI в `boot`:** запишите `images/boot-gta8.img` в `mmcblk0p37`
   (rawflash из UMS-сеанса или `dd` из TWRP):

   ```powershell
   powershell -ExecutionPolicy Bypass -File `
       Platform\Samsung\ums512\gta8\Windows\tools\gta8_rawflash.ps1
   ```

   По умолчанию rawflash проверяет, что в `boot` сейчас лежит
   `images/boot-pmos-ums.img` (SHA‑256 `FD042D39…BB2BAC8C`). Если UMS-образ
   пересобран и его хэш отличается, передайте `-ExpectedOld ''`. После записи
   перезагрузите планшет в Windows.

9. **Дополнительные драйверы после установки** ставятся офлайн из UMS-сеанса
   через DISM (или скриптами цикла `tools/`):
   `dism.exe /Image:W:\ /Add-Driver /Driver:<путь>\signed\<driver>.inf /ForceUnsigned`.
   Драйвер `gta8ppm` — это kernel-сервис без INF (копируется в
   `System32\drivers` и регистрируется в offline `SYSTEM` hive).

10. **Диагностика:** `gta8_diag.ps1` + `gta8_run.cmd` на ESP выполняются при
    загрузке Windows и пишут `C:\esp\logs\gta8_diag.log`; после возврата в TWRP
    `gta8_cycle.ps1` забирает лог и запускает `decode_sdio_log.py`. Подробнее:
    [`tools/README.md`](Platform/Samsung/ums512/gta8/Windows/tools/README.md).

> Скрипты `winprep-2-configure.ps1` (авто-логин с пустым паролем) и
> `gta8_ums_setup.ps1` (отключает UAC, меняет раздел `boot`) используйте только
> на выделенном тестовом устройстве.

## Пересборка обслуживающих образов

Все скрипты ищут `avbtool.py` в `tools/avbtool.py` или `~/tools/avb/avbtool.py`;
путь можно задать переменной `AVBTOOL`. Для WSL/Linux нужны `python3`, `zstd`,
`cpio`, `dtc`.

```bash
# UMS-образ: нужен исходный pmOS boot image (из порта librehat или бэкап)
./tools/make-pmos-ums-gta8.sh ~/gta8-backup/boot-current.img images/boot-pmos-ums.img

# dtbo-noop.img (dtc + DT table + AVB hash footer, 8 MiB)
./tools/make-dtbo-noop-gta8.sh
```

Исходный pmOS boot image можно получить из сборки/установки
[librehat/gta8-sm-x200-linux](https://github.com/librehat/gta8-sm-x200-linux) либо
из бэкапа раздела `boot` до замены.

## Wi‑Fi / UWE5622: текущее состояние

Разработка остановлена на этапе bring-up. Драйвер `gta8wcn` 1.0.0.17 умеет:
инициализировать SDIO-карту, загрузить прошивку и INI, синхронизироваться с CP,
отправить `OPEN`/`SCAN`/`CONNECT`, выполнить WPA2‑PSK 4-way handshake на стороне
хоста (PMK PBKDF2‑HMAC‑SHA1, PTK PRF‑512, MIC msg3, AES Key Wrap, `KEY ADD`
PTK/GTK), отправить ARP и принять ответ от шлюза (эталонные логи `diag38`/`diag39`).
Следующий шаг для полноценного Wi‑Fi — минимальный **WiFiCx/WDI**-минипорт поверх
этого транспорта (не начат). Технические детали (SDHCI/квирки, MEM_PD save/restore,
команды/каналы, WPA2) сохранены в исходниках `gta8sdio`/`gta8wcn` и README.
Файл прошивки `wcnmodem.bin` (~10 МБ) в репозиторий не входит; положите его в
`out/firmware/wcnmodem.bin`, тогда `winprep-2-configure.ps1` или
`gta8_ums_offline_driver_wcn.ps1` скопируют его в
`C:\Windows\System32\drivers\gcn\wcnmodem.bin` на планшете.

## Лицензии и благодарности

- **librehat** — [gta8-sm-x200-linux](https://github.com/librehat/gta8-sm-x200-linux)
  (Nura Edge / postmarketOS для SM-X200/SM-X205) и ядро
  [librehat/linux](https://github.com/librehat/linux): pmOS/Linux-ядро и исходный
  boot image, ставший базой для `boot-pmos-ums.img`, DTBO no-op (`dtbo-noop.dts`),
  аппаратная документация.
- [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd) — база UEFI-порта,
  она в свою очередь основана на [edk2-msm](https://github.com/edk2-porting/edk2-msm)
  (Renegade Project) и [SimpleInit](https://github.com/BigfootACA/simple-init);
  см. исходный README edk2-sprd и заголовки файлов.
- AOSP `avbtool` / `mkbootimg` (Apache‑2.0) — упаковка и AVB-футеры образов.
- Код `GPLDrivers` и драйверы с `SPDX-License-Identifier: GPL-2.0-only`
  распространяются под GPLv2; остальной код — под лицензиями из заголовков файлов
  (`gta8sdio` основан на Microsoft SDHC sample).
