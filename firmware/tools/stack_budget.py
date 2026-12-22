#!/usr/bin/env python3
"""stack_budget.py: does every callback that runs on a small shared task's stack fit in that stack? Checked on the linked firmware image, at build time.

Why this exists. A callback that an ESP-IDF service calls (an event handler on the default event loop, an esp_timer callback, a NimBLE host callback) runs on the
stack of that service's task, not on the stack of the task the product code is proud of. The default event task has 2304 bytes. A handler that keeps a few
arrays of scan results in its frame overflows it the first time the event comes, and the host simulator never notices because it does not model task stacks.

How it checks. For every callback named in the configuration the tool computes the worst stack depth that can be reached from it, on the image that is
really going to run: the sum of the frames along the deepest call path, plus the frames the service itself always has on the stack (`base`), plus a `margin`.
Both architectures of the ESP32 family are read, and the image says which one it is: on Xtensa (ESP32, S2, S3) a frame is the `entry a1, N` of the windowed ABI, on
RISC-V (C2, C3, C5, C6, C61, H2, P4) it is how far the function moves `sp` down, followed along its branches (the compiler gives an early return no frame, allocates a big one in
steps and puts cold code behind the epilogue). The call graph comes from the disassembly (`objdump -d`) of the ELF: direct calls, and calls whose target
the compiler loaded just before (from the literal pool on Xtensa, with `lui`/`auipc` on RISC-V: how it reaches a function in another section). The deepest path is printed, so a failure says which
function to look at. Measuring the image and not the source means the compiler's inlining is already in the answer.

Two choices keep the number meaningful. (1) The walk follows `levels` calls deep (default 10) and never enters a function twice on one path: the C library
and the heap are one tangled graph whose longest simple path is a one-time initialisation or an error path that the real call never takes, so an unbounded
walk reports thousands of bytes that no run uses; ten levels reach a `printf` and a `malloc` from any callback and no further. (2) The functions that never
return (abort, assert, the panic handler) end a path: the firmware is already dying there.

What it does not see (stated, not hidden):
  * a call through a pointer that is stored in memory. A pointer in a variable (a registered hook such as the log output function) is named in the report;
    say what it holds with `[[edge]] via = "<variable>"`. Other pointers (a vtable, a struct field) cannot be named: `[[edge]] from = "<function>"` adds
    the targets for that function; without one the path stops there (the report counts such calls on the worst path, so a path that is "too good" is visible);
  * interrupt and exception frames, and functions that are not in the ELF (ROM): `margin` is the allowance for the first, ROM code is small;
  * RISC-V: a frame whose size is only known at run time (a variable-length array, `alloca`). The functions on the path that have one are named (`dynamic` in the JSON).
So the number is a lower bound of the real depth, and a configuration that keeps `margin` generous stays honest.

Configuration (TOML), owned by the product, because only the product knows which callbacks it registers:

    margin = 192                                  # bytes kept free under the deepest path (default 192)
    levels = 10                                   # how many calls deep the walk goes (default 10)
    terminal = ["my_fatal_path"]                  # functions that never return to the caller (added to the built-in abort/panic list)

    [task.sys_evt]                                # the task whose stack the callbacks run on
    stack = "CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE"   # a number, or the name of an option in the build's sdkconfig (so the check follows the setting)
    base = ["esp_event_loop_run_task", "esp_event_loop_run"]   # frames always on that stack under a callback (their own frame only)
    callbacks = ["wifi_event"]                    # must exist in the image: a name that is not found is an error (a renamed function must not leave the check empty)
    optional = ["borrow_cb"]                      # present only in some images (the rescue image does not link every component); skipped when absent,
                                                  # required with --require-optional (the build of the full image)
    base_extra = 0                                # bytes the service keeps on the stack that no function names (an allowance, say where it comes from)

    [[edge]]                                      # what a pointer held in a variable points to
    via = "esp_log_vprint_func"
    to = ["vprintf"]
    [[edge]]                                      # or the targets of an indirect call that a function makes
    from = "some_dispatcher"
    to = ["handler_a", "handler_b"]

`--check-sources DIR...` is the other half: it reads the source folders for the callbacks that are registered with the services above (`esp_event_handler_register`,
`callback = fn` of an esp_timer, the NimBLE `sync_cb` / `reset_cb` / `access_cb` / the callback of `ble_gap_adv_start`) and fails when a function that is defined there
is not in the configuration, so a new callback cannot slip in without being checked. (A registered function that is not defined in these folders belongs to a library.) A folder below them
with a stack_budget.toml of its own (firmware/idf/kit) is left to that file; pass the folder itself to read it.

A name matches a function by its demangled name without the parameter list; `ns::name` and `name` both match `ns::(anonymous namespace)::name(int)`. A name
that matches several functions checks all of them. The exit code is 0 when everything fits, 1 when a callback does not, 2 when the input is not usable.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

try:
    import tomllib
except ImportError:  # pragma: no cover: Python < 3.11
    tomllib = None

DEFAULT_MARGIN = 192
DEFAULT_LEVELS = 10
# Failure paths that never return: whatever they call (panic printing, the core dump) runs when the firmware is already dying, not on the callback's budget.
BUILTIN_TERMINAL = ("abort", "__assert_func", "esp_system_abort", "panic_abort", "esp_panic_handler", "xt_unhandled_exception")

FUNC_RE = re.compile(r"^([0-9a-f]{8}) <(.+)>:$")
INS_RE = re.compile(r"^\s*([0-9a-f]+):\s+([a-z0-9_.]+)\s*(.*?)\s*$")
TARGET_RE = re.compile(r"<(.+?)(\+0x[0-9a-f]+)?>$")
L32R_RE = re.compile(r"^(a\d+),.*\([0-9a-f]{8} <(.+?)(\+0x[0-9a-f]+)?>\)$")
LOAD_RE = re.compile(r"^(a\d+),\s*(a\d+),")
FORMAT_RE = re.compile(r"file format elf32-(\w+)")
ARCH = {"xtensa": "xtensa", "littleriscv": "riscv"}                       # what objdump calls the format -> the name contract/chips.toml uses
ELF_MACHINE = {94: "xtensa", 243: "riscv"}
OBJDUMPS = {"xtensa": ("xtensa-esp32s3-elf-objdump", "xtensa-esp-elf-objdump", "xtensa-esp32-elf-objdump"), "riscv": ("riscv32-esp-elf-objdump",)}
RV_SYMBOL_RE = re.compile(r"<([^<>]+(?:<.*>)?[^<>]*)>$")                    # the `# 42002100 <name>` objdump adds to an address it worked out, or the target of a jump
RV_BRANCHES = {"beq", "bne", "blt", "bge", "bltu", "bgeu", "bgt", "ble", "bgtu", "bleu", "beqz", "bnez", "blez", "bgez", "bltz", "bgtz"}
RV_NO_DEST = {"sw", "sh", "sb", "fsw", "fsd", "nop", "fence", "fence.i", "ecall", "ebreak", "wfi", "unimp", "csrw", "csrs", "csrc", "csrwi", "csrsi", "csrci"}
RV_CALLER_SAVED = {"ra"} | {"a%d" % i for i in range(8)} | {"t%d" % i for i in range(7)}


class Problem(Exception):
    """The input is not usable (exit code 2)."""


class Func:
    __slots__ = ("name", "frame", "calls", "indirect", "via", "dynamic")

    def __init__(self, name):
        self.name = name
        self.frame = None   # None: no `entry` (not a windowed-ABI function: assembly, a leaf that keeps no frame)
        self.calls = []     # names of the functions it calls directly
        self.indirect = 0   # calls through a pointer the tool could not name at all
        self.via = []       # variables whose content it calls through (a registered hook)
        self.dynamic = False   # part of the frame has a size that only the running code knows (RISC-V: `sub sp,sp,reg`)


def parse_disassembly(lines, sizes=None):
    """{name: Func} from the text of `objdump -C -d`. Only the facts the check needs: the frame, the calls, the pointer calls of each function.
    `sizes` ({address: size} of the function symbols) keeps the parse inside each function: the literal pools between functions are data, and the
    disassembler shows data as instructions."""
    funcs = {}
    cur = None
    end = None
    loaded = {}   # register -> ("addr", symbol, offset): an address the latest `l32r` loaded; ("ptr", symbol, offset): a value loaded from that variable
    for raw in lines:
        line = raw.rstrip("\n")
        m = FUNC_RE.match(line)
        if m:
            cur = funcs.setdefault(m.group(2), Func(m.group(2)))
            size = (sizes or {}).get(int(m.group(1), 16))
            end = int(m.group(1), 16) + size if size else None
            loaded = {}
            continue
        if cur is None:
            continue
        m = INS_RE.match(line)
        if not m:
            continue
        if end is not None and int(m.group(1), 16) >= end:
            continue
        op, rest = m.group(2), m.group(3)
        if op == "entry":
            if cur.frame is None:
                cur.frame = int(rest.split(",")[1].strip(), 0)
        elif op == "l32r":
            mm = L32R_RE.match(rest)
            if mm:
                loaded[mm.group(1)] = ("addr", mm.group(2), mm.group(3))
            else:
                loaded.pop(rest.split(",")[0].strip(), None)
        elif op in ("l32i", "l32i.n"):
            mm = LOAD_RE.match(rest)
            if mm:
                src = loaded.get(mm.group(2))
                if src is not None and src[0] == "addr":
                    loaded[mm.group(1)] = ("ptr", src[1], None)
                else:
                    loaded.pop(mm.group(1), None)
        elif op in ("call0", "call4", "call8", "call12"):
            mm = TARGET_RE.search(rest)
            if mm and not mm.group(2):
                cur.calls.append(mm.group(1))
            else:
                cur.indirect += 1   # the target is inside another function: a function that has no symbol of its own, so its frame is unknown
        elif op in ("callx0", "callx4", "callx8", "callx12"):
            kind = loaded.get(rest.strip())
            if kind is None:
                cur.indirect += 1
            elif kind[0] == "addr":
                if kind[2] is None:   # a function's address is the symbol itself, not somewhere inside it; a data symbol is dropped later (it is not a function)
                    cur.calls.append(kind[1])
                else:
                    cur.indirect += 1
            else:
                cur.via.append(kind[1])
        elif op == "j":   # a tail jump into another function is a call (a jump inside the function targets <self+0x..>)
            mm = TARGET_RE.search(rest)
            if mm and not mm.group(2) and mm.group(1) != cur.name:
                cur.calls.append(mm.group(1))
    return funcs


def architecture(lines):
    """"xtensa" or "riscv", from the "file format" line objdump starts with. A text without that line is read as Xtensa (what this tool knew first)."""
    for line in lines[:20]:
        m = FORMAT_RE.search(line)
        if m:
            arch = ARCH.get(m.group(1).split("_")[0])
            if arch is None:
                raise Problem("the image is %s: this check knows Xtensa and RISC-V (the ESP32 family)" % m.group(1))
            return arch
    return "xtensa"


def split_functions(lines, sizes=None):
    """[(name, [(address, op, operands), ...])] of a disassembly; `sizes` as in parse_disassembly."""
    out, end = [], None
    for raw in lines:
        m = FUNC_RE.match(raw.rstrip("\n"))
        if m:
            size = (sizes or {}).get(int(m.group(1), 16))
            end = int(m.group(1), 16) + size if size else None
            out.append((m.group(2), []))
            continue
        m = INS_RE.match(raw) if out else None
        if m and (end is None or int(m.group(1), 16) < end):
            out[-1][1].append((int(m.group(1), 16), m.group(2), m.group(3)))
    return out


def _rv_symbol(rest):
    """(symbol, inside) of the address in an operand text: `# 40389366 <esp_log+0x4>` is ("esp_log", True); (None, False) when objdump names none."""
    m = RV_SYMBOL_RE.search(rest)
    if not m:
        return None, False
    name, _, off = m.group(1).rpartition("+0x")
    if name and re.fullmatch(r"[0-9a-f]+", off):
        return name, True
    return m.group(1), False


def _rv_imm(text):
    try:
        return int(text, 0)
    except ValueError:
        return None


def _rv_constants(body):
    """{index: value} of the register an `add sp,sp,reg` uses, for a frame that does not fit an immediate (`li t0,-N`, or `lui t0,X` and `addi t0,t0,Y`): the value the register has there."""
    known, out = {}, {}
    for i, (_, op, rest) in enumerate(body):
        a = [x.strip() for x in rest.split("#")[0].split(",")]
        if op == "li" and len(a) == 2:
            known[a[0]] = _rv_imm(a[1])
        elif op == "lui" and len(a) == 2:
            v = _rv_imm(a[1])
            known[a[0]] = None if v is None else ((v << 12) & 0xFFFFFFFF) - ((v & 0x80000) << 13)
        elif op == "addi" and len(a) == 3 and a[0] != "sp":
            base, imm = known.get(a[1]), _rv_imm(a[2])
            known[a[0]] = None if base is None or imm is None else base + imm
        elif op in ("add", "sub") and a[:2] == ["sp", "sp"] and len(a) == 3:
            out[i] = known.get(a[2])
        elif op not in RV_NO_DEST and op not in RV_BRANCHES and a:
            known.pop(a[0], None)
    return out


def _rv_frame(body):
    """(deepest `sp` movement in bytes, {index: depth before the instruction}, dynamic) of one function: every path is followed from the first instruction, so paths that exclude each other are not added up.
    A path ends at a call that never returns (an assert): the code behind it belongs to another path, with another depth."""
    at = {addr: i for i, (addr, _, _) in enumerate(body)}
    constants = _rv_constants(body)
    depth_at, todo, deepest, dynamic, visits = {}, [(0, 0)], 0, False, {}
    while todo:
        i, depth = todo.pop()
        while i < len(body) and depth > depth_at.get(i, -1) and visits.get(i, 0) < 2:
            # In compiled code every place has one depth. A place that is reached again deeper was reached through a call that never returns and that nobody told us about: the deeper value counts, once, so that a
            # loop around such a call ends too.
            depth_at[i] = depth
            visits[i] = visits.get(i, 0) + 1
            _, op, rest = body[i]
            args = [x.strip() for x in rest.split("#")[0].split(",")]
            move = 0
            if op == "addi" and args[:2] == ["sp", "sp"] and len(args) == 3:
                move = -(_rv_imm(args[2]) or 0)
            elif op in ("add", "sub") and args[:2] == ["sp", "sp"]:
                v = constants.get(i)
                if v is None:
                    dynamic = True
                else:
                    move = -v if op == "add" else v
            elif op == "cm.push":
                move = -(_rv_imm(args[-1]) or 0)
            elif op == "cm.pop":
                move = -(_rv_imm(args[-1]) or 0)
            depth = max(0, depth + move)
            deepest = max(deepest, depth)
            if op in ("ret", "mret", "jr", "cm.popret", "cm.popretz", "cm.jt", "unimp", "ebreak"):
                if op in ("jr", "cm.jt"):                              # a jump table: the cases are the code that nothing else reaches; they run with this frame
                    todo.extend((k, depth) for k in range(len(body)) if k not in depth_at and body[k - 1][1] in ("ret", "j", "jr", "cm.popret", "cm.popretz"))
                break
            if op in ("jal", "jalr", "call") and _rv_symbol(rest)[0] in BUILTIN_TERMINAL:
                break
            if op == "j" or op in RV_BRANCHES:
                m = re.search(r"\b([0-9a-f]+) <", rest)
                target = at.get(int(m.group(1), 16)) if m else None
                if op == "j":
                    if target is None:
                        break
                    i = target
                    continue
                if target is not None:
                    todo.append((target, depth))
            i += 1
    return deepest, depth_at, dynamic


def parse_riscv(lines, sizes=None):
    """parse_disassembly for RISC-V."""
    funcs = {}
    for name, body in split_functions(lines, sizes):
        f = funcs.setdefault(name, Func(name))
        deepest, depth_at, dynamic = _rv_frame(body)
        f.dynamic = f.dynamic or dynamic
        if deepest or f.frame is None:
            f.frame = max(f.frame or 0, deepest) or None
        loaded = {}                                                     # register -> ("addr", symbol, inside) an address; ("ptr", symbol, inside) the value of that variable
        for i, (_, op, rest) in enumerate(body):
            args = [x.strip() for x in rest.split("#")[0].split(",")]
            symbol, inside = _rv_symbol(rest)
            leaves = op in ("jal", "jalr", "j", "jr", "tail", "call")
            if not leaves and op not in RV_BRANCHES:
                if op in RV_NO_DEST or not args or not args[0]:
                    continue
                if op == "addi" and symbol is not None:
                    loaded[args[0]] = ("addr", symbol, inside)
                elif op == "lw" and symbol is not None:
                    loaded[args[0]] = ("ptr", symbol, inside)
                elif op == "mv" and args[1] in loaded:
                    loaded[args[0]] = loaded[args[1]]
                else:
                    loaded.pop(args[0], None)
                continue
            if symbol is not None:                                      # a near or far call, a tail call, a branch into another function; a jump inside the function targets <self+0x..>
                if symbol != name:
                    if inside:
                        f.indirect += 1                                 # the middle of another function: a function without a symbol of its own, its frame is unknown
                    else:
                        f.calls.append(symbol)
                elif op in ("jal", "jalr") and not inside:
                    f.calls.append(symbol)
            elif op in ("jalr", "jr"):
                reg = re.sub(r"^-?\d*\((\w+)\)$", r"\1", args[-1])
                kind = loaded.get(reg)
                if op == "jr" and (kind is None or kind[0] != "addr") and depth_at.get(i, 0) > 0:
                    pass                                                # the frame is still there: the jump table of a switch, not a tail call
                elif kind is None or kind[2]:
                    f.indirect += 1
                elif kind[0] == "addr":
                    f.calls.append(kind[1])
                else:
                    f.via.append(kind[1])
            if op in ("jal", "jalr", "call"):
                for reg in RV_CALLER_SAVED:
                    loaded.pop(reg, None)
    return funcs


def short_names(name):
    """The spellings a configuration may use for a demangled function name: with its namespaces, and without them, the parameter list removed."""
    base = name
    depth = 0
    for i in range(len(name) - 1, -1, -1):   # drop the trailing "(params)" and any " const" after it
        c = name[i]
        if c == ")":
            depth += 1
        elif c == "(":
            depth -= 1
            if depth == 0 and not name.startswith("(anonymous namespace)", i):
                base = name[:i]
                break
    base = re.sub(r"\s+(const|volatile)$", "", base)
    out = {name, base}
    for spelling in (name, base):   # the qualified name, the plain name; with the parameter list too, to tell overloads apart: `on_sync(timeval*)`
        parts = spelling.split("::")
        for i in range(len(parts)):
            out.add("::".join(parts[i:]))
    out.discard("")
    return out


class Graph:
    def __init__(self, funcs, edges=(), terminal=(), levels=DEFAULT_LEVELS):
        self.funcs = funcs
        self.levels = levels
        self.index = {}
        for n in funcs:
            for s in short_names(n):
                self.index.setdefault(s, []).append(n)
        self.by_from, self.by_via = {}, {}
        for e in edges:
            if "via" in e:
                self.by_via.setdefault(e["via"], []).extend(e["to"])
            else:
                for src in self.find(e["from"]):
                    self.by_from.setdefault(src, []).extend(e["to"])
        self.terminal = set()
        for t in tuple(BUILTIN_TERMINAL) + tuple(terminal):
            self.terminal.update(self.find(t))
        self._memo, self._callees, self._bounds = {}, {}, {}

    def find(self, name):
        return list(self.index.get(name, ()))

    def frame(self, name):
        f = self.funcs.get(name)
        return (f.frame or 0) if f else 0

    def callees(self, f):
        """The functions `f` can call: its direct calls, and the targets the configuration gives for its pointer calls."""
        out = set(c for c in f.calls if c in self.funcs)
        for c in self.by_from.get(f.name, ()):
            out.update(self.find(c))
        for v in f.via:
            for c in self.by_via.get(v, ()):
                out.update(self.find(c))
        return sorted(out)

    def depth(self, name):
        """(bytes, [function:frame, ...], pointer calls that were not followed) of the deepest path from `name`, `levels` calls deep, never twice through one function. Of paths that are equally deep: the first in the
        order of the names."""
        if name not in self._memo:
            self._memo[name] = self._walk(name, self.levels, (), 0) if name in self.funcs else (0, [], 0)
        return self._memo[name]

    def _next(self, name):
        """The callees a path can go on to: not the function itself, and nothing that never returns."""
        if name not in self._callees:
            self._callees[name] = [] if name in self.terminal else [c for c in self.callees(self.funcs[name]) if c != name and c not in self.terminal]
        return self._callees[name]

    def _bound(self, name, levels):
        """No path from `name` is deeper than this: the deepest one that may go through a function twice. Cheap, because it does not depend on how the walk came here."""
        key = (name, levels)
        if key not in self._bounds:
            self._bounds[key] = self.frame(name) + (max((self._bound(c, levels - 1) for c in self._next(name)), default=0) if levels > 0 else 0)
        return self._bounds[key]

    def _walk(self, name, levels, stack, need):
        """The deepest path from `name` that avoids `stack`; None when it is not at least `need` bytes deep. The number of simple paths grows exponentially with `levels` (a RISC-V image has a denser graph than
        an Xtensa one: hours), so what cannot reach the best path so far is not walked: the callee with the highest bound goes first, and most of the others are then out."""
        f = self.funcs[name]
        frame = f.frame or 0
        best, best_at = (0, [], 0), -1                   # (bytes, path, unfollowed) of the callee's part, and which callee it is
        if levels > 0:
            order = [(-self._bound(c, levels - 1), i, c) for i, c in enumerate(self._next(name)) if c not in stack]
            for bound, i, c in sorted(order):
                want = max(best[0] + (0 if best_at > i else 1), need - frame)       # as deep as the best one counts only for a callee that comes before it
                if -bound < want:
                    if -bound < max(best[0], need - frame):
                        break                            # sorted: nobody after this one can either
                    continue
                d = self._walk(c, levels - 1, stack + (name,), want)
                if d is not None:
                    best, best_at = d, i
        if frame + best[0] < need:
            return None
        return frame + best[0], ["%s:%d" % (name, frame)] + best[1], f.indirect + sum(1 for v in f.via if v not in self.by_via) + best[2]


def resolve_stack(value, sdkconfig):
    if isinstance(value, int):
        return value
    if isinstance(value, str) and value.startswith("CONFIG_"):
        if sdkconfig is None:
            raise Problem("the stack of a task is the option %s: pass --sdkconfig <the build's sdkconfig>" % value)
        with open(sdkconfig, encoding="utf-8") as f:
            for line in f:
                m = re.match(r"^%s=(\d+)\s*$" % re.escape(value), line)
                if m:
                    return int(m.group(1))
        raise Problem("%s is not set in %s" % (value, sdkconfig))
    raise Problem("a task's `stack` is a number or the name of an sdkconfig option (CONFIG_...), not %r" % (value,))


def check(graph, config, sdkconfig=None, require_optional=False):
    """The result per callback: a list of dicts (task, callback, function, frames, base, margin, need, stack, ok, path, indirect) and a list of notes."""
    margin = int(config.get("margin", DEFAULT_MARGIN))
    rows, notes = [], []
    tasks = config.get("task")
    if not isinstance(tasks, dict) or not tasks:
        raise Problem("the configuration has no [task.<name>] table: there is nothing to check")
    for tname, t in tasks.items():
        stack = resolve_stack(t.get("stack"), sdkconfig)
        callbacks = list(t.get("callbacks", []))
        optional = [] if require_optional else list(t.get("optional", []))
        callbacks += list(t.get("optional", [])) if require_optional else []
        if not callbacks and not optional:
            raise Problem("task %s lists no callbacks" % tname)
        present = []
        for cb in callbacks + optional:
            found = graph.find(cb)
            if found:
                present.append((cb, found))
            elif cb in optional:
                notes.append("task %s: %s is not in this image (optional)" % (tname, cb))
            else:
                raise Problem("task %s: the callback %r is not in the image (renamed, removed, or optimised away? the configuration must follow the code)" % (tname, cb))
        if not present:   # nothing of this task is in the image (the component is not linked): there is no stack to check, and its base functions are not there either
            continue
        base = 0
        for b in t.get("base", []):
            found = graph.find(b)
            if not found:
                raise Problem("task %s: the base function %r is not in the image" % (tname, b))
            base += max(graph.frame(n) for n in found)
        base += int(t.get("base_extra", 0))
        for cb, found in present:
            for fn in found:
                d = graph.depth(fn)
                need = base + d[0] + margin
                rows.append({"task": tname, "callback": cb, "function": fn, "frames": d[0], "base": base, "margin": margin, "need": need, "stack": stack,
                             "ok": need <= stack, "path": d[1], "indirect": d[2],
                             "dynamic": [n for n in (p.rsplit(":", 1)[0] for p in d[1]) if graph.funcs[n].dynamic]})
    return rows, notes


REGISTRATIONS = (
    re.compile(r"esp_event_handler(?:_instance)?_register(?:_with)?\s*\(\s*[^,;]+,\s*[^,;]+,\s*&?\s*(\w+)\s*,"),   # the default event loop
    re.compile(r"\bcallback\s*=\s*&?\s*(\w+)\s*[,;}]"),                                                           # esp_timer_create_args_t
    re.compile(r"\b(?:sync_cb|reset_cb|access_cb)\s*=\s*&?\s*(\w+)\s*[,;}]"),                                         # NimBLE host and GATT
    re.compile(r"ble_gap_(?:adv_start|connect|disc|ext_adv_start)\s*\([^;]*?,\s*&?(\w+)\s*,\s*[\w:]+\s*\)\s*;"),    # NimBLE GAP events
)


def source_files(dirs):
    """The C and C++ files of these folders. A folder below them that has a stack_budget.toml of its own (the kit) is checked with that one: a board that builds it passes the folder by name."""
    for d in dirs:
        for root, subdirs, files in os.walk(d):
            if root != d and "stack_budget.toml" in files:
                subdirs[:] = []
                continue
            subdirs[:] = [x for x in subdirs if x not in ("build", ".git", "managed_components")]
            for f in sorted(files):
                if f.endswith((".c", ".cpp", ".cc", ".h", ".hpp")):
                    yield os.path.join(root, f)


def registered_callbacks(dirs):
    """{name: [files]} of the functions that are registered as callbacks in these source folders and defined in them (a library's function is not our frame)."""
    texts = {}
    for path in source_files(dirs):
        with open(path, encoding="utf-8", errors="replace") as f:
            texts[path] = f.read()
    found = {}
    for path, text in texts.items():
        for pat in REGISTRATIONS:
            for m in pat.finditer(text):
                found.setdefault(m.group(1), set()).add(path)
    out = {}
    for name, paths in found.items():
        define = re.compile(r"(?m)^[^\n;]*\b%s\s*\([^;{}]*\)\s*(?:const\s*|noexcept\s*)*\{" % re.escape(name))
        if any(define.search(t) for t in texts.values()):
            out[name] = sorted(paths)
    return out


def listed_names(config):
    """The plain names (no namespace, no parameter list) the configuration checks."""
    names = set()
    for t in (config.get("task") or {}).values():
        for n in list(t.get("callbacks", [])) + list(t.get("optional", [])):
            names.add(re.sub(r"\(.*\)\s*$", "", n).split("::")[-1].strip())
    return names


def unlisted_callbacks(config, dirs):
    listed = listed_names(config)
    return {n: p for n, p in sorted(registered_callbacks(dirs).items()) if n not in listed}


def tool_beside(objdump, name):
    """binutils' `objcopy`/`nm` that sit next to the given objdump (the toolchain's own: same prefix)."""
    base = os.path.basename(objdump)
    if "objdump" not in base:
        raise Problem("cannot find %s next to %s (the objdump has to be a toolchain's own, xtensa-...-objdump or riscv32-esp-elf-objdump)" % (name, objdump))
    cand = os.path.join(os.path.dirname(objdump), base.replace("objdump", name))
    if not os.path.exists(cand):
        found = shutil.which(base.replace("objdump", name))
        if not found:
            raise Problem("%s not found next to %s" % (name, objdump))
        return found
    return cand


def disassemble(objdump, elf):
    """(lines, sizes) of the image. The Xtensa disassembler consults the image's `.xt.prop` table to tell literal data from code, and for part of the code
    of a linked image that table says data (a callback of a component built with section-local literals was shown as raw words): a copy without that
    table, and without debug information, is disassembled instead; the function symbols' sizes then keep the parse out of the literal pools."""
    objcopy, nm = tool_beside(objdump, "objcopy"), tool_beside(objdump, "nm")
    with tempfile.TemporaryDirectory(prefix="stack-budget-") as tmp:
        plain = os.path.join(tmp, "image.elf")
        for cmd in ([objcopy, "-R", ".xt.prop", "--strip-debug", elf, plain], ):
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
            if r.returncode != 0:
                raise Problem("%s failed: %s" % (os.path.basename(cmd[0]), r.stderr.strip()[-300:]))
        try:
            dis = subprocess.run([objdump, "-C", "-d", "--no-show-raw-insn", plain], capture_output=True, text=True, timeout=600)
            syms = subprocess.run([nm, "-C", "-S", "--defined-only", plain], capture_output=True, text=True, timeout=600)
        except (OSError, subprocess.SubprocessError) as e:
            raise Problem("%s failed: %s" % (objdump, e)) from None
    if dis.returncode != 0:
        raise Problem("%s failed: %s" % (objdump, dis.stderr.strip()[-300:]))
    sizes = {}
    for line in syms.stdout.splitlines():
        parts = line.split(None, 3)
        if len(parts) == 4 and parts[2] in ("t", "T", "w", "W"):
            try:
                addr, size = int(parts[0], 16), int(parts[1], 16)
            except ValueError:
                continue
            sizes[addr] = max(size, sizes.get(addr, 0))
    return dis.stdout.splitlines(), sizes


def elf_architecture(elf):
    """"xtensa" or "riscv" from the header of the ELF file."""
    try:
        with open(elf, "rb") as f:
            head = f.read(20)
    except OSError as e:
        raise Problem("cannot read %s: %s" % (elf, e)) from None
    machine = int.from_bytes(head[18:20], "little") if head[:4] == b"\x7fELF" and len(head) == 20 else None
    if machine not in ELF_MACHINE:
        raise Problem("%s is not an ELF image of an Xtensa or RISC-V chip" % elf)
    return ELF_MACHINE[machine]


def find_objdump(given, arch="xtensa"):
    names = OBJDUMPS[arch]
    for cand in (given, os.environ.get("OBJDUMP")) + names:
        if cand and (os.path.isfile(cand) or shutil.which(cand)):
            return cand if os.path.isfile(cand) else shutil.which(cand)
    raise Problem("no objdump for %s: pass --objdump <path> (ESP-IDF's toolchain has %s)" % ("Xtensa" if arch == "xtensa" else "RISC-V", names[0]))


def render(rows, notes, verbose):
    out = []
    for r in rows:
        mark = "ok  " if r["ok"] else "FAIL"
        out.append("%s %-10s %-34s %5d of %5d bytes  (frames %d + task base %d + margin %d)" % (mark, r["task"], r["callback"], r["need"], r["stack"], r["frames"], r["base"], r["margin"]))
        if not r["ok"] or verbose:
            out.append("       deepest path: " + " > ".join(r["path"][:12]) + (" > ..." if len(r["path"]) > 12 else ""))
            if r["dynamic"]:
                out.append("       the frame of %s has a part whose size is only known at run time: it is not in the number" % ", ".join(r["dynamic"]))
            if r["indirect"]:
                out.append("       %d call(s) on that path go through a pointer the tool did not follow (declare what it holds with [[edge]] if it matters)" % r["indirect"])
        if not r["ok"]:
            out.append("       over the budget by %d bytes: keep large arrays out of the callback's frame (work in a buffer that has an owner, or hand the work to a task with a stack of its own); a bigger task stack only hides it" % (r["need"] - r["stack"]))
    out.extend("note: " + n for n in notes)
    return "\n".join(out)


def load_config(path):
    if tomllib is None:
        raise Problem("Python 3.11 or newer is needed (tomllib)")
    try:
        with open(path, "rb") as f:
            return tomllib.load(f)
    except (OSError, ValueError) as e:
        raise Problem("cannot read the configuration %s: %s" % (path, e)) from None


def analyse(lines, config, sdkconfig=None, sizes=None, require_optional=False):
    arch = architecture(lines)
    funcs = parse_riscv(lines, sizes) if arch == "riscv" else parse_disassembly(lines, sizes)
    if not any(f.frame is not None for f in funcs.values()):
        raise Problem("no function with a stack frame in the image: is it a linked RISC-V firmware?" if arch == "riscv"
                      else "no `entry` instruction in the image: an Xtensa image (ESP32, ESP32-S2, ESP32-S3) uses the windowed ABI")
    edges = list(config.get("edge", []))
    for e in edges:
        if "to" not in e or ("from" in e) == ("via" in e):
            raise Problem("an [[edge]] needs `to` and exactly one of `from` (a function) or `via` (a variable)")
    graph = Graph(funcs, edges, config.get("terminal", []), int(config.get("levels", DEFAULT_LEVELS)))
    return check(graph, config, sdkconfig, require_optional)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Check that callbacks running on a small shared task's stack fit in it (see the module docstring).")
    ap.add_argument("--check-sources", nargs="+", metavar="DIR", help="fail when a callback registered in these source folders is not in the configuration (no image needed)")
    ap.add_argument("--elf", help="the linked firmware image")
    ap.add_argument("--disasm", help="the text of `objdump -C -d --no-show-raw-insn` instead of --elf (tests)")
    ap.add_argument("--config", required=True, help="the product's stack budget file (TOML)")
    ap.add_argument("--sdkconfig", help="the build's sdkconfig (for a `stack` given as an option name)")
    ap.add_argument("--objdump", help="the toolchain's objdump for the image's architecture (default: $OBJDUMP, then the ESP-IDF toolchain's on PATH)")
    ap.add_argument("--require-optional", action="store_true", help="the image has every component: the `optional` callbacks must be there too (the main image; the rescue image leaves this off)")
    ap.add_argument("-v", "--verbose", action="store_true", help="print the deepest path of every callback, not only of the failing ones")
    ap.add_argument("--json", action="store_true", help="print the result as JSON")
    a = ap.parse_args(argv)
    sys.setrecursionlimit(20000)
    try:
        config = load_config(a.config)
        if a.check_sources:
            missing = unlisted_callbacks(config, a.check_sources)
            for name, paths in missing.items():
                print("stack_budget: the callback %s is registered in %s and is not in %s: say which task's stack it runs on" % (name, ", ".join(paths), a.config), file=sys.stderr)
            if not (a.elf or a.disasm):
                if not missing:
                    print("stack_budget: every registered callback is in the configuration")
                return 1 if missing else 0
        sizes = None
        if a.disasm:
            with open(a.disasm, encoding="utf-8", errors="replace") as f:
                lines = f.read().splitlines()
        elif a.elf:
            lines, sizes = disassemble(find_objdump(a.objdump, elf_architecture(a.elf)), a.elf)
        else:
            raise Problem("pass --elf (or --disasm, or --check-sources)")
        rows, notes = analyse(lines, config, a.sdkconfig, sizes, a.require_optional)
    except Problem as e:
        print("stack_budget: %s" % e, file=sys.stderr)
        return 2
    bad = [r for r in rows if not r["ok"]]
    if a.json:
        print(json.dumps({"ok": not bad, "rows": rows, "notes": notes}, indent=1))
    else:
        print(render(rows, notes, a.verbose))
        print("stack_budget: %d callback(s) checked, %d over budget" % (len(rows), len(bad)))
    return 1 if (bad or (a.check_sources and missing)) else 0


if __name__ == "__main__":
    sys.exit(main())
