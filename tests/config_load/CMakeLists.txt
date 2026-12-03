# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_app_config_load)

set(APP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../app)

target_include_directories(app PRIVATE ${APP_SRC_DIR}/src)
target_sources(app PRIVATE
  ${APP_SRC_DIR}/src/app_config.c
  src/main.c
)
# Default scenario (run by tests/run_native.sh): the settings backend fails
# to initialise (corrupt NVS, #552 K-4). TEST_BACKEND_OK=1 checks a healthy boot.
if(TEST_BACKEND_OK)
  target_compile_definitions(app PRIVATE TEST_BACKEND_OK=1)
endif()
