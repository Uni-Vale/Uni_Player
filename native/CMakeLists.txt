cmake_minimum_required(VERSION 3.21)
project(UniAudio VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(MSVC)
  add_compile_options(/utf-8 /permissive- /EHsc /W3 /Zc:__cplusplus /MP)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

# Qt 6.5+ is required by the QML (QtQuick.Effects).  Qt 6.4 still builds for compile checks.
find_package(Qt6 6.4 REQUIRED COMPONENTS Core Gui Widgets Network Quick Qml QuickControls2)
if(UNIX AND NOT APPLE)
  find_package(Qt6 REQUIRED COMPONENTS DBus)
endif()

include(cmake/FindDeps.cmake)

option(UNI_BUILD_TESTS "Build unit tests (uni_tests)" OFF)

add_subdirectory(src/common)
add_subdirectory(src/backend)
add_subdirectory(src/ui)

if(UNI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
