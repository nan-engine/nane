#pragma once
#include "nane_services.h"
#define NANE_PHYSICS_SERVICE "nane.physics"
#define NANE_RIGID_BODIES_SERVICE "nane.rigid_bodies"
#define NANE_HAIR_SERVICE "nane.hair"
typedef struct NaneVector3 { float x, y, z; } NaneVector3;
typedef struct NaneGuide { NaneVector3 root, tip; } NaneGuide;

// UINT32_MAX denotes an invalid body. Only the creating DLL may release a handle.
typedef struct NanePhysicsV1 {
    void* (*create)(void);
    void (*destroy)(void*);
    uint32_t (*add_static_box)(void*, NaneVector3 center, NaneVector3 half_extent);
    uint32_t (*add_ball)(void*, NaneVector3 center, float radius, NaneVector3 velocity);
    int (*launch)(void*, uint32_t body, NaneVector3 position, NaneVector3 velocity);
    int (*advance)(void*, float seconds);
    int (*position)(const void*, uint32_t body, NaneVector3* result);
    // Optional pair. Rows extend down from top_left. Pin the top row.
    uint32_t (*add_curtain)(void*, NaneVector3 top_left, uint32_t columns, uint32_t rows, float spacing);
    int (*cloth_vertices)(const void*, uint32_t body, NaneVector3* xyz, uint32_t count);
} NanePhysicsV1;

// World-space axes. Combine one or more flags for a dynamic body.
typedef enum NaneAllowedDOFs {
    NANE_DOF_TRANSLATION_X = 1u << 0,
    NANE_DOF_TRANSLATION_Y = 1u << 1,
    NANE_DOF_TRANSLATION_Z = 1u << 2,
    NANE_DOF_ROTATION_X = 1u << 3,
    NANE_DOF_ROTATION_Y = 1u << 4,
    NANE_DOF_ROTATION_Z = 1u << 5,
    NANE_DOF_ALL = 63
} NaneAllowedDOFs;

typedef struct NaneQuaternion { float x, y, z, w; } NaneQuaternion;
typedef struct NaneRigidBodyState {
    NaneVector3 position;         // Center of mass, meters.
    NaneQuaternion rotation;      // Local to world. Identity is {0, 0, 0, 1}.
    NaneVector3 linear_velocity;  // World space, m/s.
    NaneVector3 angular_velocity; // World space, rad/s.
} NaneRigidBodyState;

typedef struct NaneDynamicBox {
    NaneRigidBodyState state;
    NaneVector3 half_extent;     // Positive local half lengths, meters.
    float mass;                  // Positive, kg.
    float friction;              // Nonnegative.
    float restitution;           // [0, 1].
    uint32_t allowed_dofs;       // NaneAllowedDOFs bit mask.
    NaneVector3 inertia;         // Local diagonal, kg m^2. Zero per axis uses solid box inertia.
    uint32_t ccd;                // Nonzero requests linear cast collision detection.
} NaneDynamicBox;

// Independent single-owner worlds. Release before unloading the provider.
// A body handle belongs to its world until remove. UINT64_MAX denotes failure.
// int functions return nonzero on success. State writes respect velocity locks.
typedef struct NaneRigidBodiesV1 {
    void* (*create)(void);
    void (*destroy)(void*);
    int (*set_gravity)(void*, NaneVector3 acceleration);
    uint64_t (*add_box)(void*, const NaneDynamicBox* box);
    int (*remove)(void*, uint64_t body);
    int (*set_state)(void*, uint64_t body, const NaneRigidBodyState* state);
    int (*get_state)(const void*, uint64_t body, NaneRigidBodyState* state);
    int (*step)(void*, float seconds); // One solver update, no accumulator or subdivision.
} NaneRigidBodiesV1;

typedef struct NaneHairV1 {
    void* (*create)(const NaneGuide guides[3]);
    void (*destroy)(void*);
    void (*reset)(void*);
    int (*update)(void*, NaneVector3 head, const float rotation_xyzw[4], float seconds, NaneVector3 offsets[3]);
} NaneHairV1;
