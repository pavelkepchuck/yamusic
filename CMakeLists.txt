cmake_minimum_required(VERSION 3.24)
project(ninov_music LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "ninov.music builds only on Windows.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "Build with Win32 / x86 architecture (not x64).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(ninov_music_asi SHARED src/plugin.cpp)
target_compile_definitions(ninov_music_asi PRIVATE NINOV_ASI UNICODE _UNICODE)
target_link_libraries(ninov_music_asi PRIVATE windowsapp dwmapi ole32 winmm)
set_target_properties(ninov_music_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "ninov_music"
    ARCHIVE_OUTPUT_NAME "ninov_music_asi"
    SUFFIX ".asi"
)

add_library(ninov_music_dll SHARED src/plugin.cpp src/ninov_music.def)
target_compile_definitions(ninov_music_dll PRIVATE NINOV_LAUNCHER_DLL UNICODE _UNICODE)
target_link_libraries(ninov_music_dll PRIVATE windowsapp dwmapi ole32 winmm)
set_target_properties(ninov_music_dll PROPERTIES
    PREFIX ""
    OUTPUT_NAME "ninov_music"
    SUFFIX ".dll"
)
