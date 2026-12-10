# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(uet-native-preview LANGUAGES C)
find_package(VPP REQUIRED)
find_library(UET_SVM_LIBRARY NAMES svm HINTS "${VPP_DIR}/../.." REQUIRED)
include_directories(SYSTEM ${UET_REF_ROOT}/vpp-plugin ${UET_REF_ROOT}/vpp-plugin/client)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
add_library(uet_native_packet_client SHARED rtc_client.c)
set_target_properties(uet_native_packet_client PROPERTIES OUTPUT_NAME uet_vpp_client SOVERSION 1)
add_vpp_plugin(uet_native_context SOURCES native_context.c LINK_LIBRARIES dl)
target_include_directories(uet_native_context_plugin SYSTEM PRIVATE
  ${UET_REF_ROOT} ${UET_REF_ROOT}/nic_shim ${UET_REF_ROOT}/util
  ${UET_REF_ROOT}/libfabric_headers ${UET_REF_ROOT}/libfabric_headers/include)
target_compile_definitions(uet_native_context_plugin PRIVATE ENABLE_VERBS=0 UET_CONTEXT_RX_BORROW=1)
add_vpp_plugin(uet_native_ofi_channel SOURCES native_ofi_channel.c
  LINK_LIBRARIES ${UET_SVM_LIBRARY} uet_native_packet_client)
set_target_properties(uet_native_ofi_channel_plugin PROPERTIES BUILD_RPATH_USE_ORIGIN TRUE)
