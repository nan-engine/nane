# Архитектура системы хранения ассетов `nane` (Dev + Ship)

**Статус:** Архитектурная спецификация (Design RFC)  
**Область действия:** `modules/content`, `modules/authoring`, `src/nane_services.h`, `src/game_module_api.hpp`, `plugins/render_vulkan`  
**Связанные документы:** [AGENTS.md](../AGENTS.md), [ENGINE_MODULES.md](ENGINE_MODULES.md), [CONTENT_PIPELINE_CONTRACT.md](CONTENT_PIPELINE_CONTRACT.md)

---

## 1. Цели дизайна и зафиксированные решения

Система должна обеспечить быструю, предсказуемую и удобную работу с ассетами одновременно в **редакторе (Dev)** и в **релизной сборке (Ship)** при росте проекта до десятков тысяч ассетов и десятков гигабайт данных.

> **Главный принцип (честный WYSIWYG):**  
> Один бинарный рантайм-формат в Dev и Ship. Игровой цикл, рендер и физика никогда не декодируют PNG/JPEG/EXR, не парсят сырые JSON моделей/материалов/текстур и не пересчитывают LOD, Cluster LOD или meshlets на старте. Меняется только бэкенд чтения за единой виртуальной файловой системой (VFS).

### Зафиксированные архитектурные решения («золотая середина»)

| Решение | Выбранный вариант | Обоснование и компромиссы |
| --- | --- | --- |
| **Сжатие** | `None` + `LZ4` на старте; 1-байтовое поле `codec` с зарезервированным слотом `Zstd = 2` | Минимальная зависимость (2 C-файла, легко проверять под ASan), распаковка ~3–5 ГБ/с на ядро и быстрое сжатие для инкрементального кука в Dev. Подключение `Zstd` для более компактного Ship-билда не потребует смены формата. |
| **Область DDC** | Проектный `<project>/.nane/cache/` по умолчанию + интерфейс read-through цепочки `IDdcStore` под опциональный `NANE_SHARED_DDC` | Полная изоляция проектов (удаление папки не оставляет хвостов на системном диске, соответствует гигиене [AGENTS.md](../AGENTS.md)), отсутствие межпроцессных блокировок в базовом режиме. Общий кэш между проектами/ветками подключается явно при необходимости. |
| **Идентификация** | `AssetKey = XXH3_64(canonical_virtual_path)` с жёсткой проверкой коллизий при индексации/упаковке + обратный граф зависимостей в `AssetRegistry` | 100% совместимость с текущими проектами, сценами, префабами и динамическими путями в C++ Game DLL; чистые Git-диффы без дубликатов GUID при копировании файлов в ОС. Безопасное переименование в редакторе обеспечивается через обратный граф зависимостей (как Rename в IDE). |
| **Ship-паки** | Мульти-пак стек монтирования с приоритетами и `chunk_id` с первого дня + авто-разбиение томов (2–4 ГБ) с co-location сортировкой + автоподхват `patch_*.nanepak` | Патчи/моды работают сразу за счёт приоритетного перекрытия. Нет преждевременной сложности ручного разбиения общих ассетов между уровнями и риска забыть динамический ресурс Game DLL; точка расширения под `pack_rules.json` / `level_*.nanepak` заложена в формате заранее. |

---

## 2. Аудит текущего пайплайна `nane`

У движка уже есть сильная основа:
- бинарные контейнеры `.nanemesh` v1–v3 (`VCRMESH\0`, [cooked_model_asset.hpp](../src/cooked_model_asset.hpp), [cooked_model_asset.cpp](../modules/content/cooked_model_asset.cpp));
- блочно-сжатые `.nanetex` (`VCRTEX01`, BC7/BC4 + фильтрованные мипы, [texture_compression.hpp](../src/texture_compression.hpp), [texture_compression.cpp](../modules/content/texture_compression.cpp));
- архив `content.nanepak` (`VCRPAK01`, [asset_pak.hpp](../src/asset_pak.hpp), [asset_pak.cpp](../modules/content/asset_pak.cpp)) с lock-free `ReadFile(OVERLAPPED)` на Windows;
- строгая проверка относительных путей и защита от символических ссылок, атомарный staging в `ShippingStaging` ([project_shipping.cpp](../modules/authoring/project_shipping.cpp)).

Вместе с тем аудит выявил **6 системных узких мест**:

1. **Разрыв Dev vs Ship (нарушение WYSIWYG):**
   - В Dev текстуры часто грузятся из сырых `.png`/`.jpg`/`.exr` (CPU-декодирование и сырой RGBA8 — в 4–8× больше VRAM).
   - В [asset_preparation.cpp](../modules/content/asset_preparation.cpp) вызовы `prepare_model_lods`, `prepare_cluster_lod` ([cluster_lod.cpp](../modules/content/cluster_lod.cpp)) и `prepare_meshlets` ([meshlets.cpp](../modules/content/meshlets.cpp)) выполняются при загрузке на каждом запуске.
   - В [project_shipping.cpp](../modules/authoring/project_shipping.cpp) запекаются только дискретные LOD (`prebaked_lods`), тогда как `ClusterLodForest` и `PreparedMeshlets` считаются в рантайме даже в релизной сборке.
2. **Отсутствие единой VFS:**
   - Логика `read_asset_bytes_pak_or_disk` и `resolve_asset_file` продублирована в [cooked_model_asset.cpp](../modules/content/cooked_model_asset.cpp) и [cooked_texture_asset.cpp](../modules/content/cooked_texture_asset.cpp).
   - Сцены, префабы, аудио, `.naneskin`/`.naneanim`/`.nanemorph`, шрифты, локализация, диалоги, катсцены, navmesh, behavior trees, `.spv` шейдеры и дополнительные файлы (`ship_files.json`) не проходят через `asset_pak` и остаются россыпью на диске.
   - `GameModuleHostContext` ([game_module_api.hpp](../src/game_module_api.hpp)) передаёт игровым DLL сырой `asset_root` вместо VFS-сервиса, из-за чего появился отдельный механизм loose-копирования `ship_files.json` ([CONTENT_PIPELINE_CONTRACT.md](CONTENT_PIPELINE_CONTRACT.md)).
3. **Накладные расходы ОС в обоих режимах:**
   - В Dev: множество мелких JSON-файлов, покомпонентный обход `symlink_status`, обход `MAX_PATH` через `extended_windows_path` ([native_asset_path.hpp](../src/native_asset_path.hpp)), нагрузка на Windows Defender и прямой обход ФС в [asset_browser.cpp](../modules/authoring/asset_browser.cpp).
   - В Ship: [asset_pak.cpp](../modules/content/asset_pak.cpp) вызывает `stat_pak_file` (`symlink_status`, `file_size`, `last_write_time`) на **каждое** обращение к архиву; на не-Windows платформах чтение сериализовано через `std::mutex + std::ifstream` вместо `pread()`; внутри `content.nanepak` по-прежнему хранится текстовый JSON, который парсится через `nlohmann::json` в рантайме.
4. **Ограничения формата `VCRPAK01`:**
   - Один монолитный `content.nanepak`, выравнивание 16 байт, нет поблочного сжатия, нет частичного чтения (`read_range`) для стриминга мипов/LOD/аудио и нет приоритетного стека монтирования.
5. **Неинкрементальный и требовательный к RAM `ship_project()`:**
   - `AssetPakWriter::entries_` ([asset_pak.hpp](../src/asset_pak.hpp)) хранит **весь** будущий архив в памяти (`std::map<std::string, std::vector<std::uint8_t>>`), что создаёт риск OOM на проектах 10–30 ГБ.
   - `ship_project()` каждый раз заново перекодирует все текстуры и модели без переиспользования результатов прошлых сборок.
6. **Кросс-ассетные зависимости кукинга:**
   - В [project_shipping.cpp](../modules/authoring/project_shipping.cpp) сжатая текстура зависит не только от своего изображения, но и от минимального `alpha_cutoff` среди всех материалов и импосторов, которые на неё ссылаются.
   - Модели, являющиеся только дочерними LOD (`derivative_only_lods`), впекаются в родительский `.nanemesh` и не экспортируются отдельно, если на них нет прямых ссылок. Эти правила должны стать частью графа зависимостей `AssetRegistry`.

### Сравнение: текущее состояние vs целевая архитектура

| Параметр | Сейчас (`VCRPAK01`) | Целевая архитектура (`VCRPAK02` + DDC) |
| --- | --- | --- |
| Формат в Dev | Сырые PNG/EXR/JSON + расчёт LOD/CLOD/meshlets на старте | Те же бинарные `.nanemeta` / `.nanetex` v2 / `.nanemesh` v4, что и в Ship |
| Метаданные в рантайме | Текстовый JSON (`nlohmann::json`) | Плоские бинарные `.nanemeta` (минимум аллокаций) |
| Текстуры | `.nanetex` v1 (BC7/BC4) или PNG/EXR | `.nanetex` v2 (BC7/BC5/BC4/BC6H + `mip_tail` + раздельные мипы + квантили альфы) |
| Модели | `.nanemesh` v1–v3 (без CLOD и meshlets) | `.nanemesh` v4 (секционный: LOD, CLOD, Meshlets, Collision, Skin/Morphs) |
| Поиск и чтение в Ship | `stat_pak_file` на каждый read; бинарный поиск по строкам | 0 `stat()` на read; open-addressing hash-table по `AssetKey` (`XXH3_64`) |
| Чтение на Linux | `std::mutex + std::ifstream` | Lock-free `open(O_RDONLY)` + `pread()` |
| Сжатие и стриминг | Без сжатия, чтение файла целиком | Поблочный `LZ4` (+ слот `Zstd`), `read_range`, 4 KiB выравнивание |
| Сборка Ship | Полный перекук, весь пак в RAM | Потоковая перепаковка из DDC с O(1) по RAM |
| Покрытие VFS | Только модели, материалы, текстуры | Все ассеты движка + Game DLL через `NaneServices` (`"nane.vfs"`) |

---

## 3. Общая схема архитектуры (5 слоёв)

```mermaid
flowchart TD
    src["Исходники в Git (&lt;project&gt;/assets/)"] --> reg["AssetRegistry (asset_registry.naneidx)"]
    src --> watch["FileWatcher (ReadDirectoryChangesW / inotify)"]
    watch --> cook["Incremental AssetCooker (job_system)"]
    reg --> cook
    cook --> ddc["CAS DDC (&lt;project&gt;/.nane/cache/ddc_*.naneddc)"]
    cook --> hot["HotMemoryOverlay (hot-reload)"]

    ddc --> dev_mount["Dev DdcContainerMount"]
    src --> loose_mount["Dev LooseSourceMount (fallback)"]
    hot --> vfs["AssetVfs (единый API: exists / stat / read_all / read_range / open_stream)"]
    dev_mount --> vfs
    loose_mount --> vfs

    ddc --> packer["StreamingPakWriter (O(1) RAM)"]
    reg --> packer
    packer --> pak["Ship архивы: patch_*.nanepak / content_*.nanepak (VCRPAK02)"]
    pak --> ship_mount["Ship PakMount (0 stat, O(1) hash lookup)"]
    ship_mount --> vfs

    vfs --> loaders["Loaders (Model / Texture / Audio / Scene / Prefab / UI)"]
    vfs --> services["NaneServices C ABI (nane.vfs для Game DLL и плагинов)"]
    loaders --> gpu["VulkanRenderer (staging ring, deferred retire)"]
```

### Распределение ответственности по модулям

| Модуль / файл | Ответственность |
| --- | --- |
| `modules/content` | `AssetVfs`, `VCRPAK02` reader/writer (и legacy `VCRPAK01` reader), `AssetKey`/`XXH3_64`, `LZ4` codec, `.nanemeta`, `.nanetex` v2, `.nanemesh` v4, `DdcStore` (`IDdcStore`, CAS-сегменты, WAL), `AssetRegistry`. |
| `modules/authoring` | `AssetCooker` (инкрементальный и пакетный кук), `FileWatcher`, перевод [asset_browser.cpp](../modules/authoring/asset_browser.cpp) на `AssetRegistry`, потоковый `ship_project()` поверх DDC и `StreamingPakWriter`. |
| [nane_services.h](../src/nane_services.h) / [game_module_api.hpp](../src/game_module_api.hpp) | Публикация C ABI сервиса `"nane.vfs"` (`NaneVfsApiV1`) для игровых DLL и плагинов. |
| `plugins/render_vulkan` | Потребление предзапечённых `.nanetex` v2 (`mip_tail` + отдельные мипы) и `.nanemesh` v4 (`CLUSTER_LOD`, `MESHLETS`) через `AssetVfs`; безопасная hot-reload подмена GPU-ресурсов с deferred retire после fence. |

---

## 4. Слой 1: Единая VFS (`AssetVfs`) и `NaneServices` C ABI

### 4.1 Канонический виртуальный путь и `AssetKey`

Каждый ресурс в системе адресуется **каноническим виртуальным путём**:
- UTF-8, разделитель `/`, без ведущего и хвостового `/`;
- запрещены `\\`, `\0`, пустые сегменты, `.` и `..`;
- на этапе индексации (`AssetRegistry`) и упаковки (`StreamingPakWriter`) выполняется **регистронезависимая проверка коллизий** (чтобы проект одинаково вёл себя на Windows и Linux).

Для O(1) поиска без строковых аллокаций в рантайме используется:

```cpp
struct AssetKey {
    std::uint64_t value = 0U; // XXH3_64bits(canonical_path_lower_ascii)
    constexpr bool operator==(const AssetKey&) const noexcept = default;
};
```

> **Инвариант коллизий:** вероятность коллизии 64-битного `XXH3` на 100 000 ассетов ничтожно мала, однако `AssetRegistry` и `StreamingPakWriter` **обязаны** явно проверять отсутствие совпадения `AssetKey` для двух разных канонических путей и завершать сборку с диагностической ошибкой при обнаружении конфликта.

### 4.2 Локализация проверок безопасности ФС

Проверки `..`, абсолютных путей, символических ссылок и canonical-границ выполняются **ровно в двух местах**:
1. `LooseSourceMount` (fallback-чтение исходников в Dev);
2. `AssetCooker` / `AssetRegistry` при сканировании `<project>/assets/`.

В `DdcContainerMount` (Dev) и `PakMount` (Ship) ОС видит только крупные файлы контейнеров, открываемые один раз при монтировании. Проблема `MAX_PATH` ([native_asset_path.hpp](../src/native_asset_path.hpp)) и покомпонентных вызовов `symlink_status` в рантайме полностью исчезает.

### 4.3 C++23 интерфейс `AssetVfs`

```cpp
enum class VfsReadStatus : std::uint8_t {
    ok,
    not_found,
    invalid_path,
    symbolic_link,
    file_too_large,
    corrupt_data,
    unsupported_codec,
    io_error,
};

struct VfsEntryInfo {
    AssetKey key{};
    std::uint64_t logical_size = 0U;
    std::uint64_t stored_size = 0U;
    std::uint32_t mount_id = 0U;
    std::uint8_t flags = 0U;      // cooked, streamable, raw, etc.
    std::uint8_t codec = 0U;      // 0 = None, 1 = LZ4, 2 = Zstd (reserved)
};

// Move-only дескриптор для многократного range-чтения без повторного поиска в TOC.
class VfsOpenHandle final { /* mount_id, entry_index, generation */ };

// Структура запроса для будущего батчевого I/O (DirectStorage / io_uring).
struct VfsIoRequest {
    VfsOpenHandle handle{};
    std::uint64_t offset = 0U;
    std::span<std::uint8_t> destination{};
};
```

Базовые операции:
- `exists(AssetKey / std::string_view) -> bool`
- `stat(AssetKey / std::string_view, VfsEntryInfo& out) -> VfsReadStatus`
- `open(AssetKey / std::string_view, VfsOpenHandle& out) -> VfsReadStatus`
- `read_all(key_or_handle, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, std::string* err) -> VfsReadStatus`
- `read_range(VfsOpenHandle, std::uint64_t offset, std::span<std::uint8_t> dst, std::size_t& bytes_read, std::string* err) -> VfsReadStatus`
- `open_stream(key_or_handle) -> std::expected<VfsStreamReader, VfsReadStatus>` (для `AudioStreamReader` и крупных файлов)
- `mount(std::unique_ptr<IVfsMount> backend, std::int32_t priority) -> MountId` / `unmount(MountId)`

### 4.4 Стек монтирования (до 32 точек)

Поиск всегда идёт от большего приоритета к меньшему:

**Режим Ship:**
1. `patch_*.nanepak` (priority `200+`, по возрастанию номера патча) — перекрывает базовые ресурсы без пересборки паков;
2. `level_*.nanepak` (priority `100`, задел под будущее разбиение по уровням/DLC);
3. `content_000.nanepak`, `content_001.nanepak`, … (priority `50`).

Архивы открываются один раз при монтировании. При обычном чтении ассета выполняется **0 вызовов `stat()` ОС**.

**Режим Dev:**
1. `HotMemoryOverlay` (priority `300`) — только что перекомпилированный ассет до сброса/подмены в индексе;
2. `DdcContainerMount` (priority `200`) — готовые бинарные блобы из `<project>/.nane/cache/`;
3. `LooseSourceMount` (priority `50`) — безопасный fallback для ещё не скомпилированных или исходных файлов (включая пользовательские файлы игры).

### 4.5 Lock-free платформенный I/O

- **Windows:** `CreateFileW(..., GENERIC_READ, FILE_SHARE_READ, ..., OPEN_EXISTING, ...)` + `ReadFile` с **локальным `OVERLAPPED`** на стеке (смещение задаётся явно; конкурентное чтение из любого числа потоков без мьютекса).
- **Linux:** `open(path, O_RDONLY)` + `pread(fd, dst, chunk, offset)` — полностью убирает текущую сериализацию `std::mutex + std::ifstream` из [asset_pak.cpp](../modules/content/asset_pak.cpp).
- Крупные bulk-секции выравниваются по **4 KiB**, а `read_range` принимает `std::span<std::uint8_t>` в выделенный вызывающей стороной буфер — прямой задел под `DirectStorage` (Windows) и `io_uring` (Linux).

### 4.6 Публичный C ABI для Game DLL и плагинов (`"nane.vfs"`)

По контракту «Мимо крокодил» ([AGENTS.md](../AGENTS.md)) игровые модули и плагины не должны обходить движок прямым доступом к диску и требовать `ship_files.json`. В [nane_services.h](../src/nane_services.h) публикуется стандартный сервис:

```c
typedef struct NaneVfsApiV1 {
    uint32_t bytes;
    int (*exists)(const void* ctx, const char* virtual_path);
    int (*stat)(const void* ctx, const char* virtual_path, uint64_t* out_size);
    /* Если dst == NULL, возвращает требуемый размер через *out_bytes. */
    int (*read_all)(
        const void* ctx,
        const char* virtual_path,
        void* dst,
        uint64_t dst_capacity,
        uint64_t* out_bytes);
    int (*read_range)(
        const void* ctx,
        const char* virtual_path,
        uint64_t offset,
        void* dst,
        uint64_t size,
        uint64_t* out_bytes);
} NaneVfsApiV1;
```

- Сервис доступен через существующий `NaneServices` в `GameModuleHostContext` ([game_module_api.hpp](../src/game_module_api.hpp)) и `NanePluginHostV2` ([nane_services.h](../src/nane_services.h)).
- Кастомные файлы проекта (например, `world/map.bin`, `config/mask.pgm`) читаются одинаково в Dev и в Ship — при упаковке они просто попадают в `.nanepak`.
- `ship_files.json` сохраняется только как декларация *какие дополнительные пути включить в граф упаковки*, но перестаёт означать копирование россыпью на диск (на переходный период поддерживается совместимость).

---

## 5. Слой 2: Единые бинарные форматы рантайма (Cooked Payloads)

Все скомпилированные форматы следуют единому паттерну **`Header + Streamable Bulk`**:
- строго **little-endian**;
- 8-байтный `magic` + `uint32_t version` + `flags`;
- все POD-структуры проверяются `static_assert(std::is_trivially_copyable_v<T>)` и `sizeof`/`offsetof`;
- любая арифметика смещений, размеров, stride и количества элементов проверяется на переполнение **до** аллокации памяти или чтения.

### 5.1 Бинарные метаданные (`.nanemeta`)

Читаемые `.naneasset.json`, `.nanematerial.json`, `.nanetexture.json` остаются в Git как единственный источник правды. В DDC и `.nanepak` рядом/вместо них попадает компактный бинарный `.nanemeta`:
- фиксированный заголовок (`magic = "NANEMETA"`, `version`, `kind = Model | Material | Texture`, `string_table_offset`, `string_table_bytes`);
- плоские массивы фиксированных структур с относительными смещениями `(uint32_t offset, uint32_t length)` в общую строковую таблицу;
- заранее нормализованные числовые поля (цвета, факторы, битовые маски `coverage`, `alpha_cutoff`, `tessellation`, `grass_wind`, ссылки `AssetKey64` + канонические пути для отладки).

Результат: загрузка метаданных выполняется одним `read_all` без `nlohmann::json` и без десятков мелких аллокаций в куче.

### 5.2 Текстуры `.nanetex` v2 (`VCRTEX02`)

```text
+-------------------------------------------------------------------+
| Header (128 bytes, aligned)                                       |
|   magic[8]             = "VCRTEX02"                               |
|   version              = 2                                        |
|   pixel_format         = CookedTexturePixelFormat (BC7/BC5/BC4/   |
|                          BC6H_UFLOAT/BC6H_SFLOAT/BC1/BC2/BC3/RGBA)|
|   color_space          = srgb | linear                            |
|   semantic             = CookedTextureSemantic                    |
|   flags                = clamp_to_edge | premultiplied | ...      |
|   width, height        = uint32                                   |
|   mip_levels           = uint32                                   |
|   mip_tail_first_level = uint32  (все мипы <= 64x64)              |
|   average_linear[3]    = float[3]                                 |
|   alpha_quantiles[32]  = uint8[32] (TextureAlphaDistribution)     |
|   mip_tail_offset      = uint64  (относительно начала файла)      |
|   mip_tail_size        = uint64                                   |
|   mip_table_offset     = uint64                                   |
|   reserved[...]        = 0                                        |
+-------------------------------------------------------------------+
| MipTable[mip_tail_first_level] (для крупных мипов mip 0 .. K-1)   |
|   offset (uint64), stored_size (uint64), raw_size (uint64),       |
|   width (uint32), height (uint32), codec (uint8), pad[3]          |
+-------------------------------------------------------------------+
| Mip Tail payload (все мелкие мипы одним непрерывным блоком)       |
+-------------------------------------------------------------------+
| Padding to 4 KiB                                                  |
| Mip K-1 payload (aligned 4 KiB)                                   |
| ...                                                               |
| Mip 0 payload (aligned 4 KiB)                                     |
+-------------------------------------------------------------------+
```

Ключевые улучшения относительно `VCRTEX01`:
- единый контейнер для **всех** форматов `CookedTexturePixelFormat` ([cooked_texture_asset.hpp](../src/cooked_texture_asset.hpp)): `BC7` (albedo/emissive), `BC5` (нормали), `BC4` (одноканальные маски/roughness/displacement), `BC6H` (HDR);
- `average_linear` и 32 квантиля `TextureAlphaDistribution` (для SVOGI) предвычисляются кукером — рантайму больше не нужно декодировать BC mip0 обратно на CPU;
- `Mip Tail` грузится мгновенно одним маленьким чтением, а крупные мипы готовы для отложенного `read_range` стриминга.

### 5.3 Модели `.nanemesh` v4 (`VCRMESH4`)

Переход от монолитной раскладки v1–v3 к секционному контейнеру:

```text
+-------------------------------------------------------------------+
| Header (32 bytes)                                                 |
|   magic[8]      = "VCRMESH4"                                      |
|   version       = 4                                               |
|   flags         = uint32 (skinned, prebaked_lods, has_clod, ...)  |
|   section_count = uint32                                          |
|   reserved      = uint64                                          |
+-------------------------------------------------------------------+
| SectionTable[section_count] (32 bytes per entry)                  |
|   kind        = SectionKind (uint32)                              |
|   flags       = uint32                                            |
|   offset      = uint64 (aligned 16 B / 4 KiB для bulk-секций)     |
|   size        = uint64                                            |
|   item_count  = uint32                                            |
|   crc32c      = uint32                                            |
+-------------------------------------------------------------------+
| Section payloads (выровненные данные)                             |
+-------------------------------------------------------------------+
```

Типы секций (`SectionKind`):
- `BASE_GEOMETRY` — вершины (48-байтный `CookedModelVertex`), базовые индексы LOD0, submeshes;
- `PREBAKED_LODS` — дискретные цепочки LOD1..LOD5 (как в текущих v2/v3);
- `SKIN_AND_MORPHS` — опционально: `naneskin` веса/кости, `nanemorph` таргеты;
- `CLUSTER_LOD` — предзапечённый `ClusterLodForest` (устраняет расчёт на старте в Dev и Ship);
- `MESHLETS` — предзапечённый `PreparedMeshlets` (при `mesh_shaders == off` секция **не читается** с диска и не занимает RAM/VRAM);
- `COLLISION` — bounds, `submesh_boxes`, `convex_hull_vertices`, треугольная коллизия;
- `TRESSFX_FIBERS` — контакты и предвычисленные `fiber_indices`;
- `IMPOSTOR_PROXY` — геометрия/метаданные сферических и октаэдрических импосторов.

### 5.4 Полное покрытие остальных типов ассетов

Внутри `AssetVfs` и `.nanepak` хранятся **все** рантайм-ресурсы проекта:
- **Аудио:** `.wav`/`.ogg`/`.flac` + `.naneaudio.nanemeta`. Короткие клипы читаются через `read_all`; длинная музыка/эмбиент читаются через `Vfs::open_stream` / `read_range` в `AudioStreamReader` ([cooked_audio_asset.hpp](../src/cooked_audio_asset.hpp)) без распаковки целиком.
- **Анимации:** `.naneanim`.
- **Сцены, саблевелы, префабы:** `scenes/*.json` (используется [sublevel_streaming.hpp](../src/sublevel_streaming.hpp)), `.naneprefab.json`. На первом этапе упаковываются в `.nanepak` с LZ4; при необходимости профилирования можно компилировать в бинарный формат позже.
- **UI, AI и геймплейные данные:** `.nanefont.json` + атлас, `.naneloc.json`, `.nanedlg.json`, `.naneseq.json`, `.nanenav.json`, `.nanebt.json`, `.nanecue.json`, `config/*.json`.
- **Шейдеры проекта:** `.spv` (`ocean_shader`, `surface_shader`, precipitation shaders).
- **Пользовательские файлы игры:** всё, что читает Game DLL через `NaneVfsApiV1` (в том числе перечисленное в `ship_files.json`).

---

## 6. Слой 3: Dev-хранилище — `AssetRegistry` и Content-Addressed DDC

### 6.1 Раскладка на диске

```text
<project>/
├── assets/                     # В Git: исходники (JSON, PNG/EXR, GLB, WAV, сцены)
├── project.naneproject.json    # В Git
└── .nane/                      # В .gitignore: полностью восстанавливаемый локальный кэш
    └── cache/
        ├── asset_registry.naneidx   # Бинарный индекс исходников, хэшей и зависимостей
        ├── ddc_index.naneidx        # Индекс DerivedKey -> положение в .naneddc
        ├── ddc_wal.log              # Журнал crash-safe коммитов записей в DDC
        ├── ddc_000.naneddc          # Append-only сегмент (1–2 ГБ)
        └── ddc_001.naneddc
```

Опциональный второй уровень: переменная окружения `NANE_SHARED_DDC` (путь к общему пулу блобов на рабочей станции или CI). По умолчанию **отключён**.

### 6.2 Почему CAS Append-Only контейнеры, а не LMDB

Для хранения десятков тысяч скомпилированных ассетов идея «один/несколько крупных файлов вместо россыпи» критична на Windows. Однако чистый **LMDB** имеет три практических риска для игрового движка:
1. **Фиксированный `mapsize` на NTFS:** риск преждевременного резервирования десятков ГБ дискового пространства и сложности с динамическим ростом `mapsize` при конкурентных читателях.
2. **Write amplification в B+Tree:** перезапись крупных блобов (BC7 текстуры 16–64 МБ, `.nanemesh` 50+ МБ) внутри B+Tree неэффективна — даже сам LMDB рекомендует выносить крупные значения во внешние файлы.
3. **Принудительный `mmap`:** раздувает working set процесса на больших проектах и не стыкуется с `ReadFile(OVERLAPPED)` / будущим `DirectStorage`.

**CAS Append-Only сегменты + компактный бинарный индекс** дают ту же скорость (единицы файловых дескрипторов, 0 мелких файлов для NTFS/Defender), но проще в реализации, zero-dependency, 100% RAII/ASan-friendly и используют один и тот же формат сжатых блоков с `VCRPAK02`.

### 6.3 Бинарный реестр `asset_registry.naneidx`

Один файл, вычитываемый в RAM за единицы миллисекунд при открытии проекта.

Запись `RegistryEntry`:
- `AssetKey key` (64-bit `XXH3` канонического пути);
- `canonical_path` (срез в общей строковой таблице);
- `AssetEntryKind kind` (model, material, texture, audio, scene, prefab, shader, …);
- `uint64_t source_mtime_ns`, `uint64_t source_size`;
- `Hash128 source_hash` (`XXH3_128bits` содержимого исходника);
- `DerivedKey derived_key` (128-bit ключ текущего скомпилированного результата);
- `uint32_t dep_first`, `uint32_t dep_count` — исходящие зависимости (`DependencyEdge`: целевой `AssetKey`, тип связи, например `UsesTexture` + `float alpha_cutoff`, `HasLodChild`, `UsesMaterial`, `HasImpostorAtlas`).

В оперативной памяти сразу строится **обратный граф зависимостей** (`target_key -> [dependent_keys]`).

**Использование в редакторе:**
- [asset_browser.cpp](../modules/authoring/asset_browser.cpp) перестаёт обходить директории ОС и работает по `AssetRegistry` в памяти (мгновенный поиск, фильтрация по типу/размеру, «Где используется?»).
- Операция **Rename / Move** в редакторе находит всех потребителей через обратный граф и атомарно обновляет ссылки в JSON.

### 6.4 Content-Addressed DDC (`IDdcStore`)

**Формулы `DerivedKey` (128-bit, детерминированные):**
- **Текстура:** `Hash(source_hash, semantic, color_space, min_alpha_cutoff, target_bc_format, clamp_to_edge, texture_cooker_version)`
  - `min_alpha_cutoff` вычисляется по обратному графу зависимостей среди всех материалов и импосторов, использующих эту текстуру — это гарантирует точное совпадение поведения с [project_shipping.cpp](../modules/authoring/project_shipping.cpp).
- **Модель:** `Hash(mesh_source_hash, metadata_hash, lod_child_hashes, lod_settings, cluster_lod_enabled, mesh_shader_mode, model_cooker_version)`
- **Материал:** `Hash(material_json_hash, meta_cooker_version)`

> **Бонус переключения Git-веток:** при возврате на старую ветку `DerivedKey` совпадает с уже лежащей в `.naneddc` записью — перекук не требуется.

**Индекс `ddc_index.naneidx` (64 байта на запись; 100 000 записей ≈ 6.4 МБ):**

```cpp
struct DdcIndexEntry {
    Hash128 derived_key{};
    std::uint32_t container_id = 0U;   // номер ddc_XXX.naneddc
    std::uint32_t block_count = 0U;    // 0 = единый блок без BlockTable
    std::uint64_t offset = 0U;         // выровнено по 4 KiB для bulk
    std::uint64_t stored_size = 0U;
    std::uint64_t raw_size = 0U;
    std::uint64_t block_table_offset = 0U;
    std::uint32_t crc32c = 0U;
    std::uint8_t codec = 0U;           // 0 = None, 1 = LZ4, 2 = Zstd (reserved)
    std::uint8_t reserved[3]{};
};
static_assert(sizeof(DdcIndexEntry) == 64U);
```

**Запись, WAL и компакция:**
1. Новый блоб (с блоками, уже сжатыми в том же формате, что и `VCRPAK02`) дописывается в конец активного сегмента `ddc_XXX.naneddc` (выравнивание 4 KiB, лимит сегмента 1–2 ГБ).
2. После сброса данных выполняется `append + flush` записи в `ddc_wal.log`, затем обновляется in-memory индекс. Старое смещение помечается как `dead_bytes` соответствующего сегмента.
3. Периодически и при закрытии проекта `ddc_index.naneidx` сохраняется атомарно (temp file + rename), а `ddc_wal.log` усекается.
4. При аварийном завершении на старте проигрывается `ddc_wal.log`; записи за пределами размера файла отбрасываются.
5. Когда доля `dead_bytes` в неактивном сегменте превышает **30%**, фоновая компакция переписывает живые записи в новый сегмент и удаляет старый.

**Расширяемый интерфейс `IDdcStore`:**
- `find(DerivedKey)` / `read_all` / `read_range` / `read_raw_compressed` (для копирования без пережатия в `StreamingPakWriter`) / `put`.
- Композитный `ChainedDdcStore` реализует read-through цепочку `[ProjectDdc, SharedDdc?]` — при включённом `NANE_SHARED_DDC` промоутит найденные блобы в локальный индекс без изменения кода кукера.

### 6.5 Инкрементальный кукинг и Hot-Reload

- **Старт редактора:** быстрое сканирование `assets/` с проверкой `(mtime_ns, size)`. Хэш `source_hash` пересчитывается только при расхождении. В очередь кукинга попадают только изменённые файлы и их обратные зависимости из `AssetRegistry` (например, изменение `alpha_cutoff` материала ставит в перекук только затронутую текстуру).
- **Фоновый FileWatcher:** `ReadDirectoryChangesW` (Windows) и `inotify` (Linux) с debounce 50–100 мс. Задачи уходят в `job_system` с ограниченной квотой потоков, чтобы не конкурировать с потоком рендера и UI.
- **Приоритеты очередей:**
  1. `Critical / Visible` — ресурс, который сцена запросила прямо сейчас (on-demand подъём в начало очереди);
  2. `Streaming / Prefetch` — мипы и соседние саблевелы;
  3. `BackgroundCook` — остальные изменения в фоне.
- **Поведение при отсутствующем блобе:** рендер временно показывает placeholder или уже загруженный `Mip Tail`, не блокируя главный цикл.

```mermaid
sequenceDiagram
    participant FS as "ОС (assets/)"
    participant W as "FileWatcher"
    participant C as "AssetCooker (worker)"
    participant D as "CAS DDC + HotMemoryOverlay"
    participant V as "AssetVfs"
    participant R as "VulkanRenderer"

    FS->>W: "Изменён rock_albedo.png"
    W->>W: "Debounce 50–100 ms"
    W->>C: "Пересчёт source_hash, проверка DerivedKey"
    C->>C: "Кодирование .nanetex v2 (BC7 + мипы + LZ4)"
    C->>D: "Append в ddc_XXX.naneddc + WAL + обновление Registry"
    C->>V: "Уведомление (AssetKey готов)"
    R->>V: "Асинхронное чтение Mip Tail / мипов"
    R->>R: "Upload через staging ring -> замена handle"
    R->>R: "Старый VkImage -> deferred retire после fence"
```

---

## 7. Слой 4: Ship-хранилище — `VCRPAK02` и потоковый `StreamingPakWriter`

### 7.1 Бинарный формат `VCRPAK02`

Таблица оглавления (TOC) располагается **в конце файла**, что позволяет писать архив строго последовательно за один проход без возвратов и удержания данных в RAM.

```text
+-------------------------------------------------------------------+
| Header (64 bytes, offset 0)                                       |
|   magic[8]             = "NANEPAK2"                               |
|   version              = 2                                        |
|   flags                = uint32 (has_path_table, encrypted, ...)  |
|   chunk_id             = uint32 (0 = core/content, N = level/DLC) |
|   priority_hint        = int32  (50 = base, 100 = level, 200+ =   |
|                                  patch)                           |
|   entry_count          = uint32                                   |
|   default_block_size   = uint32 (64 KiB или 256 KiB)              |
|   toc_offset           = uint64                                   |
|   toc_stored_size      = uint64                                   |
|   toc_raw_size         = uint64                                   |
|   toc_crc32c           = uint32                                   |
|   toc_codec            = uint8  (0 = None, 1 = LZ4, 2 = Zstd)     |
|   reserved[3]          = 0                                        |
+-------------------------------------------------------------------+
| Payload Region                                                    |
|   Записи с выравниванием: 16 B (мелкие метаданные)                |
|                           4 KiB (bulk: .nanetex, .nanemesh, audio)|
|   Для записей > 256 KiB: независимые сжатые блоки + BlockTable    |
+-------------------------------------------------------------------+
| Footer / TOC (по смещению toc_offset, опционально сжата)          |
|   PakEntryV2[entry_count]                                         |
|   BlockTable[] (массив uint32 stored_size + uint32 flags)         |
|   PathPool (опциональная таблица строковых путей для валидации)   |
+-------------------------------------------------------------------+
```

```cpp
struct PakEntryV2 {
    std::uint64_t asset_key = 0U;          // XXH3_64(canonical_path)
    std::uint64_t data_offset = 0U;
    std::uint64_t stored_size = 0U;        // суммарный размер в архиве
    std::uint64_t raw_size = 0U;           // логический размер
    std::uint64_t block_table_offset = 0U; // 0 если entry не разбита на блоки
    std::uint32_t block_count = 0U;
    std::uint32_t crc32c = 0U;
    std::uint32_t path_offset = 0U;        // смещение в PathPool (0 если нет)
    std::uint16_t path_len = 0U;
    std::uint8_t codec = 0U;               // 0 = None, 1 = LZ4, 2 = Zstd (reserved)
    std::uint8_t flags = 0U;               // bulk_4k, streamed, ...
};
static_assert(sizeof(PakEntryV2) == 56U);
```

### 7.2 Поблочное сжатие и Smart Skip

- Записи **≤ 256 KiB** сжимаются одним блоком (`block_count = 0`).
- Записи **> 256 KiB** делятся на независимые блоки по `default_block_size` (64–256 KiB). В `BlockTable` на каждый блок хранится его сжатый размер и флаг (сжат / raw).
- При вызове `read_range(offset, size)` VFS читает и распаковывает **только** блоки, пересекающие диапазон `[offset, offset + size)`.
- **Smart Skip:** предварительно сжатые форматы (`.ogg`, `.flac`, `.jpg`, `.png`) и любые блоки, где `compressed_size >= 0.95 * raw_size`, автоматически сохраняются с `codec = None`.

### 7.3 Поиск в RAM

При монтировании `VCRPAK02` строит плоскую open-addressing хэш-таблицу `AssetKey -> EntryIndex` (load factor ≤ 0.7). Для 100 000 записей таблица записей (~5.6 МБ) + хэш-таблица (~1.2 МБ) занимают суммарно **< 7 МБ** и обеспечивают O(1) поиск без выделений памяти и без `stat()`.

### 7.4 Сортировка по локальности (Co-location) и разбиение на тома

Внутри `.nanepak` записи укладываются не по алфавиту, а по порядку обращения при загрузке:
1. все бинарные метаданные (`.nanemeta`), сцены, конфиги и `Mip Tail` текстур;
2. геометрия моделей (`.nanemesh` v4), сгруппированная по сценам/кластерам;
3. крупные мипы (`mip 0..K-1`) и потоковое аудио.

**Тома и патчи:**
- При превышении порога тома (например, **2–4 ГБ**) `StreamingPakWriter` автоматически открывает следующий том: `content_000.nanepak`, `content_001.nanepak`, …
- При старте игры все `patch_*.nanepak` в `assets/` монтируются с повышенным приоритетом (`200+`) и автоматически перекрывают одноимённые `AssetKey`.
- Для проектов, которым в будущем потребуются DLC/эпизоды, в `StreamingPakWriter` предусмотрена точка расширения `pack_rules.json` (`chunk_id` + правила отнесения ассетов к `core` / `level_*`).

### 7.5 Потоковый `StreamingPakWriter` и `ship_project()`

```text
1. Построение графа достижимых ассетов:
   startup_scene -> sublevels -> prefabs -> models -> materials -> textures
   + конфиги, аудио, шейдеры, дополнительные файлы игры (ship_files.json).
   Сохраняется pruning derivative_only_lods (как в текущем project_shipping.cpp).
2. Инкрементальный до-кук в DDC:
   В job_system компилируются только отсутствующие или устаревшие DerivedKey.
   При полностью прогретом DDC время кукинга ≈ 0 мс.
3. Co-location сортировка плана упаковки (только лёгкие метаданные в RAM).
4. Потоковая запись во временный *.nanepak.tmp:
   Если кодек в DDC совпадает с целевым кодеком пака — готовые сжатые блоки
   копируются напрямую (zero-recompress), иначе проходят через ограниченный
   потоковый буфер. В RAM хранится только формируемый TOC.
5. Атомарный rename (MoveFileExW / rename) + пост-валидация строго против
   staging/assets (включая загрузку сцен, моделей и проверку ссылок через VFS).
```

### 7.6 Обратная совместимость

На переходный период `AssetVfs` сохраняет read-only `VcrPakV1Mount` для существующих архивов `VCRPAK01` (`content.nanepak`). Все новые сборки `ship_project()` выпускаются исключительно в `VCRPAK02`.

---

## 8. Слой 5: Память, потоки, безопасность и соответствие `AGENTS.md`

### 8.1 Инварианты владения и многопоточности

- **Move-only RAII:** все дескрипторы файлов (`HANDLE`/`fd`), временные staging-файлы, `VfsOpenHandle`, scratch-буферы декомпрессии и `DdcWriter` владеют ресурсами строго через RAII с `noexcept` деструктором и детерминированным обратным порядком уничтожения.
- **Неизменяемые снимки архивов:** смонтированный архив (`MountedArchive`) после инициализации **не изменяется** и удерживается через `std::shared_ptr<const MountedArchive>` (как в текущем [asset_pak.cpp](../modules/content/asset_pak.cpp)). Это гарантирует lock-free конкурентные чтения даже во время размонтирования/перезагрузки пака.
- **Zero-alloc steady state:** каждый рабочий поток пула держит собственный переиспользуемый буфер распаковки LZ4; выгрузки на GPU идут через кольцевой staging buffer. На горячем кадре рендера отсутствуют файловые I/O, аллокации в куче и логи.
- **Идемпотентный сброс и восстановление:** частичная ошибка инициализации VFS/DDC безопасно откатывает уже открытые дескрипторы; `HotMemoryOverlay` и старые GPU-ресурсы освобождаются строго после сигнала соответствующего fence (2 frames in flight).

### 8.2 Ограниченные кэши и счётчики `high_water`

| Кэш / пул | Лимит по умолчанию | Точка сброса | Метрика |
| --- | --- | --- | --- |
| `MountedPakRegistry` | до 32 смонтированных архивов | `unmount` / shutdown | `mounted_count`, `high_water` |
| `DdcIndex` | ограниченный размер сегментов + компакция при > 30% dead bytes | shutdown / GC | `entry_count`, `dead_bytes`, `segment_bytes` |
| `DecompressScratchPool` | 1 буфер на воркер (макс. `default_block_size`) | shutdown | `bytes_reserved`, `high_water` |
| `IoRequestQueue` | кольцевая очередь фиксированной ёмкости | drain на shutdown | `in_flight`, `high_water` |
| `HotMemoryOverlay` | лимит по байтам (например, 256 МБ) | выгрузка в DDC / flush | `bytes_used`, `high_water` |

---

## 9. Поэтапная дорожная карта внедрения

| Этап | Объём работ | Критерии приёмки (гейты) |
| --- | --- | --- |
| **Этап 1. Единая `AssetVfs`** | Ввести `AssetVfs` (`exists`, `stat`, `read_all`, `read_range`, `open_stream`) и `AssetKey`/`XXH3_64` в `modules/content`; перевести все загрузчики (модели, текстуры, аудио, сцены, префабы, шрифты, локализацию, шейдеры) на VFS; убрать `stat_pak_file` на каждый read; заменить Linux `std::mutex + std::ifstream` на `pread()`; опубликовать `NaneVfsApiV1` в `NaneServices`. | Зелёный `CTest` (Debug / Release / ASan), Linux Release; тест игровой DLL, читающей кастомный файл через `nane.vfs`; 0 `stat()` на чтение из смонтированного архива. |
| **Этап 2. `VCRPAK02` + `StreamingPakWriter` + `LZ4`** | Добавить `LZ4` в `.tools/deps`; реализовать `VCRPAK02` (Header 64 B, поблочный LZ4 + Smart Skip, `read_range`, TOC в конце, hash-table lookup, multi-pak с приоритетами и автоподхватом `patch_*.nanepak`) и потоковый `StreamingPakWriter` (O(1) RAM); сохранить read-only fallback для `VCRPAK01`. | Контрольный A/B замер холодного старта Ship и пикового RAM в `ship_project()`; проверка перекрытия ассета через `patch_001.nanepak`; валидация повреждённых/усечённых архивов под Windows ASan. |
| **Этап 3. Единые бинарные форматы** | Реализовать `.nanemeta` (модели/материалы/текстуры), `.nanetex` v2 (`VCRTEX02`: все BC-форматы, `mip_tail`, отдельные мипы, `average_linear`, `alpha_quantiles`) и `.nanemesh` v4 (`VCRMESH4`: секции `CLUSTER_LOD` и `MESHLETS`). | Побитовая / визуальная эквивалентность рендера; 0 вызовов `nlohmann::json` и 0 пересчётов `prepare_model_lods` / `prepare_cluster_lod` / `prepare_meshlets` при загрузке Ship. |
| **Этап 4. `AssetRegistry` + CAS DDC** | Ввести `.nane/cache/asset_registry.naneidx` и CAS `ddc_index.naneidx` + `ddc_wal.log` + `ddc_XXX.naneddc` (с `IDdcStore` и детерминированным `DerivedKey`, включая `min_alpha_cutoff` и LOD-зависимости); подключить `DdcContainerMount` в Dev; перевести [asset_browser.cpp](../modules/authoring/asset_browser.cpp) на реестр; перевести `ship_project()` на потоковую сборку из DDC. | Повторный запуск редактора и повторный `ship_project()` без изменений выполняют 0 перекодировок; паритет FPS, времени загрузки и VRAM между Dev и Ship; тест восстановления после обрыва записи (WAL). |
| **Этап 5. Watcher + Hot-Reload + Streaming** | Добавить фоновый `ReadDirectoryChangesW` / `inotify` с debounce, приоритетную очередь перекука, `HotMemoryOverlay` и безопасную подмену GPU-ресурсов в [renderer_assets.cpp](../plugins/render_vulkan/renderer_assets.cpp) с deferred retire по fence; затем — асинхронный Mip/LOD-стриминг поверх `read_range` и `.nanetex` v2. | Редактирование текстуры/материала на лету без утечек VMA и без ошибок `VK_LAYER_KHRONOS_validation`; многократный reload/resize/shutdown с нулевым балансом ресурсов. |

### Протокол измерений (согласно [AGENTS.md](../AGENTS.md))

Для этапов 2–5 фиксируются GPU, драйвер, тип сборки, разрешение, режим презентации, тестовый проект/сцена и фоновые процессы; выполняется прогрев и минимум по **3 сопоставимых прогона** «до» и «после» (медиана и разброс):
- время холодного старта сцены в Dev и в Ship;
- число I/O syscalls и суммарно прочитанных байт с диска при старте;
- пиковое потребление RAM при `ship_project()`;
- потребление VRAM и паритет FPS / 1% low между Dev и Ship;
- время инкрементального перекука 1 изменённой текстуры / 1 изменённого материала и повторного `ship_project()`.

---

## 10. Точки расширения на будущее

Архитектура позволяет добавить следующие возможности **без изменения базовых форматов и VFS API**:

1. **Подключение `Zstd` (`codec = 2`):** добавление второго кодека для компактных Ship-дистрибутивов или холодных чанков; слот в `VCRPAK02`, `.naneddc` и `.nanetex` v2 уже зарезервирован.
2. **Общий кэш `NANE_SHARED_DDC`:** подключение второго уровня в `ChainedDdcStore` с межпроцессными блокировками (`LockFileEx` / `flock`), квотой и фоновым LRU-сборщиком мусора для команд и CI.
3. **Проектные правила чанков (`pack_rules.json`):** разбиение Ship-билда на `core.nanepak` + `level_<id>.nanepak` + DLC с автоматическим подъёмом общих ассетов в `core`.
4. **Платформенные очереди быстрого I/O:** реализация `DirectStorage` (Windows) и `io_uring` (Linux) под существующим интерфейсом `VfsIoRequest` и 4 KiB выравниванием.
5. **Безопасный рефакторинг по ссылкам в редакторе:** расширение операций `AssetRegistry` для пакетного перемещения/переименования папок и аудита неиспользуемых ассетов.
