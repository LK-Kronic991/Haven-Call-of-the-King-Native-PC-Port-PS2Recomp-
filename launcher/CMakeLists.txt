cmake_minimum_required(VERSION 3.21)
project(HavenLauncher CXX RC)
file(STRINGS VERSION HAVEN_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS VERSION)
string(REPLACE "." "," HAVEN_VERSION_RC "${HAVEN_VERSION},0")
configure_file(src/launcher.rc.in launcher.rc @ONLY)
# the icon and manifest are pulled in by the .rc file; rebuild it when they change
set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/launcher.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/launcher.ico;${CMAKE_CURRENT_SOURCE_DIR}/src/launcher.manifest")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tools/PS2Recomp/build-game/_deps/imgui-src" CACHE PATH "Dear ImGui source folder")
add_executable(HavenLauncher WIN32 src/main.cpp ${CMAKE_CURRENT_BINARY_DIR}/launcher.rc
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(HavenLauncher PRIVATE ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_compile_definitions(HavenLauncher PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
    )
set_source_files_properties(src/main.cpp PROPERTIES COMPILE_DEFINITIONS "HAVEN_VERSION=\"${HAVEN_VERSION}\"")
target_link_libraries(HavenLauncher PRIVATE d3d11 d3dcompiler dxgi dwmapi ole32 shell32 uuid gdi32 imm32 winhttp bcrypt)
if(MINGW)
    target_link_options(HavenLauncher PRIVATE -static -municode -s)
endif()
