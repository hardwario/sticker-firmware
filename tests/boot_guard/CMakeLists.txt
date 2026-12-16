# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

set(APP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../app)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_app_boot_guard)

target_include_directories(app PRIVATE ${APP_SRC_DIR}/src)

target_sources(app PRIVATE
  ${APP_SRC_DIR}/src/app_boot_guard.c
  src/main.c
)
