# The node core (portable C), the scene renderer and the BorrowLink glue, compiled from where they are in the SDK. The one copy of this list for every board of the kit.
# The capacities of the board (board_<key>_limits.h) go in front of every file that sees struct node: they change its size, so they are a public option of this component.
file(GLOB NODE_SRCS "${EW_SDK}/firmware/node_core/*.c")
idf_component_register(
    SRCS ${NODE_SRCS}
         "${EW_SDK}/scene/weave_scene.c"
         "${EW_SDK}/scene/font_data.c"
         "${EW_SDK}/deps/borrowlink/adapters/common/bl_driver.c"
    INCLUDE_DIRS "include" "${EW_SDK}/firmware/node_core" "${EW_SDK}/scene" "${EW_SDK}/deps/borrowlink/adapters/common" "${EW_GEN_DIR}"
    REQUIRES borrowlink
)
target_compile_options(${COMPONENT_LIB} PUBLIC "SHELL:-include ${EW_BOARD_STEM}_limits.h")
target_compile_definitions(${COMPONENT_LIB} PUBLIC "EW_BOARD_HEADER=\"board_${EW_BOARD_KEY}.h\"" "EW_BOARD_HW_HEADER=\"board_${EW_BOARD_KEY}_hw.h\"")
