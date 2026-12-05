cmake_minimum_required(VERSION 3.25)
project(TWallPaper VERSION 1.0.7 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
  message(FATAL_ERROR "TWallPaper requires MSVC (Visual Studio 2022, v143 toolset).")
endif()

# Static CRT: no VC++ redistributable, no third-party runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(
  UNICODE _UNICODE
  WIN32_LEAN_AND_MEAN NOMINMAX
  _WIN32_WINNT=0x0A00 WINVER=0x0A00
  _CRT_SECURE_NO_WARNINGS
)
add_compile_options(/W4 /permissive- /utf-8 /EHsc /Zc:__cplusplus /MP)
add_compile_options($<$<CONFIG:Release>:/O2> $<$<CONFIG:Debug>:/Od>)
# A Release build emits no PDB by default, which makes a faulting offset in the log an unattributable
# number (see the exit-time abort fixed in 1.0.7: 0xC0000409 with no way to tell which object's
# destructor did it). /Zi + /DEBUG costs the build nothing at run time and ships nothing: the release
# job filters *.pdb out of the zip.
add_compile_options($<$<CONFIG:Release>:/Zi>)
add_link_options($<$<CONFIG:Release>:/DEBUG>)

add_library(tw_common STATIC
  src/common/util.cpp
  src/common/log.cpp
  src/common/paths.cpp
  src/common/json.cpp
  src/common/config.cpp
  src/common/ipc.cpp
  src/common/win_version.cpp
)
target_include_directories(tw_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/src/common
  ${CMAKE_CURRENT_SOURCE_DIR}/src/host
)
target_link_libraries(tw_common PUBLIC
  ole32 shell32 shlwapi propsys user32 advapi32
)

set(HOST_SOURCES
  src/host/main.cpp
  src/host/host_app.cpp
  src/host/engine.cpp
  src/host/playlist.cpp
  src/host/power.cpp
  src/host/ipc_server.cpp
  src/host/desktop/topology.cpp
  src/host/desktop/monitors.cpp
  src/host/desktop/mounter.cpp
  src/host/render/d3d.cpp
  src/host/render/sprite.cpp
  src/host/we/pkg.cpp
  src/host/we/scene.cpp
  src/host/we/tex.cpp
  src/host/we/render.cpp
  src/host/media/video.cpp
  src/host/library/library.cpp
  src/host/library/watcher.cpp
  src/host/library/importer.cpp
  src/host/ui/tray.cpp
)

add_executable(TWallPaper.Host WIN32 ${HOST_SOURCES} resources/app.rc)
target_link_libraries(TWallPaper.Host PRIVATE tw_common
  d3d11 dxgi dxguid d2d1 dwrite dcomp
  mfplat mfreadwrite mfuuid mf
  windowscodecs
  comctl32 gdi32 wtsapi32 psapi shcore ntdll
)
set_target_properties(TWallPaper.Host PROPERTIES OUTPUT_NAME "TWallPaper.Host")
target_link_options(TWallPaper.Host PRIVATE
  "/SUBSYSTEM:WINDOWS,10.0"
  "/MANIFEST:EMBED"
  "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
)

set(SETTINGS_SOURCES
  src/settings/main.cpp
  src/settings/app.cpp
  src/settings/ui.cpp
  src/settings/theme.cpp
  src/settings/pages.cpp
  src/settings/ipc_client.cpp
)

add_executable(TWallPaper.Settings WIN32 ${SETTINGS_SOURCES} resources/app.rc)
target_link_libraries(TWallPaper.Settings PRIVATE tw_common
  d2d1 dwrite dwmapi windowscodecs comctl32 gdi32
)
set_target_properties(TWallPaper.Settings PROPERTIES OUTPUT_NAME "TWallPaper.Settings")
target_link_options(TWallPaper.Settings PRIVATE
  "/SUBSYSTEM:WINDOWS,10.0"
  "/MANIFEST:EMBED"
  "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
)

# Both exes must sit next to each other: Settings is launched from Host by path.
set_target_properties(TWallPaper.Host TWallPaper.Settings PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

option(TW_BUILD_TESTS "Build unit tests" ON)
if(TW_BUILD_TESTS)
  add_executable(tw_tests
    tests/main.cpp
    src/host/desktop/topology.cpp
  )
  target_link_libraries(tw_tests PRIVATE tw_common)
  set_target_properties(tw_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
  )
  target_compile_definitions(tw_tests PRIVATE TW_TESTING=1)
  add_test(NAME tw_tests COMMAND tw_tests)
endif()
