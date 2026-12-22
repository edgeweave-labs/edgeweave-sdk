"""firmware/tools/stack_budget.py: a callback that runs on a small shared task's stack is checked against that stack on the disassembly of the image.
The tests feed it hand-made disassembly text (what `objdump -C -d --no-show-raw-insn` prints for an Xtensa image), so they need no toolchain."""
import json
import os
import random
import subprocess
import sys
import tempfile
import time
import unittest

from tests.support import ROOT

sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import stack_budget  # noqa: E402

TOOL = ROOT / "firmware" / "tools" / "stack_budget.py"


def fn(addr, name, frame, *body):
    """One function of a disassembly: its header, an `entry` for `frame` (None: no frame), and the instructions of `body` (a call is "call8 <name>")."""
    lines = ["%08x <%s>:" % (addr, name)]
    pc = addr
    if frame is not None:
        lines.append("%08x:\tentry\ta1, %d" % (pc, frame))
        pc += 3
    for ins in body:
        lines.append("%08x:\t%s" % (pc, ins))
        pc += 3
    lines.append("%08x:\tretw.n" % pc)
    return "\n".join(lines) + "\n"


def call(name, off=None):
    return "call8\t42000000 <%s%s>" % (name, "" if off is None else "+0x%x" % off)


# The incident, reduced: a handler on the default event loop calls the scan-done function, whose frame holds the scan arrays (5808 bytes on the real image).
EVENT_LOOP = fn(0x42000100, "esp_event_loop_run_task", 32, call("esp_event_loop_run")) + fn(0x42000200, "esp_event_loop_run", 80)
OLD = (EVENT_LOOP + fn(0x42001000, "(anonymous namespace)::wifi_event(void*, char const*, long, void*)", 32, call("wifi_main_on_scan_done"))
       + fn(0x42001100, "wifi_main_on_scan_done", 5808, call("(anonymous namespace)::make_order(ew_wifi_ap const*, int)"))
       + fn(0x42001200, "(anonymous namespace)::make_order(ew_wifi_ap const*, int)", 512))
FIXED = OLD.replace("entry\ta1, 5808", "entry\ta1, 64").replace("entry\ta1, 512", "entry\ta1, 96")

CONFIG = '''
margin = 192
[task.sys_evt]
stack = 2304
base = ["esp_event_loop_run_task", "esp_event_loop_run"]
callbacks = ["wifi_event"]
'''


class Run:
    def __init__(self, test, disasm, config, *extra):
        self.tmp = tempfile.TemporaryDirectory()
        test.addCleanup(self.tmp.cleanup)
        d = os.path.join(self.tmp.name, "image.dis")
        c = os.path.join(self.tmp.name, "stack_budget.toml")
        with open(d, "w", encoding="utf-8") as f:
            f.write(disasm)
        with open(c, "w", encoding="utf-8") as f:
            f.write(config)
        self.r = subprocess.run([sys.executable, str(TOOL), "--disasm", d, "--config", c, "--json", *extra], capture_output=True, text=True,
                                env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        self.code = self.r.returncode
        self.out = json.loads(self.r.stdout) if self.r.stdout.strip().startswith("{") else None
        self.err = self.r.stderr


class StackBudget(unittest.TestCase):
    def test_the_incident_fails_and_names_the_frame(self):
        r = Run(self, OLD, CONFIG)
        self.assertEqual(r.code, 1, r.err)
        row = r.out["rows"][0]
        self.assertFalse(row["ok"])
        self.assertEqual(row["base"], 32 + 80)                       # the frames the event loop itself keeps on the stack
        self.assertEqual(row["frames"], 32 + 5808 + 512)
        self.assertIn("wifi_main_on_scan_done:5808", row["path"])    # the report says which function to look at

    def test_the_fixed_image_passes(self):
        r = Run(self, FIXED, CONFIG)
        self.assertEqual(r.code, 0, r.err)
        row = r.out["rows"][0]
        self.assertTrue(row["ok"])
        self.assertEqual(row["need"], 112 + 32 + 64 + 96 + 192)

    def test_a_callback_that_is_not_in_the_image_is_an_error_not_a_pass(self):
        r = Run(self, FIXED, CONFIG.replace('"wifi_event"', '"wifi_evnt"'))
        self.assertEqual(r.code, 2)
        self.assertIn("wifi_evnt", r.err)

    def test_an_optional_callback_may_be_absent(self):
        r = Run(self, FIXED, CONFIG + 'optional = ["borrow_cb"]\n')
        self.assertEqual(r.code, 0, r.err)
        self.assertTrue(any("borrow_cb" in n for n in r.out["notes"]))

    def test_an_allowance_for_frames_nobody_names_is_added_to_the_base(self):
        r = Run(self, FIXED, CONFIG.replace('callbacks', 'base_extra = 300\ncallbacks'))
        self.assertEqual(r.out["rows"][0]["base"], 112 + 300)

    def test_a_task_whose_callbacks_are_all_absent_is_skipped_with_its_base(self):
        cfg = CONFIG + '[task.ble]\nstack = 100\nbase = ["host_task"]\noptional = ["gap_event"]\n'
        r = Run(self, FIXED, cfg)
        self.assertEqual(r.code, 0, r.err)                                        # the image has no BLE host: its base function is not there either
        self.assertEqual([row["task"] for row in r.out["rows"]], ["sys_evt"])
        self.assertEqual(Run(self, FIXED, cfg, "--require-optional").code, 2)     # the full image must have it

    def test_an_optional_callback_is_required_when_the_image_has_every_component(self):
        r = Run(self, FIXED, CONFIG + 'optional = ["borrow_cb"]\n', "--require-optional")
        self.assertEqual(r.code, 2)
        self.assertIn("borrow_cb", r.err)

    def test_the_stack_can_be_an_option_of_the_build(self):
        cfg = CONFIG.replace("stack = 2304", 'stack = "CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE"')
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        sdkconfig = os.path.join(d.name, "sdkconfig")
        with open(sdkconfig, "w", encoding="utf-8") as f:
            f.write("CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=400\n")
        r = Run(self, FIXED, cfg, "--sdkconfig", sdkconfig)
        self.assertEqual((r.code, r.out["rows"][0]["stack"]), (1, 400), r.err)    # the same image fits 2304 and not 400
        r = Run(self, FIXED, cfg)
        self.assertEqual(r.code, 2)                                                  # an option name without a sdkconfig is refused, not guessed
        self.assertIn("--sdkconfig", r.err)

    def test_names_match_without_the_namespace_and_the_parameter_list(self):
        for name in ("wifi_event", "(anonymous namespace)::wifi_event", "wifi_event(void*, char const*, long, void*)"):
            self.assertEqual(Run(self, FIXED, CONFIG.replace('"wifi_event"', '"%s"' % name)).code, 0, name)

    def test_a_pointer_held_in_a_variable_is_followed_when_the_configuration_says_what_it_holds(self):
        log = (fn(0x42002000, "esp_log", 96, "l32r\ta8, 42000c1c <_stext+0xbfc> (3fca1c5c <esp_log_vprint_func>)", "l32i.n\ta8, a8, 0", "callx8\ta8")
               + fn(0x42002100, "vprintf", 48, call("vfprintf_like")) + fn(0x42002200, "vfprintf_like", 800))
        image = FIXED + log + fn(0x42001300, "uses_log", 32, call("esp_log"))
        cfg = CONFIG.replace('callbacks = ["wifi_event"]', 'callbacks = ["uses_log"]')
        blind = Run(self, image, cfg)
        self.assertEqual(blind.out["rows"][0]["frames"], 32 + 96)    # without the declaration the path stops at the pointer ...
        self.assertEqual(blind.out["rows"][0]["indirect"], 1)        # ... and says so
        seen = Run(self, image, cfg + '[[edge]]\nvia = "esp_log_vprint_func"\nto = ["vprintf"]\n')
        self.assertEqual(seen.out["rows"][0]["frames"], 32 + 96 + 48 + 800)
        self.assertEqual(seen.out["rows"][0]["indirect"], 0)

    def test_a_function_address_from_the_literal_pool_is_a_call(self):
        image = fn(0x42003000, "caller", 32, "l32r\ta8, 42000c1c <_stext+0xbfc> (42003100 <callee>)", "callx8\ta8") + fn(0x42003100, "callee", 400)
        cfg = 'margin = 0\n[task.t]\nstack = 1000\ncallbacks = ["caller"]\n'
        self.assertEqual(Run(self, image, cfg).out["rows"][0]["frames"], 432)

    def test_a_call_into_the_middle_of_a_function_is_not_taken_for_a_call_to_it(self):
        image = fn(0x42003000, "caller", 32, call("other", 0x40)) + fn(0x42003100, "other", 4000)
        cfg = 'margin = 0\n[task.t]\nstack = 1000\ncallbacks = ["caller"]\n'
        row = Run(self, image, cfg).out["rows"][0]
        self.assertEqual((row["frames"], row["indirect"]), (32, 1))

    def test_a_path_ends_before_a_function_that_never_returns(self):
        image = fn(0x42003000, "caller", 32, call("abort")) + fn(0x42003100, "abort", 4000)
        cfg = 'margin = 0\n[task.t]\nstack = 1000\ncallbacks = ["caller"]\n'
        self.assertEqual(Run(self, image, cfg).out["rows"][0]["frames"], 32)
        self.assertEqual(Run(self, image, 'terminal = ["other_fatal"]\n' + cfg).out["rows"][0]["frames"], 32)      # the built-in list stays when the product adds its own

    def test_the_walk_is_bounded_and_does_not_loop(self):
        image = fn(0x42003000, "a", 32, call("b")) + fn(0x42003100, "b", 32, call("a"), call("c")) + fn(0x42003200, "c", 32, call("d")) + fn(0x42003300, "d", 1000)
        cfg = 'margin = 0\nlevels = %d\n[task.t]\nstack = 5000\ncallbacks = ["a"]\n'
        self.assertEqual(Run(self, image, cfg % 10).out["rows"][0]["frames"], 32 * 3 + 1000)     # the cycle a-b-a is not entered twice
        self.assertEqual(Run(self, image, cfg % 2).out["rows"][0]["frames"], 32 * 3)             # a, b, c: two calls deep, d is out of reach

    def test_instructions_outside_a_function_symbol_are_not_read(self):
        # the literal pool in front of a function is data that the disassembler shows as instructions: a "call" there must not become an edge
        image = fn(0x42003000, "caller", 32) .replace("\tretw.n", "\tretw.n\n42003010:\tcall8\t42000000 <phantom>") + fn(0x42003100, "phantom", 4000)
        cfg = 'margin = 0\n[task.t]\nstack = 1000\ncallbacks = ["caller"]\n'
        self.assertEqual(Run(self, image, cfg).out["rows"][0]["frames"], 4032)                    # without the symbol sizes the phantom is read
        sys.path.insert(0, str(ROOT / "firmware" / "tools"))
        try:
            import stack_budget
        finally:
            sys.path.pop(0)
        funcs = stack_budget.parse_disassembly(image.splitlines(), {0x42003000: 0x10})
        self.assertEqual(funcs["caller"].calls, [])

    def test_an_image_without_entry_instructions_is_refused(self):
        r = Run(self, "40000000 <main>:\n40000000:\taddi\tsp, sp, -16\n", CONFIG)
        self.assertEqual(r.code, 2)
        self.assertIn("Xtensa", r.err)

    def test_the_configuration_must_name_a_task(self):
        r = Run(self, FIXED, "margin = 10\n")
        self.assertEqual(r.code, 2)


SOURCES = {
    "main/app.cpp": """
void wifi_event(void *, esp_event_base_t base, int32_t id, void *data) {}
void late_cb(void *arg) {
}
static int not_ours(int x);
void setup() {
  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, nullptr);
  esp_timer_create_args_t a = {.callback = late_cb, .arg = nullptr, .name = "late"};
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;   // a library's function: not ours, not checked
  ble_hs_cfg.sync_cb = on_sync_somewhere_else;               // registered but not defined in these folders
}
""",
    "main/ble.cpp": """
int gap_event(struct ble_gap_event *event, void *) { return 0; }
void go() { ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &adv_params, gap_event, nullptr); }
""",
}


class Walk(unittest.TestCase):
    """The deepest path is found by a search that skips what cannot be deeper; the answer has to be the one a search of everything gives, path included."""

    def everything(self, g, name, levels, stack=()):
        f = g.funcs[name]
        best = (0, [], 0)
        if name not in g.terminal and levels > 0:
            for c in g.callees(f):
                if c not in stack and c != name and c not in g.terminal:
                    d = self.everything(g, c, levels - 1, stack + (name,))
                    best = d if d[0] > best[0] else best
        return (f.frame or 0) + best[0], ["%s:%d" % (name, f.frame or 0)] + best[1], f.indirect + best[2]

    def graph(self, n, calls, seed, levels):
        rnd = random.Random(seed)
        funcs = {}
        for i in range(n):
            f = funcs["f%d" % i] = stack_budget.Func("f%d" % i)
            f.frame = rnd.choice((None, 0, 16, 16, 32, 32, 48, 256))
            f.indirect = rnd.choice((0, 0, 1))
            f.calls = {"f%d" % rnd.randrange(n) for _ in range(rnd.randrange(calls + 1))}
        funcs["f1"].name = "f1"
        return stack_budget.Graph(funcs, terminal=["f3"], levels=levels)

    def test_it_is_the_answer_of_a_search_of_everything(self):
        for seed in range(150):
            g = self.graph(14, 4, seed, 6)
            for name in ("f0", "f1", "f2"):
                self.assertEqual(g.depth(name), self.everything(g, name, 6), (seed, name))

    def test_a_dense_graph_of_an_image_is_walked_in_no_time(self):
        """The radio library of a RISC-V image: a thousand functions that call each other in circles. A search of everything takes hours."""
        g = self.graph(1500, 12, 7, 10)
        t0 = time.process_time()
        total, path, _ = g.depth("f0")
        self.assertLess(time.process_time() - t0, 10)
        self.assertEqual(total, sum(int(p.rsplit(":", 1)[1]) for p in path))
        self.assertLessEqual(len(path), 11)


class Sources(unittest.TestCase):
    def run_check(self, listed, files=SOURCES):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        for name, text in files.items():
            path = os.path.join(tmp.name, "src", name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
        cfg = os.path.join(tmp.name, "stack_budget.toml")
        with open(cfg, "w", encoding="utf-8") as f:
            f.write('[task.t]\nstack = 1000\ncallbacks = [%s]\n' % ", ".join('"%s"' % n for n in listed))
        return subprocess.run([sys.executable, str(TOOL), "--config", cfg, "--check-sources", os.path.join(tmp.name, "src")], capture_output=True, text=True)

    def test_a_registered_callback_that_is_not_listed_fails(self):
        r = self.run_check(["wifi_event", "gap_event"])
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("late_cb", r.stderr)
        self.assertNotIn("wifi_event", r.stderr)
        self.assertNotIn("ble_store_util_status_rr", r.stderr)     # a library's function is not ours
        self.assertNotIn("on_sync_somewhere_else", r.stderr)

    def test_everything_listed_passes_and_the_names_may_carry_a_namespace_and_parameters(self):
        r = self.run_check(["wifi_event", "late_cb(void*)", "ns::gap_event"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_the_gap_callback_of_an_advertising_start_is_found(self):
        r = self.run_check(["wifi_event", "late_cb"])
        self.assertEqual(r.returncode, 1)
        self.assertIn("gap_event", r.stderr)

    def test_a_part_with_a_configuration_of_its_own_is_not_the_boards(self):
        """The kit lies among the SDK's sources a board passes, but a board that does not build it must not have to list its callbacks: they are checked with the kit's own file."""
        own = {"kit/stack_budget.toml": "[task.t]\nstack = 1\n", "kit/deep/link.c": SOURCES[next(iter(SOURCES))].replace("wifi_event", "kit_event") + "\nstatic void kit_event(void *a) {\n}\nvoid f(void) { esp_event_handler_register(X, 1, kit_event, 0); }\n"}
        everything = ["wifi_event", "late_cb", "gap_event"]
        r = self.run_check(everything, dict(SOURCES, **own))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = self.run_check(everything, dict(SOURCES, **{k: v for k, v in own.items() if k.endswith(".c")}))
        self.assertEqual(r.returncode, 1)                          # without a file of its own it is the board's
        self.assertIn("kit_event", r.stderr)
        r = self.run_check(everything, {"stack_budget.toml": "", **SOURCES, **{"link.c": own["kit/deep/link.c"]}})
        self.assertEqual(r.returncode, 1)                          # a folder that is passed by name is always read
        self.assertIn("kit_event", r.stderr)


if __name__ == "__main__":
    unittest.main()
