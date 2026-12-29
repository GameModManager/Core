# UI - Qt lives here. Static library linking Qt6 and the Qt-free engine.
# The Qt-using files that used to live under src/engine/ (theme/style_manager,
# theme/icon_manager, notify/notification_backend, nxm/nxm_ipc,
# app/multi_process) were relocated here (issue/33) so gmm_engine stays
# Qt-free at the CMake level.

set(UI_SOURCES
    settings/settings.cpp
    settings/settings_migration.cpp
    settings/instance_settings.cpp
    settings/settings_dialog.cpp
    settings/settings_content_widget.cpp
    settings/source_pages.cpp
    settings/categories_dialog.cpp
    settings/category_import_dialog.cpp
    main_window/main_window.cpp
    main_window/loot_sort_worker.cpp
    main_window/conflict_scan_worker.cpp
    main_window/mod_scan_worker.cpp
    main_window/source_update_worker.cpp
    main_window/plugin_db_load_worker.cpp
    main_window/saves_scan_worker.cpp
    main_window/data_tab_build_worker.cpp
    main_window/deploy_worker.cpp
    update/update_controller.cpp
    update/update_dialog.cpp
    controllers/launch_controller.cpp
    controllers/queue_controller.cpp
    controllers/overwrite_controller.cpp
    controllers/downloads_controller.cpp
    controllers/mod_list_controller.cpp
    controllers/mod_actions.cpp
    controllers/mod_store.cpp
    controllers/backup_actions.cpp
    controllers/mod_context_menu.cpp
    controllers/settings_controller.cpp
    controllers/tab_mode_controller.cpp
    widgets/mod_list_model.cpp
    widgets/mod_list_sort_proxy.cpp
    widgets/mod_table_view.cpp
    widgets/install_widget.cpp
    widgets/main_toolbar.cpp
    widgets/main_tab_container.cpp
    widgets/profile_bar.cpp
    profile/profile_create_dialog.cpp
    profile/profile_manager_dialog.cpp
    profile/profile_settings_widget.cpp
    widgets/right_panel.cpp
    widgets/exec_controls_bar.cpp
    widgets/executables_entry.h
    widgets/executables_content_widget.cpp
    widgets/executables_dialog.h
    widgets/executables_dialog.cpp
    widgets/console_panel.cpp
    widgets/loot_report_dialog.cpp
    widgets/find_dialog.cpp
    widgets/status_bar.cpp
    widgets/instance_switcher_dialog.cpp
    widgets/instance_switcher_content_widget.cpp
    widgets/game_icon_cache.cpp
    widgets/game_path_banner.cpp
    widgets/instance_statistics_dialog.cpp
    widgets/stats_content_widget.cpp
    widgets/debug_window.cpp
    widgets/pipeline_content_widget.cpp
    widgets/pipeline_window.cpp
    widgets/zoom_controls.cpp
    widgets/mod_filter_bar.cpp
    widgets/category_filter_panel.cpp
    widgets/right_filter_bar.cpp
    widgets/column_toggle_header.cpp
    widgets/list_dialog.cpp
    widgets/task_dialog.cpp
    widgets/error_popup.cpp
    widgets/save_info_dialog.cpp
    widgets/menu_bar.cpp
    widgets/rolling_chart.cpp
    widgets/line_number_edit.cpp
    widgets/web_link.cpp
    widgets/dialog_placement.cpp
    # Reusable UI primitives pack (Workspace-axva, MO2 U264/U265/U269).
    widgets/sortable_tree_widget.cpp
    widgets/expander_widget.cpp
    widgets/file_dialog_memory.cpp
    widgets/link_label.cpp
    widgets/line_edit_clear.cpp
    widgets/event_filter.cpp
    panels/downloads_tab.cpp
    panels/plugin_view.cpp
    panels/plugins_tab.cpp
    panels/plugin_context_menu.cpp
    panels/archives_tab.cpp
    panels/data_tab.cpp
    panels/saves_tab.cpp
    panels/conflicts_tab.cpp
    workers/pipeline_worker.cpp
    workers/exe_icon_worker.cpp
    preview/preview_widget.cpp
    preview/preview_window.cpp
    preview/preview_registry.cpp
    game_selection/game_card.cpp
    game_selection/game_selection_widget.cpp
    overwrite/sync_overwrite_dialog.cpp
    overwrite/move_to_mod_dialog.cpp
    overwrite/overwrite_info_dialog.cpp
    overwrite/query_overwrite_dialog.cpp
    install/install_name_dialog.cpp
    install/install_progress_dialog.cpp
    install/layout_dialog.cpp
    install/password_prompt.cpp
    modpack/modpack_import_dialog.cpp
    modpack/modpack_instance_dialog.cpp
    modpack/modpack_install_wizard.cpp
    instance_creation/instance_creation_wizard.cpp
    modpack/export_pack_worker.cpp
    modpack/export_wizard.cpp
    fomod/fomod_image_viewer.cpp
    fomod/fomod_wizard_dialog.cpp
    instance_options/instance_options_panel.cpp
    instance_options/instance_options_widget.cpp
    system_tray/system_tray_manager.cpp
    system_tray/tray_decision.h
    nxm/collection_click.h
    network/network_options_bridge.cpp
    ui_locker.cpp
    # Qt-using files relocated from src/engine/ (issue/33) - keeps gmm_engine Qt-free
    ${PROJECT_SOURCE_DIR}/src/ui/theme/style_manager.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/theme/icon_manager.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/notify/notification_backend.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/nxm/nxm_ipc.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/app/multi_process.cpp
)

# FileViewer module - reusable file viewers (image/video/3D-scene). The video
# page needs QtMultimedia; without it the container shows the unsupported page.
set(FILE_VIEWER_SOURCES
    viewer/file_viewer_widget.cpp
    viewer/file_viewer.cpp
    viewer/image_viewer.cpp
    viewer/scene_viewer.cpp
)
if(Qt6Multimedia_FOUND)
    list(APPEND FILE_VIEWER_SOURCES viewer/video_viewer.cpp)
endif()
list(APPEND UI_SOURCES ${FILE_VIEWER_SOURCES})

# Mod Info dialog - the 9 MO2-parity tabs plus the dialog shell.
#
# bbcode.cpp stays at the END of the list so it sees the consumers
# (nexus_source_panel.cpp / steam_source_panel.cpp) above it - matches the
# pre-Workspace-1qc layout. Either order would work for the linker today
# because bbcode_to_html is declared in namespace ui (the mangled symbol
# is unique); keeping it last is a defensive habit against future TUs
# that might add new forward references.
set(MODINFO_SOURCES
    modinfo/mod_info_data.cpp
    modinfo/mod_info_tab.cpp
    modinfo/mod_info_dialog.cpp
    modinfo/generic_files_tab.cpp
    modinfo/text_files_tab.cpp
    modinfo/config_files_tab.cpp
    modinfo/images_tab.cpp
    modinfo/esps_tab.cpp
    modinfo/conflicts_tab.cpp
    modinfo/categories_tab.cpp
    modinfo/source_tab.cpp
    modinfo/git_ops.cpp
    modinfo/source_fetch_worker.cpp
    modinfo/loverslab_fetch_worker.cpp
    modinfo/modpub_fetch_worker.cpp
    modinfo/source_panels/source_info_panel.cpp
    modinfo/source_panels/generic_source_panel.cpp
    modinfo/source_panels/nexus_source_panel.cpp
    modinfo/source_panels/steam_source_panel.cpp
    modinfo/source_panels/loverslab_source_panel.cpp
    modinfo/source_panels/modpub_source_panel.cpp
    modinfo/source_panels/git_source_panel.cpp
    modinfo/notes_tab.cpp
    modinfo/filetree_tab.cpp
    modinfo/description_browser.cpp
    modinfo/description_renderer.cpp
    modinfo/bbcode.cpp
)
list(APPEND UI_SOURCES ${MODINFO_SOURCES})

# QWebEngineView description renderer: compiled only when the Qt6
# WebEngineWidgets module is available. GMM_HAS_WEBENGINE selects the
# WebEngine backend in the DescriptionRenderer factory; without it the
# QTextBrowser fallback is used.
if(Qt6WebEngineWidgets_FOUND)
    list(APPEND UI_SOURCES modinfo/webview_description_renderer.cpp)
endif()

# libcbb - single-header BBCode-to-HTML library (vendored from
# third_party/libcbb/, see Workspace-jw4i). The header is included from
# ui/modinfo/bbcode.cpp; the implementation TU (third_party/libcbb/libcbb.c)
# must be compiled exactly once. It's pure C11, so add it as a C source
# alongside the C++ UI sources.
list(APPEND UI_SOURCES ../../third_party/libcbb/libcbb.c)

if(GMM_PLUGIN_API_V3_ENABLED)
    list(APPEND UI_SOURCES controllers/plugin_v3_backend.cpp
                          controllers/plugin_v3_dialog.cpp)
endif()

add_library(gmm_ui STATIC ${UI_SOURCES})
if(GMM_PLUGIN_API_V3_ENABLED)
    target_link_libraries(gmm_ui PUBLIC gmm_plugin_v3)
endif()

target_include_directories(gmm_ui PUBLIC
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/external/abi/include
    ${PROJECT_SOURCE_DIR}/third_party/pugixml
)
# libcbb is a vendored C header only needed by bbcode.cpp - keep it PRIVATE
# so it does not leak into every gmm_ui consumer's include path.
target_include_directories(gmm_ui PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party/libcbb
)

target_compile_definitions(gmm_ui PUBLIC VERSION="${PROJECT_VERSION}")

# Qt is PUBLIC: consumers (tests, the app) compile their own sources against
# Qt headers and link Qt, so the usage requirements must propagate.
target_link_libraries(gmm_ui PUBLIC
    Qt6::Widgets
    Qt6::Network
)
target_link_libraries(gmm_ui PRIVATE
    gmm_engine
    gmm_runtime
    gmm_platform
    PkgConfig::TOMLPLUSPLUS
)
if(Qt6Multimedia_FOUND)
    target_compile_definitions(gmm_ui PUBLIC GMM_HAS_MULTIMEDIA=1)
    target_link_libraries(gmm_ui PRIVATE Qt6::Multimedia Qt6::MultimediaWidgets)
endif()
if(KF6SyntaxHighlighting_FOUND)
    target_compile_definitions(gmm_ui PUBLIC GMM_HAS_SYNTAX_HIGHLIGHTING=1)
    target_link_libraries(gmm_ui PRIVATE KF6::SyntaxHighlighting)
endif()
# DebugWindow charts: Qt6::Charts is optional. When found, the RollingChart
# widget uses QChartView/QLineSeries; when missing it falls back to a
# QPainter polyline. GMM_HAS_QTCHARTS guards the chart-using code in
# rolling_chart.h so the file always compiles.
if(Qt6Charts_FOUND)
    target_compile_definitions(gmm_ui PUBLIC GMM_HAS_QTCHARTS=1)
    target_link_libraries(gmm_ui PRIVATE Qt6::Charts)
endif()
if(Qt6WebEngineWidgets_FOUND)
    target_compile_definitions(gmm_ui PUBLIC GMM_HAS_WEBENGINE=1)
    target_link_libraries(gmm_ui PRIVATE Qt6::WebEngineWidgets)
endif()
