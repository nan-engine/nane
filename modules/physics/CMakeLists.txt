target_sources(nane_engine PRIVATE
    animated_character.cpp
    collision.cpp
    gameplay.cpp
    physics_world.cpp
    runtime_transform_registry.cpp
)
# Private CPU simulation library. The public Nane SDK exposes no Jolt types.
nane_dependency(jolt FILES Build Jolt LICENSE)
set(OVERRIDE_CXX_FLAGS OFF)
set(ENABLE_ALL_WARNINGS OFF)
set(ENABLE_INSTALL OFF)
set(INTERPROCEDURAL_OPTIMIZATION OFF)
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF)
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF)
set(PROFILER_IN_DEBUG_AND_RELEASE OFF)
set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF)
set(JPH_USE_DX12 OFF)
set(JPH_USE_VK OFF)
set(JPH_USE_MTL OFF)
foreach(feature SSE4_1 SSE4_2 AVX AVX2 LZCNT TZCNT F16C FMADD)
    set(USE_${feature} OFF)
endforeach()
add_subdirectory("${jolt_SOURCE_DIR}/Build" "${CMAKE_CURRENT_BINARY_DIR}/jolt" EXCLUDE_FROM_ALL)
add_library(nane_jolt OBJECT jolt_simulation.cpp)
target_include_directories(nane_jolt PRIVATE "${NANE_ENGINE_SOURCE}/src")
target_link_libraries(nane_jolt PRIVATE Jolt glm::glm)
set_target_properties(nane_jolt PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_sources(nane_engine PRIVATE $<TARGET_OBJECTS:nane_jolt>)
# The integration object inherits Jolt ISA/ABI flags. Keep them private to it.
target_link_libraries(nane_engine PRIVATE "$<TARGET_FILE:Jolt>")
