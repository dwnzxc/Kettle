add_library(kettle_core STATIC
  accounts.cpp
  windows.cpp
  profile_client.cpp
  application.cpp
)
target_include_directories(kettle_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(kettle_core PUBLIC
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
)
target_compile_options(kettle_core PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
target_link_libraries(kettle_core PUBLIC
  kettle_json crypt32 advapi32 shell32 ole32 winhttp xmllite shlwapi
)

add_library(kettle_cli STATIC cli.cpp)
target_compile_options(kettle_cli PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
target_link_libraries(kettle_cli PUBLIC kettle_core)

configure_file(
  "${PROJECT_SOURCE_DIR}/assets/windows/app.rc.in"
  "${CMAKE_CURRENT_BINARY_DIR}/kettle.rc"
  @ONLY
)
add_executable(Kettle WIN32
  main.cpp
  gui.cpp
  "${CMAKE_CURRENT_BINARY_DIR}/kettle.rc"
)
target_compile_options(Kettle PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
target_link_libraries(Kettle PRIVATE kettle_cli imgui d3d11 dxgi windowscodecs comdlg32)
# The complete manifest is embedded by the resource file.
target_link_options(Kettle PRIVATE /MANIFEST:NO)
set_target_properties(Kettle PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin"
)
