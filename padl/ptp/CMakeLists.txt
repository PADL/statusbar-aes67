# Copyright 2026 PADL Software Pty Ltd
# SPDX-License-Identifier: MIT

statusbar_add_module(
  NAME
  ptp
  SOURCES
  ptp_best_master.cpp
  ptp_clock.cpp
  ptp_estimator.cpp
  ptp_message.cpp
  DEPS
  statusbar::buffer
  statusbar::ieee
  statusbar::seeded_random
  statusbar::tsn
  TESTS
  ptp_best_master_test.cpp
  ptp_clock_test.cpp
  ptp_earliest_test.cpp
  ptp_message_test.cpp
  ptp_time_map_test.cpp)

# Fuzz harness (built only when -DENABLE_FUZZING=ON).
add_aes67_fuzzer(${CMAKE_CURRENT_LIST_DIR}/ptp_clock_fuzzer.cpp)
