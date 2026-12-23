cmake_minimum_required(VERSION 3.25)
project(FactorioXboxStream C)

add_executable(default main.c)
set_target_properties(default PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_include_directories(default PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../protocol")
target_compile_options(default PRIVATE -O2 -Wall -Wextra -Wno-unused-function -Wno-sign-compare)
target_link_libraries(default PRIVATE m)
xsdk_add_xex(default)
