cmake_minimum_required(VERSION 3.16)
project(fs C CXX)

include(FetchContent)
set(CMAKE_BUILD_TYPE Release)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if (USE_CPU_NATIVE AND FAT_RUNTIME)
    message(FATAL_ERROR "Fat runtime is not compatible with Native CPU detection")
endif()

set(USE_CPU_NATIVE ON CACHE BOOL "" FORCE)
set(FAT_RUNTIME OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    vectorscan
    GIT_REPOSITORY https://github.com/VectorCamp/vectorscan.git
    GIT_TAG        vectorscan/5.4.12
    GIT_SHALLOW    TRUE
    GIT_PROGRESS   TRUE
)
FetchContent_MakeAvailable(vectorscan)

find_package(Threads REQUIRED)

file(GLOB_RECURSE SRC_FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
file(GLOB_RECURSE HEADER_FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h")

add_executable(fs ${SRC_FILES} ${HEADER_FILES})

target_include_directories(fs PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${vectorscan_SOURCE_DIR}/src
    ${vectorscan_BINARY_DIR}
)

target_link_libraries(fs PRIVATE hs m Threads::Threads)
