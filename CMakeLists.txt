cmake_minimum_required(VERSION 3.20)
project(TotalThumbs CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the DLL has no runtime dependencies (no VC++ redistributable needed).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options(/EHa /W3 /utf-8 /permissive- /Zc:threadSafeInit /MP)
add_compile_definitions(UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00 WINVER=0x0A00)

set(CORE_SOURCES
    src/thumbnailer.cpp
    src/render.cpp
    src/inflate.cpp
    src/load_stl.cpp
    src/load_obj.cpp
    src/load_fbx.cpp
    src/load_step.cpp
    src/step_file.cpp
    src/zip.cpp
    src/json.cpp
    src/image.cpp
    src/load_3mf.cpp
    src/load_gltf.cpp
    src/load_usd.cpp
)

add_library(ttcore STATIC ${CORE_SOURCES})
target_include_directories(ttcore PUBLIC src)
target_link_libraries(ttcore PUBLIC windowscodecs ole32)

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(DLL_NAME TotalThumbs64)
else()
    set(DLL_NAME TotalThumbs32)
endif()

add_library(TotalThumbs SHARED src/dllmain.cpp src/TotalThumbs.def)
set_target_properties(TotalThumbs PROPERTIES OUTPUT_NAME ${DLL_NAME})
target_link_libraries(TotalThumbs PRIVATE ttcore shlwapi ole32 uuid shell32)

add_executable(thumbtest tools/thumbtest.cpp)
target_link_libraries(thumbtest PRIVATE ttcore ole32 windowscodecs shlwapi gdi32 shell32)

# Out-of-process renderer used by the (non-isolated) .gltf provider
add_executable(TotalThumbsRender tools/render_helper.cpp)
target_link_libraries(TotalThumbsRender PRIVATE ttcore ole32 windowscodecs)
