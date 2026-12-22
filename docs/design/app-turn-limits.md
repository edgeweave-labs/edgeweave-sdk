# How a turn of an app ends

An app is code somebody else wrote, and the runtime calls it: the main program, a timer, a callback. One such stretch, until the app has nothing more to do now, is a turn. This page says what ends a turn that does
not end by itself, and what the rest of the app keeps when that happens.

Two earlier versions listed the places where an app can spend time and gave each its own check. Each review found places that were not on the list. This version has no list: it names who promises what, and
counts at the few points that all work passes through.

## Two layers

| | Inner layer: the meter (`runtime/rt_core.c`) | Outer layer |
| --- | --- | --- |
| For | An app with an ordinary mistake: an endless loop, a runaway pattern. It ends cleanly, with the reason and the line, and the app goes on | The guarantee: whatever the app found, the device or the Hub comes back |
| How | Counts work, and raises an error in the code of the app | Does not need the thread of the app at all |
| May miss something | Yes. A hole costs one app its process, or its user a restart | No |

**On the Hub** the outer layer is a timer of the kernel in `weave-rt`, on the CPU time of the process, set in C around each turn: twice the limit of a turn plus 5 s. When it fires, the signal handler writes the reason to
stderr and ends the process (status 70). The Hub is the parent: it sees the process end, writes `app_exit` with the status and the last lines of stderr, and takes the app off the list. Nothing in the Hub changes for this.
The other way, the Hub asking `weave-rt` for a sign of life, was not taken: it measures the clock on the wall, so a busy computer or a Hub that is slow to read would end apps that did nothing wrong (the very mistake
described under "Time" below), and it needs a second protocol.

**On a device with keys** the outer layer is there already: the power key. On the Metalio it is read by the `input` task and judged by the `power` task. Neither waits for the task that runs apps, and an app that
computes holds none of their locks, so holding the key switches the device off; it starts again on its home screen, without the app. There is no second mechanism. (The key combination of `rescue.c` does not cover
this: it counts only in the first ten seconds after a start and is judged by the task that hangs. The task watchdog of ESP-IDF only prints.) A board for the system layer must keep this property: some key that ends
everything, judged outside the ui task.

**On a device with one app and no keys** (`ew_solo`) there is only the plug, and the app starts again with it. The inner layer has to do there. Whether such a device should restart by its watchdog, and leave out an app
that hung, is open.

## The inner layer counts at common points

One count for the whole Lua state, in units of about one instruction of the VM. After each 1000 units the runtime is asked whether the turn may go on.

| Point | Units |
| --- | --- |
| Each instruction of the VM (`luaG_traceexec`) | 1 |
| Each call of a C function, from wherever (`precallC`) | 1 |
| Each step along a chain of `__call` (`tryfuncTM`) | 1, and 1 for each 8 arguments moved |
| Each allocation (the allocator of the state) | 1 for each 64 bytes; one that is refused: 1 for each 64 bytes in use, as a full collection follows |
| Loops of the table and string functions | 1 for each step; in a pattern 1 for each step and for each 8 bytes looked at, the text of the set included |
| Encoding a value to send; compiling a module | 1 for each value; 1 for each 4 bytes of source |

The rule behind it: **a unit costs at most one pass over one value that the app holds.** So what is between two questions is bounded by the memory limit, and only a loop around such passes has to count. A new library
function that has a pass inside a loop tells `lua_meter`; anything else needs nothing.

## What the app keeps: the scheduler and the app do not share a thread

1. The code of an app runs in coroutines. The scheduler of `weave.lua` runs on the main thread, and nothing of the app runs there: it reads no table that the app can reach, calls no global that the app can replace,
   and the text of an error is made in a coroutine too.
2. **The meter raises only in coroutines, never on the main thread.** So no limit cuts the scheduler in half.
3. All that is to run is in one of three linked lists: ready, sleeping, waiting for a reply. An entry is made before it is needed, and one assignment puts it in or takes it out. A change is made or it is not,
   also in `weave.every`, which runs in the coroutine of the app. A full memory does not cut the scheduler in half either: in Lua even the call of a function may need memory, so the runtime has 64 KB of its own beyond the
   limit of the app (`OWN_ROOM`). The code of the app never runs with it (`P.resume`, `P.close`), a message becomes values without it, and what the scheduler makes for the app to keep (an entry for an event, a
   coroutine) it makes only while the app is within its limit (`P.fits`). `tests/test_rt_scheduler.py` lets the memory be full from each allocation of the scheduler on. What is left is a device whose memory is really
   gone, not only the share of the app: that is an error like any other there, and it stops the app.
4. The scheduler takes one entry at a time and asks before each whether the turn is over. If it is, the rest stays in the lists and runs in the next turn: other timers, a sleeping main program, the second subscriber of
   the same event.
5. The limit counts from the start of each entry, so a callback is ended for what it did itself. A turn is over when all of it together has used the limit. A turn is therefore at most two limits long.
6. The runtime reports the end, not the app: once, even if the code caught the error or yielded out of it. The coroutine is dropped. A timer of `weave.every` goes on, as after any other error.
7. A coroutine that fails without being ended is closed: its `<close>` variables run, in every kind of callback, within the same limits. They cannot wait there (no `weave.sleep`, no call). After an end by the limit nothing of
   the app runs any more in that turn, so they do not run either.
8. A built-in module that is loaded at its first use (`weave.ui`, the page layouts) and is cut off in the middle is as if the load had not begun: the next use loads it.

## Time

The limit of the Hub was called CPU time and measured the clock on the wall. An app that wrote while the Hub was not reading, or on a busy computer, was ended for waiting. It is now the CPU time of the thread
(`rt_platform.cpu`, `CLOCK_THREAD_CPUTIME_ID` in `weave-rt`). Waiting costs nothing. A device counts units only, as before.

## The test makes its own cases

`tests/test_rt_limits.py` asks the running sandbox which functions an app can reach, and puts them together: every function, with every kind of large or awkward value, and with objects whose metamethods are functions of the
libraries, in an endless loop. For each case it checks that the turn ends within a fixed amount of CPU time, that it is reported once, and that a timer due in the same turn, a sleeping main program and a second subscriber
are still there in the next one. A function that is added later is in the test without anybody adding it.

A second part has no limit of time, as on a device: one loop for each kind of work, over something large, has to end by its units alone in a few seconds. It notices when allocations, refusals, compiling, encoding or
calls of C functions stop counting, which a limit of time hides.
