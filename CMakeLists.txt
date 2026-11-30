cmake_minimum_required(VERSION 3.25)

project(SimpleStreamer VERSION 0.5.5 LANGUAGES CXX C)

if(NOT MSVC)
    message(FATAL_ERROR "本项目仅支持 MSVC（Windows 10 1809+ / 11 x64）")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 静态 CRT：发布包不得依赖 vcruntime140.dll / msvcp140.dll / ucrtbase.dll
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ---- C++/WinRT 投影头（Windows SDK 内置预生成版本，不做代码生成）----
if(DEFINED ENV{WindowsSdkDir})
    file(TO_CMAKE_PATH "$ENV{WindowsSdkDir}" _sdkroot)
    if(DEFINED ENV{WindowsSDKVersion})
        string(REGEX REPLACE "\\\\$" "" _sdkver "$ENV{WindowsSDKVersion}")
        set(_cwrt "${_sdkroot}/Include/${_sdkver}/cppwinrt")
    endif()
    if(NOT EXISTS "${_cwrt}/winrt/base.h")
        file(GLOB _cwrt_candidates "${_sdkroot}/Include/*/cppwinrt")
        if(_cwrt_candidates)
            list(SORT _cwrt_candidates)
            list(REVERSE _cwrt_candidates)
            list(GET _cwrt_candidates 0 _cwrt)
        endif()
    endif()
    if(EXISTS "${_cwrt}/winrt/base.h")
        message(STATUS "C++/WinRT headers: ${_cwrt}")
    else()
        set(_cwrt "")
        message(WARNING "未找到 C++/WinRT 投影头，桌面采集将无法编译")
    endif()
else()
    set(_cwrt "")
    message(WARNING "WindowsSdkDir 未设置：请在 vcvars 环境下运行 cmake")
endif()

add_executable(SimpleStreamer WIN32
    resources/app.rc
    src/main.cpp
    src/app/selftest.cpp
    src/app/smoke.cpp
    src/app/gui.cpp
    src/infra/audio_convert.cpp
    src/infra/common.cpp
    src/infra/error.cpp
    src/infra/log.cpp
    src/infra/config.cpp
    src/infra/url.cpp
    src/infra/gpu_lock.cpp
    src/capture/desktop_wgc.cpp
    src/capture/camera_mf.cpp
    src/capture/audio_wasapi.cpp
    src/capture/audio_mix.cpp
    src/capture/audio_silence.cpp
    src/capture/audio_mic_slot.cpp
    src/media/compositor_d3d11.cpp
    src/media/gpu_fence.cpp
    src/media/cfr_pacer.cpp
    src/mux/amf0.cpp
    src/mux/flv_muxer.cpp
    src/codec/h264_enc_mf.cpp
    src/codec/aac_enc_mf.cpp
    src/rtmp/rtmp_client.cpp
)

target_include_directories(SimpleStreamer PRIVATE include)
if(_cwrt)
    target_include_directories(SimpleStreamer PRIVATE "${_cwrt}")
endif()

target_compile_definitions(SimpleStreamer PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    _CRT_SECURE_NO_WARNINGS
    _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS=1
    SS_VERSION_STRING="${PROJECT_VERSION}"
)

target_compile_options(SimpleStreamer PRIVATE
    /W4
    /permissive-
    /utf-8
    /EHsc
    /Gy
    /Gw
)

target_link_options(SimpleStreamer PRIVATE
    /OPT:REF
    /OPT:ICF
    # 合并自定义清单（comctl32 v6 + PerMonitorV2），与链器自动生成的那份合并而非重复嵌入
    "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
)

target_link_libraries(SimpleStreamer PRIVATE
    d3d11
    dxgi
    dwmapi
    gdiplus
    mfplat
    mfreadwrite
    mfuuid
    mf
    WindowsApp
    ole32
    oleaut32
    shell32
    advapi32
    propsys
    winmm
    avrt
    ws2_32
    comctl32
)

# 便于 `ctest` 直接跑 L0
enable_testing()
add_test(NAME L0_selftest COMMAND SimpleStreamer --selftest)
