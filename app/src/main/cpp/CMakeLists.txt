cmake_minimum_required(VERSION 3.22.1)
project("wuapacker")

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(zstd/build/cmake)

add_library(wuapacker SHARED
    native-lib.cpp
    ZArchive/src/zarchivewriter.cpp
    ZArchive/src/sha_256.c
)

target_include_directories(wuapacker PRIVATE
    ZArchive/include
    zstd/lib
)

target_link_libraries(wuapacker
    libzstd_static
    log
)
