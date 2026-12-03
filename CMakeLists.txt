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

if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
  set(CMAKE_CUDA_ARCHITECTURES 80 90)
  set(DAQIRI_USING_DEFAULT_CUDA_ARCHITECTURES ON)
endif()

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" DAQIRI_PROJECT_VERSION)
string(STRIP "${DAQIRI_PROJECT_VERSION}" DAQIRI_PROJECT_VERSION)
if(NOT DAQIRI_PROJECT_VERSION MATCHES "^([0-9][0-9][0-9][0-9])\\.([1-9]|1[0-2])\\.(0|[1-9][0-9]*)$")
  message(FATAL_ERROR "VERSION must use CalVer format YYYY.MM.PATCH, for example 2026.7.0")
endif()

project(daqiri VERSION ${DAQIRI_PROJECT_VERSION} LANGUAGES C CXX CUDA)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CTest)
find_package(CUDAToolkit REQUIRED)

set(DAQIRI_ABI_VERSION "3" CACHE STRING "DAQIRI shared library ABI version")
if(NOT DAQIRI_ABI_VERSION MATCHES "^(0|[1-9][0-9]*)$")
  message(FATAL_ERROR "DAQIRI_ABI_VERSION must be a non-negative integer")
endif()

set(DAQIRI_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/daqiri_version.h.in
  ${DAQIRI_GENERATED_INCLUDE_DIR}/daqiri/version.h
  @ONLY
)

if(DAQIRI_USING_DEFAULT_CUDA_ARCHITECTURES AND
   CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 13.0)
  list(APPEND CMAKE_CUDA_ARCHITECTURES 121)
endif()

option(DAQIRI_IBVERBS_DLOPEN "Load verbs/mlx5/RDMA CM glue at runtime instead of linking engines to RDMA libraries" OFF)
option(DAQIRI_BUILD_PYTHON "Build Python bindings" OFF)
option(DAQIRI_BUILD_EXAMPLES "Build standalone examples" ON)
option(DAQIRI_BUILD_APPLICATIONS "Build example applications (requires TensorRT)" OFF)
option(DAQIRI_ENABLE_OTEL_METRICS "Enable OpenTelemetry metrics instrumentation" OFF)
set(DAQIRI_ENGINE "dpdk ibverbs" CACHE STRING "Optional engine implementations to build: dpdk, ibverbs, mgbe (Linux sockets are always built in)")

add_subdirectory(src)
add_subdirectory(tools)

if(TARGET daqiri_mgbe)
  install(DIRECTORY examples/mgbe/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/daqiri/examples/mgbe
    COMPONENT daqiri-cpp FILES_MATCHING PATTERN "*.yaml")
  install(DIRECTORY drivers/mgbe/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/daqiri/drivers/mgbe
    COMPONENT daqiri-cpp
    PATTERN "__pycache__" EXCLUDE)
endif()

if(BUILD_TESTING)
  add_subdirectory(tests/cpp)
endif()

if(TARGET yaml-cpp)
  install(
    TARGETS yaml-cpp
    EXPORT daqiriTargets
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
  )
endif()

if(DAQIRI_BUILD_PYTHON)
  add_subdirectory(python)
endif()

if(DAQIRI_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(DAQIRI_BUILD_APPLICATIONS)
  add_subdirectory(applications)
endif()

set(DAQIRI_CONFIG_GENERATOR_DATA_SUBDIR "daqiri/config-generator")
if(IS_ABSOLUTE "${CMAKE_INSTALL_DATADIR}")
  set(DAQIRI_CONFIG_GENERATOR_MODULE_HINT
      "${CMAKE_INSTALL_DATADIR}/${DAQIRI_CONFIG_GENERATOR_DATA_SUBDIR}")
elseif(IS_ABSOLUTE "${CMAKE_INSTALL_BINDIR}")
  set(DAQIRI_CONFIG_GENERATOR_MODULE_HINT
      "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/${DAQIRI_CONFIG_GENERATOR_DATA_SUBDIR}")
else()
  file(RELATIVE_PATH DAQIRI_CONFIG_GENERATOR_MODULE_HINT
       "/${CMAKE_INSTALL_BINDIR}"
       "/${CMAKE_INSTALL_DATADIR}/${DAQIRI_CONFIG_GENERATOR_DATA_SUBDIR}")
endif()
configure_file(scripts/gen_daqiri_config.py
               ${CMAKE_CURRENT_BINARY_DIR}/gen_daqiri_config.py
               @ONLY)
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/gen_daqiri_config.py
        DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY scripts/daqiri_config
        DESTINATION ${CMAKE_INSTALL_DATADIR}/${DAQIRI_CONFIG_GENERATOR_DATA_SUBDIR}
        PATTERN "__pycache__" EXCLUDE)

if(DAQIRI_BUILD_EXAMPLES)
  configure_file(scripts/daqiri_perftest.py ${CMAKE_CURRENT_BINARY_DIR}/daqiri_perftest @ONLY)
  configure_file(python/tune_system.py ${CMAKE_CURRENT_BINARY_DIR}/tune_system.py COPYONLY)
  install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/daqiri_perftest DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(DAQIRI_BUILD_EXAMPLES OR DAQIRI_BUILD_PYTHON)
  install(PROGRAMS python/tune_system.py DESTINATION ${CMAKE_INSTALL_BINDIR}
          COMPONENT daqiri-utils)
endif()

install(
  EXPORT daqiriTargets
  NAMESPACE daqiri::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/daqiri
)

configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/daqiriConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/daqiriConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/daqiri
)

write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/daqiriConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY AnyNewerVersion
)

if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  set(DAQIRI_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
  set(DAQIRI_PKGCONFIG_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
  set(DAQIRI_PC_PREFIX_FROM_PCFILEDIR "..")
  string(REPLACE "/" ";" DAQIRI_PC_LIBDIR_COMPONENTS "${CMAKE_INSTALL_LIBDIR}")
  foreach(component IN LISTS DAQIRI_PC_LIBDIR_COMPONENTS)
    if(NOT component STREQUAL "")
      string(APPEND DAQIRI_PC_PREFIX_FROM_PCFILEDIR "/..")
    endif()
  endforeach()
  set(DAQIRI_PC_PREFIX "\${pcfiledir}/${DAQIRI_PC_PREFIX_FROM_PCFILEDIR}")
  set(DAQIRI_PKGCONFIG_LIBDIR "\${pcfiledir}/..")
endif()

if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
  set(DAQIRI_PKGCONFIG_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
  set(DAQIRI_PKGCONFIG_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()

set(DAQIRI_PC_REQUIRES "")
set(DAQIRI_PC_REQUIRES_PRIVATE "")
set(DAQIRI_PC_LIBS "-lyaml-cpp")
if(DAQIRI_ENABLE_OTEL_METRICS)
  string(APPEND DAQIRI_PC_LIBS " -lopentelemetry_api")
endif()
# The ibverbs engine (and the socket RoCE path it backs) needs libibverbs /
# librdmacm. Plain Linux UDP/TCP sockets need nothing extra.
separate_arguments(DAQIRI_PC_ENGINE_LIST UNIX_COMMAND "${DAQIRI_ENGINE}")
list(FIND DAQIRI_PC_ENGINE_LIST "ibverbs" DAQIRI_PC_HAS_IBVERBS_IDX)
list(FIND DAQIRI_PC_ENGINE_LIST "dpdk" DAQIRI_PC_HAS_DPDK_IDX)
if(NOT DAQIRI_PC_HAS_DPDK_IDX EQUAL -1)
  string(APPEND DAQIRI_PC_REQUIRES_PRIVATE " libdpdk")
endif()
if(NOT DAQIRI_PC_HAS_IBVERBS_IDX EQUAL -1 AND NOT DAQIRI_IBVERBS_DLOPEN)
  string(APPEND DAQIRI_PC_REQUIRES_PRIVATE " libibverbs libmlx5 librdmacm")
endif()

set(DAQIRI_PC_REQUIRES_LINE "")
if(DAQIRI_PC_REQUIRES)
  set(DAQIRI_PC_REQUIRES_LINE "Requires: ${DAQIRI_PC_REQUIRES}")
endif()

set(DAQIRI_PC_REQUIRES_PRIVATE_LINE "")
if(DAQIRI_PC_REQUIRES_PRIVATE)
  set(DAQIRI_PC_REQUIRES_PRIVATE_LINE "Requires.private: ${DAQIRI_PC_REQUIRES_PRIVATE}")
endif()

set(DAQIRI_PC_EXTRA_CFLAGS "")
foreach(include_dir IN LISTS CUDAToolkit_INCLUDE_DIRS)
  if(include_dir)
    string(APPEND DAQIRI_PC_EXTRA_CFLAGS " -I${include_dir}")
  endif()
endforeach()

# Match the CMake target's engine feature flags for consumers of inline public
# engine/configuration helpers through pkg-config as well.
get_target_property(DAQIRI_PC_PUBLIC_DEFINITIONS daqiri_common INTERFACE_COMPILE_DEFINITIONS)
foreach(definition IN LISTS DAQIRI_PC_PUBLIC_DEFINITIONS)
  if(definition MATCHES "^DAQIRI_ENGINE_[A-Z_]+=1$")
    string(APPEND DAQIRI_PC_EXTRA_CFLAGS " -D${definition}")
  endif()
endforeach()

set(DAQIRI_PC_LIBS_PRIVATE "-lcudart -lcuda")
if(CUDAToolkit_LIBRARY_DIR)
  string(PREPEND DAQIRI_PC_LIBS_PRIVATE "-L${CUDAToolkit_LIBRARY_DIR} ")
endif()
if(NOT DAQIRI_PC_HAS_IBVERBS_IDX EQUAL -1 AND DAQIRI_IBVERBS_DLOPEN)
  foreach(dl_library IN LISTS CMAKE_DL_LIBS)
    string(APPEND DAQIRI_PC_LIBS_PRIVATE " -l${dl_library}")
  endforeach()
endif()
if(NOT BUILD_SHARED_LIBS)
  # Engine archives reference helpers in libdaqiri; rescan the group for consumers.
  string(APPEND DAQIRI_PC_LIBS_PRIVATE " -Wl,--start-group -ldaqiri")
  foreach(engine IN LISTS DAQIRI_PC_ENGINE_LIST)
    if(engine STREQUAL "ibverbs")
      string(APPEND DAQIRI_PC_LIBS_PRIVATE " -ldaqiri_ibverbs -ldaqiri_rdma")
    elseif(engine STREQUAL "dpdk")
      string(APPEND DAQIRI_PC_LIBS_PRIVATE " -ldaqiri_dpdk")
    elseif(engine STREQUAL "mgbe")
      string(APPEND DAQIRI_PC_LIBS_PRIVATE " -ldaqiri_mgbe")
    endif()
  endforeach()
  string(APPEND DAQIRI_PC_LIBS_PRIVATE " -ldaqiri_socket -Wl,--end-group")
  if(DAQIRI_HAVE_NUMA)
    string(APPEND DAQIRI_PC_LIBS_PRIVATE " -lnuma")
  endif()
endif()
if(DAQIRI_ENABLE_S3)
  string(APPEND DAQIRI_PC_LIBS_PRIVATE " -laws-cpp-sdk-s3 -laws-cpp-sdk-core")
endif()

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/daqiri.pc.in
  ${CMAKE_CURRENT_BINARY_DIR}/daqiri.pc
  @ONLY
)

install(
  FILES
    ${CMAKE_CURRENT_BINARY_DIR}/daqiriConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/daqiriConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/daqiri
)

install(
  FILES
    ${CMAKE_CURRENT_BINARY_DIR}/daqiri.pc
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
  COMPONENT daqiri-cpp
)

install(
  FILES ${DAQIRI_GENERATED_INCLUDE_DIR}/daqiri/version.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/daqiri
  COMPONENT daqiri-cpp
)
