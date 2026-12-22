# The smallest node there is, for every chip: firmware/tools/build_matrix.py builds it with a generated profile per chip. A board pack starts from a copy of this folder.
cmake_minimum_required(VERSION 3.16)
set(EW_APP_DIR "${CMAKE_CURRENT_LIST_DIR}/app")                            # only for a profile with `[firmware] apps = "one"`: the app that runs on the device itself
include("${CMAKE_CURRENT_LIST_DIR}/../kit.cmake")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")   # a generated file: not in the source tree
project(edgeweave_${EW_BOARD_KEY})
