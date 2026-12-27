set_property(SOURCE "../scene/runtime_assets.cpp" TARGET_DIRECTORY nane_engine APPEND PROPERTY COMPILE_DEFINITIONS NANE_STORAGE_AUTHORING=1)
target_sources(nane_engine PRIVATE
    asset_browser.cpp
    editor_scene_tools.cpp
    open_level.cpp
    project_shipping.cpp
    storage_build.cpp
    storage_watch.cpp
    studio_asset_publication.cpp
)

add_library(nane_asset_import STATIC asset_importer.cpp terrain_paint.cpp)
target_compile_definitions(nane_asset_import PRIVATE NANE_HAS_ASSIMP=1)
target_link_libraries(nane_asset_import PUBLIC nane::engine PRIVATE assimp::assimp glm::glm nlohmann_json::nlohmann_json)
nane_apply_cxx_warning_flags(nane_asset_import)
