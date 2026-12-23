"""What node_core does before the panel is told to refresh, and what it leaves for after.

A person who presses a key waits for everything that comes before the panel starts to move. The ghost accounting (a walk over every changed pixel, about 70 ms for a large picture on a 800x480 panel) is not
needed for the refresh it belongs to: the decision is taken with the debt from before, and so is what the log and the panel are told. It is done while the panel moves, before the old picture is replaced.

Driven through build/fw/node-refresh-order-test (tests/c/node_refresh_order_test.c): the real node_core on a fake platform that reports the ledger, the baseline, the marker and the picture at the moment of
every present. The ledger is computed here a second time, from the rules (every pixel that changed in a partial refresh is one on its 16x16 tile, the offline marker is one per pixel, a full refresh clears), and
the two have to agree tile by tile after every command: the accounting moved, its numbers did not.
"""
import json
import random
import subprocess
import unittest

from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-refresh-order-test"
W, H, TILE = 96, 64, 16
COLS, ROWS = W // TILE, H // TILE
MARKER = (W - 12, 2, 10, 10)
UNKNOWN = 65535                                          # what a tile counts as when nobody knows what it went through


def pixels(hexed):
    raw = bytes.fromhex(hexed)
    return [(raw[i // 8] >> (i % 8)) & 1 for i in range(W * H)]


def tile(x, y):
    return (y // TILE) * COLS + x // TILE


def ledger_after(before, present):
    """The rules of the ledger, written again: `present` is the event of one present, its base and fb are the old and the new picture."""
    if not present["partial"]:
        return [0] * len(before)
    out = list(before)
    if present["dirty"]:                                 # a new picture: compared with the one on the panel
        old, new = pixels(present["base"]), pixels(present["fb"])
        for i, (a, b) in enumerate(zip(old, new)):
            if a != b:
                out[tile(i % W, i // W)] += 1
    if present["offline"]:                               # the marker is drawn or erased: it is not in the picture, every pixel of it counts
        for y in range(MARKER[1], MARKER[1] + MARKER[3]):
            for x in range(MARKER[0], MARKER[0] + MARKER[2]):
                out[tile(x, y)] += 1
    return [min(v, 65535) for v in out]


def scene(*rects):
    return {"background": "white", "elements": [{"kind": "rect", "x": x, "y": y, "w": w, "h": h, "color": "black", "filled": True} for x, y, w, h in rects]}


class Node:
    """The driver, and beside it the model: `ledger` is what the rules say the ledger is."""

    def __init__(self, case):
        self.case = case
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.ledger = None
        self.base = None

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.close()
        except BrokenPipeError:
            pass
        self.proc.wait(5)
        self.proc.stdout.close()

    def raw(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        presents = []
        while True:
            row = self.proc.stdout.readline()
            if not row:
                raise RuntimeError("node-refresh-order-test ended (%s)" % self.proc.poll())
            e = json.loads(row)
            if e["event"] == "done":
                return presents, e
            presents.append(e)

    def boot(self, how="boot"):
        """A new node on the store: what it knows about the panel comes from there, so the model starts again from what the first command finds."""
        self.raw(how)
        self.ledger, self.base = None, None

    def do(self, line):
        """One command. Every present in it saw the ledger and the picture of the panel from before it, and the marker on flash; afterwards the ledger is what the rules say."""
        presents, done = self.raw(line)
        for p in presents:
            if self.ledger is not None:
                self.case.assertEqual(p["ledger"], self.ledger, "%s: the panel is told first, the accounting is done after that" % line)
                self.case.assertEqual(p["base"], self.base, "%s: the old picture is still there when the panel is told" % line)
            self.case.assertEqual(p["mark"], 1, "%s: the store is marked behind before the panel moves" % line)
            self.case.assertEqual(p["overlap"], 0, "%s: a refresh in flight ended before the next one" % line)
            self.ledger = ledger_after(p["ledger"], p)
            self.base = p["fb"] if p["dirty"] else p["base"]    # not dirty: only the marker was drawn or erased, the picture under it is the same
        if self.ledger is None:
            self.ledger, self.base = done["ledger"], done["base"]
        else:
            self.case.assertEqual(done["ledger"], self.ledger, "%s: the ledger" % line)
            if presents and done["base_valid"]:
                self.case.assertEqual(done["base"], self.base, "%s: the picture of the panel" % line)
        if presents:
            self.case.assertEqual(done["result_ghost"], max(self.ledger), "%s: the result tells the debt after the refresh" % line)
        return presents, done

    def show(self, s, **extra):
        return self.do("show " + cbor.dumps(dict({"scene": s}, **extra)).hex())


class Base(unittest.TestCase):
    def setUp(self):
        self.node = Node(self)
        self.addCleanup(self.node.close)


class ThePanelIsToldBeforeTheAccounting(Base):
    def test_a_partial_refresh(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        p, done = n.show(scene((10, 10, 30, 24)))
        self.assertEqual([e["partial"] for e in p], [1])
        self.assertEqual(sum(done["ledger"]) - sum(p[0]["ledger"]), 30 * 4, "four more rows of thirty pixels")

    def test_a_full_refresh_clears_the_ledger_after_the_panel_was_told(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.show(scene((10, 10, 40, 30)))
        p, done = n.show(scene((0, 0, 50, 50)), refresh="full")
        self.assertEqual([e["partial"] for e in p], [0])
        self.assertGreater(max(p[0]["ledger"]), 0)
        self.assertEqual(max(done["ledger"]), 0)

    def test_the_hold_of_a_sleeping_screen(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.show(scene((10, 10, 40, 30)))
        n.raw("state")
        p, done = n.raw("full")
        self.assertEqual(p[0]["ledger"], n.ledger)
        self.assertEqual(p[0]["mark"], 1)
        self.assertEqual((max(done["ledger"]), done["result_ghost"]), (0, 0))

    def test_the_offline_marker_and_the_picture_that_erases_it(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        drawn = []
        for _ in range(6):
            drawn += n.do("cycle")[0]
        self.assertEqual([(e["partial"], e["offline"]) for e in drawn], [(1, 1)], "the hub is out of reach: the marker is drawn once")
        p, _ = n.show(scene((10, 10, 30, 28)))
        self.assertEqual([(e["partial"], e["offline"], e["dirty"]) for e in p], [(1, 1, 1)], "the picture and the marker are two accounts")

    def test_a_refresh_that_fails_is_in_the_ledger_too_and_the_next_one_is_full(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.do("fail 1")
        p, done = n.show(scene((10, 10, 30, 24)))
        self.assertEqual((p[0]["partial"], done["unsure"]), (1, 1))
        p, done = n.show(scene((10, 10, 30, 26)))
        self.assertEqual((p[0]["partial"], done["unsure"], max(done["ledger"])), (0, 0, 0))


class PresentsThatNobodyWaitsFor(Base):
    def test_quick_presses(self):
        """The pictures that come while the panel moves replace each other; the last one goes out when it is still, compared with the picture the panel has."""
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.do("nowait 1")
        p, _ = n.show(scene((10, 10, 30, 24)))
        self.assertEqual([e["nowait"] for e in p], [1])
        n.do("busy 9")
        for h in (28, 32, 36):
            p, done = n.show(scene((10, 10, 30, h)))
            self.assertEqual((p, done["due"]), ([], 1))
        n.do("busy 0")
        p, done = n.do("due")
        self.assertEqual((len(p), done["due"]), (1, 0))
        self.assertEqual(sum(done["ledger"]) - sum(p[0]["ledger"]), 30 * 12, "from the picture on the panel to the last one, the two between do not count")

    def test_one_that_ended_badly(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.do("nowait 1")
        n.show(scene((10, 10, 30, 24)))
        n.do("fail_end 1")
        p, _ = n.show(scene((10, 10, 30, 28)))
        self.assertEqual([e["partial"] for e in p], [0])

    def test_before_a_sleep_the_waiting_picture_goes_out_and_the_store_has_the_ledger_of_after(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.do("nowait 1")
        n.show(scene((10, 10, 30, 24)))
        n.do("busy 9")
        n.show(scene((10, 10, 30, 30)))
        n.do("busy 0")
        p, done = n.do("finish")
        self.assertEqual((len(p), done["due"]), (1, 0))
        n.do("flush")
        before = (n.ledger, n.base)
        n.boot()
        p, done = n.show(scene((10, 10, 30, 30)))        # the same picture: the store was not behind, nothing moves
        self.assertEqual(p, [])
        self.assertEqual((done["ledger"], done["base"]), before)


class TheOldOrderIsStillThere(unittest.TestCase):
    """node_set_quick_start(0), what a device setting turns off: the accounting comes before the panel again, and the board is told to leave the end of a refresh to the next picture."""

    def pair(self):
        nodes = [Node(self), Node(self)]
        for n in nodes:
            self.addCleanup(n.close)
        nodes[1].raw("quick 0")
        return nodes

    def test_the_accounting_is_done_when_the_panel_is_told(self):
        quick, old = self.pair()
        for n in (quick, old):
            n.raw("show " + cbor.dumps({"scene": scene((10, 10, 30, 20))}).hex())
        line = "show " + cbor.dumps({"scene": scene((10, 10, 30, 24))}).hex()
        (a,), done_a = quick.raw(line)
        (b,), done_b = old.raw(line)
        self.assertEqual((a["late_end"], b["late_end"]), (0, 1))
        self.assertEqual(b["ledger"], ledger_after(a["ledger"], a), "already counted when the panel is told")
        self.assertEqual(a["base"], b["base"], "the old picture is still there")
        self.assertEqual(b["mark"], 1)
        self.assertEqual(done_a, done_b)

    def test_it_is_a_matter_of_order_only(self):
        """The same few hundred steps on both, the switch of one of them thrown now and then: the panel gets the same refreshes, and after every step ledger, picture and result are the same."""
        rnd = random.Random(521)
        quick, other = self.pair()
        seen = {0: 0, 1: 0}
        for _ in range(400):
            step = rnd.random()
            if step < 0.75:
                rects = [(rnd.randrange(80), rnd.randrange(48), rnd.randrange(1, 60), rnd.randrange(1, 40)) for _ in range(rnd.randrange(1, 4))]
                line = "show " + cbor.dumps({"scene": scene(*rects), "refresh": rnd.choice(["auto", "auto", "partial", "full"])}).hex()
            else:
                line = rnd.choice(["nowait 0", "nowait 1", "busy 2", "due", "finish", "flush", "fail 1", "fail_end 1", "cycle", "cycle"])
            if rnd.random() < 0.1:
                other.raw("quick %d" % rnd.randrange(2))
            (a, done_a), (b, done_b) = quick.raw(line), other.raw(line)
            self.assertEqual(done_a, done_b, line)
            self.assertEqual([(e["partial"], e["rect"], e["nowait"], e["fb"]) for e in a], [(e["partial"], e["rect"], e["nowait"], e["fb"]) for e in b], line)
            for e in b:
                seen[e["late_end"]] += 1
        self.assertGreater(min(seen.values()), 20)


class ThePowerFailsInTheRefresh(Base):
    def test_the_next_boot_knows_that_the_store_is_behind(self):
        n = self.node
        n.show(scene((10, 10, 30, 20)))
        n.do("flush")
        p, _ = n.show(scene((10, 10, 30, 24)))
        self.assertEqual(p[0]["partial"], 1)
        n.boot("boot_at_present")
        p, done = n.show(scene((10, 10, 30, 24)))
        self.assertEqual([e["partial"] for e in p], [0], "what the panel shows is not known: a full refresh")
        self.assertEqual(min(p[0]["ledger"]), UNKNOWN, "and the debt counts as high until it is washed")
        self.assertEqual(max(done["ledger"]), 0)


class TheNumbersAreTheSame(Base):
    def test_a_few_hundred_random_steps(self):
        """Everything mixed; Node.do compares the ledger, the baseline and the result after every step, and the order at every present."""
        rnd = random.Random(520)
        kinds = {"partial": 0, "full": 0, "marker": 0, "waited": 0, "failed": 0}
        n = self.node
        n.show(scene((1, 1, 9, 9)))
        for _ in range(600):
            step = rnd.random()
            if step < 0.70:
                rects = [(rnd.randrange(80), rnd.randrange(48), rnd.randrange(1, 60), rnd.randrange(1, 40)) for _ in range(rnd.randrange(1, 4))]
                p, done = n.show(scene(*rects), refresh=rnd.choice(["auto", "auto", "partial", "partial", "full"]))
                kinds["waited"] += done["due"]
            elif step < 0.76:
                p, done = n.do("nowait %d" % rnd.randrange(2))
            elif step < 0.82:
                p, done = n.do("busy %d" % rnd.randrange(4))
            elif step < 0.88:
                p, done = n.do(rnd.choice(["due", "finish"]))
            elif step < 0.92:
                p, done = n.do("flush")
            elif step < 0.94:
                p, done = n.do(rnd.choice(["fail 1", "fail_end 1"]))
                kinds["failed"] += 1
            else:
                p, done = [], None
                for _ in range(rnd.randrange(1, 5)):
                    q, done = n.do("cycle")
                    p += q
            for e in p:
                kinds["partial" if e["partial"] else "full"] += 1
                kinds["marker"] += 1 if e["offline"] else 0
        for k, v in kinds.items():
            self.assertGreater(v, 5, "the walk has to pass through %s" % k)


if __name__ == "__main__":
    unittest.main()
