# Capability gating: a board compiles only the capabilities it declares

A board profile (`board.toml`, or `boards/<id>.toml`) lists what the board can do, in `[[capability]]` entries. That list is the only source for what the system layer of the SDK (`firmware/ew_system`)
compiles for this board. A capability the board does not declare costs nothing in the image: no provider, no method table entry, no permission code, no string.

## The rule

1. `firmware/tools/gen_board.py` turns the profile into `board_<key>.h` (the node's declaration, as before) and, next to it,
   - `board_<key>_caps.h`: `#define EW_CAP_<KIND> 1` for every declared kind (`sys.overlay` becomes `EW_CAP_SYS_OVERLAY`, `audio.mic` becomes `EW_CAP_AUDIO_MIC`);
   - `board_<key>_syssrc.mk` and `board_<key>_syssrc.cmake`: the list of the SDK's system-layer files this board compiles (`EW_SYS_SRC_<key>`, `EW_SYS_SDK_SRCS`).
2. `firmware/ew_system/CAPGATE.toml` says which files belong to which capability. A file listed there is in the source list only for a board that declares the kind; every other file is always in it.
3. The files that are always compiled reach a gated capability only through `#if EW_CAP_<KIND>` (`ew_sys_priv.h` includes the caps header named by `-DEW_CAPS_HEADER`; a macro that is not defined is 0). Where the capability is not compiled
   the hooks are empty macros, so no always-compiled file has an `#if` of its own around a call.
4. A kind that only the system layer provides (it is in `CAPGATE.toml`, the contract says `local = true`) is declared in the profile like any other, but the generator does not put it into the node's declaration:
   the Hub never sees it. A kind the firmware's node core provides (`FW_METHODS` in `gen_board.py`) also gets its `EW_CAP_` macro, and is announced
   when the platform gives node core the callbacks it is served with (`build_manifest`): the profile says what the board has, the manifest says what this boot can do. So a board whose `audio.mic` and `audio.speaker` are served by the system layer
   (`ew_sysplat.mic`, `ew_sysplat.speaker`: blobs, for its own apps) and that gives no streaming driver (`node_platform.mic_*`, `speaker_*`) does not announce them; its apps have them all the same, and the Hub learns of them from the `own` list of `hub.bind`.
   The same goes for `actuator.led`, `audio.tone`, `sys.clock`, `sys.log`, `sys.debug`, `sys.install` and `ui.widget`.
5. A capability that an app asks for and the board did not declare is "not on this device" (`weave.need` finds nothing; the Hub binds it elsewhere when it can). It is never a crash.

A downstream build uses the list and the flag:

```make
$(eval $(call BOARD_HEADER,metalio,board.toml))          # mk/fw.mk
include $(BUILD)/gen/board_metalio_syssrc.mk
SYS_SRC = $(EW_SYS_SRC_metalio) ...                        # never a wildcard over firmware/ew_system
CFLAGS += -DEW_CAPS_HEADER='"board_metalio_caps.h"'
```

ESP-IDF: `include("${EW_GEN_DIR}/board_<key>_syssrc.cmake")` gives `EW_SYS_SDK_SRCS`; the component compiles with `EW_CAPS_HEADER` set to the caps header in `EW_GEN_DIR`.

## New capabilities follow the rule from the first commit

A new kind goes into `contract/capabilities.toml` (with `local = true` when only the device provides it), its provider into a file listed in `CAPGATE.toml`, its call sites behind `#if EW_CAP_<KIND>`
with an empty fallback in `ew_sys_priv.h`, and `tests/support_capgate.py` (`GATED`) lists its symbols and words. `tests/test_capgate.py` compiles the system layer for a board that declares every gated kind and for one that
declares none, and fails when one of the symbols or words (`nm`, `strings`) of an undeclared capability is in the objects. A downstream repository runs the same check on its own board and on a board of another maker.

## The optional providers that were there before (inventory)

| Provider | Where | Moved? | Why not |
|---|---|---|---|
| `sys.overlay`, `sys.inspect`, `sys.capture` | `overlay.c`, `inspect.c`, `capture.c` | yes, gated from the start | |
| `audio.mic` | `audio_mic.c` | yes, gated from the start | The board layer's driver (`ew_sysplat.mic`) is the board's; a board declares the kind only when it has the driver. |
| `audio.speaker` | `audio_speaker.c` | yes, gated from the start | The board layer's driver (`ew_sysplat.speaker`); same rule as the microphone. |
| `camera.still` | `camera_still.c` | yes, gated from the start | The board layer's driver (`ew_sysplat.camera`); same rule as the microphone, and a boot on which no camera was found leaves the driver out and the capability with it. Its calls never wait: the driver works on its own. |
| `sense.motion` | `prov_motion.c` | yes, gated from the start | The accelerometer is the board's (`ew_sysplat.motion`): a board declares the kind, and the capability appears only when the platform gives the function (the chip answered at boot). One reading per call, no background sampling. |
| the blob store (`sys.capture`, `audio.mic`, `audio.speaker` and `camera.still` make or take blobs) | `blob.c` | yes: compiled when any of these capabilities is declared (listed under all of them in `CAPGATE.toml`), in no other build | The hooks in `remote.c`, `fgapp.c` and `ew_system.c` are empty macros without it. |
| `sys.softkeys` | `softkeys.c`, the strip in `chrome.c`, the route in `keyroute.c`, `ew_system.c` | no | The usable rectangle of every app (`ew_chrome_rect`) is computed from the strip; the keys are already data (`soft_pkey = -1` means none). Gating would put stubs in four files for a few hundred bytes. |
| `net.http` through the host (borrowed network) | `borrow_net.c`, `prov_net.c` | no | `prov_net.c` holds `net.status`, `net.http` and `net.wifi` with shared state; `ew_sysplat.borrow` is a public type; BorrowLink's HTTP profile is also compiled for the node hosts (`mk/fw.mk`). The runtime already drops the capability when the platform gives no provider. |
| `net.wifi` | `prov_net.c`, `wifi_select.c`, `wifi_store.c`, `wifi_wait.c` | no | The three pure files are also compiled by board layers and the rescue image; the provider shares `prov_net.c`. |
| `haptic.pulse` | `prov_app.c` | no | A dozen lines; a board that has a motor says so with the platform's `haptic` function, and the simulated host tests that with a flag, not with a declaration. |
| `sys.install`, `ui.widget`, `sys.update`, `sys.settings`, `sys.notify` | `install.c`, `prov_widget.c`, `ew_update.c`, ... | no | Called unconditionally from the step loop, the catalogue and the settings; the system apps need them. `sys.install` and `ui.widget` are declared by the board already: the first candidates once their call sites are behind a few hooks. |

## The room of an overlay, and a fake source for a host build

- `system_elements` on the `display.scene` entry of a board profile ([board-profile.md](../reference/board-profile.md)): the node renders that many elements **on top of** `spec.max_elements`. Apps and the Hub see only `spec.max_elements`; the system layer holds the foreground
  (the app's elements and the system's status bar and title row) to it (`ew_scene_fg_max`) and the overlay draws in the extra room, so a full foreground never keeps the overlay from drawing. How many the overlay may draw is shell data (`ew_shell.overlay.max_elements`).
  A scene a Hub app draws on a device directly (a remote foreground) is validated by the node against the larger number: the node's core does not know the difference (a gap to close in `node_core`, where scenes from the Hub are validated).
- `gen_board.py <profile> <out> --also-declare audio.mic` (`BOARD_HEADER(key, profile, kinds)` in `mk/fw.mk`): only for a simulated host build. The kinds join the `EW_CAP_*` macros and the source list of that key, never the board header, so a simulator can provide a capability with a
  fake source (the microphone, before the board has a driver) while the firmware, which does not pass the option, compiles none of it.
