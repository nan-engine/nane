#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require

#define NANE_PROJECT_SURFACE 1
#define NANE_STATIC_BATCH 1
#define NANE_SHARED_MAPS 1
#define NANE_SSS_TEMPORAL 1
#include "editor_model_fragment.glsl"
