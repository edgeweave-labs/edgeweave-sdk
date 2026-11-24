"""The input queue of the system layer (firmware/ew_system/ew_inbox.c): a move right behind a move replaces it, nothing else is merged or reordered, a stall cannot push the "up" out.

Why: the touch panel reports a move every few milliseconds. While the UI task is blocked (a refresh of the panel takes a second) they piled up and every stale one ran a Lua turn and a redraw, one
panel refresh after the other: the UI lagged behind the finger by as many refreshes as moves had queued up. The ring is a pure data structure, compiled into a .so for these tests."""
import ctypes
import unittest

from tests.support import build

EW_INBOX = 48
EV_KEY, EV_TOUCH, EV_DATA = 1, 2, 3
TAP, DOWN, MOVE, UP = 1, 2, 3, 4


class Ev(ctypes.Structure):
    """ew_ev (ew_inbox.h)"""
    _fields_ = [("type", ctypes.c_uint8), ("code", ctypes.c_uint8), ("pkey", ctypes.c_int8), ("kind", ctypes.c_uint8), ("x", ctypes.c_int16), ("y", ctypes.c_int16),
                ("t", ctypes.c_uint32), ("vlen", ctypes.c_uint8), ("cap", ctypes.c_char * 12), ("name", ctypes.c_char * 12), ("val", ctypes.c_uint8 * 24)]


class Inbox(ctypes.Structure):
    """ew_inbox (ew_inbox.h)"""
    _fields_ = [("q", Ev * EW_INBOX), ("head", ctypes.c_uint), ("tail", ctypes.c_uint), ("coalesced", ctypes.c_uint), ("dropped", ctypes.c_uint)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_inbox.so")))
    pi, pe = ctypes.POINTER(Inbox), ctypes.POINTER(Ev)
    L.ew_inbox_init.argtypes = [pi]
    L.ew_inbox_push.argtypes = [pi, pe]
    L.ew_inbox_push.restype = ctypes.c_int
    L.ew_inbox_pop.argtypes = [pi, pe]
    L.ew_inbox_pop.restype = ctypes.c_int
    L.ew_inbox_empty.argtypes = [pi]
    L.ew_inbox_empty.restype = ctypes.c_int
    L.ew_inbox_count.argtypes = [pi]
    L.ew_inbox_count.restype = ctypes.c_uint
    return L


class Queue(unittest.TestCase):
    def setUp(self):
        self.L = lib()
        self.b = Inbox()
        self.L.ew_inbox_init(ctypes.byref(self.b))

    def push(self, type_=EV_TOUCH, kind=0, x=0, y=0, t=0, code=0):
        return self.L.ew_inbox_push(ctypes.byref(self.b), ctypes.byref(Ev(type=type_, kind=kind, x=x, y=y, t=t, code=code)))

    def touch(self, kind, x=0, y=0, t=0):
        return self.push(EV_TOUCH, kind, x, y, t)

    def pop(self):
        e = Ev()
        return e if self.L.ew_inbox_pop(ctypes.byref(self.b), ctypes.byref(e)) else None

    def drain(self):
        out = []
        while (e := self.pop()) is not None:
            out.append((e.type, e.kind, e.x, e.y, e.t))
        return out


class MovesAreCoalesced(Queue):
    def test_a_move_right_behind_a_move_replaces_it_and_only_the_latest_position_is_delivered(self):
        self.assertEqual(self.touch(DOWN, 10, 10, 1), 1)
        self.assertEqual(self.touch(MOVE, 20, 20, 2), 1)
        self.assertEqual(self.touch(MOVE, 30, 30, 3), 2)
        self.assertEqual(self.touch(MOVE, 40, 40, 4), 2)
        self.assertEqual(self.touch(UP, 40, 40, 5), 1)
        self.assertEqual(self.drain(), [(EV_TOUCH, DOWN, 10, 10, 1), (EV_TOUCH, MOVE, 40, 40, 4), (EV_TOUCH, UP, 40, 40, 5)])
        self.assertEqual(self.b.coalesced, 2)

    def test_moves_separated_by_another_event_are_not_merged(self):
        self.touch(MOVE, 1, 1, 1)
        self.push(EV_KEY, code=3, t=2)                       # something observed the first move in between: it stays
        self.touch(MOVE, 2, 2, 3)
        self.assertEqual([e[:2] for e in self.drain()], [(EV_TOUCH, MOVE), (EV_KEY, 0), (EV_TOUCH, MOVE)])

    def test_down_up_and_tap_are_never_merged_or_reordered(self):
        for k in (DOWN, UP, TAP, DOWN, UP):
            self.touch(k)
        self.assertEqual([e[1] for e in self.drain()], [DOWN, UP, TAP, DOWN, UP])

    def test_a_move_of_another_contact_after_an_up_starts_a_new_run(self):
        self.touch(DOWN, 1, 1, 1)
        self.touch(MOVE, 2, 2, 2)
        self.touch(UP, 2, 2, 3)
        self.touch(DOWN, 50, 50, 4)
        self.touch(MOVE, 51, 51, 5)
        self.assertEqual([e[1] for e in self.drain()], [DOWN, MOVE, UP, DOWN, MOVE])

    def test_a_long_stall_does_not_fill_the_ring_and_the_up_is_not_lost(self):
        """The UI task is blocked for a second: 100 moves arrive. The old ring dropped everything after the 47th event, the up among them."""
        self.touch(DOWN, 0, 0, 0)
        for i in range(1, 101):
            self.touch(MOVE, i, i, i)
        self.assertEqual(self.touch(UP, 100, 100, 101), 1)
        self.assertEqual(self.drain(), [(EV_TOUCH, DOWN, 0, 0, 0), (EV_TOUCH, MOVE, 100, 100, 100), (EV_TOUCH, UP, 100, 100, 101)])
        self.assertEqual(self.b.dropped, 0)

    def test_the_time_of_a_replaced_move_is_the_time_of_the_newest_one(self):
        self.touch(MOVE, 1, 1, 10)
        self.touch(MOVE, 2, 2, 90)
        self.assertEqual(self.drain(), [(EV_TOUCH, MOVE, 2, 2, 90)])


class TheRingItself(Queue):
    def test_events_come_out_in_the_order_they_went_in(self):
        for i in range(5):
            self.push(EV_DATA, t=i)
        self.assertEqual([e[4] for e in self.drain()], [0, 1, 2, 3, 4])
        self.assertTrue(self.L.ew_inbox_empty(ctypes.byref(self.b)))

    def test_a_full_ring_drops_the_new_event_and_counts_it(self):
        for i in range(EW_INBOX - 1):
            self.assertEqual(self.push(EV_DATA, t=i), 1)
        self.assertEqual(self.L.ew_inbox_count(ctypes.byref(self.b)), EW_INBOX - 1)
        self.assertEqual(self.push(EV_DATA, t=99), 0)
        self.assertEqual(self.b.dropped, 1)
        self.assertEqual(len(self.drain()), EW_INBOX - 1)

    def test_the_ring_wraps_around(self):
        for r in range(3):
            for i in range(EW_INBOX - 1):
                self.push(EV_DATA, t=r * 100 + i)
            self.assertEqual([e[4] for e in self.drain()], [r * 100 + i for i in range(EW_INBOX - 1)])

    def test_pop_on_an_empty_ring_gives_nothing(self):
        self.assertIsNone(self.pop())


if __name__ == "__main__":
    unittest.main()
