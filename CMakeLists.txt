# MicForge — CMake build (the planned replacement for micforge.pro; both are kept in sync during the move).
#
#   cmake -B build-cmake -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-cmake
#   ctest --test-dir build-cmake --output-on-failure
#   cmake --install build-cmake --prefix ~/.local
cmake_minimum_required(VERSION 3.21)
project(MicForge VERSION 0.3.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ---------------------------------------------------------------- options
if(LINUX)
    set(_default_backend pipewire)
elseif(WIN32)
    set(_default_backend wasapi)
else()
    set(_default_backend none)
endif()
set(MICFORGE_BACKEND ${_default_backend} CACHE STRING "Audio backend: pipewire (Linux) or wasapi (Windows).")
option(MICFORGE_WITH_LV2  "Host LV2 plugins (lilv is loaded at run time)" ${LINUX})
option(MICFORGE_WITH_VST3 "Host VST3 plugins (Steinberg VST3 SDK, MIT)" ON)
option(MICFORGE_BUILD_TESTS "Build the automated tests" ON)

if(NOT MICFORGE_BACKEND MATCHES "^(pipewire|wasapi)$")
    message(FATAL_ERROR "MICFORGE_BACKEND=${MICFORGE_BACKEND}: use pipewire (Linux) or wasapi (Windows); see docs/CROSS_PLATFORM.md.")
endif()
if(NOT MICFORGE_WITH_VST3)
    message(FATAL_ERROR "Building without VST3 isn't supported yet.")
endif()

set(_qt_components Core Gui Widgets Qml Quick QuickControls2 Network Concurrent)
if(LINUX)
    list(APPEND _qt_components DBus) # XDG portals (global shortcuts)
endif()
find_package(Qt6 6.5 REQUIRED COMPONENTS ${_qt_components})
if(MSVC)
    add_compile_definitions(_USE_MATH_DEFINES NOMINMAX _CRT_SECURE_NO_WARNINGS) # M_PI; no min/max macros
    add_compile_options(/utf-8 /permissive- /Zc:__cplusplus)
endif()
find_package(Threads REQUIRED)
set(MF_QT_LIBS)
foreach(_c ${_qt_components})
    list(APPEND MF_QT_LIBS Qt6::${_c})
endforeach()

# Platform pieces: audio backend, autostart, global shortcuts, plugins in a separate process.
if(MICFORGE_BACKEND STREQUAL "pipewire")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    set(MF_PLATFORM_SOURCES src/audio/pipewirebackend.cpp src/platform/autostart_xdg.cpp
        src/platform/globalshortcuts_portal.cpp src/plugins/bridge.cpp src/plugins/remoteplugin.cpp)
    set(MF_PLATFORM_LIBS PkgConfig::PIPEWIRE)
    set(MF_PLATFORM_DEFS MICFORGE_PIPEWIRE=1)
else()
    # Windows: WASAPI; output goes to a virtual audio cable the user installs (docs/WINDOWS.md).
    set(MF_PLATFORM_SOURCES src/audio/wasapibackend.cpp src/platform/autostart_win.cpp
        src/platform/globalshortcuts_none.cpp src/plugins/remoteplugin_none.cpp
        src/plugins/remoteplugin.h) # listed so AUTOMOC generates its Qt code (no remoteplugin.cpp here)
    set(MF_PLATFORM_LIBS ole32 uuid avrt ksuser advapi32)
    set(MF_PLATFORM_DEFS MICFORGE_WASAPI=1 UNICODE _UNICODE)
endif()
if(MICFORGE_WITH_LV2)
    pkg_check_modules(LILV REQUIRED lilv-0)   # headers only; the library is loaded at run time
endif()

# ---------------------------------------------------------------- VST3 SDK (only the hosting pieces)
set(VST3SDK ${CMAKE_SOURCE_DIR}/third_party/vst3sdk)
if(NOT EXISTS ${VST3SDK}/pluginterfaces/base/funknown.h)
    message(FATAL_ERROR "VST3 SDK missing: run ./scripts/fetch-vst3sdk.sh (or git submodule update --init)")
endif()
add_library(vst3host STATIC
    ${VST3SDK}/pluginterfaces/base/conststringtable.cpp
    ${VST3SDK}/pluginterfaces/base/coreiids.cpp
    ${VST3SDK}/pluginterfaces/base/funknown.cpp
    ${VST3SDK}/pluginterfaces/base/ustring.cpp
    ${VST3SDK}/base/source/baseiids.cpp
    ${VST3SDK}/base/source/fbuffer.cpp
    ${VST3SDK}/base/source/fdebug.cpp
    ${VST3SDK}/base/source/fobject.cpp
    ${VST3SDK}/base/source/fstreamer.cpp
    ${VST3SDK}/base/source/fstring.cpp
    ${VST3SDK}/base/source/updatehandler.cpp
    ${VST3SDK}/base/thread/source/flock.cpp
    ${VST3SDK}/base/thread/source/fcondition.cpp
    ${VST3SDK}/public.sdk/source/common/commoniids.cpp
    ${VST3SDK}/public.sdk/source/common/commonstringconvert.cpp
    ${VST3SDK}/public.sdk/source/common/memorystream.cpp
    ${VST3SDK}/public.sdk/source/vst/vstinitiids.cpp
    ${VST3SDK}/public.sdk/source/vst/utility/stringconvert.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/module.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/plugprovider.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/hostclasses.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/parameterchanges.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/processdata.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/connectionproxy.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
    ${VST3SDK}/public.sdk/source/vst/hosting/eventlist.cpp)
if(LINUX)
    target_sources(vst3host PRIVATE
        ${VST3SDK}/public.sdk/source/common/threadchecker_linux.cpp
        ${VST3SDK}/public.sdk/source/vst/hosting/module_linux.cpp)
elseif(WIN32)
    target_sources(vst3host PRIVATE
        ${VST3SDK}/public.sdk/source/common/threadchecker_win32.cpp
        ${VST3SDK}/public.sdk/source/vst/hosting/module_win32.cpp)
endif()
target_include_directories(vst3host PUBLIC ${VST3SDK})
target_compile_definitions(vst3host PUBLIC RELEASE=1)
set_target_properties(vst3host PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT MSVC)
    target_compile_options(vst3host PRIVATE -w)   # third-party code
endif()
target_link_libraries(vst3host PUBLIC ${CMAKE_DL_LIBS})

# ---------------------------------------------------------------- application
add_executable(micforge
    src/main.cpp src/startup.cpp src/controller.cpp src/pluginmanager.cpp src/diagnostics.cpp src/mictest.cpp src/calibprofiles.cpp src/detectorspectrum.cpp src/presetfile.cpp
    src/updater.cpp
    src/audio/audiocore.cpp
    src/plugins/plugins.cpp src/plugins/vst3host.cpp
    src/optional/rnnoise_api.cpp
    ${MF_PLATFORM_SOURCES}
    resources.qrc)
if(WIN32)
    set_target_properties(micforge PROPERTIES WIN32_EXECUTABLE TRUE) # no console window
    target_sources(micforge PRIVATE packaging/windows/micforge.rc)
    set_source_files_properties(packaging/windows/micforge.rc PROPERTIES COMPILE_DEFINITIONS
        "MICFORGE_RC_VERSION=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0;MICFORGE_RC_VERSION_STR=\"${PROJECT_VERSION}\"")
endif()
if(MICFORGE_WITH_LV2)
    target_sources(micforge PRIVATE src/plugins/lv2host.cpp src/optional/lilv_api.cpp)
    target_include_directories(micforge PRIVATE ${LILV_INCLUDE_DIRS})
else()
    target_sources(micforge PRIVATE src/plugins/lv2_disabled.cpp)
endif()
target_include_directories(micforge PRIVATE src)
target_compile_definitions(micforge PRIVATE MICFORGE_VERSION="${PROJECT_VERSION}" ${MF_PLATFORM_DEFS})
target_link_libraries(micforge PRIVATE ${MF_QT_LIBS} ${MF_PLATFORM_LIBS} vst3host Threads::Threads ${CMAKE_DL_LIBS})

include(GNUInstallDirs)
install(TARGETS micforge RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(LINUX)
    install(FILES data/micforge.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES icons/micforge.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
    install(FILES data/io.github.stuartw_source.micforge.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/micforge)
endif()

# ---------------------------------------------------------------- tests
if(MICFORGE_BUILD_TESTS)
    enable_testing()
    # DSP + voice-separation tests: no Qt, no audio backend (also the first thing to run on Windows).
    add_executable(dsp_test tests/dsp_test.cpp src/optional/rnnoise_api.cpp)
    target_include_directories(dsp_test PRIVATE src)
    target_compile_definitions(dsp_test PRIVATE ${MF_PLATFORM_DEFS})
    target_link_libraries(dsp_test PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME dsp COMMAND dsp_test)

    add_executable(audiocore_test tests/audiocore_test.cpp src/audio/audiocore.cpp src/optional/rnnoise_api.cpp src/plugins/plugins.cpp)
    target_include_directories(audiocore_test PRIVATE src)
    target_compile_definitions(audiocore_test PRIVATE ${MF_PLATFORM_DEFS})
    target_link_libraries(audiocore_test PRIVATE Qt6::Core Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME audiocore COMMAND audiocore_test)

    # Windows backend decisions (when to reopen streams, which mic, loop warnings): no Windows needed.
    add_executable(streampolicy_test tests/streampolicy_test.cpp)
    target_include_directories(streampolicy_test PRIVATE src)
    add_test(NAME streampolicy COMMAND streampolicy_test)

    add_executable(privacy_test tests/privacy_test.cpp)
    target_include_directories(privacy_test PRIVATE src)
    target_link_libraries(privacy_test PRIVATE Qt6::Core)
    add_test(NAME privacy COMMAND privacy_test)

    add_executable(calibprofiles_test tests/calibprofiles_test.cpp src/calibprofiles.cpp)
    target_include_directories(calibprofiles_test PRIVATE src)
    target_link_libraries(calibprofiles_test PRIVATE Qt6::Core)
    add_test(NAME calibprofiles COMMAND calibprofiles_test)

    add_executable(updatecheck_test tests/updatecheck_test.cpp)
    target_include_directories(updatecheck_test PRIVATE src)
    target_link_libraries(updatecheck_test PRIVATE Qt6::Core)
    add_test(NAME updatecheck COMMAND updatecheck_test)

    add_executable(presetfile_test tests/presetfile_test.cpp src/presetfile.cpp)
    target_include_directories(presetfile_test PRIVATE src)
    target_link_libraries(presetfile_test PRIVATE Qt6::Core)
    add_test(NAME presetfile COMMAND presetfile_test)

    add_executable(undostack_test tests/undostack_test.cpp)
    target_include_directories(undostack_test PRIVATE src)
    target_link_libraries(undostack_test PRIVATE Qt6::Core)
    add_test(NAME undostack COMMAND undostack_test)

    if(LINUX) # the remaining tests use PipeWire, POSIX shared memory or XDG autostart
    # Controller (undo, presets, import/export) with private settings folders.
    get_target_property(_mf_sources micforge SOURCES)
    list(FILTER _mf_sources EXCLUDE REGEX "src/main\\.cpp$")
    add_executable(controller_test tests/controller_test.cpp ${_mf_sources})
    target_include_directories(controller_test PRIVATE src ${LILV_INCLUDE_DIRS})
    target_compile_definitions(controller_test PRIVATE MICFORGE_VERSION="${PROJECT_VERSION}" ${MF_PLATFORM_DEFS})
    target_link_libraries(controller_test PRIVATE ${MF_QT_LIBS} ${MF_PLATFORM_LIBS} vst3host Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME controller COMMAND controller_test)

    add_executable(bridge_test tests/bridge_test.cpp src/plugins/bridge.cpp)
    target_include_directories(bridge_test PRIVATE src)
    target_link_libraries(bridge_test PRIVATE rt)
    add_test(NAME bridge COMMAND bridge_test)

    add_executable(remoteplugin_test tests/remoteplugin_test.cpp src/plugins/remoteplugin.cpp src/plugins/bridge.cpp
        src/plugins/plugins.cpp src/plugins/vst3host.cpp src/plugins/lv2host.cpp src/optional/lilv_api.cpp)
    target_include_directories(remoteplugin_test PRIVATE src ${LILV_INCLUDE_DIRS})
    target_link_libraries(remoteplugin_test PRIVATE Qt6::Core Qt6::Gui vst3host Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME remoteplugin COMMAND remoteplugin_test)
    set_tests_properties(remoteplugin PROPERTIES ENVIRONMENT "MICFORGE_HOST_BINARY=$<TARGET_FILE:micforge>;QT_QPA_PLATFORM=offscreen")

    # Manual: opens a VST3 plugin window (needs lsp-plugins-vst3); not run by ctest.
    add_executable(plugin_editor_check tests/plugin_editor_check.cpp src/plugins/remoteplugin.cpp src/plugins/bridge.cpp
        src/plugins/plugins.cpp src/plugins/vst3host.cpp src/plugins/lv2host.cpp src/optional/lilv_api.cpp)
    target_include_directories(plugin_editor_check PRIVATE src ${LILV_INCLUDE_DIRS})
    target_link_libraries(plugin_editor_check PRIVATE Qt6::Core Qt6::Gui vst3host Threads::Threads ${CMAKE_DL_LIBS})

    add_executable(autostart_test tests/autostart_test.cpp src/platform/autostart_xdg.cpp)
    target_include_directories(autostart_test PRIVATE src)
    target_link_libraries(autostart_test PRIVATE Qt6::Core)
    add_test(NAME autostart COMMAND autostart_test)

    add_test(NAME startup COMMAND ${CMAKE_SOURCE_DIR}/tests/startup_test.sh $<TARGET_FILE:micforge>)
    add_test(NAME reconnect COMMAND ${CMAKE_SOURCE_DIR}/tests/reconnect_test.sh $<TARGET_FILE:micforge>)
    set_tests_properties(startup reconnect PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
    endif()
endif()
