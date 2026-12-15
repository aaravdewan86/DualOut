cmake_minimum_required(VERSION 3.15)
project(DualOut LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: one self-contained exe, no VC++ redistributable needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_executable(DualOut WIN32
    src/main.cpp
    src/audio.cpp
    src/config.cpp
    res/DualOut.rc)

target_include_directories(DualOut PRIVATE res)
target_compile_definitions(DualOut PRIVATE UNICODE _UNICODE NOMINMAX)
target_link_libraries(DualOut PRIVATE ole32 uuid user32 gdi32 comctl32 shell32 advapi32)

if(MSVC)
    target_compile_options(DualOut PRIVATE /W4 /O1 /GL /utf-8 /EHsc)
    # The manifest (ComCtl32 v6, DPI, OS compatibility) is embedded by res/DualOut.rc.
    target_link_options(DualOut PRIVATE /MANIFEST:NO /OPT:REF /OPT:ICF /LTCG)
endif()
