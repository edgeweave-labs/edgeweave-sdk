# EdgeWeave SDK: contract, portable device-firmware core, scene renderer, app runtime, generic device system layer.
# `make` builds what running needs (generated files, the renderer, the runtime, the shared libraries); the C test drivers
# stay for `make test`. `make test` runs the SDK's own tests (no Hub, no board, no platform needed).
#
# Output goes to $(BUILD) (default: ./build). A downstream repository that pins this one as the submodule deps/edgeweave-sdk builds the shared
# pieces with `make -C deps/edgeweave-sdk BUILD=<its build dir> ...` (see mk/fw.mk for the rules a board or product reuses); the Python modules
# read EDGEWEAVE_BUILD, which this Makefile exports, so Python and C always agree on where the artifacts are.
PY ?= /usr/bin/python3
BUILD ?= $(if $(EDGEWEAVE_BUILD),$(EDGEWEAVE_BUILD),$(CURDIR)/build)
export EDGEWEAVE_BUILD := $(BUILD)
export PYTHONPATH := $(CURDIR)
export PYTHONDONTWRITEBYTECODE := 1

# Portable pure functions of the generic device system layer (firmware/ew_system), each compiled to a .so for the tests: lib name:source base.
# A file that a later revision of the layer moves to a product simply drops out of the list (the rule exists only when the source does).
SYS_PURE = ew_power:power_policy ew_swipe:ew_swipe ew_latency:ew_latency ew_pivot:ew_pivot ew_panic:panic_record ew_triallog:ew_triallog ew_debugmode:ew_debugmode ew_usbdbg:ew_usbdbg ew_powerlog:powerlog ew_keyroute:keyroute ew_inbox:ew_inbox ew_wifi:wifi_level ew_wifisel:wifi_select ew_wifistore:wifi_store ew_netroute:net_route ew_wifiwait:wifi_wait ew_cellmodem:cell_modem ew_cellframe:cell_frame
SYS_PURE_LIBS = $(foreach p,$(SYS_PURE),$(if $(wildcard firmware/ew_system/$(word 2,$(subst :, ,$(p))).c),$(BUILD)/lib$(word 1,$(subst :, ,$(p))).so))

.PHONY: all gen test clean check-clean check-docs check-outsider-route matrix emulate

# The test-only C drivers (also the two that need a C++ compiler): `make` never builds them, `make test` does.
TESTBINS = $(BUILD)/fw/node-persist-test $(BUILD)/fw/node-persist-lit-test $(BUILD)/fw/node-panel-test $(BUILD)/fw/recent-test $(BUILD)/fw/node-crash-test $(BUILD)/fw/node-trial-test $(BUILD)/fw/node-audio-test $(BUILD)/fw/node-sensor-test $(BUILD)/fw/node-debug-test $(BUILD)/fw/node-auth-test $(BUILD)/fw/node-caps-test $(BUILD)/fw/blob-test $(BUILD)/fw/install-test $(BUILD)/fw/save-test $(BUILD)/fw/icons-embed-test $(BUILD)/fw/lua-flash-test $(BUILD)/fw/solo-test $(BUILD)/fw/rt-scheduler-test $(BUILD)/fw/borrow-net-test $(BUILD)/fw/chrome-test $(BUILD)/fw/rescue-test $(BUILD)/fw/ble-gatt-test $(BUILD)/fw/compat-test $(BUILD)/fw/sha256-test $(BUILD)/fw/touch-cal-test $(BUILD)/fw/ncbor-test $(BUILD)/fw/node-refresh-order-test $(BUILD)/fw/node-shown-test

all: gen $(BUILD)/libew_font.so $(BUILD)/libweave_scene.so $(BUILD)/weave-rt $(BUILD)/libborrowlink_wire.so $(BUILD)/libborrowlink_http.so $(BUILD)/libmolt_logring.so $(BUILD)/libnode_refresh.so $(BUILD)/libew_borrow.so $(SYS_PURE_LIBS)

gen:
	$(PY) contract/gen.py

# The full output goes to $(BUILD)/test.log; only the last lines stay on the screen (when a test fails: its name and the reason)
test: check-clean all $(TESTBINS)
	@mkdir -p $(BUILD)
	@$(PY) -W ignore::ResourceWarning -m unittest discover -s tests -t . > $(BUILD)/test.log 2>&1; rc=$$?; \
	  if [ $$rc -ne 0 ]; then grep -E "^(ERROR|FAIL):" $(BUILD)/test.log | head -20; fi; tail -n 4 $(BUILD)/test.log; exit $$rc

# Cleanliness check (tools/check_clean.py): generic rules; a maintainer adds `CHECK_CLEAN_ARGS=--require-private` and a deny list (EDGEWEAVE_CLEAN_DENY)
check-clean:
	@$(PY) tools/check_clean.py $(CHECK_CLEAN_ARGS)

# Build the kit's example node for every ESP32 family (needs ESP-IDF in the environment: `. $$IDF_PATH/export.sh`); not part of `make test`
matrix:
	$(PY) firmware/tools/build_matrix.py

# Run an app on an emulated ESP32-C3 and ESP32 without PSRAM, against a small Hub (needs ESP-IDF in the environment and Espressif's QEMU: `idf_tools.py install qemu-riscv32 qemu-xtensa`); not part of `make test`
emulate:
	$(PY) firmware/tools/emulate_app.py

# Documentation check: every relative link in the Markdown documents resolves
check-docs:
	@$(PY) tools/check_doc_links.py

# Outsider route: documents teach only commands that exist and link nowhere an outsider cannot open (needs the network)
check-outsider-route:
	@$(PY) tools/check_outsider_route.py

clean:
	rm -rf $(BUILD)

# ---- Transport: compile BorrowLink's wire.c into a .so so that tests can compare the Python and C encodings through ctypes
$(BUILD)/libborrowlink_wire.so: deps/borrowlink/src/wire.c deps/borrowlink/include/borrowlink/borrowlink.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -fPIC -shared -Ideps/borrowlink/include $< -o $@

# ---- The HTTP profile's codec (profiles/http.c, which needs no other BorrowLink source): the same, for link/http.py
$(BUILD)/libborrowlink_http.so: deps/borrowlink/profiles/http.c deps/borrowlink/include/borrowlink/http.h deps/borrowlink/include/borrowlink/borrowlink.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -fPIC -shared -Ideps/borrowlink/include $< -o $@

# ---- The ring buffer of the remote log is in Molt (deps/molt/src/logring.c): compiled into a .so so that tests (ctypes) and the simulator's Python version can be compared one by one
$(BUILD)/libmolt_logring.so: deps/molt/src/logring.c deps/molt/include/molt/logring.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Ideps/molt/include $< -o $@

# ---- The decision of "do not refresh when nothing changed" and of partial refresh on e-paper (firmware/node_core/node_refresh.c, a pure function)
$(BUILD)/libnode_refresh.so: firmware/node_core/node_refresh.c firmware/node_core/node_refresh.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Ifirmware/node_core $< -o $@

# ---- node_core on a fake platform with the SDK's own board fixture: the picture of the panel in RAM, the deferred store, the marker (tests/test_node_persist.py)
FW_CORE_SRC = $(wildcard firmware/node_core/*.c)
BL_SRC = deps/borrowlink/src/wire.c deps/borrowlink/src/session.c deps/borrowlink/src/binding.c deps/borrowlink/profiles/message.c deps/borrowlink/adapters/common/bl_driver.c
$(BUILD)/gen/board_testmono.h: tests/fixtures/boards/test-epaper-mono.toml firmware/tools/gen_board.py $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/gen_board.py $< $@
# The driver includes node_core.c itself (it reaches the static present_full, which only the hold of a sleeping screen calls): node_core.c is not in the list of sources
$(BUILD)/fw/node-persist-test: tests/c/node_persist_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_persist_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@
# The same driver on a board whose screen lights itself (board_testsolo.h): no picture is kept
$(BUILD)/fw/node-persist-lit-test: tests/c/node_persist_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testsolo.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testsolo.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_persist_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@
# The picture a launch shows at once and the place an app comes back to (tests/test_recent.py)
$(BUILD)/fw/recent-test: tests/c/recent_test.c firmware/ew_system/recent.c $(BUILD)/gen/board_testfull.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h $(wildcard firmware/ew_system/*.h)
	@mkdir -p $(BUILD)/fw
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -DBOARD_HEADER='"board_testfull.h"' -DEW_CAPS_HEADER='"board_testfull_caps.h"' -Ifirmware/node_core -Ifirmware/ew_system -Ifirmware/ew_font -Iruntime -Iscene -I$(BUILD)/gen \
	  -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include -Ideps/lua/src tests/c/recent_test.c firmware/ew_system/recent.c -o $@
# A panel that moves on its own while the caller goes on (tests/test_node_panel.py)
$(BUILD)/fw/node-panel-test: tests/c/node_panel_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_panel_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@
# What is done before the panel is told to refresh and what is left for after (tests/test_node_refresh_order.py). It includes node_core.c for the ledger and the static present_full.
$(BUILD)/fw/node-refresh-order-test: tests/c/node_refresh_order_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_refresh_order_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# which picture was finished on the panel at a moment (tests/test_node_shown.py)
$(BUILD)/fw/node-shown-test: tests/c/node_shown_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_shown_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@
# ---- node_core audio streaming on a fake platform with mic+speaker (tests/test_node_audio.py)
$(BUILD)/gen/board_testaudio.h: tests/fixtures/boards/test-audio.toml firmware/tools/gen_board.py $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/gen_board.py $< $@
$(BUILD)/fw/node-audio-test: tests/c/node_audio_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testaudio.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testaudio.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_audio_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# ---- node_core on a board without a screen (tests/test_node_sensor.py)
$(BUILD)/gen/board_testsensor.h: tests/fixtures/boards/test-sensor.toml firmware/tools/gen_board.py $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/gen_board.py $< $@
$(BUILD)/fw/node-sensor-test: tests/c/node_sensor_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testsensor.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testsensor.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_sensor_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# ---- The tables that hold a board's capabilities (tests/test_node_caps.py) and the owners of a blob's bytes (tests/test_blob_store.py), on a board that declares every kind.
# node-caps-test includes node_core.c and links apphost.c for its table alone: the sections of the rest of that file are dropped by the linker.
$(BUILD)/gen/board_testfull.h: tests/fixtures/boards/test-full.toml firmware/tools/gen_board.py firmware/ew_system/CAPGATE.toml $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/gen_board.py $< $@
SYS_TEST_HDR = $(BUILD)/gen/board_testfull.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h $(wildcard firmware/ew_system/*.h)
SYS_TEST_FLAGS = -std=gnu11 -O2 -Wall -Wextra -Werror -DBOARD_HEADER='"board_testfull.h"' -DEW_CAPS_HEADER='"board_testfull_caps.h"' -Ifirmware/node_core -Ifirmware/ew_system -Ifirmware/ew_font -Iruntime -Iscene -I$(BUILD)/gen \
  -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include -Ideps/lua/src
$(BUILD)/fw/node-caps-test: tests/c/node_caps_test.c $(FW_CORE_SRC) firmware/ew_system/apphost.c firmware/ew_system/app_msg.c scene/weave_scene.c scene/font_data.c $(BL_SRC) $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(SYS_TEST_FLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections tests/c/node_caps_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) firmware/ew_system/apphost.c firmware/ew_system/app_msg.c scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@
BLOB_TEST_SRC = tests/c/blob_test.c $(addprefix firmware/ew_system/,blob.c audio_mic.c audio_speaker.c camera_still.c capture.c ew_cbor.c session.c widget_pass.c) $(addprefix firmware/node_core/,node_sha256.c node_cbor.c node_scene.c) scene/weave_scene.c scene/font_data.c
$(BUILD)/fw/blob-test: $(BLOB_TEST_SRC) $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(SYS_TEST_FLAGS) $(BLOB_TEST_SRC) -o $@

# The installer on two storages in memory whose power goes, or whose writes fail, at any step (tests/test_install_power.py)
INSTALL_TEST_SRC = tests/c/install_test.c $(addprefix firmware/ew_system/,install.c appcat.c app_package.c) $(addprefix firmware/node_core/,node_sha256.c node_cbor.c)
$(BUILD)/fw/install-test: $(INSTALL_TEST_SRC) $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(SYS_TEST_FLAGS) $(INSTALL_TEST_SRC) -o $@

# what the user changes and what an app keeps, on a persistent store whose writes can fail (tests/c/save_test.c): what is not saved does not take effect, or is tried again
SAVE_TEST_SRC = tests/c/save_test.c $(addprefix firmware/ew_system/,prov_settings.c prov_widget.c perm.c app_package.c store.c ew_cbor.c keyroute.c) $(addprefix firmware/node_core/,node_sha256.c node_cbor.c)
$(BUILD)/fw/save-test: $(SAVE_TEST_SRC) $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(SYS_TEST_FLAGS) $(SAVE_TEST_SRC) -o $@

# sys.firmware.last_crash / ack_crash and the way the manifest declares them (tests/test_node_crash.py); the driver includes node_core.c itself, like the one above
$(BUILD)/fw/node-crash-test: tests/c/node_crash_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_crash_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# sys.firmware.trial_log / ack_trial_log through node_core with the real trial log store on a NOR flash model (tests/test_node_trial.py); the driver includes node_core.c and ew_triallog.c itself
$(BUILD)/fw/node-trial-test: tests/c/node_trial_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testmono.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h firmware/ew_system/ew_triallog.c firmware/ew_system/ew_triallog.h firmware/ew_system/ew_triallog_node.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testmono.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_trial_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# ---- What node_core does for Debug Mode (tests/test_node_debug.py): the origin of an enable, the reply the Hub gets, the mark in every picture
$(BUILD)/fw/node-debug-test: tests/c/node_debug_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testfull.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testfull.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_debug_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# ---- Who may command a node (tests/test_node_auth.py): one round of node_core against a scripted peer that does, or does not, know the key; the driver includes node_core.c itself
$(BUILD)/fw/node-auth-test: tests/c/node_auth_test.c $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) $(BUILD)/gen/board_testfull.h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -DBOARD_HEADER='"board_testfull.h"' -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include \
	  tests/c/node_auth_test.c $(filter-out %/node_core.c,$(FW_CORE_SRC)) scene/weave_scene.c scene/font_data.c $(BL_SRC) -o $@

# ---- Borrowing the host's network (firmware/ew_system/borrow_net.c, portable C): the HTTP-profile client of net.http against BorrowLink's scripted fake host (tests/c/borrow_net_test.c),
# and the proof as a .so so that tests (ctypes) compare it with link/borrow_auth.py. The system layer's other files are not needed: the client includes only ew_http.h.
BL_BORROW_SRC = deps/borrowlink/src/wire.c deps/borrowlink/src/session.c deps/borrowlink/src/binding.c deps/borrowlink/profiles/message.c deps/borrowlink/profiles/http.c deps/borrowlink/adapters/common/bl_driver.c deps/borrowlink/adapters/common/bl_http_client.c
BORROW_INC = -Ifirmware/ew_system -Ifirmware/node_core -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common
$(BUILD)/fw/borrow-net-test: tests/c/borrow_net_test.c firmware/ew_system/borrow_net.c firmware/ew_system/borrow_net.h firmware/ew_system/ew_http.h firmware/node_core/node_sha256.c $(BL_BORROW_SRC) deps/borrowlink/tests/fake_adapter/fake_host.c
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic $(BORROW_INC) -Ideps/borrowlink/tests/fake_adapter tests/c/borrow_net_test.c firmware/ew_system/borrow_net.c firmware/node_core/node_sha256.c $(BL_BORROW_SRC) \
	  deps/borrowlink/tests/fake_adapter/fake_host.c -o $@
# ---- Known-answer tests of the portable node_core pure functions: SHA-256/HMAC (node_sha256.c), touch calibration (touch_cal.h), the CBOR subset (node_cbor.c)
$(BUILD)/fw/sha256-test: tests/c/sha256_test.c firmware/node_core/node_sha256.c firmware/node_core/node_sha256.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Ifirmware/node_core tests/c/sha256_test.c firmware/node_core/node_sha256.c -o $@
$(BUILD)/fw/touch-cal-test: tests/c/touch_cal_test.c firmware/node_core/touch_cal.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Ifirmware/node_core tests/c/touch_cal_test.c -o $@
$(BUILD)/fw/ncbor-test: tests/c/ncbor_test.c firmware/node_core/node_cbor.c firmware/node_core/node_cbor.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -Ifirmware/node_core tests/c/ncbor_test.c firmware/node_core/node_cbor.c -o $@
$(BUILD)/libew_borrow.so: firmware/ew_system/borrow_net.c firmware/ew_system/borrow_net.h firmware/ew_system/ew_http.h firmware/node_core/node_sha256.c $(BL_BORROW_SRC)
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared $(BORROW_INC) firmware/ew_system/borrow_net.c firmware/node_core/node_sha256.c $(BL_BORROW_SRC) -o $@

# ---- Offline Chinese: parsing the bitmap font file, line breaking and rasterising (firmware/ew_font, portable C; the firmware and the tests use the same source)
$(BUILD)/libew_font.so: firmware/ew_font/ew_font.c firmware/ew_font/ew_font.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Ifirmware/ew_font $< -o $@

# ---- Scene (C): the same source is compiled into the firmware; here it is compiled into a .so for Python and the simulator
SCENE_SRC = scene/weave_scene.c scene/font_data.c
$(BUILD)/libweave_scene.so: $(SCENE_SRC) scene/weave_scene.h $(BUILD)/gen/weave_contract.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Iscene -I$(BUILD)/gen $(SCENE_SRC) -o $@

$(BUILD)/gen/weave_contract.h: contract/capabilities.toml contract/gen.py contract/types.py
	$(PY) contract/gen.py

$(BUILD)/gen/contract_defs.py: contract/capabilities.toml contract/gen.py contract/types.py
	$(PY) contract/gen.py

# ---- App runner: Lua 5.4 (vendored) + the weave module
LUA_SRCS = $(wildcard deps/lua/src/*.c)
LUA_OBJS = $(patsubst deps/lua/src/%.c,$(BUILD)/lua/%.o,$(LUA_SRCS))
RT_LUA = $(sort $(wildcard runtime/lua/*.lua))
RT_ICONS = $(sort $(wildcard runtime/icons/*.art))

# -fPIC: these objects also link into PIE executables (the default on current distros)
$(BUILD)/lua/%.o: deps/lua/src/%.c $(wildcard deps/lua/src/*.h)
	@mkdir -p $(BUILD)/lua
	$(CC) -std=gnu99 -O2 -DLUA_USE_POSIX -fPIC -c $< -o $@

# The built-in Lua files are compiled (without debug info) at build time: the runtime never parses source text of its own libraries (runtime/embed.py, runtime/luastrip.c)
$(BUILD)/luastrip: runtime/luastrip.c $(LUA_OBJS)
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ideps/lua/src runtime/luastrip.c $(LUA_OBJS) -lm -o $@

# The small icons (runtime/icons/*.art) are the one definition of each picture: the same step makes the C arrays the status bar draws (firmware/ew_system/chrome.c) and the marks weave.ui draws
$(BUILD)/rt_embed.c: runtime/embed.py $(BUILD)/luastrip $(RT_LUA) $(RT_ICONS)
	@mkdir -p $(BUILD)
	$(PY) runtime/embed.py $@ $(BUILD)/luastrip $(RT_LUA) $(RT_ICONS)

# The portable core rt_core.c + the Linux platform rt_linux.c (the device version is firmware/idf/common/ew_runtime)
$(BUILD)/weave-rt: runtime/rt_core.c runtime/rt_core.h runtime/rt_linux.c runtime/wcbor.c runtime/wcbor.h $(BUILD)/rt_embed.c $(LUA_OBJS)
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ideps/lua/src -Iruntime runtime/rt_core.c runtime/rt_linux.c runtime/wcbor.c $(BUILD)/rt_embed.c $(LUA_OBJS) -lm -o $@

# ---- The scheduler of weave.lua with no memory left, and on a clock that starts again (tests/test_rt_scheduler.py): the driver includes rt_core.c itself
$(BUILD)/fw/rt-scheduler-test: tests/c/rt_scheduler_test.c runtime/rt_core.c runtime/rt_core.h runtime/wcbor.c runtime/wcbor.h firmware/node_core/node_cbor.c firmware/node_core/node_cbor.h $(BUILD)/rt_embed.c $(LUA_OBJS)
	@mkdir -p $(BUILD)/fw
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Wl,--wrap=lua_resume -Ideps/lua/src -Iruntime -Ifirmware/node_core tests/c/rt_scheduler_test.c runtime/wcbor.c firmware/node_core/node_cbor.c $(BUILD)/rt_embed.c $(LUA_OBJS) -lm -o $@

# ---- The small icons as each consumer sees them (the status bar's C arrays and weave.ui's Lua table), both made from runtime/icons/*.art (tests/test_icons_art.py)
$(BUILD)/fw/lua-flash-test: tests/c/lua_flash_test.c $(BUILD)/rt_embed.c $(LUA_OBJS)
	@mkdir -p $(BUILD)/fw
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ideps/lua/src tests/c/lua_flash_test.c $(BUILD)/rt_embed.c $(LUA_OBJS) -lm -o $@

# One app on a device without PSRAM: the host of one app (firmware/ew_solo) with the real node_core, runtime and package rules, on a model of the device (tests/test_solo.py)
$(BUILD)/gen/board_testsolo.h: tests/fixtures/boards/test-solo.toml firmware/tools/gen_board.py firmware/ew_system/CAPGATE.toml $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/gen_board.py $< $@
$(BUILD)/gen/solo_catalog.c: firmware/tools/embed_app.py runtime/embed_apps.py $(BUILD)/gen/contract_defs.py
	$(PY) firmware/tools/embed_app.py - $@
SOLO_SRC = $(wildcard firmware/ew_solo/*.c) $(addprefix firmware/ew_system/,app_msg.c app_package.c ew_cbor.c raster_text.c) firmware/ew_font/ew_font.c
$(BUILD)/fw/solo-test: tests/c/solo_test.c $(SOLO_SRC) $(wildcard firmware/ew_solo/*.h) $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) runtime/rt_core.c runtime/rt_core.h runtime/wcbor.c $(BUILD)/rt_embed.c $(LUA_OBJS) \
  $(BUILD)/gen/solo_catalog.c $(BUILD)/gen/board_testsolo.h $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(subst board_testfull,board_testsolo,$(SYS_TEST_FLAGS)) -Ifirmware/ew_solo tests/c/solo_test.c $(SOLO_SRC) $(FW_CORE_SRC) scene/weave_scene.c scene/font_data.c $(BL_SRC) runtime/rt_core.c runtime/wcbor.c $(BUILD)/rt_embed.c \
	  $(BUILD)/gen/solo_catalog.c $(LUA_OBJS) -lm -o $@

$(BUILD)/fw/icons-embed-test: tests/c/icons_embed_test.c $(BUILD)/rt_embed.c $(LUA_OBJS)
	@mkdir -p $(BUILD)/fw
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ideps/lua/src tests/c/icons_embed_test.c $(BUILD)/rt_embed.c $(LUA_OBJS) -lm -o $@

# ---- The system chrome (status bar, title row, banner) as the items it adds to a scene, for a given shell (tests/test_ew_chrome.py): the real chrome.c and scene_compose.c on stubs
CHROME_SRC = firmware/ew_system/chrome.c firmware/ew_system/scene_compose.c firmware/ew_system/ew_cbor.c firmware/node_core/node_cbor.c firmware/ew_font/ew_font.c
$(BUILD)/fw/chrome-test: tests/c/chrome_test.c $(CHROME_SRC) $(wildcard firmware/ew_system/*.h) firmware/node_core/node_core.h firmware/ew_font/ew_font.h $(BUILD)/rt_embed.c $(LUA_OBJS) $(BUILD)/gen/weave_contract.h
	@mkdir -p $(BUILD)/fw
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ifirmware/ew_system -Ifirmware/node_core -Ifirmware/ew_font -Iruntime -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common -Ideps/molt/include -Ideps/lua/src \
	  tests/c/chrome_test.c $(CHROME_SRC) $(BUILD)/rt_embed.c $(LUA_OBJS) -lm -o $@

# ---- The rescue combo (tests/test_ew_rescue.py): the real rescue.c with the system layer's struct, on a clock the test sets
$(BUILD)/fw/rescue-test: tests/c/rescue_test.c firmware/ew_system/rescue.c $(SYS_TEST_HDR)
	@mkdir -p $(BUILD)/fw
	$(CC) $(SYS_TEST_FLAGS) tests/c/rescue_test.c firmware/ew_system/rescue.c -o $@

# ---- The Bluetooth carriage (tests/test_ble_gatt.py): the real ew_ble_gatt.cpp on a small FreeRTOS and NimBLE. Every header of ESP-IDF that it includes becomes a file that includes the stub.
BLE_GATT_DIR = firmware/idf/common/ew_ble_gatt
$(BUILD)/fw/ble-gatt-test: tests/c/ble_gatt_test.cpp tests/c/idf_stub.h $(BLE_GATT_DIR)/ew_ble_gatt.cpp $(wildcard $(BLE_GATT_DIR)/include/*.h)
	@mkdir -p $(BUILD)/fw
	@for h in $$(sed -n 's/^#include "\(.*\)"/\1/p' $(BLE_GATT_DIR)/ew_ble_gatt.cpp | grep -v '^ew_ble_'); do mkdir -p $$(dirname $(BUILD)/idf_stub/$$h) && echo '#include "idf_stub.h"' > $(BUILD)/idf_stub/$$h; done
	$(CXX) -std=gnu++17 -O1 -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter -Itests/c -I$(BUILD)/idf_stub -I$(BLE_GATT_DIR) -I$(BLE_GATT_DIR)/include tests/c/ble_gatt_test.cpp -o $@

# ---- node_core's platform on top of Molt (tests/test_compat.py): the real ew_compat.cpp with a Molt and an ESP-IDF made by the test
COMPAT_DIR = firmware/idf/common/ew_compat
$(BUILD)/fw/compat-test: tests/c/compat_test.cpp tests/c/compat_stub.h $(COMPAT_DIR)/ew_compat.cpp $(COMPAT_DIR)/ew_nvs.cpp $(COMPAT_DIR)/ew_nvs.h $(COMPAT_DIR)/include/ew_compat.h firmware/node_core/node_core.h $(BUILD)/gen/weave_contract.h $(wildcard deps/molt/include/molt/*)
	@mkdir -p $(BUILD)/fw $(BUILD)/compat_stub/soc
	@for h in esp_attr esp_err esp_log esp_ota_ops esp_system nvs_flash sdkconfig soc/soc_caps; do echo '#include "compat_stub.h"' > $(BUILD)/compat_stub/$$h.h; done
	$(CXX) -std=gnu++17 -O1 -Wall -Wextra -Werror -Wno-unused-function -Itests/c -I$(BUILD)/compat_stub -I$(COMPAT_DIR) -I$(COMPAT_DIR)/include -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/molt/include \
	  -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common tests/c/compat_test.cpp -o $@

# ---- Portable pure functions of the generic system layer (firmware/ew_system), compiled into .so files for tests:
# power policy, the slide-to-unlock gesture, the interaction latency histogram, the pivot-panel swipe, the text of the last panic
define SYS_PURE_RULE
$(BUILD)/lib$(1).so: firmware/ew_system/$(2).c firmware/ew_system/$(2).h $(BUILD)/gen/weave_contract.h firmware/node_core/node_core.h
	@mkdir -p $(BUILD)
	$$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Ifirmware/ew_system -Ifirmware/node_core -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common $$< -o $$@
endef
# keyroute.c reads the shell's key description (ew_shell.h) and the system layer's types: it needs the node core, the font and the runtime headers too
$(BUILD)/libew_keyroute.so: firmware/ew_system/keyroute.c firmware/ew_system/ew_system.h firmware/ew_system/ew_shell.h $(BUILD)/gen/weave_contract.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pedantic -fPIC -shared -Ifirmware/ew_system -Ifirmware/node_core -Ifirmware/ew_font -Iruntime -Iscene -I$(BUILD)/gen -Ideps/borrowlink/include -Ideps/borrowlink/adapters/common $< -o $@
$(foreach p,$(filter-out ew_keyroute:keyroute,$(SYS_PURE)),$(if $(wildcard firmware/ew_system/$(word 2,$(subst :, ,$(p))).c),$(eval $(call SYS_PURE_RULE,$(word 1,$(subst :, ,$(p))),$(word 2,$(subst :, ,$(p)))))))
