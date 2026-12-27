#pragma once
#include "nane_services.h"

// Publish one NaneService per contribution. The suffix uniquely identifies
// the provider and contribution. Text is UTF-8. All callbacks are synchronous,
// run on the editor thread, and must not throw or retain the borrowed UI.
#define NANE_EDITOR_PANEL_PREFIX "nane.editor.panel."
#define NANE_EDITOR_PANEL_VERSION 1u

typedef struct NaneEditorUiV1 {
    const char* panel;
    const char* tab; // null for a panel's main area
    void (*heading)(const char* label);
    void (*text)(const char* text);
    void (*help)(const char* text);
    int (*toggle)(const char* label, int* value);
    int (*real)(const char* label, float* value, float step, float minimum, float maximum);
    int (*integer)(const char* label, int* value, float step, int minimum, int maximum);
    int (*choice)(const char* label, int* index, const char* const* items, int count);
    int (*input)(const char* label, char* utf8, uint32_t capacity);
    int (*button)(const char* label);
    // True on release after editing the last drag/input widget.
    int (*committed)(void);
} NaneEditorUiV1;

typedef struct NaneEditorPanelV1 {
    const char* panel; // exact window name, e.g. "Renderer"
    const char* tab;   // optional nested tab name, e.g. "Physics" in "Inspector"
    void* context;
    void (*draw)(void* context, const NaneEditorUiV1* ui);
} NaneEditorPanelV1;

// Standalone dockable window with an automatic Window menu entry. Use a
// stable, unique service name. The host owns all layout state. The original
// panel ABI above continues to edit values owned by the provider.
#define NANE_EDITOR_WINDOW_PREFIX "nane.editor.window."
#define NANE_EDITOR_WINDOW_VERSION 1u
typedef struct NaneEditorWindowUiV1 {
    NaneEditorUiV1 widgets;
    // Return the current state, including any change from this frame.
    int (*option)(const char* label, int default_on);
    int (*section)(const char* label, int default_open);
    // Returns the active index, or -1 when hidden.
    int (*tabs)(const char* id, const char* const* labels, int count);
} NaneEditorWindowUiV1;

typedef struct NaneEditorWindowV1 {
    const char* title;
    int default_open;
    void* context;
    void (*draw)(void* context, const NaneEditorWindowUiV1* ui);
} NaneEditorWindowV1;

// A service's suffix is the persistent component type ID. The editor owns
// authored values. Providers own behavior and optional live/default values.
// No service pointers are retained across frames or module reloads.
#define NANE_EDITOR_COMPONENT_PREFIX "nane.editor.component."
#define NANE_EDITOR_COMPONENT_VERSION 1u
typedef enum NanePropertyKind {
    NANE_PROPERTY_BOOL, NANE_PROPERTY_INT, NANE_PROPERTY_FLOAT, NANE_PROPERTY_COLOR,
    NANE_PROPERTY_TEXT, NANE_PROPERTY_CHOICE, NANE_PROPERTY_ENTITY, NANE_PROPERTY_READONLY,
    NANE_PROPERTY_SECTION, NANE_PROPERTY_INDEXED
} NanePropertyKind;

typedef struct NanePropertyV1 {
    const char* key;
    const char* label;
    NanePropertyKind kind;
    float minimum, maximum, step;
    const char* const* choices; // null-terminated, stored as a zero-based index
    const struct NanePropertyV1* fields; // indexed group, terminated by null key
    const char* help;
} NanePropertyV1;

typedef struct NaneEditorComponentV1 {
    const char* label;
    const NanePropertyV1* fields; // terminated by null key
    void* context;
    // Optional. key == null checks attachment, otherwise filters a reference.
    int (*accepts)(void* context, const char* key, uint32_t kind, const char* asset);
    // Optional. Returns a borrowed UTF-8 JSON object of computed and inherited
    // values. At root group is null and indexed keys give their current counts.
    // For a group, item is zero based. Authored values take precedence.
    const char* (*values)(void* context, uint32_t node, uint32_t generation,
                          const char* group, uint32_t item);
} NaneEditorComponentV1;

// Optional game-module contribution. Same service tables as NanePluginV2.
// Return null past the last service. Tables are borrowed for this UI frame.
#define NANE_EDITOR_SERVICE_SYMBOL "nane_editor_service_v1"
typedef const NaneService* (*NaneEditorServiceAtV1)(uint64_t instance, int preview, uint32_t index);
