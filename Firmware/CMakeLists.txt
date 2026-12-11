# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

# LVGL's #warning is not an error, for the whole project including the managed components
add_compile_options("-Wno-error=cpp")


include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ESP32-IDF-Mezz-Audio)
