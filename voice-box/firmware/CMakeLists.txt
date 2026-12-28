# Muse Voice Terminal (headless) - built on esp32_base (ESP-IDF 5.3.6)
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(voice_terminal)

# LVGL 8 uses these hooks only in lv_mem.c. Keep DMA and FreeRTOS allocations
# on the IDF defaults, without modifying the managed LVGL sources.
idf_component_get_property(lvgl_dir lvgl__lvgl COMPONENT_DIR)
set_property(SOURCE "${lvgl_dir}/src/misc/lv_mem.c" DIRECTORY "${lvgl_dir}"
             APPEND PROPERTY COMPILE_OPTIONS
             "-include" "${CMAKE_CURRENT_SOURCE_DIR}/main/ui/lv_psram.h")
