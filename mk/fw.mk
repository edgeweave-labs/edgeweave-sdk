# Rules a downstream repository (a board pack, a device product) reuses to build host-side artifacts from the SDK's sources.
# Include it after setting BUILD (the output folder) and PY; SDK is found from this file's own location, so it works wherever the SDK is checked out
# (normally as the submodule deps/edgeweave-sdk).
#
#   include deps/edgeweave-sdk/mk/fw.mk
#   $(eval $(call BOARD_HEADER,e1002,board.toml))                       # $(BUILD)/gen/board_e1002.h from the board profile
#   $(eval $(call NODE_HOST,edgeweave-node-host-e1002,e1002,-include $(CURDIR)/idf/node_limits.h))
#
# NODE_HOST builds the Linux node (firmware/host/host_node.c: node core + scene + BorrowLink + Molt's log ring) for that board.
SDK := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
PY ?= /usr/bin/python3
BUILD ?= $(if $(EDGEWEAVE_BUILD),$(EDGEWEAVE_BUILD),$(CURDIR)/build)
export EDGEWEAVE_BUILD := $(BUILD)
export PYTHONDONTWRITEBYTECODE := 1

SDK_BL = $(SDK)/deps/borrowlink
SDK_FW_CORE_SRC = $(wildcard $(SDK)/firmware/node_core/*.c)
SDK_FW_MOLT_SRC = $(SDK)/deps/molt/src/logring.c
SDK_SCENE_SRC = $(SDK)/scene/weave_scene.c $(SDK)/scene/font_data.c
SDK_FW_BL_SRC = $(SDK_BL)/src/wire.c $(SDK_BL)/src/session.c $(SDK_BL)/src/binding.c $(SDK_BL)/profiles/message.c $(SDK_BL)/adapters/common/bl_driver.c \
  $(SDK_BL)/profiles/http.c $(SDK_BL)/adapters/common/bl_http_client.c   # the HTTP profile too: the system layer's borrowed net.http (firmware/ew_system/borrow_net.c) uses it
SDK_FW_INC = -I$(SDK)/firmware/node_core -I$(SDK)/scene -I$(BUILD)/gen -I$(SDK_BL)/include -I$(SDK_BL)/adapters/common -I$(SDK)/deps/molt/include
SDK_LUA_SRCS = $(wildcard $(SDK)/deps/lua/src/*.c)
SDK_LUA_OBJS = $(patsubst $(SDK)/deps/lua/src/%.c,$(BUILD)/lua/%.o,$(SDK_LUA_SRCS))

# the contract's generated files (the SDK's own Makefile has the same rule)
$(BUILD)/gen/contract_defs.py $(BUILD)/gen/weave_contract.h: $(SDK)/contract/capabilities.toml $(SDK)/contract/gen.py $(SDK)/contract/types.py
	$(PY) $(SDK)/contract/gen.py

# The shared SDK artifacts a downstream repository needs (Lua objects, the embedded runtime): built by the SDK's own Makefile into the same BUILD folder.
# Their prerequisites are the same as in the SDK's Makefile, so a changed runtime/lua/*.lua (or embed.py) is embedded again here too; without them a downstream build kept the first rt_embed.c forever.
$(BUILD)/rt_embed.c: $(SDK)/runtime/embed.py $(SDK)/runtime/luastrip.c $(sort $(wildcard $(SDK)/runtime/lua/*.lua)) $(sort $(wildcard $(SDK)/runtime/icons/*.art))
	$(MAKE) -s -C $(SDK) BUILD=$(BUILD) $@
# The headers too: the state of Lua is a structure they all share, and objects made before and after a change of it crash together.
$(SDK_LUA_OBJS): $(BUILD)/lua/%.o: $(SDK)/deps/lua/src/%.c $(wildcard $(SDK)/deps/lua/src/*.h)
	$(MAKE) -s -C $(SDK) BUILD=$(BUILD) $@

# BOARD_HEADER(key, board profile path[, kinds]): $(BUILD)/gen/board_<key>.h from the board profile, and next to it what the capabilities the board declares decide (capability gating,
# docs/design/capability-gating.md): board_<key>_caps.h (EW_CAP_<KIND> macros, give the system layer -DEW_CAPS_HEADER='"board_<key>_caps.h"'), board_<key>_syssrc.mk (defines
# EW_SYS_SRC_<key>: the SDK's system-layer sources this board compiles) and board_<key>_syssrc.cmake (EW_SYS_SDK_SRCS for ESP-IDF).
# The optional third argument is only for a simulated host build: kinds of the system layer that the board does not declare but the host provides with a fake source (`audio.mic` before the board has the driver);
# they join the EW_CAP_* macros and the source list of that key, never the board header (nothing is announced to the Hub), and a real firmware build never has them.
#   $(eval $(call BOARD_HEADER,metalio,board.toml))
#   $(eval $(call BOARD_HEADER,metalio_sim,board.toml,audio.mic))     # the simulated host: the same board plus a fake microphone
#   include $(BUILD)/gen/board_metalio_syssrc.mk
#   SYS_SRC = $(EW_SYS_SRC_metalio) ...        # never a wildcard over firmware/ew_system
define BOARD_HEADER
$(BUILD)/gen/board_$(1).h: $(2) $(SDK)/firmware/tools/gen_board.py $(SDK)/firmware/ew_system/CAPGATE.toml $(BUILD)/gen/contract_defs.py
	$$(PY) $(SDK)/firmware/tools/gen_board.py $(2) $$@ $(if $(3),--also-declare $(3))
$(BUILD)/gen/board_$(1)_caps.h $(BUILD)/gen/board_$(1)_syssrc.mk $(BUILD)/gen/board_$(1)_syssrc.cmake: $(BUILD)/gen/board_$(1).h
	@test -e $$@
endef

# NODE_HOST(binary name, board key, extra compiler flags)
define NODE_HOST
$(BUILD)/fw/$(1): $(SDK)/firmware/host/host_node.c $(SDK_FW_CORE_SRC) $(SDK_FW_MOLT_SRC) $(SDK_SCENE_SRC) $(SDK_FW_BL_SRC) $(BUILD)/gen/board_$(2).h $(SDK)/firmware/node_core/node_core.h \
  $(SDK)/firmware/ew_system/ew_triallog.c $(SDK)/firmware/ew_system/ew_triallog.h $(SDK)/firmware/ew_system/ew_triallog_node.h   # host_node.c includes the trial log's sources itself
	@mkdir -p $(BUILD)/fw
	$$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic $(3) -DBOARD_HEADER='"board_$(2).h"' $(SDK_FW_INC) \
	  $(SDK)/firmware/host/host_node.c $(SDK_FW_CORE_SRC) $(SDK_FW_MOLT_SRC) $(SDK_SCENE_SRC) $(SDK_FW_BL_SRC) -o $$@
endef
