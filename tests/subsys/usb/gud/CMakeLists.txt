# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(test_usb_gud)

set(GUD_SAMPLE_DIR ${ZEPHYR_BASE}/samples/subsys/usb/gud/src)

include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
target_include_directories(app PRIVATE
  ${GUD_SAMPLE_DIR}
  ${ZEPHYR_BASE}/subsys/usb/host
)
target_sources(app PRIVATE
  src/main.c
  ${GUD_SAMPLE_DIR}/gud.c
)
