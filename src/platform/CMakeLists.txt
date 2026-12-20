# Platform module - Qt-free static library. Compiles only the current OS's
# implementation (LinuxPlatform / WindowsPlatform behind Platform) plus the
# file-type dispatcher for that platform.

if(APPLE)
    enable_language(OBJCXX)
    set_source_files_properties(macos/macos_platform.cpp PROPERTIES LANGUAGE OBJCXX)
endif()

add_library(gmm_platform STATIC
    ${GMM_PLATFORM}/${GMM_PLATFORM}_platform.cpp
    ${GMM_PLATFORM}/${GMM_PLATFORM}_file_type_dispatch.cpp
)

target_include_directories(gmm_platform PUBLIC ${PROJECT_SOURCE_DIR}/src)

if(APPLE)
    set_target_properties(gmm_platform PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_link_libraries(gmm_platform PRIVATE "-framework Foundation" "-framework CoreServices")
endif()

if(WIN32)
    target_link_libraries(gmm_platform PRIVATE ole32 shell32 uuid)
endif()
