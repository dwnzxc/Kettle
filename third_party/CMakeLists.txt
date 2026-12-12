# Only build integration belongs here; upstream sources stay unmodified.
add_library(imgui STATIC
  imgui/imgui.cpp
  imgui/imgui_draw.cpp
  imgui/imgui_tables.cpp
  imgui/imgui_widgets.cpp
  imgui/backends/imgui_impl_win32.cpp
  imgui/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui SYSTEM PUBLIC imgui imgui/backends)
target_compile_definitions(imgui PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
target_link_libraries(imgui PRIVATE d3d11 d3dcompiler dwmapi)

add_library(kettle_json INTERFACE)
target_include_directories(kettle_json SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
