# Samsung Galaxy Tab A8 10.5 (SM-X200) port

Порт UEFI-прошивки (EDK2) на планшет **Samsung Galaxy Tab A8 10.5 (2021)**, Wi-Fi модель
**SM-X200** (кодовое имя Samsung — *gta8*), SoC **Unisoc UMS512 / Tiger T618** (SharkL5Pro).
Цель: загрузить **Windows on ARM** (в перспективе — и mainline Linux/postmarketOS).

База: форк [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd) (EDK2-порт для
Spreadtrum/Unisoc), где UMS512 уже поддержан (дисплей, PMIC, eMMC, USB, GPIO, I2C, ACPI,
BootShim, SimpleInit, KernelErrataPatcher). В Mu-Silicium поддержки Unisoc нет, поэтому
используется идеология Renegade / edk2-msm, но на UMS512-базе.

Linux/postmarketOS-порт для SM-X200/SM-X205, pmOS-ядро и исходный boot image взяты из
порта **librehat**: [librehat/gta8-sm-x200-linux](https://github.com/librehat/gta8-sm-x200-linux)
и [librehat/linux](https://github.com/librehat/linux).

## Подтверждённые данные с конкретного экземпляра (SM-X200, R9JT403T5PM)

Снято с работающего postmarketOS (ядро 7.3.8-sprd-ums512, mainline DTS `ums512-samsung-gta8`).

| Узел | Что подтверждено | Статус в порте |
|---|---|---|
| SoC | UMS512-AC (T618), 8 ядер (2×A75 + 6×A55), GICv3, PMIC SC2730, crystal 26 МГц (`lcd_hx83102e_xy_inx_mipi_hdp`) | из `ums512.dsc` |
| RAM | 4 GiB (`androidboot.ddrsize=4096M`, MemTotal 3.47 GiB): 2 GiB ниже 4 GiB + 2 GiB по 0x1_7FFFF000 | профиль `Mem4G` |
| Дисплей | 1200×1920 (портрет), панель `lcd_hx83102e_xy_inx_mipi_hdp`, DSI/DPU инициализирует LK; splash-фреймбуфер `0x9E000000` (carveout `0x9E4000`) | PCD 1200×1920, `PcdMipiDisplayInitialized=TRUE` |
| Тачскрин | **Himax HX83102E** на SPI2 CS0 (`spi2.0`, база 0x70a00000), прошивка `hx83102e_xy_inx_firmware.bin`, reset AP GPIO145, IRQ EIC async 0. (Novatek NT36523B CS1 и FocalTech FT8201AB CS2 на этом экземпляре не используются) | TODO: драйвер под HX83102E (в базе только Synaptics S3908) |
| Кнопки | Power: PMIC EIC1 (active low); Vol+: AP GPIO125 (active low); Vol−: PMIC EIC4 (active high); Hall: AP GPIO84 | `Platform/Samsung/ums512/gta8/Drivers/SprdButtonDxe` |
| Зарядка | **BQ25890** (Texas Instruments) на AP I2C4 `0x70700000`, адрес `0x6a` (в Linux — `4-006a`, драйвер `bq25890-charger`). SGM41542 `0x3b` не обнаружен | TODO: в базовом `SprdPmicDxe` зашит FAN54015 на AON I2C — не наш случай |
| eMMC | 122 142 720 КиБ (116.5 GiB), HS400, `/dev/mmcblk0`, загрузочные `mmcblk0boot0/1` (4 МиБ) | базовый `SprdEmmcDxe` |
| USB | MUSB OTG (`musb-hdrc.13.auto`), Type-C PD SC2730; в Linux по умолчанию peripheral («not attached») | TODO: host-режим (VBUS через BQ25890 OTG boost) для клавиатуры/мыши/установки Windows |
| UART | uart1 / debug @ `0x70100000`, 115200 (`earlycon=sprd_serial,0x70100000,115200n8`) | PCD базы совпадает |
| Прочее | I2C: 3/4 — AP (0x70300000/0x70700000), 5 — hw; датчики на i2c-7; звук AW88266 ×4 на i2c-3; камеры на i2c-6 | вне M1 |

### Разделы eMMC (GPT, без A/B)

| Раздел | Устройство | Размер | Примечание |
|---|---|---|---|
| `boot` | `/dev/disk/by-partlabel/boot` = `mmcblk0p37` | 64 MiB | UEFI `images/boot-gta8.img`; для UMS-сеанса временно `images/boot-pmos-ums.img` |
| `recovery` | `mmcblk0p38` | 64 MiB | **TWRP обязателен** — без него бутлуп |
| `dtbo` | `mmcblk0p39` | 8 MiB | `images/dtbo-noop.img` — **no-op** (иначе LK выбирает DTBO по board_id 0x1100) |
| `vbmeta` | `mmcblk0p26` | 1 MiB | не трогать (стоковый); самодельный `vbmeta-disabled` и пустой vbmeta приводят к бутлупу |
| `vbmeta_bak` / `vbmeta_system` / `vbmeta_vendor` | p27 / p43 / p44 | 1 / 1 / 1 MiB | не трогать |
| `super` | `mmcblk0p46` | 6.3 GiB | Android system (не используется) |
| `userdata` | `mmcblk0p53` | 109.1 GiB | удалён и размечен под ESP 512 MiB (`S:`), MSR 16 MiB и NTFS Windows (`W:`, ~108 GiB) скриптом `tools/install/repartition-gta8.ps1` |

### Параметры загрузочного образа Samsung LK (проверено на текущем pmOS boot.img)

- `ANDROID!` header v2, page size 2048, base 0
- `kernel_offset = 0x00008000`, `ramdisk_offset = 0x05400000`, `tags_offset = 0x00000100`, `dtb_offset = 0x01f00000`
- `os_version = 12.0.0`, `os_patch_level = 2099-12`
- `dtb` — Android DT table (`0xd7b7ab1e`), собран из mainline `ums512-samsung-gta8.dtb`
  (файл `Platform/Samsung/ums512/FdtBlob_compat/gta8.dtb`, 47 480 байт)
- AVB: `avbtool add_hash_footer --partition_name boot --partition_size 67108864 --algorithm NONE`
- пустой `ramdisk` допустим (UEFI целиком лежит в kernel = `BootShim.bin` + `ums512_UEFI.fd`);
  на практике для gta8 упаковщик кладёт 1-байтовый placeholder (`ramdisk_size = 1`), т.к. с
  `ramdisk_size = 0` в паре с 32-МиБ FD образ не загрузился (см. примечание про FD ниже)

## Карта памяти

`Platform/Samsung/ums512/gta8/Library/PlatformMemoryMapLib/PlatformMemoryMapLib.c`
— gta8-специфичная карта: из общей UMS512-карты вырезаны carveout'ы из DTS и подтверждённые
dmesg (nomap/non-reusable): ddrbist, sysdumpinfo, rebootescrow, audio-пулы, sipc, smem/pmsys,
audiodsp, cp-modem, sec_debug, ss_plog, sml, tos, sh-mem, framebuffer 0x9E000000 (до 0x9F000000),
SVP/DRM 0xE32AE000–0xEFAAE000, FaceID 0xEFAAE000–0xEFFAE000, VDSP 0xF09AE000–0xF40AE000,
display CMA 0xFD708000–0xFF562000, writeback 0xFF562000–0xFFF80000, ramoops 0xFFF80000,
debug-mem 0x1_00000000. Пересечений и дыр в покрытии RAM нет (проверено скриптом).

UEFI: `FD_BASE = 0xCE000000`, `FD_SIZE = 0x01000000` (16 МиБ; задано в
`configs/devices/gta8.conf` и `Platform/Samsung/ums512/gta8/gta8.fdf`, в карте памяти
`UEFI FD (High)` 16 МиБ + `Main RAM 2C` 0xCF000000..0xD0000000); DXE heap
`0xA0000000..0xCE000000`; PrePi stack `0x9FF90000..0x9FFD0000`, CPU vectors `0x9FF8C000`.

> **Почему FD 16 МиБ.** Ядро в `boot.img` (`BootShim` 112 Б + FD) грузится LK по адресу
> `0x8000`, а DTB — по `0x01f00000`. С FD 32 МиБ blob занимал `0x8000..0x2008070` и
> перекрывал DTB (образ уходил в Download Mode). С 16 МиБ blob заканчивается на
> `0x1008070`, до DTB остаётся ~1 МиБ. Внешний `FVMAIN_COMPACT` в 16-МиБ FD занят на
> ~5.7 МиБ из 16 МиБ (`EFI_FV_TAKEN_SIZE = 0x576258`), внутренний сжатый `FVMAIN` —
> ~28.8 МиБ в распакованном виде (FDF авто-подбирает его размер, `NumBlocks = 0`).

## Сборка (WSL Ubuntu 22.04)

```bash
# зависимости: sudo apt install uuid-dev gettext python3-pil python3-git \
#   clang lld llvm acpica-tools nasm abootimg sshpass libssl-dev e2fsprogs mtools dosfstools \
#   zstd xz-utils qemu-utils parted gdisk android-sdk-libsparse-utils device-tree-compiler
cd /path/to/repo
./build.sh --device gta8                      # -> workspace/uefi-gta8-kernel (+ .gz)
./tools/pack-bootimg-gta8.sh                  # -> images/boot-gta8.img (64 MiB, AVB hash footer)
```
`AVBTOOL=~/tools/avb/avbtool.py` (или `tools/avbtool.py`) подхватывается автоматически; `SKIP_AVB=1` — без футера (только для отладки).
При проблемах со сборкой clang: `./build.sh --device gta8 --fixclang`, отладочный вывод на экран/ UART: `-r DEBUG -u`.
Ускорить сборку можно, если `workspace` держать на ext4 (сейчас `/mnt/d` — 9p, медленно).

Обслуживающие образы: `tools/make-pmos-ums-gta8.sh` (UMS-образ из pmOS boot image),
`tools/make-dtbo-noop-gta8.sh` (`dtbo-noop.img`). Установка Windows: `tools/install/`
(см. корневой README).

> **TWRP обязателен.** Без установленного TWRP в разделе `recovery` планшет уходит
> в бутлуп. Раздел `vbmeta` не трогайте.

## Прошивка и откат

Бэкап текущего состояния (сделан, лежит в WSL `~/gta8-backup/`):
`boot-current.img`, `dtbo-current.img`, `vbmeta-current.img`, `boot-file.img`, `ums512-samsung-gta8.dtb`, `initramfs-current`.

- **Heimdall (Windows, из Download mode: Vol+ & Vol− при подключении USB):**
  нужен свежий Heimdall (1.4.2, MSYS2 clang64) и драйвер WinUSB на `A03CORE`
  (`VID_04E8&PID_685D`): штатный Samsung `dg_ssudbus` libusb не открывает, поэтому один раз
  заменяем драйвер через Zadig 2.9 (WinUSB), затем
  `heimdall.exe print-pit --no-reboot`, `heimdall.exe flash --boot images/boot-gta8.img`
  (имя раздела в PIT — строчное `boot`, не `BOOT`). После действия с `--no-reboot`
  следующее действие требует `--resume`, либо переподключить USB.
  Аналогично пишется `images/dtbo-noop.img` (`--dtbo`). Раздел `vbmeta` не трогать.
- **Из TWRP (adb):** залить образ в `/tmp` и сделать
  `dd if=/tmp/boot-gta8.img of=/dev/block/mmcblk0p37 bs=1M conv=fsync` (boot),
  `mmcblk0p39` (dtbo). TWRP должен оставаться установленным в `recovery` —
  без него бутлуп.
- **С работающего pmOS по SSH:** залить образ через `scp` в `/tmp` и
  `sudo dd if=/tmp/boot-gta8.img of=/dev/disk/by-partlabel/boot bs=1M conv=fsync`, затем `sudo reboot`.
- **Откат:** прошить стоковый `boot` тем же способом.
- `dtbo` заменяется один раз на `images/dtbo-noop.img`; после этого не трогается.
  `vbmeta` не трогается, TWRP остаётся в `recovery`.

## План работ

- **M0. Сборочное окружение** — готово (WSL 22.04: clang 14, lld, iasl, nasm, msgfmt, PIL, submodules edk2/edk2-platforms/SimpleInit/freetype).
- **M1. Первая сборка и загрузка**: `uefi-gta8-kernel` → `boot-gta8.img` → прошить → увидеть UEFI/SimpleInit на экране.
- **M2. Ввод и накопитель**: кнопки (готово в коде), USB host (BQ25890 VBUS/OTG boost + Type-C source через SC2730), eMMC/ESP, тач HX83102E (позже).
- **M3. Windows on ARM**:
  - ACPI/DSDT достаточно базовых таблиц UMS512 (в `Socs.md` UMS512 = `Linux/Win`); проверить на gta8 и при необходимости адаптировать (SPCR не включать — см. y60.fdf.inc).
  - Windows требует один core (`numproc 1` в BCD) из-за ограничений управления питанием (README edk2-sprd); `KernelErrataPatcher` уже в образе.
  - Разметить `userdata`: ESP (FAT32, ~512 MiB) + NTFS под Windows (~64 GiB); установка WinPE/WIM или Dism++ (как в Renegade/edk2_m5a).
  - Драйверы Windows: базовый дисплей (MS Basic Display), eMMC/ACPI/UART — из коробки; тач/зарядка/кнопки — отдельные драйверы (ориентир: проекты `Kyros70/edk2_m5a`, `Seuj09/edk2-sprd`, WOA-Drivers).
- **M4. Периферия**: тач HX83102E, зарядка BQ25890, USB role switch, RTC/батарея.
- **M5. Полировка**: gta8-специфичный DSDT, установщик, документация.

## Статус

- [x] Клон базы edk2-sprd, ветка `gta8`
- [x] `configs/devices/gta8.conf`, `Platform/Samsung/ums512/gta8/gta8.dsc`, `gta8.fdf.inc`
- [x] `SprdButtonDxe` (Power/Vol+/Vol− по DTS gta8)
- [x] gta8 `PlatformMemoryMapLib`
- [x] Подмодули edk2/edk2-platforms/SimpleInit/freetype/openssl/brotli/softfloat/oniguruma
- [x] Зависимости сборки в WSL
- [x] Упаковщик `tools/pack-bootimg-gta8.sh` + `FdtBlob_compat/gta8.dtb`
- [x] Бэкап текущих разделов и файлов pmOS
- [x] Первая сборка (`UMS512_UEFI.fd` 16 МиБ)
- [x] Прошивка `boot` и проверка на устройстве: UEFI/SimpleInit-интерфейс загружается на экране 1200×1920
- [x] Образы: `images/boot-gta8.img`, `images/boot-pmos-ums.img`, `images/dtbo-noop.img`; TWRP в `recovery` обязателен (без него бутлуп)
- [x] Windows 11 ARM64 25H2 установлена и загружается с eMMC; eMMC (`sprdsdhc`), тач (`gta8himax`), батарея (`gta8batt`), CPU DVFS/CPPC (`gta8ppm`) работают
- [x] Скрипты установки Windows: `tools/install/`
- [x] Wi‑Fi/UWE5622 bring-up до Stage 9 (`gta8wcn` + `gta8sdio`); полноценный Wi‑Fi-стек (WiFiCx/WDI) не начат, разработка приостановлена
- [ ] USB host (OTG), Type‑C/PD, подсветка, big-кластер (FAN53555)
- [ ] Аудио, датчики, камеры, модем, GPU-ускорение
