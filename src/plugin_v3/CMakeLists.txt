# Host for v3 plugins. Qt, so it sits beside the Qt-free engine, not in it.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(_uibase ${PROJECT_SOURCE_DIR}/external/abi/uibase)
set(_stubs ${CMAKE_CURRENT_BINARY_DIR}/organizer_stubs.h)
add_custom_command(OUTPUT ${_stubs}
    COMMAND ${Python3_EXECUTABLE} ${_uibase}/tools/gen_host_stubs.py
            ${_uibase}/include/uibase ${_stubs}
    DEPENDS ${_uibase}/tools/gen_host_stubs.py ${_uibase}/include/uibase/imoinfo.h
    VERBATIM)

add_library(gmm_plugin_v3 STATIC host.cpp ${_stubs})
target_include_directories(gmm_plugin_v3
    PUBLIC ${PROJECT_SOURCE_DIR}/src
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(gmm_plugin_v3 PUBLIC gmm_engine PRIVATE uibase)
