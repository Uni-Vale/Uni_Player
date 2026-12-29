file(GLOB UI_SRC CONFIGURE_DEPENDS *.cpp *.h)
list(FILTER UI_SRC EXCLUDE REGEX "/main\\.cpp$")

# QML files are embedded as resources (qrc:/qml/...). qmldir lives next to them (singleton Tr).
file(GLOB QML_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/qml/*.qml ${CMAKE_SOURCE_DIR}/qml/qmldir)
qt_add_resources(UI_QML_RC qml_resources.qrc)

add_library(uni_ui_core STATIC ${UI_SRC})
target_include_directories(uni_ui_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(uni_ui_core PUBLIC uni_common uni_backend_core uniwindow::window Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Quick Qt6::Qml Qt6::QuickControls2)
if(WIN32)
  target_link_libraries(uni_ui_core PUBLIC shell32 user32 ole32 advapi32)
endif()

set(_ui_rc "")
if(WIN32)
  set(_ui_rc ${CMAKE_SOURCE_DIR}/resources/ui.rc)
endif()
add_executable(uni_audio_ui WIN32 main.cpp ${UI_QML_RC} ${_ui_rc})
target_link_libraries(uni_audio_ui PRIVATE uni_ui_core)
if(MSVC)
  target_link_options(uni_audio_ui PRIVATE /ENTRY:mainCRTStartup)
endif()
