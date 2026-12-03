# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.20)
project(daqiri_mgbe_driver LANGUAGES CXX)

find_package(Threads REQUIRED)
add_library(daqiri_mgbe_driver STATIC src/mgbe_pmd.cpp src/mgbe_tap.cpp src/mgbe_flow.cpp)
target_link_libraries(daqiri_mgbe_driver PUBLIC Threads::Threads)
target_compile_features(daqiri_mgbe_driver PUBLIC cxx_std_17)
target_include_directories(daqiri_mgbe_driver PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
set_target_properties(daqiri_mgbe_driver PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(daqiri_mgbe_driver PRIVATE -Wall -Wextra -Wpedantic)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(CTest)
  if(BUILD_TESTING)
    add_executable(mgbe_flow_test tests/flow_test.cpp)
    target_link_libraries(mgbe_flow_test PRIVATE daqiri_mgbe_driver)
    target_compile_options(mgbe_flow_test PRIVATE -UNDEBUG)
    add_test(NAME mgbe_flow COMMAND mgbe_flow_test)
    add_executable(mgbe_queue_test tests/queue_test.cpp)
    target_link_libraries(mgbe_queue_test PRIVATE daqiri_mgbe_driver)
    target_compile_options(mgbe_queue_test PRIVATE -UNDEBUG)
    add_test(NAME mgbe_queue COMMAND mgbe_queue_test)
    add_executable(mgbe_tap_test tests/tap_test.cpp)
    target_link_libraries(mgbe_tap_test PRIVATE daqiri_mgbe_driver)
    target_compile_options(mgbe_tap_test PRIVATE -UNDEBUG)
    add_test(NAME mgbe_tap COMMAND mgbe_tap_test)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME mgbe_module_recovery COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/module_recovery_test.py)
  endif()
  add_executable(mgbe_lifecycle_test tests/lifecycle_test.cpp)
  target_link_libraries(mgbe_lifecycle_test PRIVATE daqiri_mgbe_driver)
  target_compile_options(mgbe_lifecycle_test PRIVATE -UNDEBUG)
  add_executable(mgbe_pool_hardware_test tests/pool_hardware_test.cpp)
  target_link_libraries(mgbe_pool_hardware_test PRIVATE daqiri_mgbe_driver)
  # Real TAP/ARP/ICMP integration needs CAP_NET_ADMIN; never register in CTest.
  add_executable(mgbe_tap_stack_test tests/tap_stack_test.cpp)
  target_link_libraries(mgbe_tap_stack_test PRIVATE daqiri_mgbe_driver)
  target_compile_options(mgbe_tap_stack_test PRIVATE -UNDEBUG)
endif()
