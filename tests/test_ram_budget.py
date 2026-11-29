"""firmware/tools/ram_budget.py and the memory plan of the BLE carriage (firmware/idf/common/ew_ble_gatt/include/ew_ble_budget.h).

The incident (Metalio v0.2.31, 2026-11-27): NimBLE's host takes its memory with an allocator that aborts when it fails, the pools were configured into the internal RAM (the default), and the heap did not have
them when BLE started. The simulator has no heap that runs out, so nothing here could see it; these tests pin what does: the plan's arithmetic, the verdict of the tool on the real settings of the image
that aborted (it must fail) and on the settings of the fix (it must pass), and the order in which the component asks the heap and starts the stack."""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tests.support import ROOT

TOOL = ROOT / "firmware" / "tools" / "ram_budget.py"
COMP = ROOT / "firmware" / "idf" / "common" / "ew_ble_gatt"
OLD_CFG = ROOT / "tests" / "fixtures" / "sdkconfig-nimble-v0.2.31.txt"


def run_tool(sdkconfig_text, product_toml, *extra):
    with tempfile.TemporaryDirectory() as tmp:
        sc, ct = Path(tmp) / "sdkconfig", Path(tmp) / "ram_budget.toml"
        sc.write_text(sdkconfig_text, encoding="utf-8")
        ct.write_text(product_toml, encoding="utf-8")
        return subprocess.run([sys.executable, str(TOOL), "--config", str(ct), "--sdkconfig", str(sc), *extra], capture_output=True, text=True)


PRODUCT = '[ble]\ninternal_free_kb = %d\nsource = "%s"\nfloor_kb = 60\n'
FIXED_CFG = OLD_CFG.read_text(encoding="utf-8").replace("CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL=y", "CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y")


class TheVerdict(unittest.TestCase):
    def test_the_settings_of_the_image_that_aborted_fail_the_check(self):
        r = run_tool(OLD_CFG.read_text(encoding="utf-8"), PRODUCT % (64, "estimate: test"))
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("FAILED", r.stderr)
        self.assertIn("MEM_ALLOC_MODE_EXTERNAL", r.stderr, "the failure names the way out")          # the host's pools are what to move
        self.assertIn("placed in internal RAM", r.stdout)

    def test_the_host_in_psram_passes_with_the_same_statement(self):
        r = run_tool(FIXED_CFG, PRODUCT % (64, "estimate: test"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("placed in PSRAM", r.stdout)
        self.assertIn("ESTIMATE", r.stdout, "a number nobody measured is called an estimate every time")

    def test_a_measured_statement_is_not_called_an_estimate(self):
        r = run_tool(FIXED_CFG, PRODUCT % (64, "measured: ble started: internal 180 -> 128 free"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("ESTIMATE", r.stdout)

    def test_a_bigger_pool_grows_the_host_memory_the_plan_counts(self):
        # the pools are NimBLE options: nothing here is a copy of a number that the sdkconfig owns
        r = run_tool(FIXED_CFG.replace("CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT=24", "CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT=240"), PRODUCT % (64, "estimate: test"))
        self.assertEqual(r.returncode, 0, "in PSRAM a bigger pool needs PSRAM, not internal RAM: " + r.stdout)
        self.assertRegex(r.stdout, r"host memory \(pools and tables\) (\d+\.\d) KB")
        big = float(re.search(r"host memory \(pools and tables\) (\d+\.\d) KB", r.stdout).group(1))
        small = float(re.search(r"host memory \(pools and tables\) (\d+\.\d) KB", run_tool(FIXED_CFG, PRODUCT % (64, "x")).stdout).group(1))
        self.assertGreater(big, small + 50)

    def test_a_statement_without_a_source_is_refused(self):
        r = run_tool(FIXED_CFG, '[ble]\ninternal_free_kb = 64\n')
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("source", r.stderr)

    def test_an_image_without_nimble_has_nothing_to_check(self):
        r = run_tool("CONFIG_SPIRAM=y\n", PRODUCT % (64, "estimate: test"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("nothing to check", r.stdout)

    def test_a_sdkconfig_that_does_not_name_the_pools_is_unusable_not_green(self):
        r = run_tool("CONFIG_BT_NIMBLE_ENABLED=y\n", PRODUCT % (64, "estimate: test"))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)


CONSUMER = '[[consumer]]\nname = "%s"\nkb = %s\nwhen = "%s"\nwith_ble = "%s"\n%ssource = "estimate: test"\n'


def consumer(name="cell", kb=8, when="standing", ble="always", by=None):
    return CONSUMER % (name, kb, when, ble, ('excluded_by = "%s"\n' % by) if by else "")


def room(r):
    return float(re.search(r"ok \(([\d.]+) KB of room\)", r.stdout).group(1))


class TheConsumers(unittest.TestCase):
    """The product's other holders of internal RAM, declared one by one ([[consumer]]): the ones that can be there when BLE starts come off what BLE finds, each is listed, and the lowest water mark with all of them is
    reported against the floor. A product that declares none is checked as it always was."""

    BASE = PRODUCT % (64, "estimate: test")

    def tool(self, toml, *extra):
        return run_tool(FIXED_CFG, toml, *extra)

    def test_a_product_without_consumers_is_checked_as_before(self):
        a = self.tool(self.BASE)
        self.assertEqual(a.returncode, 0, a.stdout + a.stderr)
        self.assertNotIn("other holders", a.stdout)
        self.assertNotIn("lowest water", a.stdout)

    def test_an_always_consumer_is_taken_off_what_ble_finds_and_listed(self):
        base = room(self.tool(self.BASE))
        r = self.tool(self.BASE + consumer(kb=5))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertAlmostEqual(room(r), base - 5, places=1)
        self.assertIn("other holders of internal RAM (1)", r.stdout)
        self.assertRegex(r.stdout, r"cell\s+5 KB\s+standing\s+with BLE: always")
        self.assertIn("ESTIMATE: estimate: test", r.stdout)                      # an estimate is called one on its line

    def test_what_is_left_is_the_verdict_to_the_kilobyte(self):
        base = int(room(self.tool(self.BASE)))
        exact = self.tool(self.BASE + consumer(kb=base))
        self.assertEqual(exact.returncode, 0, exact.stdout + exact.stderr)       # it just fits
        over = self.tool(self.BASE + consumer(kb=base + 1))
        self.assertEqual(over.returncode, 1, over.stdout + over.stderr)
        self.assertIn("FAILED", over.stderr)
        self.assertIn("that the other holders keep", over.stderr)
        self.assertIn("not for passing the check", over.stderr)                  # the way out named: the use, not the numbers

    def test_several_consumers_add_up_and_each_is_listed(self):
        base = int(room(self.tool(self.BASE)))
        r = self.tool(self.BASE + consumer("a", 3) + consumer("b", base - 3, "in-use"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.tool(self.BASE + consumer("a", 3) + consumer("b", base - 2, "in-use")).returncode, 1)
        self.assertRegex(r.stdout, r"a\s+3 KB")
        self.assertIn("(2)", r.stdout)

    def test_a_never_consumer_is_not_taken_off_but_is_in_the_lowest_water_mark(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "x.cpp").write_text("void keep_apart() {}\n", encoding="utf-8")
            base = room(self.tool(self.BASE))
            r = self.tool(self.BASE + consumer("cam", 40, "in-use", "never", "x.cpp:keep_apart"), "--root", root)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertAlmostEqual(room(r), base, places=1)                      # not deducted from what BLE finds
            self.assertIn("by x.cpp:keep_apart", r.stdout)
            self.assertIn("lowest water", r.stdout)
            self.assertIn("24.0 KB", r.stdout)                                    # 64 - 40: with the camera there as well

    def test_the_lowest_water_mark_is_reported_against_the_floor_and_is_not_a_verdict(self):
        r = self.tool(self.BASE + consumer(kb=5))
        self.assertIn("lowest water", r.stdout)
        self.assertRegex(r.stdout, r"59\.0 KB; the plan's floor is 60\.0 KB: BELOW it by 1\.0 KB")
        self.assertEqual(r.returncode, 0)
        ok = self.tool(self.BASE + consumer(kb=4))
        self.assertRegex(ok.stdout, r"60\.0 KB; the plan's floor is 60\.0 KB: above it by 0\.0 KB")

    def test_a_standing_holder_cannot_be_never(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "x.cpp").write_text("void keep_apart() {}\n", encoding="utf-8")
            r = self.tool(self.BASE + consumer(when="standing", ble="never", by="x.cpp:keep_apart"), "--root", root)
            self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
            self.assertIn("standing", r.stderr)

    def test_never_needs_code_that_exists(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "x.cpp").write_text("void keep_apart() {}\n", encoding="utf-8")
            for toml, word in ((consumer(when="in-use", ble="never"), "excluded_by"),
                               (consumer(when="in-use", ble="never", by="keep_apart"), "excluded_by"),
                               (consumer(when="in-use", ble="never", by="nofile.cpp:keep_apart"), "not a file"),
                               (consumer(when="in-use", ble="never", by="x.cpp:another_one"), "does not have it")):
                r = self.tool(self.BASE + toml, "--root", root)
                self.assertEqual(r.returncode, 2, toml + r.stdout + r.stderr)
                self.assertIn(word, r.stderr)

    def test_excluded_by_is_only_for_never(self):
        r = self.tool(self.BASE + consumer(by="x.cpp:f"))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)

    def test_a_table_that_is_not_complete_is_refused_not_guessed(self):
        bad = [consumer(kb=0), consumer(kb=-3), consumer(kb='"8"'), consumer(kb="8.5"), consumer(when="sometimes"), consumer(ble="maybe"), consumer(name=""),
               consumer("a") + consumer("a"),
               '[[consumer]]\nname = "x"\nkb = 3\nwhen = "standing"\nwith_ble = "always"\n',                      # no source
               consumer() + 'extra = 1\n',                                                                       # a key that is a typo
               consumer().replace("with_ble", "with_blee")]
        for toml in bad:
            r = self.tool(self.BASE + toml)
            self.assertEqual(r.returncode, 2, toml + r.stdout + r.stderr)

    def test_a_consumer_that_is_not_a_table_is_refused(self):
        r = self.tool('consumer = 3\n' + self.BASE)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)


class ThePlan(unittest.TestCase):
    """ew_ble_budget.h is plain C: compile a few lines against it."""

    def run_c(self, body):
        with tempfile.TemporaryDirectory() as tmp:
            c, exe = Path(tmp) / "t.c", Path(tmp) / "t"
            c.write_text('#include <stdio.h>\n#include "ew_ble_budget.h"\nint main(void){ew_ble_pools p = {12,256,24,320,24,255,30,70,8}; ew_ble_need n; %s return 0;}\n' % body)
            r = subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-I", str(COMP / "include"), str(c), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            return subprocess.run([str(exe)], capture_output=True, text=True).stdout.split()

    def test_the_host_moves_out_of_the_internal_need_when_it_is_in_psram(self):
        host, ni_int, ne_int, ni_ext, ne_ext = self.run_c('n = ew_ble_need_calc(&p, 0, 0); printf("%zu %zu %zu ", n.host, n.need_internal, n.need_external); n = ew_ble_need_calc(&p, 1, 0); printf("%zu %zu", n.need_internal, n.need_external);')
        self.assertEqual(int(ne_int), 0)
        self.assertEqual(int(ni_int) - int(ni_ext), int(host), "the internal need loses exactly the host's pools")
        self.assertEqual(int(ne_ext), int(host) + 65536)

    def test_the_heap_has_it_only_when_both_kinds_are_there(self):
        out = self.run_c('n = ew_ble_need_calc(&p, 1, 0); printf("%d %d %d %d", ew_ble_need_met(&n, n.need_internal, n.need_external), ew_ble_need_met(&n, n.need_internal - 1, n.need_external), '
                         'ew_ble_need_met(&n, n.need_internal, n.need_external - 1), ew_ble_need_met(&n, 0, 0));')
        self.assertEqual(out, ["1", "0", "0", "0"])


class TheComponent(unittest.TestCase):
    def setUp(self):
        self.src = (COMP / "ew_ble_gatt.cpp").read_text(encoding="utf-8")
        self.hdr = (COMP / "include" / "ew_ble_gatt.h").read_text(encoding="utf-8")
        self.init = self.src[self.src.index("bool ew_ble_init("):self.src.index("void ew_ble_deinit(")]

    def test_the_heap_is_asked_before_anything_is_started(self):
        # NimBLE's host aborts on an allocation that fails (an assert nobody can catch): the question comes first
        self.assertLess(self.init.index("ew_ble_need_met("), self.init.index("nimble_port_init()"))
        self.assertLess(self.init.index("ew_ble_need_met("), self.init.index("make_queue("))
        self.assertIn("EW_BLE_ERR_NO_MEMORY", self.init)
        self.assertNotIn("abort(", self.src)

    def test_a_failure_after_the_port_started_gives_it_back(self):
        after = self.init[self.init.index("nimble_port_init()"):]
        self.assertEqual(after.count("nimble_port_deinit();"), 3, "gatts count, gatts add and the name: each leaves nothing behind")
        self.assertLess(after.index("g_up = true;"), after.index("nimble_port_freertos_init(host_task);"))

    def test_the_numbers_of_the_start_are_logged_and_readable(self):
        self.assertIn("ble started: internal", self.init)                       # the line the product's statement is measured from (idf/ram_budget.toml)
        self.assertIn("void ew_ble_mem_report(ew_ble_mem *out)", self.src)
        self.assertIn("int ew_ble_last_error(void);", self.hdr)

    def test_the_bond_count_does_not_need_the_radio(self):
        body = self.src[self.src.index("int ew_ble_bond_count(void) {"):]
        body = body[:body.index("\n}\n")]
        self.assertIn("bonds_in_nvs()", body)
        self.assertIn("if (g_up)", body)
        self.assertNotIn("nimble_port_init", body)
        nvs = self.src[self.src.index("int bonds_in_nvs() {"):]
        nvs = nvs[:nvs.index("\n}\n")]
        self.assertIn('"nimble_bond"', nvs)                                       # NimBLE's own store (ble_store_nvs.c)
        self.assertIn('"our_sec_%d"', nvs)
        self.assertIn("NVS_READONLY", nvs)                                         # counting never writes

    def test_the_queues_can_live_in_psram_and_default_to_where_they_were(self):
        self.assertIn("int queues_external;", self.hdr)
        mk = self.src[self.src.index("QueueHandle_t make_queue("):]
        mk = mk[:mk.index("\n}\n")]
        self.assertIn("xQueueCreateWithCaps", mk)
        self.assertIn("return xQueueCreate(depth, item);", mk)                   # a board that does not ask, or has no PSRAM, gets the internal queue it always had


if __name__ == "__main__":
    unittest.main()
