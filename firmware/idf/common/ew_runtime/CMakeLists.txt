# 裝置端 Lua runtime（ESP-IDF 平台）。可攜核心 runtime/rt_core.c、CBOR 轉換 runtime/wcbor.c 與 Lua 5.4（deps/lua，vendored）都從 repo 原位編進來，
# 內建的 Lua 檔（runtime/lua 底下的 .lua，只有那一份 weave.lua）在建置時由 runtime/embed.py 轉成 C 檔：repo 裡沒有第二份副本。
# 板子層不認識這個元件；node_core 也不認識它。見 DESIGN.md「韌體分層」與 docs/superpowers/plans/2026-11-24-metalio-wave2.md T1。
get_filename_component(EW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
set(RT_DIR "${EW_ROOT}/runtime")
set(LUA_DIR "${EW_ROOT}/deps/lua/src")

# Lua 核心與我們開的五個標準庫（base、table、string、math、coroutine）；不編 io／os／package／debug／utf8、linit、lua.c、luac.c
set(LUA_SRCS
    lapi.c lcode.c lctype.c ldebug.c ldo.c ldump.c lfunc.c lgc.c llex.c lmem.c lobject.c lopcodes.c lparser.c lstate.c lstring.c
    ltable.c ltm.c lundump.c lvm.c lzio.c lauxlib.c lbaselib.c lcorolib.c lstrlib.c ltablib.c lmathlib.c)
list(TRANSFORM LUA_SRCS PREPEND "${LUA_DIR}/")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)   # 早期展開（只收集相依）是腳本模式，GLOB／custom_command 不能用
    file(GLOB RT_LUA CONFIGURE_DEPENDS "${RT_DIR}/lua/*.lua")
    list(SORT RT_LUA)
    set(RT_EMBED_C "${CMAKE_CURRENT_BINARY_DIR}/rt_embed.c")
    idf_build_get_property(rt_python PYTHON)
    add_custom_command(
        OUTPUT "${RT_EMBED_C}"
        COMMAND ${rt_python} "${RT_DIR}/embed.py" "${RT_EMBED_C}" ${RT_LUA}
        DEPENDS "${RT_DIR}/embed.py" ${RT_LUA}
        COMMENT "runtime/embed.py：內建 Lua 檔轉成 C"
        VERBATIM)
endif()

idf_component_register(
    SRCS "ew_runtime.c" "${RT_DIR}/rt_core.c" "${RT_DIR}/wcbor.c" ${LUA_SRCS}
    INCLUDE_DIRS "include" "${RT_DIR}"
    PRIV_INCLUDE_DIRS "${LUA_DIR}"
    PRIV_REQUIRES esp_timer heap)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    target_sources(${COMPONENT_LIB} PRIVATE "${RT_EMBED_C}")
endif()
# Lua 是第三方原始碼：不用 IDF 的嚴格警告
set_source_files_properties(${LUA_SRCS} PROPERTIES COMPILE_OPTIONS "-w")
