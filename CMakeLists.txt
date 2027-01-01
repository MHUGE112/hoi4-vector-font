cmake_minimum_required(VERSION 3.24)
project(hoi4_vector_font LANGUAGES C CXX ASM_MASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT (/MT) so the deployed DLL has zero external VCRUNTIME dependencies.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)

FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.4
    GIT_SHALLOW    TRUE
)

FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.9b
    GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(minhook imgui)

# Static ImGui library with Win32 + DX11 backends
add_library(imgui_lib STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui_lib PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(imgui_lib PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
if(MSVC)
    target_compile_options(imgui_lib PRIVATE /utf-8 /EHsc /O2)
endif()

add_library(xinput1_3 SHARED
    src/dllmain.cpp
    src/proxy/xinput_proxy.cpp
    src/proxy/xinput_proxy.asm
    src/core/paths.cpp
    src/core/log.cpp
    src/core/config.cpp
    src/core/rtti_scanner.cpp
    src/fonts/dwrite_enum.cpp
    src/fonts/dwrite_rasterizer.cpp
    src/fonts/dx11_atlas.cpp
    src/fonts/font_engine.cpp
    src/hooks/dx11_imgui.cpp
    src/hooks/ui_upscaler.cpp
)

set_target_properties(xinput1_3 PROPERTIES
    OUTPUT_NAME "xinput1_3"
    PREFIX ""
    SUFFIX ".dll"
)

target_include_directories(xinput1_3 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(xinput1_3 PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(xinput1_3 PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /W4 /EHsc /permissive->
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O2>
    )
    target_link_options(xinput1_3 PRIVATE
        "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/xinput_proxy.def"
    )
endif()

target_link_libraries(xinput1_3 PRIVATE
    minhook
    imgui_lib
    d3d11
    d3dcompiler
    dxgi
    dwrite
    user32
    gdi32
    shell32
    ole32
)
