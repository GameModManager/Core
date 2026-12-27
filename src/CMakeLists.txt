# Core sources - one static library per subsystem, plus the app executable.
# Dependency direction: ui -> engine -> runtime -> platform (Qt lives only in
# the ui and app layers; engine/runtime/platform/cli are Qt-free).

add_subdirectory(platform)
add_subdirectory(runtime)
add_subdirectory(engine)
add_subdirectory(ui)
add_subdirectory(cli)
if(GMM_PLUGIN_API_V3_ENABLED)
    add_subdirectory(plugin_v3)
endif()

# ---------------------------------------------------------------------------
# App entry point - thin main() + wiring only
# ---------------------------------------------------------------------------
add_executable(gamemodmanager
    main.cpp
    cli/command_line.cpp
    app/core.cpp
)

# Keep the binary at <build>/gamemodmanager (documented in README.md), same
# as the pre-split layout where the app was defined at the repo root.
set_target_properties(gamemodmanager PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

if(APPLE)
    # Let CMake add build-tree search paths for Qt and 7-Zip. dyld needs
    # native paths for installed libraries and app bundle frameworks.
    set_target_properties(gamemodmanager PROPERTIES
        INSTALL_RPATH "@loader_path/lib;@loader_path/../Frameworks"
    )
elseif(NOT WIN32)
    # Linux packaging copies the build-tree executable directly. Keep its
    # RUNPATH relative so it finds 7-Zip in the adjacent lib/ directory.
    set_target_properties(gamemodmanager PROPERTIES
        INSTALL_RPATH "$ORIGIN/lib"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()

# Plugins resolve the gmm_* opaque-handle accessors (abi_bridge.cpp) through
# dlopen, so the executable must export them to its dynamic symbol table.
# Without this a plugin calling gmm_mod_name()/gmm_instance_game_id() etc.
# fails to load with "undefined symbol".
#
# Force extraction from gmm_engine even if accessors move to separate objects.
if(APPLE)
    target_link_options(gamemodmanager PRIVATE -Wl,-export_dynamic -Wl,-u,_gmm_instance_game_id)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(gmm_v1_accessors
        gmm_mod_id gmm_mod_name gmm_mod_version gmm_mod_state gmm_mod_set_state
        gmm_mod_file_at gmm_mod_file_count
        gmm_instance_game_id gmm_instance_root gmm_instance_path_for
        gmm_conflict_add_file gmm_conflict_remove_mod gmm_conflict_winner
        gmm_profile_add_mod gmm_profile_remove_mod gmm_profile_set_enabled
        gmm_profile_move_mod gmm_profile_priority_of
    )
    target_link_options(gamemodmanager PRIVATE -rdynamic)
    foreach(accessor IN LISTS gmm_v1_accessors)
        target_link_options(gamemodmanager PRIVATE "-Wl,-u,${accessor}")
    endforeach()

    # Archive extraction alone does not guarantee dynamic visibility.
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/check_abi_exports.cmake" CONTENT [=[
cmake_minimum_required(VERSION 3.22)
execute_process(COMMAND "@CMAKE_NM@" -D --defined-only -j "${executable}"
            OUTPUT_VARIABLE exports COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" exports "${exports}")
set(accessors "@gmm_v1_accessors@")
foreach(accessor IN LISTS accessors)
    if(NOT accessor IN_LIST exports)
        message(FATAL_ERROR "Missing dynamic ABI export ${accessor} in ${executable}")
    endif()
endforeach()
]=] @ONLY)
    add_custom_command(TARGET gamemodmanager POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-Dexecutable=$<TARGET_FILE:gamemodmanager>"
                -P "${CMAKE_CURRENT_BINARY_DIR}/check_abi_exports.cmake"
        VERBATIM)
elseif(NOT WIN32)
    target_link_options(gamemodmanager PRIVATE -rdynamic -Wl,-u,gmm_instance_game_id)
endif()

# OS keyring (QtKeychain) - compiled in wherever the library is available
if(Qt6Keychain_FOUND)
    target_sources(gamemodmanager PRIVATE engine/keyring/qtkeychain_keyring.cpp)
    target_compile_definitions(gamemodmanager PRIVATE GMM_HAS_QTKEYCHAIN=1)
    target_link_libraries(gamemodmanager PRIVATE Qt6Keychain::Qt6Keychain)
endif()

# Translations - source language is English.
# - qt_add_lupdate registers the standard `update_translations` target that
#   refreshes i18n/en_US.ts with lupdate.
# - qt_add_translations runs lrelease and embeds the resulting .qm under :/i18n/.
set(TS_FILES
    ${PROJECT_SOURCE_DIR}/i18n/en_US.ts
    ${PROJECT_SOURCE_DIR}/i18n/de_DE.ts
    ${PROJECT_SOURCE_DIR}/i18n/ro_RO.ts
)
# Qt < 6.7 already registers <target>_lupdate from qt_add_translations, so the
# explicit call would redefine it ("target already exists").
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.7)
    qt_add_lupdate(gamemodmanager
        TS_FILES ${TS_FILES}
        SOURCE_TARGETS gamemodmanager
    )
endif()
qt_add_translations(gamemodmanager
    TS_FILES ${TS_FILES}
    RESOURCE_PREFIX /i18n
)

# Link libraries - the subsystem libraries carry their own transitive deps
# (engine -> libarchive/sqlite3/yaml-cpp/curl/nlohmann_json/zlib/lz4/python;
# ui -> Qt6 + engine). The app links Qt directly for main.cpp and repeats the
# pkg-config deps explicitly so the final link line is self-documenting.
target_include_directories(gamemodmanager PRIVATE
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/external/abi/include
    ${PROJECT_SOURCE_DIR}/third_party/pugixml
)
target_compile_definitions(gamemodmanager PRIVATE VERSION="${PROJECT_VERSION}")
target_link_libraries(gamemodmanager PRIVATE
    gmm_ui gmm_cli gmm_engine gmm_runtime gmm_platform
    Qt6::Widgets Qt6::Network
    PkgConfig::LIBARCHIVE PkgConfig::SQLITE3 PkgConfig::YAMLCPP PkgConfig::CURL
    PkgConfig::NLOHMANN_JSON PkgConfig::TOMLPLUSPLUS PkgConfig::ZLIB PkgConfig::LZ4
    pybind11::embed Python3::Python
)
if(GMM_PLUGIN_API_V3_ENABLED)
    target_link_libraries(gamemodmanager PRIVATE gmm_plugin_v3)
    target_compile_definitions(gamemodmanager PRIVATE GMM_PLUGIN_API_V3)
endif()
if(KF6SyntaxHighlighting_FOUND)
    target_link_libraries(gamemodmanager PRIVATE KF6::SyntaxHighlighting)
endif()
if(Qt6Multimedia_FOUND)
    target_link_libraries(gamemodmanager PRIVATE Qt6::Multimedia Qt6::MultimediaWidgets)
endif()
if(Qt6WebEngineWidgets_FOUND)
    # gmm_ui links the module PRIVATE, so the executable repeats the link
    # for the WebEngine symbols pulled in via the static gmm_ui archive
    # (profile setup now lives in webview_description_renderer.cpp).
    target_link_libraries(gamemodmanager PRIVATE Qt6::WebEngineWidgets)
endif()
if(NOT WIN32)
    target_link_libraries(gamemodmanager PRIVATE ${CMAKE_DL_LIBS})
else()
    # Windows: link ws2_32 for network, advapi32 for registry, shell32 for
    # SHFileOperation (Recycle Bin / move-to-trash)
    target_link_libraries(gamemodmanager PRIVATE ws2_32 advapi32 shlwapi shell32)
endif()

# ---------------------------------------------------------------------------
# LD_PRELOAD intercept libraries - Linux-only, C, built as shared libs
# ---------------------------------------------------------------------------
if(UNIX AND NOT APPLE)
    add_library(gmm_overlay_intercept SHARED platform/linux/overlay_intercept.c)
    target_include_directories(gmm_overlay_intercept PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(gmm_overlay_intercept PRIVATE dl)
    set_target_properties(gmm_overlay_intercept PROPERTIES
        AUTOMOC OFF
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    )
endif()
