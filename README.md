# CrossFire Reborn

Windows-платформа (C++20 ядро + C# .NET 8 WPF) для работы с несколькими видеокартами: мониторинг и раздельный учёт VRAM, замер обмена между картами, тестовый рендер с Dual Render и AMD FSR 1.0, слой Vulkan для игр.

> **Главный принцип.** Программа не объединяет две видеопамяти в одну. У каждой карты свой пул, обмен между картами идёт через оперативную память (прямой VRAM→VRAM возможен только при аппаратном P2P / Linked Device Group, и ядро это честно проверяет). Если выигрыша нет, режим не включается.

Это форк с новым интерфейсом (`ui/CrossFireOverlay`). Что проверено и что нет, смотрите в [docs/ANALYSIS_AND_PORT.md](docs/ANALYSIS_AND_PORT.md), архитектура — в [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

> **Итог исследования двух карт (13–17.12.2026):** на реальных играх прироста нет, на своих DX12-сценах +52…+93%. Этапы, цифры, провалы и причины: [docs/RESEARCH_HISTORY.md](docs/RESEARCH_HISTORY.md); краткий отчёт на английском: [docs/REPORT_FOR_ANTIGRAVITY.md](docs/REPORT_FOR_ANTIGRAVITY.md).

---

## Статус: что работает и что проверено

| Часть | Статус |
|---|---|
| Обнаружение GPU (DXGI + Vulkan 1.1), телеметрия (DXGI, PDH, NVML, ADL) | Работает, проверено на GTX 1060 + Intel HD 630 |
| Раздельный учёт VRAM, каталог ресурсов, холодный кэш, стриминг | Работает, покрыто тестами ядра |
| Проверка P2P / Device Group, бенчмарк передачи 4–128 МБ через ОЗУ | Работает, проверено |
| Тестовый Vulkan-рендерер, `FPS / 1% Low / 0.1% Low`, 3D-предпросмотр | Работает |
| **FSR 1.0 EASU + RCAS** (алгоритм AMD, шейдеры `core/shaders`) | Проверен численными тестами на реальном GPU |
| Dual Render (split-frame, асинхронное чтение полосы) | Работает. **Прирост FPS не доказан**: на GTX 1060 + HD 630 он отрицательный. Оценить можно только на двух равных картах |
| Планировщик Multi-GPU | По умолчанию публикует только Single GPU, пока многокарточный режим выключен |
| Слой Vulkan (`CrossFireVulkanLayer.dll`) | По умолчанию: нативный рендер на GPU 0, RCAS-резкость и счётчик FPS. В живых играх **не проверялся** |
| Интерфейс (7 разделов, тосты, трей, SQLite) | Работает |

### Экспериментальный режим
Зеркалирование кадров (shadow-AFR), завышение `heapBudget` и spillover на вторую карту **выключены по умолчанию**: результат второй карты не попадал в картинку, а завышенный бюджет вводил игру в заблуждение. Для лабораторных опытов: переменная окружения `CFR_EXPERIMENTAL_MULTI_GPU=1`.

### Про FSR в играх
Слой в игре применяет только RCAS (резкость). Апскейл EASU возможен, когда приложение рендерит в меньшем разрешении, как в тестовом рендерере.

---

## Структура

```
core/            C++20: ядро (CrossFireCore.exe), слой Vulkan, тесты
  src/           hardware, monitor, ipc, vram, transfer, streaming, assist,
                 render (FSR 1.0), diagnostics, scheduler
  layer/         CrossFireVulkanLayer.dll (неявный слой Vulkan)
  shaders/       GLSL-исходники FSR 1.0 (SPIR-V встроен в src/render/FsrShaders.inc)
  tests/         автотесты ядра и слоя
ui/CrossFireOverlay/       основной интерфейс (WPF, MVVM)
ui/CrossFireControlCenter/ прежний интерфейс (для сравнения)
ui/DesignPrototype/        прототип дизайна по референсу
docs/            архитектура, анализ, референс дизайна
tools/           DXVK, VKD3D, glslang
```

---

## Сборка

Нужны: MinGW-w64 (GCC), CMake, Ninja, .NET 8 SDK. Тулчейн ожидается в `.toolchain\mingw64`.

**Ядро и слой**
```powershell
cmake -S core -B core/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build core/build -j 8 --target CrossFireCore CrossFireVulkanLayer CrossFireCoreTests
```
Цели указывайте явно: цель `ALL` собирает ещё модуль Vulkan-Hpp, который на MinGW не нужен.

**Тесты**
```powershell
core/build/CrossFireCoreTests.exe
core/build/CrossFireVulkanLayerTests.exe
core/build/CrossFireSchedulerTests.exe
core/build/CrossFireRenderTests.exe
core/build/CrossFireLayerSceneTests.exe   # настоящий Vulkan + слой на вашей видеокарте
core/build/CrossFireAfrTests.exe          # конвейер AFR и «Замер для двух карт» на тестовой сцене
```
(тесты собираются целями `CrossFireVulkanLayerTests`, `CrossFireSchedulerTests`, `CrossFireRenderTests`, `CrossFireLayerSceneTests`, `CrossFireAfrTests`)

**Интерфейс**
```powershell
dotnet publish ui/CrossFireOverlay/CrossFireOverlay.csproj -c Release -r win-x64 --no-self-contained -p:PublishSingleFile=true
```
Рядом с `CrossFireOverlay.exe` должны лежать `CrossFireCore.exe` и `e_sqlite3.dll`.

**Шейдеры FSR** (нужны только при правке `core/shaders/*.comp`): компилируются glslang из `tools/glslang`, затем SPIR-V переносится в `core/src/render/FsrShaders.inc`.

---

## Риски и честные оговорки по функциям слоя
- **Качество текстур** (выключено по умолчанию) меняет размеры создаваемых текстур. Не включайте его в играх с античитом (EAC, BattlEye и подобные) и в онлайн-играх, где важна целостность клиента: слой Vulkan подгружается в процесс игры, и сторонний слой может быть воспринят как вмешательство. Для одиночных игр риск ниже, но игры, читающие размер текстур сами, могут показать артефакты.
- **Приоритеты памяти** работают только если игра сама включила `VK_EXT_memory_priority`.
- **Многокарточные пути слоя** (теневой AFR, расширение бюджета, spillover) по умолчанию выключены и включаются только `CFR_EXPERIMENTAL_MULTI_GPU=1` для лабораторной работы.

## Ограничения железа
1. **AMD GCN 1.0 (R9 270X, 2 ГБ):** максимум Vulkan 1.1/1.2, расширения 1.3+ не используются.
2. **ASUS PRIME Z270-P:** `PCIe 3.0 x16` + `x4` через чипсет, аппаратного P2P нет, обмен идёт через ОЗУ. Вторая карта на x4 ограничивает пропускную способность.
3. **Разные карты (GTX 1060 + Intel HD 630):** встройка использует общую память и в Dual Render замедляет рендер. Для оценки Dual Render нужны две одинаковые или близкие карты.
4. **Сторонние игры:** слой работает в 64-битных Vulkan-играх, а DX9/10/11 только через DXVK (DX12 через VKD3D-Proton). Античиты могут реагировать на слой и подменённые DLL: используйте только в одиночных играх.
