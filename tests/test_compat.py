"""node_core's platform on top of Molt (firmware/idf/common/ew_compat): the real ew_compat.cpp in build/fw/compat-test, with a Molt and an ESP-IDF made by the driver (tests/c/compat_test.cpp)."""
import json
import subprocess
import unittest

from tests.support import build


def run(*args):
    return json.loads(subprocess.run([str(build("build/fw/compat-test")), *map(str, args)], check=True, capture_output=True, text=True).stdout)


class TheStartOfTheBoard(unittest.TestCase):
    """What became of the last update is kept in the flash store (NVS). Every board started the store after ew_compat_init, so the boot report read nothing, said that nothing had gone back, and was not believed to be wrong
    by anybody. The order is ew_compat_init's own now: a board cannot get it wrong."""

    def test_the_log_then_the_store_then_the_report(self):
        self.assertEqual(run("boot", "ok"), {"did": "log nvs report", "log": ""})

    def test_a_store_of_another_version_or_without_a_free_page_starts_empty(self):
        for state in ("full", "newer"):
            r = run("boot", state)
            self.assertEqual(r["did"], "log nvs erase nvs report", state)
            self.assertIn("it starts empty", r["log"], state)

    def test_a_store_that_does_not_start_is_in_the_boot_log(self):
        """The report behind it knows nothing: the line before says why. Nothing is erased for an error that an empty store does not cure."""
        r = run("boot", "broken")
        self.assertEqual(r["did"], "log nvs report-blind")
        self.assertIn("no store", r["log"])


class AnImageThatCannotStart(unittest.TestCase):
    """No memory, or a node that does not start: it neither crashes nor restarts, so the bootloader never takes a new image back that ends there. It is the image's own fault, whatever the network does: a verdict
    (ota::rollback_and_reboot), which counts at once, and not one trial of three."""

    def test_on_trial_it_goes_back_as_unfit_and_says_why(self):
        for plat in ("none", "bare"):                    # before there is a platform, and on one that is not complete
            r = run("give_up", 1, plat, 1)
            self.assertEqual((r["on_trial"], r["did"]), (True, "verdict"), plat)
            self.assertIn("no memory", r["log"])

    def test_it_goes_through_the_restart_of_the_platform_when_there_is_one(self):
        """The trial boot log wraps it: what is left of the log is written first."""
        self.assertEqual(run("give_up", 1, "own", 1)["did"].split(" | ")[0], "log-written verdict")

    def test_with_nothing_to_go_back_to_it_stays_and_can_be_flashed(self):
        """A restart would leave the bootloader without any image. A restart that somebody asks for afterwards is an ordinary one."""
        self.assertEqual(run("give_up", 1, "bare", 0)["did"], "nowhere-to-go")
        self.assertEqual(run("give_up", 1, "own", 0)["did"], "log-written nowhere-to-go | log-written restart")

    def test_a_valid_image_stays_where_it_is(self):
        """The restart would bring the same image to the same end, for ever, and the port that can flash another one would come and go. The same when the state cannot be read."""
        for state in (0, 2):
            for plat in ("none", "bare"):
                r = run("give_up", state, plat, 1)
                self.assertEqual((r["on_trial"], r["did"], r["log"]), (False, "", ""), (state, plat))


class ARestartOnTrialIsNoVerdict(unittest.TestCase):
    def test_the_restart_of_the_node_is_an_ordinary_one(self):
        """What the node goes back for (no Hub, the owner's answer) may be over tomorrow: the bootloader takes the image back all the same, and Molt counts one trial of three."""
        self.assertEqual(run("restart")["did"], "log-written restart | log-written restart")


class WhatBecameOfTheLastUpdate(unittest.TestCase):
    def test_the_hub_hears_that_it_went_back_as_before(self):
        """sys.firmware.status `rejected` always meant "the last update went back". Molt's own `rejected` is new and says something else (this version need not be sent again): it is not put into the old field."""
        for went, rejected in ((0, 0), (1, 0), (1, 1)):
            self.assertEqual(run("info", went, rejected), {"pending": 0, "rejected": went}, (went, rejected))


class AnImageThatCannotBeConfirmed(unittest.TestCase):
    """The bootloader's record could not be written: the image is still on trial and the next restart takes it back. The platform said nothing about it, so the node told everybody that the update was done."""

    def test_the_platform_says_that_the_image_is_still_on_trial(self):
        r = run("confirm", 1, 0)
        self.assertTrue(r["on_trial"])
        self.assertNotEqual(r["rc"], 0)
        self.assertNotEqual(run("confirm", 2, 0)["rc"], 0)      # the answer of the write counts, not what can be read back

    def test_an_image_that_was_kept_or_was_never_on_trial_is_fine(self):
        for state in (0, 1, 2):
            self.assertEqual(run("confirm", state, 1), {"rc": 0, "on_trial": False}, state)


if __name__ == "__main__":
    unittest.main()
