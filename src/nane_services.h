#pragma once
#include <stdint.h>

// Host-thread requests. Poll returns borrowed immutable bytes until release.
// A cancelled ticket is invalid immediately, including when its I/O is in flight.
typedef enum NaneIoResult {
    NANE_IO_OK, NANE_IO_PENDING, NANE_IO_NOT_FOUND, NANE_IO_RANGE, NANE_IO_FULL,
    NANE_IO_CANCELLED, NANE_IO_CORRUPT, NANE_IO_ERROR, NANE_IO_VERSION, NANE_IO_READ_ONLY
} NaneIoResult;
typedef enum NanePriority { NANE_REQUIRED, NANE_VISIBLE, NANE_PREFETCH, NANE_BACKGROUND } NanePriority;
typedef struct NaneAssetRef { uint64_t key, generation, session; } NaneAssetRef;
typedef struct NaneSectionInfo {
    const char* kind;
    uint32_t number;
    uint64_t offset, length;
} NaneSectionInfo;
typedef struct NaneQueueStats {
    uint64_t reserved_bytes, peak_bytes, budget_bytes, tickets, peak_tickets;
    uint64_t completed, late, cancelled, rejected, p95_us, p99_us;
} NaneQueueStats;
typedef struct NaneVfsV1 {
    void* context;
    NaneIoResult (*resolve)(void*,const char* path_or_binding,NaneAssetRef*,uint64_t* size);
    NaneIoResult (*read_range)(void*,NaneAssetRef,uint64_t offset,void* dst,uint64_t length);
    NaneIoResult (*request)(void*,NaneAssetRef,const char* section,uint32_t index,NanePriority,
                            uint64_t deadline_us,uint64_t* ticket);
    NaneIoResult (*activate)(void*,const char* chunk,uint64_t deadline_us,uint64_t* ticket);
    NaneIoResult (*poll)(void*,uint64_t ticket,const void** data,uint64_t* length);
    NaneIoResult (*reprioritize)(void*,uint64_t ticket,NanePriority,uint64_t deadline_us);
    void (*release)(void*,uint64_t ticket);
    // Names and section strings are borrowed until the next generation change.
    NaneIoResult (*next_asset)(void*,const char* prefix,const char* after,const char** name);
    NaneIoResult (*section)(void*,NaneAssetRef,uint32_t ordinal,NaneSectionInfo*);
    // Synchronous bounded reads for loading or tools. Never call on an audio callback.
    NaneIoResult (*open_stream)(void*,NaneAssetRef,const char* section,uint32_t index,uint64_t* stream,uint64_t* size);
    NaneIoResult (*seek)(void*,uint64_t stream,uint64_t section_offset);
    NaneIoResult (*read_stream)(void*,uint64_t stream,void* dst,uint64_t capacity,uint64_t* bytes);
    void (*close_stream)(void*,uint64_t stream);
    // Optional absolute deadlines are expressed on the same monotonic clock.
    uint64_t (*now_us)(void);
    NaneQueueStats (*statistics)(void*);
} NaneVfsV1;

typedef enum NaneStorageArea { NANE_SAVES, NANE_SETTINGS, NANE_LOGS, NANE_CACHE, NANE_WORK } NaneStorageArea;
typedef struct NaneStorageV1 {
    void* context;
    NaneIoResult (*read)(void*,NaneStorageArea,const char* name,void* dst,uint64_t capacity,uint64_t* length);
    NaneIoResult (*replace)(void*,NaneStorageArea,const char* name,const void* data,uint64_t length);
} NaneStorageV1;

typedef struct NaneService {
    const char* name;
    uint32_t version;
    uint32_t bytes;
    const void* table;
} NaneService;

// Borrowed on the host thread until stop. Declare a manifest dependency
// for any other plugin whose tables you retain.
typedef struct NaneServices {
    const void* context;
    const void* (*find)(const void*, const char* name, uint32_t version, uint32_t min_bytes);
    // Enumerate in dependency order, null after the last published table.
    const NaneService* (*at)(const void*, uint32_t index);
} NaneServices;

typedef struct NanePluginHostV2 {
    uint32_t bytes;
    const char* engine_version;
    int editor;
    void (*log)(const char*);
    NaneServices services;
} NanePluginHostV2;

// Static tables become visible together after successful start. Callbacks must not throw.
typedef struct NanePluginV2 {
    uint32_t bytes;
    const char* id;
    const char* version;
    uint32_t service_count;
    const NaneService* services;
    int (*start)(const NanePluginHostV2*);
    void (*before_update)(float seconds);
    void (*after_render)(int editor_preview, int submitted);
    void (*stop)(void);
} NanePluginV2;

#ifdef __cplusplus
template<class T>
const T* nane_service(NaneServices s, const char* name, uint32_t version = 1) noexcept {
    return s.find ? static_cast<const T*>(s.find(s.context, name, version, sizeof(T))) : nullptr;
}
extern "C" {
#endif
#if defined(_WIN32) && defined(NANE_PLUGIN_IMPLEMENTATION)
__declspec(dllexport)
#endif
const NanePluginV2* nane_plugin_v2(void);
#ifdef __cplusplus
}
#endif
