"""The classes of refresh in the latency record (PowerRecord.lat_why): partial; full because the page needed it; full that rode along with a big update; full in the middle of use (the flash).
The counters are taken and committed together with the histograms (ew_latency_take / ew_latency_commit): nothing is lost or counted twice when a report fails."""
import ctypes
import unittest

import contract
from tests.support import build

PARTIAL, DEBT, PIGGYBACK, PAGE = range(4)
# NODE_WHY_* (node_refresh.h)
FORCED_FULL, NO_BASELINE, UNCHANGED, NO_PARTIAL, FORCED_PARTIAL, OVER_HALF, W_PARTIAL, CLEAN, W_PIGGYBACK, W_DEBT = range(10)
TAP, KEY, SWIPE, UNLOCK = range(4)


def structs():
    c = contract.base()
    kinds, phases, whys = len(c["enums"]["LatKind"]), len(c["enums"]["LatPhase"]), len(c["enums"]["LatWhy"])
    buckets = len(c["latency"]["bounds_ms"]) + 1

    class Stat(ctypes.Structure):
        _fields_ = [("hist", ctypes.c_uint32 * buckets), ("max", ctypes.c_uint32)]

    class Record(ctypes.Structure):
        _fields_ = [("stat", (Stat * phases) * kinds), ("why", (ctypes.c_uint32 * whys) * kinds)]

    class Latency(ctypes.Structure):
        _fields_ = [("fresh", Record), ("sent", Record)]

    return Latency, Record


class Classes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.L = ctypes.CDLL(str(build("build/libew_latency.so")))
        cls.L.ew_latency_why_class.argtypes = [ctypes.c_int, ctypes.c_int]
        cls.L.ew_latency_why_class.restype = ctypes.c_int

    def cls_of(self, partial, why):
        return self.L.ew_latency_why_class(partial, why)

    def test_a_partial_refresh_is_partial_whatever_the_reason(self):
        for why in (W_PARTIAL, FORCED_PARTIAL, UNCHANGED):
            self.assertEqual(self.cls_of(1, why), PARTIAL)

    def test_a_full_refresh_that_rode_along_with_a_big_update_is_piggyback(self):
        self.assertEqual(self.cls_of(0, W_PIGGYBACK), PIGGYBACK)

    def test_a_full_refresh_the_page_asked_for_is_page(self):
        for why in (FORCED_FULL, NO_BASELINE, OVER_HALF, NO_PARTIAL):
            self.assertEqual(self.cls_of(0, why), PAGE)

    def test_the_flash_in_the_middle_of_use_is_debt(self):
        for why in (W_DEBT, CLEAN):
            self.assertEqual(self.cls_of(0, why), DEBT)

    def test_the_class_names_are_the_contracts(self):
        self.assertEqual(contract.base()["enums"]["LatWhy"], ["partial", "debt", "piggyback", "page"])


class Counters(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        L = cls.L = ctypes.CDLL(str(build("build/libew_latency.so")))
        cls.Latency, cls.Record = structs()
        L.ew_latency_init.argtypes = [ctypes.POINTER(cls.Latency)]
        L.ew_latency_add_why.argtypes = [ctypes.POINTER(cls.Latency), ctypes.c_int, ctypes.c_int]
        L.ew_latency_take.argtypes = [ctypes.POINTER(cls.Latency), ctypes.POINTER(cls.Record)]
        L.ew_latency_commit.argtypes = [ctypes.POINTER(cls.Latency)]

    def setUp(self):
        self.l = self.Latency()
        self.L.ew_latency_init(ctypes.byref(self.l))

    def take(self):
        r = self.Record()
        self.L.ew_latency_take(ctypes.byref(self.l), ctypes.byref(r))
        return {(k, w): r.why[k][w] for k in range(4) for w in range(4) if r.why[k][w]}

    def add(self, kind, why):
        self.L.ew_latency_add_why(ctypes.byref(self.l), kind, why)

    def test_counts_are_kept_per_kind_and_class(self):
        for _ in range(3):
            self.add(TAP, PARTIAL)
        self.add(TAP, DEBT)
        self.add(SWIPE, PIGGYBACK)
        self.assertEqual(self.take(), {(TAP, PARTIAL): 3, (TAP, DEBT): 1, (SWIPE, PIGGYBACK): 1})

    def test_what_was_not_confirmed_is_carried_to_the_next_report_and_nothing_is_counted_twice(self):
        self.add(KEY, PAGE)
        self.assertEqual(self.take(), {(KEY, PAGE): 1})
        self.add(KEY, PAGE)                                                  # the report failed: no commit
        self.assertEqual(self.take(), {(KEY, PAGE): 2})
        self.L.ew_latency_commit(ctypes.byref(self.l))                       # this one went through
        self.assertEqual(self.take(), {})
        self.add(KEY, PARTIAL)
        self.assertEqual(self.take(), {(KEY, PARTIAL): 1})

    def test_a_kind_or_class_out_of_range_is_ignored(self):
        self.add(9, PARTIAL)
        self.add(TAP, 9)
        self.add(-1, PARTIAL)
        self.assertEqual(self.take(), {})


if __name__ == "__main__":
    unittest.main()
