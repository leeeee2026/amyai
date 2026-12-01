cmake_minimum_required(VERSION 3.16)

# ---------------------------------------------------------------------------
# 版本号：1.0.<git 提交数>
#   编译时自动生成，写进固件（esp_app_get_description()->version），
#   网页 OTA 用它和服务器清单里的 version 比较。
# ---------------------------------------------------------------------------
execute_process(COMMAND git rev-list --count HEAD
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE AMYAI_GIT_COUNT
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT AMYAI_GIT_COUNT)
    set(AMYAI_GIT_COUNT "0")
endif()
set(PROJECT_VER "1.0.${AMYAI_GIT_COUNT}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(amyai)
