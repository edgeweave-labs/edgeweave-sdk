# Blobs: big data of the system layer

A request of a device to the Hub carries at most about 3,600 bytes of arguments (`EW_RARGS_MAX`; the node's send buffer is 4,096). A picture of a whole screen is 48,000 bytes, a recording much more, and putting them into Lua would eat the heap of an overlay.
So big data never goes through Lua or through one call. It is a **blob**.

## What an app sees

A capability of the system layer that makes big data returns a handle, not the bytes:

```lua
local shot = capture:screen()          -- { ok, w, h, blob = { ["$blob"] = 7, size = 48000, type = "image/1bpp" } }
local rec  = mic:stop()                -- { ok, blob = { ["$blob"] = 8, size = 64000, type = "audio/pcm16" }, seconds, samples, rate }
assist:submit({ screen = { w = shot.w, h = shot.h, bits = shot.blob }, audio = rec.blob })     -- the handle where the provider takes bytes
```

- A handle is a map with the reserved key `$blob` (contract type `Blob`). An app can only pass it on. It is not a string, so it is not a copy: nothing can read the bytes.
- Where the handle stands in the arguments of a call to another node (or to the Hub), the provider sees **plain bytes** in the field it declared (`bytes`), exactly as if the caller had sent them. Any depth, up to three handles in one call.
- A handle is single use: when its bytes have been handed to the Hub the blob is released on the device (and on the Hub as soon as the call that names it is forwarded).
- A blob belongs to the session that made it (an app, or an overlay). It is dropped when that session stops: the app stops, the overlay closes, another app comes to the front. A foreground app that is parked under an overlay keeps its blobs.
- An app that does not want a blob gives it back: `discard { blob }` on any capability that hands out blobs (`mic:discard(rec.blob)`, `camera:discard(pic.blob)`, `capture:discard(shot.blob)`). Its room is free at once, so a long recording that was thrown away does not stand in the way of the next `start`.
  What was not handed out yet is dropped by `cancel` (`audio.mic`: a recording that goes on or that ended by itself; `camera.still`: a shot and its picture).
- How many blobs at once and how many bytes together are **shell data** (`ew_shell.blob`; Metalio: 4 blobs, 1.5 MB). Over the limit the capability answers `busy: too many blobs` or `busy: not enough room for blobs`; no memory is `no_memory`.

## What the system layer does with it (`firmware/ew_system/blob.c`, `remote.c`)

1. `ew_remote_call` finds the handles in the arguments (`ew_bup_scan`) and checks that the running session owns them and they are ready (`no_such_blob` otherwise, nothing is sent).
2. The call is **held** in the remote call queue. For each handle the system layer sends the Hub `hub.blob`: `begin { id, size, type }`, `chunk { id, offset, data }` (3,072 bytes each, up to three in flight, the link keeps the order),
   `commit { id, sha256 }`. These are ordinary `RpcRequest`s to the Hub (`to` = the Hub, `cap` = `blob`), the same shape as the Hub's push of an app to a device; the wire format of BorrowLink and the manifest are not touched.
3. When the last blob is committed the held call goes out with its arguments unchanged (the handles are still in them). The Hub puts the bytes in place (`hub/blob.py`, called from `Hub._rpc_request`) and forwards the call; the provider never learns that a blob existed.
4. A step that fails (the Hub refuses, goes away, the app stops) fails the held call with `blob_upload: <reason>`; a blob that was not committed stays with the app, so the app may try again or `discard` it.

### `discard`

All kinds share one function at the owner of the store (`ew_blob_discard` in `blob.c`); which capability made the blob does not matter, only whose it is. It asks for no permission: giving back is not using.

| The handle | Answer |
| --- | --- |
| a blob that the running session holds | `ok`; the bytes are freed |
| never existed, was sent, played or discarded, or belongs to another session (the app under an overlay, for one) | `no_such_blob` |
| named by a call whose blobs are being sent (also one whose turn has not come) | `busy`: the bytes are about to belong to the Hub's call. When the upload fails the blob is the app's again |
| no handle | `bad_args` |

## What the Hub does (`hub/blob.py`)

Holds what a node sent: at most 1,000,000 bytes per blob (30 s of 16 kHz 16 bit sound is 960,000; a provider's request is one Message of 1 MiB) and 2,500,000 per node; drops a blob that is not used after 120 s, on `abort` and when the node goes offline;
checks the length and the hash at `commit` (`bad_blob`); refuses a chunk out of order (`bad_chunk`). A handle names a blob **of the node that calls**: another node's blob is `no_such_blob`. The permission of the call that carries the handle is checked as for any call;
`hub.blob` itself needs only the `read` class (the Hub's own policy), because it only stages bytes.

## The microphone (`audio_mic.c`)

`audio.mic` records into a blob that the system layer reserved at `start` for the longest time the shell allows (`ew_shell.mic.max_seconds`, Metalio 30 s). The driver is the board layer's (`ew_sysplat.mic`: `open`, `read`, `close`; 16 kHz, 16 bit, mono;
`read` does not wait). The ui task takes the samples on its own turns, tells the app `level` (at most once a second) and `ended` (the longest time was reached; the blob waits for `stop`), and `stop` returns the handle and gives back the rest of the reservation.
A recording that has no sample (the driver failed at once, or `stop` came before the first one) gives all of it back and has no blob: `stop` answers `ok` with `samples` 0 and without `blob`. One that breaks off keeps the part it has.
`cancel` ends a recording without returning it, while it goes on or after it ended by itself, and frees all of it; it never touches a recording that `stop` has returned.
One recording at a time; it belongs to the session that started it. A board declares `audio.mic` only when it has the driver, and a board whose hardware may not be there on a given boot (a module that does not answer) leaves `ew_sysplat.mic` NULL: the capability is not in the local pool then, and an app that needs it optionally gets `nil`. A simulated host provides it with a fake source (`gen_board.py --also-declare`, capability-gating.md).

## The speaker (`audio_speaker.c`)

`audio.speaker` plays a blob of type `audio/pcm16` that the running app holds (a recording of `audio.mic`, for one): `play` takes the handle, `stop` ends it, `set_volume` sets the volume (0 to 100), and the data point `ended` says why a playback that the app did not stop is over (`done`, `preempted`, `error`).
The driver is the board layer's (`ew_sysplat.speaker`: `play`, `stop`, `volume`, `state`; the sound is 16 kHz, 16 bit, mono, little endian, and nothing waits for it: the ui task asks `state` on its own turns, every 100 ms while something plays).

- **`play` takes the blob over.** The handle is single use, as it is after an upload: the bytes move from the blob table to the playback (`ew_blob_check_take`, `ew_blob_take`), so nothing that happens to the table meanwhile (a release, an upload that names the id, the end of the session) can free what the driver is reading. A second `play` of the same handle is `no_such_blob`. A blob that an upload is sending is `busy` (the bytes are about to belong to the Hub's call).
- **The bytes are freed when the playback is over**: it ended, `stop` was called, the session stopped (`ew_blob_session_end` calls `ew_speaker_drop`: an app that stops, a lock that replaces it) or the driver said it failed. `stop` returns after the driver has stopped reading.
- **One playback at a time**, and it belongs to the session that started it. The shell gives the volume a boot starts with (`ew_shell.speaker.volume`, 0 = 70); what `set_volume` or a `play` with `volume` sets stays until the next change and is not stored.
- **A line shared with the microphone** is the board layer's rule, not this file's: the driver answers `EW_SPK_BUSY` to `play` while a recording runs (`busy: a recording is going on`) and reports `EW_SPK_PREEMPTED` through `state` when a recording took the line (`ended` with `preempted`).
- **A blob that comes from the Hub** (a spoken answer that the host made) cannot be played yet: blobs only go to the Hub, never from it. Playing what the host makes needs a blob that a download fills, which is a piece of its own (the call that fills it, its permission, where the bytes land).
- **Lite streaming (nodes without on-device blob storage, e.g. AI Passport): no download-fill.** The node never holds a whole blob. Recording: the Hub polls `audio.mic/read` (~100 ms a chunk) and stages the bytes itself (`hub.blob` opened with size -1, committed with what arrived); the node publishes `level` (about once a second) and `ended` (max reached) as datapoints. Playback: the Hub sends `audio.speaker/chunk { seq, pcm }` (seq from 0, at most 8,192 bytes each); the node consumes each chunk straight into the speaker and keeps nothing, and reports `ended` (done) after the stream goes quiet. `audio.speaker/play` without `blob` only sets the volume and acknowledges. Recording while playing answers `busy`. Implemented in `firmware/node_core` (dispatch + `mic_*`/`speaker_*` platform methods); tested by `tests/test_node_audio.py` (node side) and the Hub simulation `tests/test_audio_stream.py` on the platform.

## The camera (`camera_still.c`)

`camera.still` makes one JPEG per shot (`image/jpeg`). A shot takes seconds and the driver owns a line that something else shares, so nothing waits: `take` starts it, the ui task asks the driver (`ew_sysplat.camera`: `start`, `state`, `result`, `release`) on every turn,
and when the picture is there it is copied into a blob (the room is asked for then, not when the shot starts: the size is not known before) and the app is told with `done`; `get` returns the handle. A shot that ends without a picture says why in `done` and in `get`.
It belongs to the session that started it, like a recording.

## Not covered

- Nothing is let go for the app: a handle that it neither passes on nor discards keeps its place and its bytes until the session ends. (A handle that Lua has collected is not noticed.)
- A blob is not a stream: nothing reads it while it is being made, and a call cannot take a blob that is still `FILLING`.
- The Hub's side of a call that names a handle is single-owner: a call with a handle that goes to a provider through a gate that rewrites arguments (`rpc_gates`) sees the bytes, because the handle is replaced before the gates run.
