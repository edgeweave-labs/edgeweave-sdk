# The example's app on an emulated chip (QEMU): a node with one app and no PSRAM, on the emulator's network card, with what Wi-Fi would take from the heap held back. firmware/tools/emulate_app.py builds, runs and judges it.
cmake_minimum_required(VERSION 3.16)
set(EW_APP_DIR "${CMAKE_CURRENT_LIST_DIR}/../example/app")
include("${CMAKE_CURRENT_LIST_DIR}/../kit.cmake")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
project(edgeweave_emulator)
