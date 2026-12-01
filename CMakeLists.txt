cmake_minimum_required(VERSION 3.16)

# ---------------------------------------------------------------------------
# 版本号：1.0.<git 提交数>.<测试构建号>
#   - 第三位跟 git 提交走（提交一次 +1）
#   - 第四位是测试构建号：每次跑 tools/release.ps1 自动 +1（存在 .build_no 里）
#   写进固件（esp_app_get_description()->version），网页 OTA 用它和服务器清单比较。
# ---------------------------------------------------------------------------
execute_process(COMMAND git rev-list --count HEAD
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE AMYAI_GIT_COUNT
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT AMYAI_GIT_COUNT)
    set(AMYAI_GIT_COUNT "0")
endif()

set(AMYAI_BUILD_NO "00")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.build_no")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/.build_no" AMYAI_BUILD_NO_RAW)
    string(STRIP "${AMYAI_BUILD_NO_RAW}" AMYAI_BUILD_NO_RAW)
    if(AMYAI_BUILD_NO_RAW MATCHES "^[0-9]+$")
        if(AMYAI_BUILD_NO_RAW LESS 10)
            set(AMYAI_BUILD_NO "0${AMYAI_BUILD_NO_RAW}")
        else()
            set(AMYAI_BUILD_NO "${AMYAI_BUILD_NO_RAW}")
        endif()
    endif()
endif()

set(PROJECT_VER "1.0.${AMYAI_GIT_COUNT}.${AMYAI_BUILD_NO}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(amyai)
