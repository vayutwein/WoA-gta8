# gta8gpu — WDDM display-only driver + Mali-G52 bring-up для Samsung Galaxy Tab A8 (gta8)

Драйвер видеоподсистемы Windows 11 ARM64 для планшета **SM-X200 / UMS512
(Tiger T618)**. **Этап 1** — «дисплейный» драйвер (KMDOD): WDDM-адаптер
забирает у UEFI/LK уже инициализированный кадровый буфер 1200×1920 и выводит
рабочий стол/окна в него программной копией (PresentDisplayOnly). **Этап 2** —
безопасный bring-up Mali‑G52: питание домена `GPU_TOP`, клоки GPU, снятие
reset, soft-reset и чтение идентификации/фич GPU. Рендера/UMD пока нет — см.
«Ограничения».

- ACPI-устройство: `ACPI\GTA8003` (DSDT-устройство `GPU0`, см.
  `Silicon/Spreadtrum/ums512/AcpiTables/DSDT/display.asl`); `_CRS` отдаёт
  Mali MMIO `0x60000000`, GPU APB `0x60100000`, AON APB `0x327D0000`,
  PMU APB `0x327E0000` и IRQ 60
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
| Mali‑G52 bring-up (этап 2): `GPU_EB` + `GPU_TOP`, клоки, reset, ID/фичи | Работает на устройстве: `GPU_ID=0x74021000` (G52, product `0x7402`), `shader_present=0x3` (MP2), `tiler_present=0x1`, `l2_present=0x1`, `JS=0x7`, `MMU=0x2823` |
| Mali‑G52 MP2 (шейдеры, render, UMD, прошивка/планировщик) | Нет; только чтение ID/фич и soft-reset |
| Инициализация DPU/DSI, подсветка, аппаратный курсор | Нет |
| Сон/гибернация (D3), горячее подключение | Нет (как у KMDOD-сэмпла) |

### Этап 2 (`GpuInit.cxx`)

В `StartDevice()` после регистрации HW info вызывается `Gta8ProbeMaliGpu()`.
Последовательность взята из mainline `drivers/pmdomain/sprd`, `drivers/clk/sprd`
и `drivers/gpu/drm/panfrost`:

1. `AON_APB + 0x1000` ← `BIT(11)` — включаем gate `GPU_EB`;
2. `PMU_APB + 0x2030` ← `GENMASK(25,24)` — снимаем force-shutdown домена
   `GPU_TOP`, ждём 50 мс;
3. `GPU_APB + 0x2000` ← `BIT(0)` — снимаем reset ядра GPU;
4. `GPU_APB + 0x04/0x08/0x0C` — gate + mux/div: core/mem на 26 МГц (`ext-26m`,
   mux 0, div 1), sys div 1;
5. `GPU_INT_CLEAR/MASK`, `GPU_CMD=SOFT_RESET`, опрос `GPU_INT_RAWSTAT`
   (`RESET_COMPLETED`), затем чтение `GPU_ID`, `L2/Core/Tiler/Mem/MMU/AS/JS`
   и `shader/tiler/l2/stack_present`.

Результат пишется в `C:\gta8_gpu.log`. После этапа 2 GPU остаётся включённым
до следующей перезагрузки; DPU/дисплей не затрагиваются.

Следующие этапы для полноценного GPU-драйвера: инициализация Mali‑G52
(прошивка/планировщик заданий/MMU), полный WDDM KMD + UMD (рендер),
аппаратный DPU-модсет и управление подсветкой.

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
