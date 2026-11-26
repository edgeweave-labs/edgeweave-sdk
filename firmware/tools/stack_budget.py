#!/usr/bin/env python3
"""stack_budget.py: does every callback that runs on a small shared task's stack fit in that stack? Checked on the linked firmware image, at build time.

Why this exists. A callback that an ESP-IDF service calls (an event handler on the default event loop, an esp_timer callback, a NimBLE host callback) runs on the
stack of that service's task, not on the stack of the task the product code is proud of. The default event task has 2304 bytes. A handler that keeps a few
arrays of scan results in its frame overflows it the first time the event comes, and the host simulator never notices because it does not model task stacks.

How it checks. For every callback named in the configuration the tool computes the worst stack depth that can be reached from it, on the image that is
really going to run: the sum of the frames (the `entry a1, N` of the Xtensa windowed ABI) along the deepest call path, plus the frames the service itself
always has on the stack (`base`), plus a `margin`. The call graph comes from the disassembly (`objdump -d`) of the ELF: direct calls, and calls whose target
the compiler loaded from the literal pool just before (how it reaches a function in another section). The deepest path is printed, so a failure says which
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
  * Xtensa windowed ABI only (ESP32, ESP32-S2, ESP32-S3). A RISC-V image has no `entry` instructions and is refused.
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
is not in the configuration, so a new callback cannot slip in without being checked. (A registered function that is not defined in these folders belongs to a library.)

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


class Problem(Exception):
    """The input is not usable (exit code 2)."""


class Func:
    __slots__ = ("name", "frame", "calls", "indirect", "via")

    def __init__(self, name):
        self.name = name
        self.frame = None   # None: no `entry` (not a windowed-ABI function: assembly, a leaf that keeps no frame)
        self.calls = []     # names of the functions it calls directly
        self.indirect = 0   # calls through a pointer the tool could not name at all
        self.via = []       # variables whose content it calls through (a registered hook)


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
        self._memo = {}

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

    def depth(self, name, levels=None, stack=()):
        """(bytes, [function:frame, ...], pointer calls that were not followed) of the deepest path from `name`, `levels` calls deep."""
        levels = self.levels if levels is None else levels
        key = (name, levels)
        hit = self._memo.get(key)
        if hit is not None:
            return hit
        f = self.funcs.get(name)
        if f is None:
            return (0, [], 0)
        best = (0, [], 0)
        if name not in self.terminal and levels > 0:
            for c in self.callees(f):
                if c in stack or c == name or c in self.terminal:   # the path ends before a function that never returns
                    continue
                d = self.depth(c, levels - 1, stack + (name,))
                if d[0] > best[0]:
                    best = d
        unfollowed = f.indirect + sum(1 for v in f.via if v not in self.by_via)
        res = ((f.frame or 0) + best[0], ["%s:%d" % (name, f.frame or 0)] + best[1], unfollowed + best[2])
        if not stack:   # only a result computed from the top is exact: one inside a walk depends on the path that led to it
            self._memo[key] = res
        return res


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
                             "ok": need <= stack, "path": d[1], "indirect": d[2]})
    return rows, notes


REGISTRATIONS = (
    re.compile(r"esp_event_handler(?:_instance)?_register(?:_with)?\s*\(\s*[^,;]+,\s*[^,;]+,\s*&?\s*(\w+)\s*,"),   # the default event loop
    re.compile(r"\bcallback\s*=\s*&?\s*(\w+)\s*[,;}]"),                                                           # esp_timer_create_args_t
    re.compile(r"\b(?:sync_cb|reset_cb|access_cb)\s*=\s*&?\s*(\w+)\s*[,;}]"),                                         # NimBLE host and GATT
    re.compile(r"ble_gap_(?:adv_start|connect|disc|ext_adv_start)\s*\([^;]*?,\s*&?(\w+)\s*,\s*[\w:]+\s*\)\s*;"),    # NimBLE GAP events
)


def source_files(dirs):
    for d in dirs:
        for root, subdirs, files in os.walk(d):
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
        raise Problem("cannot find %s next to %s (the objdump has to be a toolchain's xtensa-...-objdump)" % (name, objdump))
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


def find_objdump(given):
    for cand in (given, os.environ.get("OBJDUMP"), "xtensa-esp32s3-elf-objdump", "xtensa-esp-elf-objdump", "xtensa-esp32-elf-objdump"):
        if cand and (os.path.isfile(cand) or shutil.which(cand)):
            return cand if os.path.isfile(cand) else shutil.which(cand)
    raise Problem("no objdump for Xtensa: pass --objdump <path> (ESP-IDF's toolchain has xtensa-esp32s3-elf-objdump)")


def render(rows, notes, verbose):
    out = []
    for r in rows:
        mark = "ok  " if r["ok"] else "FAIL"
        out.append("%s %-10s %-34s %5d of %5d bytes  (frames %d + task base %d + margin %d)" % (mark, r["task"], r["callback"], r["need"], r["stack"], r["frames"], r["base"], r["margin"]))
        if not r["ok"] or verbose:
            out.append("       deepest path: " + " > ".join(r["path"][:12]) + (" > ..." if len(r["path"]) > 12 else ""))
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
    funcs = parse_disassembly(lines, sizes)
    if not any(f.frame is not None for f in funcs.values()):
        raise Problem("no `entry` instruction in the image: this check is for the Xtensa windowed ABI (ESP32, ESP32-S2, ESP32-S3)")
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
    ap.add_argument("--objdump", help="the Xtensa objdump (default: $OBJDUMP, then the ESP-IDF toolchain's on PATH)")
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
            lines, sizes = disassemble(find_objdump(a.objdump), a.elf)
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
