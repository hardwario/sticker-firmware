# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# The LoRaWAN backend (app_radio_lrw.c) against a fake Zephyr LoRaWAN API and
# fake LoRaMac MIB (src/stubs.c). CONFIG_LORAWAN stays unset: only the
# loramac-node headers are used, none of its sources. The test-local DT binding
# gives DEVICE_DT_GET(DT_ALIAS(lora0)) a no-op device.
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# NOTE: not APP_DIR -- find_package(Zephyr) overwrites it.
set(APP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../app)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_app_radio_lrw)

set(LORAMAC_DIR ${ZEPHYR_LORAMAC_NODE_MODULE_DIR}/src)

target_include_directories(app PRIVATE
  ${APP_SRC_DIR}/src
  ${LORAMAC_DIR}/mac
  ${LORAMAC_DIR}/mac/region
  ${LORAMAC_DIR}/system
  ${LORAMAC_DIR}/boards
  ${LORAMAC_DIR}/peripherals/soft-se
)
target_sources(app PRIVATE
  ${APP_SRC_DIR}/src/app_radio_lrw.c
  src/main.c
  src/stubs.c
)

# resolve_region() checks the compiled-in regions with IS_ENABLED(); without
# CONFIG_LORAWAN no region symbol exists, so claim EU868 and US915 here (the
# -D options are processed before autoconf.h's -imacros).
set_source_files_properties(${APP_SRC_DIR}/src/app_radio_lrw.c PROPERTIES
  COMPILE_DEFINITIONS "CONFIG_LORAMAC_REGION_EU868=1;CONFIG_LORAMAC_REGION_US915=1")
