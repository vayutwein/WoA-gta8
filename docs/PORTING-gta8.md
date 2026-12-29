# Project Silicium — Samsung Galaxy Tab A8 10.5 (SM-X200) port

Порт UEFI-прошивки (EDK2) на планшет **Samsung Galaxy Tab A8 10.5 (2021)**, Wi-Fi модель
**SM-X200** (кодовое имя Samsung — *gta8*), SoC **Unisoc UMS512 / Tiger T618** (SharkL5Pro).

База: форк [hxzbaka/edk2-sprd](https://github.com/hxzbaka/edk2-sprd) (EDK2-порт для
Spreadtrum/Unisoc), в котором UMS512 уже поддержан на уровне SoC (дисплей, PMIC, eMMC,
USB, GPIO, I2C, ACPI, BootShim, установщик). В Mu-Silicium поддержки Unisoc нет, поэтому
здесь используется та же идеология Project Silicium / Renegade, но с UMS512-базой.

## Аппаратные данные (из mainline DTS `ums512-samsung-gta8.dts`)

| Узел | Что известно | Статус в порте |
|---|---|---|
| SoC | UMS512 (SharkL5Pro), 8 ядер (2×A75 + 6×A55), GICv3 | из `ums512.dsc` |
| RAM | 4 GiB: 2 GiB ниже 4 GiB (0x80000000…) + 2 GiB выше (0x1_00000000…) | профиль `Mem4G` |
| Дисплей | 1200×1920, панель и DSI-видеолинк инициализирует загрузчик (LK); splash-фреймбуфер 32bpp @ `0x9E000000`, carveout `0x9E4000` | PCD 1200×1920, `PcdMipiDisplayInitialized=TRUE` |
| Тачскрин | SPI2 (0x70a00000): Himax HX83102E (CS0), Novatek NT36523B (CS1), FocalTech FT8201AB (CS2); reset AP GPIO145, IRQ EIC async 0 | TODO: свой драйвер (в базе только Synaptics S3908) |
| Кнопки | Power: PMIC EIC1 (active low); Vol+: AP GPIO125 (active low); Vol−: PMIC EIC4 (active high); Hall: AP GPIO84 | добавлен `SprdButtonDxe` для gta8 |
| Зарядка | BQ25890 @ I2C4 0x6a (этот экземпляр) **или** SGM41542 @ 0x3b | TODO: проверить/добавить (в базе SprdPmic) |
| eMMC | контроллер sdio3, HS400; `boot` = 64 MiB | базовый `SprdEmmcDxe` |
| USB | MUSB OTG + SC2730 Type-C PD; в Linux по умолчанию peripheral, host через role-switch | TODO: проверить host-режим в UEFI |
| UART | uart1 / debug @ `0x70100000`, 115200 | PCD базы совпадает |
| Питание/PMIC | SC2730 (+ SC2720?), EIC, FGU | базовый `SprdPmicDxe` |
| Загрузка | Samsung LK: boot.img header v2, pagesize 2048, base 0, kernel_offset 0x8000, ramdisk_offset 0x05400000, tags 0x100, dtb 0x01f00000, AVB hash footer, размер 64 MiB | TODO: упаковщик `boot.img` |

## Карта памяти

В `Platform/Samsung/ums512/gta8/Library/PlatformMemoryMapLib/PlatformMemoryMapLib.c`
сделана gta8-специфичная карта: из общей UMS512-карты выделены carveout'ы из DTS
(ddrbist, sysdumpinfo, rebootescrow, audio-пулы, CP modem, sec_debug, ss_plog, SHM,
SVP/DRM 0xE32AE000–0xEFAAE000, FaceID, VDSP, display CMA, writeback, ramoops,
debug-mem на 0x1_00000000). В общей карте эти области были помечены как обычная RAM.

## План работ

- **M0. Сборочное окружение** (WSL Ubuntu 22.04): подмодули edk2/edk2-platforms/SimpleInit/Installer,
  `uuid-dev`, `gettext`, `python3-pil`, `iasl`, clang/ld.lld — сейчас в WSL нет части пакетов
  и нет пароля sudo; есть Android clang r383902 в `~/toolchains`.
- **M1. Первая сборка и загрузка**: `uefi-gta8-kernel` (BootShim + FD) в Samsung boot.img →
  Heimdall flash `boot` → экран UEFI Shell / SimpleInit.
- **M2. Ввод и накопитель**: кнопки (сделаны в коде), USB host (клавиатура/мышь/флешка), eMMC.
- **M3. Загрузка ОС**: DTB (mainline gta8) + ACPI/DSDT для gta8, загрузка postmarketOS
  (EFI stub / SimpleInit + FDT) с eMMC.
- **M4. Периферия**: драйвер тача под конкретный контроллер, зарядка BQ25890/SGM41542,
  USB role switch, RTC/батарея.
- **M5. Полировка**: логотип/тема Silicium, gta8-специфичный DSDT, установщик/упаковка,
  документация и upstream PR в edk2-sprd.

## Статус

- [x] Клон базы edk2-sprd в `D:\Silicium-x200`
- [x] `configs/devices/gta8.conf`
- [x] `Platform/Samsung/ums512/gta8/gta8.dsc`, `gta8.fdf.inc`
- [x] `SprdButtonDxe` (power / vol+ / vol− по DTS gta8)
- [x] gta8 `PlatformMemoryMapLib` (проверена на пересечения и разрывы)
- [ ] Подмодули и сборочные зависимости
- [ ] Первая сборка
- [ ] Упаковка boot.img и прошивка
- [ ] Проверка на устройстве
