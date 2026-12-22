# Vendored Lua

- Version: Lua 5.4.8
- Source: https://www.lua.org/ftp/lua-5.4.8.tar.gz
- sha256: `4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae`
- License: MIT (full text in `LICENSE`, the original readme in `README.upstream`)
- Included: the core and the standard libraries under `src/`, **without** `lua.c` and `luac.c`: the SDK has its own hosts, `runtime/rt_core.c` (portable core),
  `runtime/rt_linux.c` (Linux) and `firmware/idf/common/ew_runtime` (devices). `liolib`, `loslib`, `ldblib` and `loadlib` are in the folder, but `weave-rt`
  does not open them (sandbox).

## Our changes

Three, marked `edgeweave:` in the source. They must be applied again when the version changes (the first one is built into Lua 5.5 and is not needed there).

- **The bytecode of built-in libraries runs from flash.** `lua_load` has one more mode, `"B"`: the instructions of a function point into the buffer of the caller
  instead of being copied. The buffer must be aligned to 4 bytes and must live longer than the function. Instructions in the bytecode are therefore padded to
  4 bytes and the format number is 1 instead of 0, so files of the official `luac` are refused. `load` and `loadfile` called from Lua cannot use `"B"`.
  Files: `ldump.c`, `lundump.c`, `lundump.h`, `ldo.c`, `lfunc.c`, `lobject.h`, `lbaselib.c`; test: `tests/c/lua_flash_test.c`.
- **The C stack is checked by address.** `lua_setcstackend(L, end)` tells Lua the lowest address the C stack of this task may use. Every nested call, coroutine and
  parser level compares with it, and raises the existing error `C stack overflow` when it is nearly used up. The original only counts levels
  (`LUAI_MAXCCALLS`, 200), which needs more than 100 KB, so on the small task stack of a small chip an app with deep recursion crashed the device. Without the call
  Lua behaves like the original. Files: `lua.h`, `lstate.h`, `lstate.c`, `ldo.c`; test: `TheStackOfTheTaskEnds` in `tests/test_solo.py`.
- **One meter for the work of the whole state.** `lua_setmeter(L, f, step)` gives Lua a function that is called after each `step` instructions, whichever coroutine runs
  them, and by the library functions for the work of loops of their own: `table.move`, `insert`, `remove`, `concat`, `unpack` and `sort`, `string.rep`, a pattern match and
  a plain `string.find`, which an argument, a metamethod or a pattern can make as long as it likes while no instruction of the program runs. `f` can end the program: the
  value it leaves is raised as an error that no message handler sees. The count hook of the original cannot do this job: it belongs to one coroutine, it is off while a hook
  raises (so not in the handler of `xpcall` and not in the `__close` functions of a coroutine that died of it), and it never sees the loops of the library. `lua_meterstep`
  changes the step for all coroutines at once. Without a meter Lua behaves like the original.
  Files: `lua.h`, `lstate.h`, `lstate.c`, `ldebug.h`, `ldebug.c`, `ltablib.c`, `lstrlib.c`; tests: `EveryPlaceTheAppsCodeRuns` and `WorkTheLimitDidNotSee` in
  `tests/test_rt_sandbox.py`.
