# gta8gpu — WDDM display-only driver для Samsung Galaxy Tab A8 (gta8)

Драйвер видеоподсистемы Windows 11 ARM64 для планшета **SM-X200 / UMS512
(Tiger T618)**. Это **этап 1** («дисплейный» драйвер, KMDOD): WDDM-адаптер
забирает у UEFI/LK уже инициализированный кадровый буфер 1200×1920 и выводит
рабочий стол/окна в него программной копией (PresentDisplayOnly). Ускорения
Mali‑G52 пока нет — см. «Ограничения».

- ACPI-устройство: `ACPI\GTA8003` (DSDT-устройство `GPU0`, см.
  `Silicon/Spreadtrum/ums512/AcpiTables/DSDT/display.asl`)
- Режим: единственный — нативный **1200×1920** (портрет), 32 bpp, частота
  панели задана LK; другие режимы не рекламируются
- Кадровый буфер: физический адрес `0x9E000000`, stride 4800 (`1200×4`),
  берётся через `DxgkCbAcquirePostDisplayOwnership` (fallback — те же
  константы из `gta8.dsc` / `PlatformMemoryMapLib.c`)
- DIMM: WDDM 1.2 display-only (`DxgkInitializeDisplayOnlyDriver`,
  `displib.lib`), без рендер-движка, без аппаратного курсора
- Поворот: программный, Identity/Rotate90/Rotate180/Rotate270 (CPU-блиттер),
  что позволяет Windows вращать портретную панель в альбомную ориентацию
- Привязка: в ключ драйвера пишется `SoftGPUAdapter=1` — без него dxgkrnl
  отклоняет перечисление video-output потомка (код 43)
- Лог: `C:\gta8_gpu.log` (best effort; туда пишутся параметры кадрового
  буфера из StartDevice и fallback)

## Что уже есть и чего нет

| Возможность | Статус |
|---|---|
| WDDM display-only адаптер (замена Microsoft Basic Display) | Работает на устройстве: один дисплей, без кода 43 |
| Вывод через LK/UEFI framebuffer 1200×1920 | Реализован (CPU blit dirty rects, синхронно) |
| Программный поворот 0/90/180/270° | Реализован |
| Режимы кроме 1200×1920 | Нет: DPU/DSI не перепрограммируются |
| Mali‑G52 MP2 (шейдеры, render, UMD) | Нет; только строка `ChipType` в реестре |
| Инициализация DPU/DSI, подсветка, аппаратный курсор | Нет |
| Сон/гибернация (D3), горячее подключение | Нет (как у KMDOD-сэмпла) |

Следующие этапы для полноценного GPU-драйвера: инициализация Mali‑G52
(прошивка/планировщик заданий), полный WDDM KMD + UMD (рендер), аппаратный
DPU-модсет и управление подсветкой.

## Сборка

Нужны WDK 10.0.26100.0 (ARM64 KM), `clang-15` с
`--driver-mode=cl --target=aarch64-pc-windows-msvc` и `lld-link-15` (WSL).
Исходники ведутся от сэмпла Microsoft `video/KMDOD`
(`BDD*.cxx`, `Blt*.cxx`, `memory.cxx`) с адаптацией под gta8.

```sh
WDK=/path/to/wdk ./build.sh          # -> build/gta8gpu.sys
```

## Подпись

```powershell
powershell -ExecutionPolicy Bypass -File sign.ps1
```

Выход: `signed/gta8gpu.{sys,inf,cat}` и `signed/gta8_test.cer` (сертификат
`CN=GTA8 WoA Test`).

## Установка и проверка

Драйвер привязывается к `ACPI\GTA8003`, поэтому **нужен UEFI-образ с
обновлённым DSDT** (в `display.asl` добавлено устройство `GPU0`):

```sh
./build.sh --device gta8 && ./tools/pack-bootimg-gta8.sh
```

затем записать новый `images/boot-gta8.img` в `boot`.

Офлайн-установка из UMS-сеанса (`images/boot-pmos-ums.img`, диск
`GTA8EMMC0001` на диске 4):

```powershell
powershell -ExecutionPolicy Bypass -File `
    Platform\Samsung\ums512\gta8\Windows\tools\gta8_ums_offline_driver_gpu.ps1
```

или вручную:

```powershell
dism.exe /Image:W:\ /Add-Driver /Driver:.\signed\gta8gpu.inf /ForceUnsigned
```

После загрузки Windows проверить:

- Диспетчер устройств → «Видеоадаптеры»: `GTA8 WDDM Display-Only Adapter`;
  устройство `ACPI\GTA8003` без кода ошибки;
- `Get-CimInstance Win32_VideoController` — 1200×1920;
- `C:\gta8_gpu.log` — строка `StartDevice: fb=0x9e000000 1200x1920 pitch=4800 ...`;
- `gta8_diag.ps1` собирает раздел `gta8gpu display diag` и копирует лог на ESP
  (`gta8_run.cmd`).

Если драйвер не запускается (код 43/ошибка в setupapi.dev.log), вернуть
Microsoft Basic Display: удалить пакет `pnputil /delete-driver oemXX.inf /uninstall /force`
или откатить установку из UMS-сеанса (`dism /Remove-Driver`).

### Отключение Microsoft Basic Display

Если в системе остаются два активных WDDM-адаптера (`gta8gpu` и Microsoft
Basic Display), появляются фантомный второй дисплей и артефакты в общем
кадровом буфере. Basic Display нужно отключить в офлайн-реестре (TWRP/UMS):

- `ControlSet001\Services\BasicDisplay` → `Start = 4` (SERVICE_DISABLED);
- `ControlSet001\Enum\ROOT\BASICDISPLAY\0000` → `ConfigFlags = 1`
  (CONFIGFLAG_DISABLED);
- удалить дочерние мониторы `Enum\DISPLAY\Default_Monitor\1&8713bca&*` и
  сохранённые конфигурации/подключения `GraphicsDrivers\Configuration` и
  `Connectivity`, ссылающиеся на `MSNILNOEDID_1414_008D...`.

После этого Windows создаёт схему с единственным монитором
`Integrated Monitor` (`3&30be81f1&0&UID0`) нашего адаптера.

## Лицензия и благодарности

Основано на сэмпле Microsoft **Kernel mode display-only miniport driver
(KMDOD)**, `microsoft/Windows-driver-samples/video/KMDOD` (MIT License,
Copyright (c) Microsoft Corporation). Изменения для gta8 — под лицензией
репозитория (см. корневой `LICENSE`).
