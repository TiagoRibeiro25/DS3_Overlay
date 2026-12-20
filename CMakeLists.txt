cmake_minimum_required(VERSION 3.20)

project(DS3ConnectionInfo VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR
        "DS3ConnectionInfo is a Windows mod. Build it on Windows or with a MinGW-w64 cross toolchain.")
endif()

add_library(dinput8 SHARED
    src/dllmain.cpp
    src/hooks.cpp
    src/log.cpp
    src/overlay.cpp
    src/steam_session.cpp
)

target_compile_features(dinput8 PRIVATE cxx_std_17)
target_compile_definitions(dinput8 PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

set_target_properties(dinput8 PROPERTIES
    OUTPUT_NAME "dinput8"
    PREFIX ""
    SUFFIX ".dll"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)

if(MSVC)
    target_compile_options(dinput8 PRIVATE /W4 /EHsc /permissive- /utf-8)
else()
    target_compile_options(dinput8 PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(dinput8 PRIVATE -Wno-dll-attribute-on-redeclaration)
    endif()
    target_link_options(dinput8 PRIVATE -static)
endif()

target_link_libraries(dinput8 PRIVATE
    d3d11
    d2d1
    dwrite
    dxgi
    dxguid
    iphlpapi
)
