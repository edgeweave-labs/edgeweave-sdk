# The ESP-IDF project of a board, from its profile (docs/design/board-support.md). A board's CMakeLists.txt is:
#
#     cmake_minimum_required(VERSION 3.16)
#     set(EW_BOARD_PROFILE "${CMAKE_CURRENT_LIST_DIR}/../board.toml")
#     set(EW_KIT_COMPONENTS my_panel)                                        # the board's own components (drivers), in components/
#     include("${CMAKE_CURRENT_LIST_DIR}/../deps/edgeweave-sdk/firmware/idf/kit/kit.cmake")
#     include($ENV{IDF_PATH}/tools/cmake/project.cmake)
#     idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
#     project(edgeweave_${EW_BOARD_KEY})
#
# It generates what follows from the profile (gen_board.py --build), picks the chip, puts the generated sdkconfig before the project's own sdkconfig.defaults, and lists the components this board needs:
# the radio, the picture store and the Bluetooth carriage are only compiled for a board that has them.
# From outside (bin/weave device build gives all three): EW_GEN_DIR, the folder for generated files (its last part is "gen"); EW_CONFIG_DIR, the folder of edgeweave_config.h (Wi-Fi, Hub address, name and key of
# the node: never in a repository); EW_BOARD_KEY, the <key> of board_<key>.h (default: the name of the profile's folder of generated files, see below).
if(NOT EW_BOARD_PROFILE)
    message(FATAL_ERROR "set EW_BOARD_PROFILE to the board's board.toml before including kit.cmake")
endif()
if(NOT EW_CONFIG_DIR)
    message(FATAL_ERROR "EW_CONFIG_DIR is not set: the folder with edgeweave_config.h (bin/weave device build writes it; firmware/tools/build_matrix.py shows a placeholder one)")
endif()
get_filename_component(EW_SDK "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
get_filename_component(EW_BOARD_PROFILE "${EW_BOARD_PROFILE}" ABSOLUTE)
if(NOT EW_GEN_DIR)
    set(EW_GEN_DIR "${CMAKE_BINARY_DIR}/ew/gen")
endif()
if(NOT EW_GEN_DIR MATCHES "/gen/?$")
    message(FATAL_ERROR "EW_GEN_DIR has to end in /gen (contract/gen.py writes to <build>/gen): ${EW_GEN_DIR}")
endif()
get_filename_component(EW_GEN_PARENT "${EW_GEN_DIR}" DIRECTORY)
if(DEFINED ENV{IDF_PYTHON_ENV_PATH})
    set(EW_PYTHON "$ENV{IDF_PYTHON_ENV_PATH}/bin/python")
else()
    set(EW_PYTHON python3)
endif()

function(ew_kit_run)
    execute_process(COMMAND ${CMAKE_COMMAND} -E env "EDGEWEAVE_BUILD=${EW_GEN_PARENT}" PYTHONDONTWRITEBYTECODE=1 ${EW_PYTHON} ${ARGN} RESULT_VARIABLE rc ERROR_VARIABLE err OUTPUT_QUIET)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${err}")
    endif()
endfunction()

if(NOT EW_BOARD_KEY)
    file(STRINGS "${EW_BOARD_PROFILE}" _id REGEX "^id[ \t]*=" LIMIT_COUNT 1)
    string(REGEX REPLACE "^id[ \t]*=[ \t]*\"([^\"]+)\".*$" "\\1" EW_BOARD_KEY "${_id}")
endif()
set(EW_BOARD_STEM "${EW_GEN_DIR}/board_${EW_BOARD_KEY}")
ew_kit_run("${EW_SDK}/contract/gen.py")
ew_kit_run("${EW_SDK}/firmware/tools/gen_board.py" "${EW_BOARD_PROFILE}" "${EW_BOARD_STEM}.h" --build)
include("${EW_BOARD_STEM}_build.cmake")
set(ENV{EW_BOARD_BUILD} "${EW_BOARD_STEM}_build.cmake")                    # ESP-IDF asks every component for its requirements in a process of its own, which sees the environment and no variable of this file
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${EW_BOARD_PROFILE}")

# ---- the chip
if(DEFINED ENV{IDF_TARGET} AND NOT "$ENV{IDF_TARGET}" STREQUAL "${EW_BOARD_CHIP}")
    message(FATAL_ERROR "IDF_TARGET is $ENV{IDF_TARGET} and the board profile says ${EW_BOARD_CHIP}")
endif()
set(IDF_TARGET "${EW_BOARD_CHIP}" CACHE STRING "from the board profile" FORCE)

# ---- sdkconfig: the facts of the board first, then the project's own file(s)
if(NOT SDKCONFIG_DEFAULTS AND EXISTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")
    set(SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")
endif()
set(SDKCONFIG_DEFAULTS "${EW_BOARD_STEM}_sdkconfig;${SDKCONFIG_DEFAULTS}")
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()
# An sdkconfig that exists wins over every defaults file: when the facts of the board changed it is made again
file(SHA256 "${EW_BOARD_STEM}_sdkconfig" _want)
set(_stamp "${CMAKE_BINARY_DIR}/ew_board_sdkconfig.sha256")
set(_have "")
if(EXISTS "${_stamp}")
    file(READ "${_stamp}" _have)
endif()
if(NOT "${_have}" STREQUAL "${_want}")
    file(REMOVE "${SDKCONFIG}")
    file(WRITE "${_stamp}" "${_want}")
endif()

# ---- components: only what this board uses
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components" "${EW_SDK}/firmware/idf/common" "${EW_SDK}/deps/borrowlink" "${EW_SDK}/deps/molt")
set(COMPONENTS main edgeweave_node ew_node_idf ew_compat borrowlink molt esptool_py nvs_flash ${EW_KIT_COMPONENTS})
if("ble" IN_LIST EW_BOARD_LINKS)
    list(APPEND COMPONENTS ew_ble_gatt)
endif()
if(EW_BOARD_PICTURE)
    list(APPEND COMPONENTS ew_fbstore)
endif()
