cmake_minimum_required(VERSION 3.20)
project(dvfull LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link MSVC runtime statically in Release so binaries run on any Windows 11 install without VC++ Redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(dvfull main.cpp)

if(MSVC)
    target_compile_options(dvfull PRIVATE /W4 /EHsc /utf-8)
    target_compile_definitions(dvfull PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

target_link_libraries(dvfull PRIVATE user32)

add_executable(dx12_dv_test dx12_dv_test.cpp)

if(MSVC)
    target_compile_options(dx12_dv_test PRIVATE /W4 /EHsc /utf-8)
    target_compile_definitions(dx12_dv_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

target_link_libraries(dx12_dv_test PRIVATE d3d12 dxgi d3dcompiler user32 winmm)

add_library(dv_hook SHARED dv_hook.cpp)

if(MSVC)
    target_compile_options(dv_hook PRIVATE /W4 /EHsc /utf-8)
    target_compile_definitions(dv_hook PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

target_link_libraries(dv_hook PRIVATE d3d11 d3d12 dxgi d3dcompiler user32)

add_executable(dv_run dv_run.cpp)

if(MSVC)
    target_compile_options(dv_run PRIVATE /W4 /EHsc /utf-8)
    target_compile_definitions(dv_run PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

target_link_libraries(dv_run PRIVATE user32)

add_executable(dv_tray WIN32 dv_tray.cpp)

if(MSVC)
    target_compile_options(dv_tray PRIVATE /W4 /EHsc /utf-8)
    target_compile_definitions(dv_tray PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

target_link_libraries(dv_tray PRIVATE user32 gdi32 shell32 advapi32 psapi)
