cmake_minimum_required(VERSION 3.16)

# Reuse workspace LVGL 8.4.1 component cleanly without duplicating 15MB of source
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components/lvgl")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tactorb_fw)
