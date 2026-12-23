"""node_shown_at (firmware/node_core): which picture was finished on the panel at a moment. The system layer asks it when a finger comes down, so that a tap belongs to the picture the finger saw."""
import subprocess
import unittest

from tests.support import build


class Shown(unittest.TestCase):
    def test_the_picture_that_was_finished_then_not_the_one_that_was_drawn(self):
        out = subprocess.run([str(build("build/fw/node-shown-test"))], capture_output=True, text=True, check=True, timeout=20).stdout
        self.assertEqual(out.splitlines(), [
            "nothing was shown: none",
            "the first picture: 1",
            "while the second moves: 1",
            "after the second: 2",
            "before it ended: 1",
            "the one in between never was there: 4",
            "the same picture under a new number: 5",
            "... also for a press before it was drawn: 5",
            "a refresh that failed: 6",                         # what the panel shows is not known, and nobody may be left without a way to press
            "the newest of many: 14",
            "older than what is kept: 0",
        ])


if __name__ == "__main__":
    unittest.main()
