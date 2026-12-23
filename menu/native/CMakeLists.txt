cmake_minimum_required(VERSION 3.18)
project(modmenu CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(modmenu SHARED modmenu.cpp)
target_compile_options(modmenu PRIVATE -Os -fvisibility=hidden -ffunction-sections -fdata-sections)
target_link_libraries(modmenu log dl android)
target_link_options(modmenu PRIVATE -Wl,--gc-sections -Wl,--exclude-libs,ALL)
