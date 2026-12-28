cmake_minimum_required(VERSION 3.20)
set(EXTRA_COMPONENT_DIRS
    "../../components/live_esp32")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(live_waveshare_lcd4b)
