#pragma once
#include <stdint.h>

// Borrowed for the interval from start through stop, on the host thread.
// Do not retain services past stop or pass C++ objects across mismatched SDKs.
typedef struct NanePluginHost {
    uint32_t abi;
    const char* engine_version;
    int editor;
    void (*log)(const char* message);
    void* frame_services; // nane::FramePluginServices for matching native SDKs
} NanePluginHost;

typedef struct NanePluginV1 {
    const char* id;
    const char* version;
    int (*start)(const NanePluginHost* host); // 0 on failure, plugin rolls itself back
    void (*before_update)(float seconds);
    void (*after_render)(int editor_preview, int submitted);
    void (*stop)(void);
} NanePluginV1;

#ifdef __cplusplus
extern "C" {
#endif
#ifndef NANE_PLUGIN_HOST
__declspec(dllexport)
#endif
const NanePluginV1* nane_plugin_v1(void);
#ifdef __cplusplus
}
#endif
