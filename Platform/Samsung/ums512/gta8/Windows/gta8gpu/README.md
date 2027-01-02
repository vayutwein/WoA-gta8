# gta8gpu — WDDM display-only driver + Mali-G52 bring-up для Samsung Galaxy Tab A8 (gta8)

Драйвер видеоподсистемы Windows 11 ARM64 для планшета **SM-X200 / UMS512
(Tiger T618)**. **Этап 1** — «дисплейный» драйвер (KMDOD): WDDM-адаптер
забирает у UEFI/LK уже инициализированный кадровый буфер 1200×1920 и выводит
рабочий стол/окна в него программной копией (PresentDisplayOnly). **Этап 2** —
безопасный bring-up Mali‑G52: питание домена `GPU_TOP`, клоки GPU, снятие
reset, soft-reset и чтение идентификации/фич GPU. **Этап 3** — проверка MMU
(`ARM_MALI_LPAE`) и очереди заданий: строится 4-уровневая таблица страниц,
включается AS0 и на JS0 выполняется `WRITE_VALUE` job. **Этап 4** — первый
реальный рендер: vertex/tiler/fragment job'ы рисуют полноэкранный красный
треугольник в линейный `R8G8B8A8_UNORM` render target 64×64. Полноценного
WDDM render KMD/UMD и видеодекодера пока нет — см. «Ограничения».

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
| Mali‑G52 MMU + job submit (этап 3): `ARM_MALI_LPAE`, AS0, JS0 `WRITE_VALUE` | Работает на устройстве: трансляция GPU VA `0x40000000` → PA, job выполнен (`done=1 err=0`, target `0xCAFEBABE`), без fault'ов |
| Mali‑G52 рендер (этап 4): vertex/tiler/fragment job'ы, VS/FS, растеризация | Работает на устройстве: треугольник в 64×64 `R8G8B8A8_UNORM` RT, `good=4096/4096`, центр/первый/последний пиксель `0xFF0000FF` (непрозрачный красный), без fault'ов |
| Mali‑G52 MP2 (полный WDDM render KMD/UMD, прошивка/планировщик, видео) | Нет; только автономные тесты MMU/рендера в `GpuInit.cxx` |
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

### Этап 3 (`Gta8TestMaliMmuAndJob` в `GpuInit.cxx`)

Проверка трансляции Mali MMU и отправки задания без прошивки (mainline
Panfrost для G52 прошивку не загружает):

1. Выделяется физически непрерывная некэшируемая память
   (`MmAllocateContiguousMemorySpecifyCache`, `MmNonCached`) под 4 таблицы
   страниц, страницу job-цепочки и целевую страницу.
2. Строится 4-уровневая таблица `ARM_MALI_LPAE` (4 КиБ, сдвиги 39/30/21/12):
   GPU VA `0x40000000` → страница job, `0x40001000` → целевая страница;
   leaf-PTE с `TYPE_BLOCK`, HAP read/write, `SH_OS`, атрибут NC (индекс 0).
3. Включаются L2/шейдеры/тилер (`L2/SHADER/TILER_PWRON_LO`, опрос `*_READY_LO`),
   для AS0 выполняется `FLUSH_MEM` (с `AS_LOCKADDR` + `AS_COMMAND_LOCK`),
   пишутся `AS_TRANSTAB = pgd | TABLE | READ_INNER`,
   `AS_MEMATTR = 0x00888D88`, `AS_TRANSCFG = ADRMODE_LEGACY` и `AS_COMMAND_UPDATE`.
4. В странице job формируется 56-байтный `WRITE_VALUE` job (`is_64b`, тип 2,
   `IMMEDIATE_32` в VA `0x40001000`) и запускается на JS0 с конфигом
   Panfrost (AS0 в младших битах, приоритет 8, clean/invalidate flush,
   `JOB_CHAIN_FLAG`, `ENABLE_FLUSH_REDUCTION`). Результат опрашивается по
   `JOB_INT_RAWSTAT` (`done`/`err`), затем проверяется магия в целевой странице.
5. В конце AS0 выключается (`TRANSCFG=UNMAPPED`, `UPDATE`), выполняется
   soft-reset GPU и питание ядер снимается; память освобождается.

Фактический лог этапа 3 на устройстве: `mem phys=0x17FDF8000`,
`success=1 target=0xCAFEBABE`, `done=1 err=0`, `as0 fault=0`, `mmuint=0`,
`MMU disable flush=1 update=1`, `cleanup soft_reset done=1`. Сбои не фатальны
для дисплейного драйвера: тест ограничен таймаутами и всегда возвращает GPU
в сброшенное состояние.

### Этап 4 (`Gta8TestMaliRender` в `GpuInit.cxx`, `Stage4Blob.h`)

Автономный рендер-тест без прошивки/UMD: полноэкранный треугольник в
линейный `R8G8B8A8_UNORM` render target 64×64 (16 КиБ), читаемый обратно CPU
через некэшируемую память.

1. `Stage4Blob.h` содержит подготовленный на хосте (Mesa panfrost/nir, arch 7,
   Mali‑G52) блоб на 64 КиБ: VS/FS бинарь, sample LUT, RT, position buffer,
   varying/attribute дескрипторы, RSD+blend, viewport, TLS, tiler heap/context,
   FBD+RT descriptor и три job'а. Блоб маппится в GPU VA `0x40000000`, tiler
   heap 1 МиБ — отдельно в `0x40010000` (256 страниц). В MMU-таблице
   отображаются 4 страницы таблиц, 16 страниц блоба и heap.
2. VS (без атрибутов, по `gl_VertexID`) пишет позиции окна
   `(0,0)`, `(128,0)`, `(0,128)` (z=0.5, w=1) в position buffer; FS выдаёт
   константный `(1,0,0,1)`. Blend opaque, early-ZS `kill=2 update=2`.
3. На JS1 отправляется цепочка `VERTEX` → `TILER` (зависимость tiler от vertex
   по индексу job'а), tiler использует `hierarchy_mask=0x82`, FBD 64×64,
   эффективный тайл 16×16 (4×4 тайла). Фрагментный job на JS0 отправляется
   **только после завершения JS1** — фрагмент читает tiler heap, и без
   неявных BO-fence'ов ядра (как в Mesa) при одновременном старте JS0 читал
   пустой список.
4. Проверка: `done0=1 done1=1 err=0 success=1`, `good=4096/4096`,
   `nonzero=4096`, `first=center=last=0xFF0000FF`. В little-endian 32-битном
   слове для `R8G8B8A8_UNORM` это байты `R=FF,G=00,B=00,A=FF` — непрозрачный
   красный (упакованный красный для BGRA/ARGB был бы `0xFFFF0000`). Fault'ы
   GPU/MMU нулевые, после теста AS0 выключается, GPU сбрасывается и питания
   ядер снимается.

Фактический лог этапа 4 на устройстве: `pages=276 blob=0x10000`,
`vtc done=1 raw=0x00000002 js1_status=0x00000000`,
`submitted vtc=0x40005400 frag=0x400055C0 cfg=0x00087B00`,
`result done0=1 done1=1 err=0 success=1`,
`pixels good=4096/4096 nonzero=4096 first=0xFF0000FF center=0xFF0000FF last=0xFF0000FF`,
`gpuint fault=0x00000000`, `as0 fault=0x00000000 mmuint=0x00000000`,
`done success=1`.

Следующие этапы для полноценного GPU-драйвера: полный WDDM KMD (рендер)
+ UMD, прошивка/планировщик, видео-блоки, аппаратный DPU-модсет и управление
подсветкой.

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
