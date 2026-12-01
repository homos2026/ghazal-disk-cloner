cmake_minimum_required(VERSION 3.20)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(GhazalDiskClonerPro VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(ghazal_core STATIC
    src/core/crc32.cpp
    src/core/bitmap_runs.cpp
    src/core/gzimg_format.cpp
    src/core/partition_planner.cpp
)
target_include_directories(ghazal_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(ghazal_core PRIVATE /W4 /utf-8 /O2)
    target_compile_definitions(ghazal_core PUBLIC _WIN32_WINNT=0x0601 UNICODE _UNICODE)
else()
    target_compile_options(ghazal_core PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE ghazal_core)
add_test(NAME ghazal_core_tests COMMAND test_core)

if(WIN32)
    include(FetchContent)
    set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZSTD_MULTITHREAD_SUPPORT ON CACHE BOOL "" FORCE)

    FetchContent_Declare(
        zstd
        URL https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz
        SOURCE_SUBDIR build/cmake
    )
    FetchContent_MakeAvailable(zstd)

    add_executable(GhazalAuto_Cloner WIN32
        src/main.cpp
        src/ui/main_window.cpp
        src/win32/win_common.cpp
        src/win32/crypto_cng.cpp
        src/win32/disk_enum.cpp
        src/win32/vss_snapshot.cpp
        src/win32/boot_fix.cpp
        src/win32/pipeline_engine.cpp
        src/win32/vhd_mount.cpp
        src/win32/rescue_usb.cpp
        src/win32/telegram_notify.cpp
        assets/app.rc
    )
    target_include_directories(GhazalAuto_Cloner PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${zstd_SOURCE_DIR}/lib
    )
    target_link_libraries(GhazalAuto_Cloner PRIVATE
        ghazal_core
        libzstd_static
        bcrypt
        gdiplus
        comctl32
        comdlg32
        shell32
        ole32
        oleaut32
        vssapi
        virtdisk
        winhttp
        delayimp
    )
    if(MSVC)
        target_compile_options(GhazalAuto_Cloner PRIVATE /W4 /utf-8)
        target_link_options(GhazalAuto_Cloner PRIVATE
            /MANIFEST:NO
            /DELAYLOAD:vssapi.dll
            /DELAYLOAD:virtdisk.dll
            /DELAYLOAD:winhttp.dll
        )
    endif()
endif()
