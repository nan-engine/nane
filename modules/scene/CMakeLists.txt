if(WIN32)
    target_sources(nane_engine PRIVATE project_plugins.cpp)
    target_link_libraries(nane_engine PRIVATE bcrypt)
endif()

target_sources(nane_engine PRIVATE
    bounds_hierarchy.cpp
    cinematic_camera.cpp
    cli_options.cpp
    dev_asset_tree.cpp
    fly_camera.cpp
    lighting.cpp
    light_emitter.cpp
    performance_metrics.cpp
    prefab_io.cpp
    prepared_document.cpp
    project_system.cpp
    project_shaders.cpp
    project_bindings.cpp
    punctual_light.cpp
    render_fixture_scene.cpp
    runtime_assets.cpp
    runtime_scene.cpp
    scene_transform.cpp
    scene_document.cpp
    scene_history.cpp
    scene_io.cpp
    scene_uuid.cpp
    scene_visibility.cpp
    sublevel_streaming.cpp
    vegetation_layer.cpp
    vegetation_preset.cpp
)
