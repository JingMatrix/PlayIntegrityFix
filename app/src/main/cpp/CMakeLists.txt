cmake_minimum_required(VERSION 3.30.5)

project("playintegrityfix")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

link_libraries(log)

add_library(${CMAKE_PROJECT_NAME} SHARED main.cpp)

add_subdirectory(Dobby)

target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE dobby_static)

# Keep the NDK's static libc++ private: an injected module must not export
# STL symbols into the processes it lives in.
target_link_options(${CMAKE_PROJECT_NAME} PRIVATE
        "-Wl,--exclude-libs,ALL"
        "-Wl,--gc-sections")
