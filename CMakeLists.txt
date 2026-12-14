cmake_minimum_required(VERSION 3.25)
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")
project(px_s1ud_winusb_driver VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "This project targets Windows (WinUSB).")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Statically link MSVC runtime (/MT) so output DLL/EXE work cleanly on any Windows 10/11/Server 2022/2025
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    add_compile_options(/W4 /utf-8 /EHsc)
endif()

# 1. Core library (Siano RIO protocol + native WinUSB transport + tuner controller)
add_library(px_s1ud_core STATIC
    src/core/siano_protocol.h
    src/core/siano_protocol.cpp
    src/core/winusb_transport.h
    src/core/winusb_transport.cpp
    src/core/siano_tuner.h
    src/core/siano_tuner.cpp
)
target_include_directories(px_s1ud_core PUBLIC src/core)
target_link_libraries(px_s1ud_core PUBLIC winusb setupapi cfgmgr32 ole32)

# 2. BonDriver DLL (IBonDriver2 compliant for TVTest / EDCB / EpgTimer)
add_library(BonDriver_PX_S1UD_WinUSB SHARED
    src/bondriver/IBonDriver.h
    src/bondriver/IBonDriver2.h
    src/bondriver/BonDriver_PX_S1UD.h
    src/bondriver/BonDriver_PX_S1UD.cpp
    src/bondriver/BonDriver.def
)
target_link_libraries(BonDriver_PX_S1UD_WinUSB PRIVATE px_s1ud_core)
set_target_properties(BonDriver_PX_S1UD_WinUSB PROPERTIES
    PREFIX ""
    OUTPUT_NAME "BonDriver_PX_S1UD_WinUSB"
)

# 3. CLI tool (list / info / scan / TS output for Mirakurun / mirakc / verification)
add_executable(px_s1ud_cli
    src/cli/main.cpp
)
target_link_libraries(px_s1ud_cli PRIVATE px_s1ud_core)

# 4. Unit tests (protocol framing, statistics parser, frequency math, TS ring buffer)
enable_testing()
add_executable(px_s1ud_tests
    src/tests/test_protocol.cpp
)
target_link_libraries(px_s1ud_tests PRIVATE px_s1ud_core)
add_test(NAME protocol_and_ring_tests COMMAND px_s1ud_tests)
