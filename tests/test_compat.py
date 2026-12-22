"""node_core's platform on top of Molt (firmware/idf/common/ew_compat): the real ew_compat.cpp in build/fw/compat-test, with a Molt and an ESP-IDF made by the driver (tests/c/compat_test.cpp)."""
import json
import subprocess
import unittest

from tests.support import build


def run(*args):
    return json.loads(subprocess.run([str(build("build/fw/compat-test")), *map(str, args)], check=True, capture_output=True, text=True).stdout)


class AnImageThatCannotStart(unittest.TestCase):
    """No memory, or a node that does not start: it neither crashes nor restarts, so the bootloader never takes a new image back that ends there."""

    def test_on_trial_it_restarts_into_the_one_before_it_and_says_why(self):
        for plat in ("none", "bare"):                    # before there is a platform, and on one that is not complete
            r = run("give_up", 1, plat)
            self.assertEqual((r["on_trial"], r["restarts"], r["own"]), (True, 1, 0), plat)
            self.assertIn("no memory", r["log"])

    def test_the_restart_goes_through_the_platform_when_there_is_one(self):
        """The trial boot log wraps it: what is left of the log is written first."""
        r = run("give_up", 1, "own")
        self.assertEqual((r["restarts"], r["own"]), (0, 1))

    def test_a_valid_image_stays_where_it_is(self):
        """The restart would bring the same image to the same end, for ever, and the port that can flash another one would come and go. The same when the state cannot be read."""
        for state in (0, 2):
            for plat in ("none", "own"):
                r = run("give_up", state, plat)
                self.assertEqual((r["on_trial"], r["restarts"], r["own"], r["log"]), (False, 0, 0, ""), (state, plat))


if __name__ == "__main__":
    unittest.main()
