# Host for v3 plugins. Qt, so it sits beside the Qt-free engine, not in it.
add_library(gmm_plugin_v3 STATIC extensions.cpp filetree.cpp host.cpp objects.cpp organizer.cpp repository.cpp)
target_include_directories(gmm_plugin_v3 PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gmm_plugin_v3 PUBLIC gmm_engine uibase)
