# ESP-IDF project CMakeLists.txt / ESP-IDF 工程根目录 CMakeLists.txt
# Minimum CMake version required by ESP-IDF v6.1 / ESP-IDF v6.1 所需的最低 CMake 版本
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Minimal build: only compile components required by main / 最小化编译：仅编译 main 依赖的组件
idf_build_set_property(MINIMAL_BUILD ON)
project(L050_i3c)
