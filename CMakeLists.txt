# HSPython for Hailstone: the Python-macros plugin, built against the client's SDK (sdk/) and the same
# Dear ImGui 1.93.0 sources. Mirrors how hailstone-nms and hailstone-gems are built outside the client tree:
#
#   cmake -S . -B build -DHAILSTONE_CLIENT_DIR=../hailstone-client -DPython3_ROOT_DIR=<Python 3.10+ prefix>
#   cmake --build build --config Release
#   cmake --install build --prefix <hailstone folder> --component hspython
#
# HAILSTONE_CLIENT_DIR is a checkout of hailstone-client that has been configured once (its build/_deps/imgui-src
# holds the client's Dear ImGui sources); the client's sdk/ is the only part of its code the plugin compiles against.
cmake_minimum_required(VERSION 3.24)
project(hspython VERSION 0.1.7 LANGUAGES CXX)

set(HAILSTONE_CLIENT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../hailstone-client" CACHE PATH
    "A checkout of hailstone-client (its sdk/ and its Dear ImGui 1.93.0 sources)")
set(HAILSTONE_SDK_DIR "${HAILSTONE_CLIENT_DIR}/sdk")
if(NOT EXISTS "${HAILSTONE_SDK_DIR}/hailstone_plugin.h")
  message(FATAL_ERROR "No sdk/hailstone_plugin.h under HAILSTONE_CLIENT_DIR (${HAILSTONE_CLIENT_DIR})")
endif()
set(IMGUI "${HAILSTONE_CLIENT_DIR}/build/_deps/imgui-src" CACHE PATH
    "Dear ImGui 1.93.0 sources (the client's build/_deps/imgui-src)")
if(NOT EXISTS "${IMGUI}/imgui.cpp")
  message(FATAL_ERROR "No Dear ImGui sources at ${IMGUI}: configure and build hailstone-client first, or set IMGUI")
endif()

find_package(Python3 3.10 REQUIRED COMPONENTS Development.Embed)

# ImGui is compiled into the plugin from the client's pinned 1.93.0 sources, with the client's options. The plugin
# sets the client's ImGui context in OnUpdateImGui (host->imgui_context) and exports hailstone_plugin_imgui_compatible.
add_library(hspython_imgui STATIC
  ${IMGUI}/imgui.cpp
  ${IMGUI}/imgui_draw.cpp
  ${IMGUI}/imgui_tables.cpp
  ${IMGUI}/imgui_widgets.cpp)
set_target_properties(hspython_imgui PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(hspython_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_include_directories(hspython_imgui SYSTEM PUBLIC "${IMGUI}")
if(MSVC)
  target_compile_options(hspython_imgui PRIVATE /w)
else()
  target_compile_options(hspython_imgui PRIVATE -w)
endif()

add_library(hspython MODULE
  src/PythonPlugin.cpp
  src/PythonInterface.cpp
  src/PythonThread.cpp
  src/PythonSandbox.cpp
  src/mq_module.cpp
  src/ImguiModule.cpp)
target_include_directories(hspython PRIVATE "${HAILSTONE_SDK_DIR}" src)
target_compile_features(hspython PRIVATE cxx_std_20)
target_link_libraries(hspython PRIVATE Python3::Python hspython_imgui)
if(WIN32)
  # Delay-load the Python runtime DLL: the add-on carries its own copy in python/ beside the plugin, which the normal
  # loader search would not look in. PythonInterface.cpp supplies the delay-load hook that finds it (and still lets a
  # copy beside hailstone.exe work for local installs).
  set(HSPYTHON_PY_DLL "python${Python3_VERSION_MAJOR}${Python3_VERSION_MINOR}.dll")
  target_compile_definitions(hspython PRIVATE HSPYTHON_PY_DLL="${HSPYTHON_PY_DLL}")
  target_link_libraries(hspython PRIVATE delayimp)
  target_link_options(hspython PRIVATE "/DELAYLOAD:${HSPYTHON_PY_DLL}")
  # MSVC cannot delay-load data imports; route the Python header's data symbols (singletons, exception pointers)
  # through accessors so only functions are delay-loaded.
  target_compile_options(hspython PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/PyDataShim.h")
endif()
if(NOT WIN32)
  target_link_libraries(hspython PRIVATE ${CMAKE_DL_LIBS})
endif()
if(UNIX AND NOT APPLE)
  # The Linux release package bundles CPython under plugins/hspython/python/; the plugin finds its libpython through
  # this RUNPATH. Without a bundle beside it the loader falls back to the system libpython (a from-source install).
  set_target_properties(hspython PROPERTIES
    BUILD_WITH_INSTALL_RPATH ON
    INSTALL_RPATH "$ORIGIN/python/lib")
endif()
set_target_properties(hspython PROPERTIES
  PREFIX ""
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/hspython$<0:>"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/hspython$<0:>")
if(APPLE)
  # The client loads a .dylib on macOS (its docs/plugins.md); CMake names a MODULE .so there.
  set_target_properties(hspython PROPERTIES SUFFIX ".dylib")
endif()
if(MSVC)
  target_compile_options(hspython PRIVATE /W4 /permissive- /utf-8)
  # The plugin runs on the client's msvcp140.dll or the system's, which may be older than this compiler. An older one
  # cannot lock a std::mutex made by the constexpr constructor; the client is built with this definition too.
  target_compile_definitions(hspython PRIVATE _CRT_SECURE_NO_WARNINGS _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
else()
  target_compile_options(hspython PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
      -Wno-missing-field-initializers)
endif()
if(WIN32)
  # Keep the Python runtime DLL beside the plugin in the build folder for local testing. Release packages bundle the
  # full runtime under plugins/hspython/python/ (tools/release.sh) and the plugin delay-loads it from there.
  add_custom_command(TARGET hspython POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:hspython> $<TARGET_FILE_DIR:hspython>
    COMMAND_EXPAND_LISTS)
endif()

option(HSPYTHON_TESTS "Build tests/host_test.cpp: the plugin run over a stand-in for the client" OFF)
if(HSPYTHON_TESTS)
  enable_testing()
  add_executable(host_test tests/host_test.cpp)
  target_include_directories(host_test PRIVATE "${HAILSTONE_SDK_DIR}")
  target_compile_features(host_test PRIVATE cxx_std_20)
  target_link_libraries(host_test PRIVATE hspython_imgui ${CMAKE_DL_LIBS})
  if(MSVC)
    target_compile_definitions(host_test PRIVATE _CRT_SECURE_NO_WARNINGS _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
  endif()
  add_test(NAME host_test COMMAND host_test $<TARGET_FILE:hspython> "${CMAKE_BINARY_DIR}/host_test_work")
endif()

install(TARGETS hspython LIBRARY DESTINATION plugins/hspython COMPONENT hspython EXCLUDE_FROM_ALL)
install(FILES "${HAILSTONE_SDK_DIR}/LICENSE" DESTINATION plugins/hspython RENAME SDK-license.txt COMPONENT hspython)
install(FILES "${IMGUI}/LICENSE.txt" DESTINATION plugins/hspython RENAME ImGui-license.txt COMPONENT hspython)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" DESTINATION plugins/hspython COMPONENT hspython)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt" DESTINATION plugins/hspython COMPONENT hspython)
