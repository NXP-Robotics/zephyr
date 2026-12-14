# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
# The link test also serves the entropy test device, see the board overlay
if(EXTRA_CONF_FILE MATCHES "overlay-link-test.conf")
  list(APPEND DTS_EXTRA_CPPFLAGS -DRPROC_DEVICE_ENTROPY)
endif()
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(rproc_device)

target_include_directories(app PRIVATE ${LIBMETAL_INCLUDE_DIR} ${OPENAMP_INCLUDE_DIR} ${PLATFORM_DIR})
target_sources(app PRIVATE src/main.c)
