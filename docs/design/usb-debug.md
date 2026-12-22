# USB control in Debug Mode

A person who works on a device wants the computer on the USB cable (a terminal, a script, an AI agent) to do what a hand would: look at the screen, press keys, touch, open and install apps, change settings, read the log,
restart, let it sleep. This is how a device allows that, and what it never allows. It is an addition to Debug Mode (`sys.debug`), not a second switch and not a second set of functions: every call ends in the function that
the settings page, the Hub or a finger already uses.

## Who opens it

- Debug Mode is off when a device leaves the factory, and after an update that changes its stored form.
- **Opened on the device** (`from = "device"`, the settings app): the log, and USB control. **Opened from the Hub** (`weave device debug`): the log only. Nobody who only has the network can open USB control: the node refuses
  `from = "device"` that comes from the network (`node_core.c` `rpc_debug_enable`), and an app that is not the system's cannot call `sys.debug.enable` (`apphost.c`). A device that the Hub opened can be widened on the device.
- It ends by itself: the battery budget (default 30 minutes; it does not run on external power), a battery below 20 %, `disable` from anywhere, `usb.debug.off`. Every end closes USB control. It survives a restart, with its mark.
- **The mark.** While it is on, the top of every picture says so (`debug_mark.c`): `除錯中`, or `除錯中・USB 可控制`. It is drawn into the frame buffer after the scene, whoever sent the scene, so a full-screen app, the lock screen and
  an app of the Hub carry it too, and a screenshot shows it. What was under it comes back when it goes.

## What it may do

The list is `CALLS` in `firmware/ew_system/usb_remote.c`; everything else is answered `not_allowed`.

| Calls | For |
|---|---|
| `display.scene.snapshot` | the picture that is on the screen |
| `sys.log.tail`, `sys.debug.status`, `sys.firmware.status`, `sys.firmware.last_crash`, `sys.status.get`, `storage`, `power` | log and state |
| `sys.apps.list`, `launch`, `stop` | apps. A launch is answered when the app has started, or with the reason why it ended. The app has its own rights from its first turn on, not those of the cable |
| `sys.settings.system`, `set`, `app`, `app_set`, `app_reset`, `app_perm`, `clear_afterimage` | settings that are not secret |
| `sys.install.*` | install (checked by the device, file by file), remove, roll back |
| `usb.debug.hello`, `key`, `touch`, `lock`, `unlock`, `sleep`, `restart`, `off` | what only a hand could do |

Keys and touches go the way of the real ones and at once, so HOME stops an app that hangs. A locked device behaves as for a finger: keys and `launch` do nothing, the slider and `unlock` work.

## What it never gives

- **Wi-Fi passwords, the node key, tokens.** No call returns one; `net.wifi`, `net.status`, `net.http` and the stores of the apps are not on the list. Log lines do not carry secrets (a rule of the platform), and the log level
  of Debug Mode does not reach the radio driver's debug lines (they are not compiled in).
- **A text setting of an app** may hold a token: it can be written but reads `***`, over USB and also on the settings page while USB control is open, because the page can be photographed. The app itself still gets the value.
- **The password page** draws dots only while USB control is open; `顯示` is dead.
- What this does not claim: a picture shows whatever an app draws, and the log says whatever an app writes about itself. And a USB cable is physical access: the chip's boot loader reads the flash of a device without flash encryption,
  with or without Debug Mode. USB control does not widen that, and closing it does not take it away.

There is no network side: the calls exist only between the transport task and the system layer. No topic, no RPC kind and no port of the Hub leads to them.

## Frames

The line is the chip's own USB Serial/JTAG, shared with the console: log lines go on as before, and a frame is a line of its own. The engine is `firmware/ew_system/ew_usbdbg.c` (pure C), the other end `link/usbdebug.py`.

```
@ewq <id:8 hex> <seq:hex> <m|e> <base64> <crc32>      computer to device; m = more follows, e = the last one
@ewa <id> <seq> <ok|bad> <crc32>                      device: this request frame arrived (the next one is sent after it: the driver drops what does not fit)
@ewr <id> <seq> <m|e><r|p> <base64> <crc32>           device: the reply; p = PackBits, r = raw
```

A request is CBOR `{k: kind, m: method, a: {...}}`, a reply `{ok, result}` or `{ok: false, error}`. A request with the id of the one before is the same request: it is answered again from memory and not done again, so a lost
reply is asked for again without pressing a key twice. While USB control is closed the device reads nothing and answers nothing.

## For a board

A board that declares `sys.debug` and has a line gives the system layer `ew_sysplat.debug` (`ew_debug_ops`: the switch, a sleep on request, the names of the keys), hooks `node_platform.scene_drawn` to
`ew_system_scene_drawn`, calls `ew_system_debug_changed` when the switch moves, and runs one transport task around `ew_system_usb_open`, `_rx`, `_tx`, `_close`. Without `ew_sysplat.debug` there is no mark and no USB control; without
`sys.debug` in its `board.toml` the code is not compiled ([capability-gating.md](capability-gating.md)). `ew_power_next_nap` is the power policy during `usb.debug.sleep`: the decision of the same device on battery and without Debug
Mode, never a deep sleep, ending on time.
