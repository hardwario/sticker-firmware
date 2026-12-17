# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_app_data_store)

set(APP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../app)
set(LORAMAC_DIR ${ZEPHYR_LORAMAC_NODE_MODULE_DIR}/src)

# #596: the runtime data store (app_data.c) on the native_sim flash simulator
# with the STM32WL geometry, next to a real settings NVS, plus its two users:
# the pulse counters and the LoRaMac NVM backend (LoRaMac itself is stubbed:
# the test owns the NVM context struct).
target_include_directories(app PRIVATE
  ${APP_DIR}/src
  ${LORAMAC_DIR}/mac
  ${LORAMAC_DIR}/mac/region
  ${LORAMAC_DIR}/system
  ${LORAMAC_DIR}/boards
)
target_compile_definitions(app PRIVATE SOFT_SE REGION_EU868 REGION_US915)
target_sources(app PRIVATE
  ${APP_DIR}/src/app_data.c
  ${APP_DIR}/src/app_counters.c
  ${APP_DIR}/src/app_lrw_nvm.c
  src/main.c
  src/stubs.c
)
