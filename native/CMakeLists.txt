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

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Network Quick Qml QuickControls2)
if(UNIX AND NOT APPLE)
  find_package(Qt6 REQUIRED COMPONENTS DBus)
endif()

include(cmake/FindDeps.cmake)

option(UNI_BUILD_TESTS "Build unit tests (uni_tests)" OFF)

# Window, widgets and tray of the Uni programs: https://github.com/Uni-Vale/Uni_GUI
# A checkout next to this repository is used when present, otherwise it is downloaded.
set(UNI_GUI_DIR "" CACHE PATH "Uni_GUI checkout (empty: ../../Uni_GUI if present, else GitHub)")
function(uni_add_gui)
  set(UNI_BUILD_TESTS OFF)        # Uni_GUI has options with the same names
  set(UNI_BUILD_EXAMPLES OFF)
  set(dir "${UNI_GUI_DIR}")
  if(NOT dir AND EXISTS "${CMAKE_SOURCE_DIR}/../../Uni_GUI/native/CMakeLists.txt")
    set(dir "${CMAKE_SOURCE_DIR}/../../Uni_GUI")
  endif()
  if(dir)
    add_subdirectory("${dir}/native" "${CMAKE_BINARY_DIR}/uni_gui" EXCLUDE_FROM_ALL)
  else()
    include(FetchContent)
    FetchContent_Declare(uniwindow GIT_REPOSITORY https://github.com/Uni-Vale/Uni_GUI.git
                         GIT_TAG main SOURCE_SUBDIR native)
    FetchContent_MakeAvailable(uniwindow)
    set(dir "${uniwindow_SOURCE_DIR}")
  endif()
  # The build scripts hand this to windeployqt so the QML modules of the shell get deployed too.
  file(WRITE "${CMAKE_BINARY_DIR}/uni_gui_qml_dir.txt" "${dir}/uniwindow/qml")
endfunction()
uni_add_gui()

add_subdirectory(src/common)
add_subdirectory(src/backend)
add_subdirectory(src/ui)

if(UNI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
