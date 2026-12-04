# Copyright (c) 2026 HARDWARIO a.s.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# Golden regression test for the SetParam / GetParam config path (issue #262).
# Same build as tests/cmd (real app_cmd.c + app_config_ingest.c against the cmd
# stubs); the case table is generated from app_config.yml at build time.
set(APP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../app)
set(KCONFIG_ROOT ${APP_SRC_DIR}/Kconfig)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_config_golden)

set(APP_DIR ${APP_SRC_DIR})

list(APPEND CMAKE_MODULE_PATH $ENV{ZEPHYR_BASE}/modules/nanopb)
include(nanopb)
set(NANOPB_GENERATE_CPP_STANDALONE OFF)
nanopb_generate_cpp(proto_srcs proto_hdrs RELPATH ${APP_DIR}
  ${APP_DIR}/src/app_config.proto)

# Cases from the yml (no hand-written field list).
set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/gen_cases.py)
set(CASES ${CMAKE_CURRENT_BINARY_DIR}/golden_cases.inc)
add_custom_command(
  OUTPUT ${CASES}
  COMMAND ${PYTHON_EXECUTABLE} ${GEN} ${APP_DIR}/src/app_config.yml
          ${APP_DIR}/src/app_config.proto ${CASES}
  DEPENDS ${GEN} ${APP_DIR}/src/app_config.yml ${APP_DIR}/src/app_config.proto
)
add_custom_target(golden_cases DEPENDS ${CASES})
add_dependencies(app golden_cases)

# -DGOLDEN_DUMP=ON prints every result line instead of comparing (regenerate.sh).
option(GOLDEN_DUMP "Print golden lines instead of comparing" OFF)
if(GOLDEN_DUMP)
  target_compile_definitions(app PRIVATE GOLDEN_DUMP=1)
endif()

target_include_directories(app PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${APP_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR})

target_sources(app PRIVATE
  ${proto_srcs}
  ${APP_DIR}/src/app_cmd.c
  ${APP_DIR}/src/app_config_ingest.c
  src/main.c
  ../cmd/src/stubs.c
)
