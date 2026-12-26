cmake_minimum_required(VERSION 3.22)
project(s3 CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Network QuickWidgets)
find_package(Python 3 REQUIRED COMPONENTS Interpreter Development)
find_package(pybind11 CONFIG REQUIRED)
set(PYPLUG "" CACHE PATH "modorganizer-plugin_python checkout")
set(UIBASE_INCLUDE "" CACHE PATH "ported uibase include dir")
set(UIBASE_LIB "" CACHE FILEPATH "libuibase.so")
add_library(uibase SHARED IMPORTED)
set_target_properties(uibase PROPERTIES IMPORTED_LOCATION ${UIBASE_LIB}
  INTERFACE_INCLUDE_DIRECTORIES ${UIBASE_INCLUDE})

add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/sip.h
  COMMAND sip-module --sip-h PyQt6.sip --target-dir ${CMAKE_BINARY_DIR})

file(GLOB_RECURSE QT_SRC ${PYPLUG}/src/pybind11-qt/*.cpp)
add_library(pybind11qt STATIC ${QT_SRC} ${CMAKE_BINARY_DIR}/sip.h)
target_include_directories(pybind11qt PUBLIC ${PYPLUG}/src/pybind11-qt/include PRIVATE ${CMAKE_BINARY_DIR})
target_compile_definitions(pybind11qt PUBLIC QT_NO_KEYWORDS)
target_link_libraries(pybind11qt PUBLIC pybind11::module Qt6::Widgets)

file(GLOB_RECURSE MOBASE_SRC ${PYPLUG}/src/mobase/*.cpp ${PYPLUG}/src/mobase/*.h ${PYPLUG}/src/pybind11-utils/*.cpp)
pybind11_add_module(mobase NO_EXTRAS ${MOBASE_SRC})
set_target_properties(mobase PROPERTIES AUTOMOC ON)
target_include_directories(mobase PRIVATE ${PYPLUG}/src/pybind11-utils/include ${PYPLUG}/src/mobase)
target_link_libraries(mobase PRIVATE pybind11qt uibase Qt6::Widgets Qt6::Network Qt6::QuickWidgets)

add_executable(host host.cpp)
target_link_libraries(host PRIVATE pybind11::embed uibase Qt6::Widgets)
