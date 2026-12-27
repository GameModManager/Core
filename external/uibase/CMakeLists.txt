# uibase: MO2's plugin library, forked for GMM. See README.md.
find_package(Qt6 REQUIRED COMPONENTS Widgets Network Qml Quick QuickWidgets)
find_package(spdlog REQUIRED)

file(GLOB _uibase_sources CONFIGURE_DEPENDS src/*.cpp src/*.ui)
file(GLOB_RECURSE _uibase_headers CONFIGURE_DEPENDS include/uibase/*.h)
# each of these has a Win32 version and a _unix one
if(WIN32)
    list(FILTER _uibase_sources EXCLUDE REGEX "_unix\\.cpp$")
else()
    list(FILTER _uibase_sources EXCLUDE REGEX "/(registry|taskprogressmanager)\\.cpp$")
endif()

add_library(uibase SHARED ${_uibase_sources} ${_uibase_headers})
set_target_properties(uibase PROPERTIES AUTOMOC ON AUTOUIC ON)
target_compile_features(uibase PUBLIC cxx_std_23)  # std::generator: GCC 14+
target_include_directories(uibase PUBLIC include PRIVATE src)
# -iquote: uibase/strings.h must not shadow the system <strings.h>
target_compile_options(uibase PRIVATE
    -iquote${CMAKE_CURRENT_SOURCE_DIR}/include/uibase
    -iquote${CMAKE_CURRENT_SOURCE_DIR}/include/uibase/game_features)
target_compile_definitions(uibase PRIVATE UIBASE_EXPORT SPDLOG_USE_STD_FORMAT)
target_link_libraries(uibase
    PUBLIC Qt6::Widgets Qt6::Network Qt6::QuickWidgets
    PRIVATE spdlog::spdlog_header_only Qt6::Qml Qt6::Quick)
target_link_options(uibase PRIVATE -Wl,--no-undefined)
target_precompile_headers(uibase PRIVATE src/pch.h)

if(GMM_BUILD_TESTS)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(uibase_port_test tests/port_test.cpp)
    set_target_properties(uibase_port_test PROPERTIES AUTOMOC ON)
    target_link_libraries(uibase_port_test PRIVATE uibase Qt6::Test Qt6::Widgets)
    add_test(NAME uibase_port_test COMMAND uibase_port_test)
    set_tests_properties(uibase_port_test PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
endif()
