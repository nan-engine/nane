if(WIN32)
    target_sources(nane_engine PRIVATE project_plugin_host.cpp content_services.cpp)
    set_source_files_properties(project_plugin_host.cpp TARGET_DIRECTORY nane_engine PROPERTIES
        COMPILE_DEFINITIONS "NANE_PLUGIN_ENGINE_VERSION=\"${PROJECT_VERSION}\"")
endif()

target_sources(nane_engine PRIVATE
    cutscene_sequencer.cpp
    game_module_loader.cpp
    game_overlay.cpp
    game_ui_runtime.cpp
    gameplay_framework.cpp
    gameplay_session.cpp
    gameplay_defaults.cpp
    input_actions.cpp
    localization.cpp
    navigation.cpp
    npc_ai.cpp
)
