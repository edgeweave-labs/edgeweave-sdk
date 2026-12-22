"""The picture a launch shows at once, and the place an app comes back to: firmware/ew_system/recent.c in build/fw/recent-test (tests/c/recent_test.c), with a system around it that the driver makes.

When a launch shows a picture first and when it does not (a deep link, a notice, launch arguments) is decided in fgapp.c, and the HOME key in ew_system.c: those need the whole system layer, which is driven by the
simulated device of a product."""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

EMPTY = {"scene": {"background": "white", "elements": []}}


def page(name):
    return {"scene": {"background": "white", "elements": [{"kind": "text", "text": name}]}}


class Recent(unittest.TestCase):
    def setUp(self):
        self.proc = subprocess.Popen([str(build("build/fw/recent-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.end)

    def end(self):
        self.proc.stdin.close()
        self.proc.stdout.close()
        self.assertEqual(self.proc.wait(10), 0, "something was not given back")

    def do(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        r = json.loads(self.proc.stdout.readline())
        self.assertNotEqual(r["rc"], -99, line)
        return r

    def draw(self, name, title="-"):
        self.do("draw %s %s" % (cbor.dumps(page(name)).hex(), title))

    def ran(self, app, *pages, rev="1"):
        """A run of an app: its first page, an input, and the pages it went to."""
        self.do("run %s %s" % (app, rev))
        self.draw(pages[0], title="t_" + pages[0])
        self.do("input")
        for p in pages[1:]:
            self.draw(p, title="t_" + p)
            self.do("input")

    def launch(self, app, rev="1"):
        r = self.do("launch %s %s" % (app, rev))
        if r["shown"] is None:
            return None
        self.assertEqual(r["left"], 1, "the app starts from a clean session")
        name, scene, title, held = r["shown"]
        self.assertEqual((name, held), (app, 1))                    # the frame is this app's, and a line for the top of the screen waits for the app's own picture
        return cbor.loads(bytes.fromhex(scene)), title


class ThePicture(Recent):
    def test_it_is_the_page_the_app_starts_at_and_not_the_one_it_was_left_at(self):
        self.ran("notes", "list", "entry", "editor")
        self.assertEqual(self.launch("notes"), (page("list"), "t_list"))

    def test_an_app_that_has_not_run_shows_its_frame_with_nothing_in_it(self):
        self.assertEqual(self.launch("notes"), (EMPTY, ""))

    def test_an_app_that_draws_the_whole_screen_has_no_frame_to_show_but_a_picture(self):
        self.do("run photos 1")
        self.do("chrome photos 1")
        self.assertIsNone(self.launch("photos"))
        self.ran("photos", "wall")
        self.assertEqual(self.launch("photos")[0], page("wall"))

    def test_another_version_of_the_app_does_not_show_the_picture_of_the_old_one(self):
        self.ran("notes", "list", rev="1")
        self.assertEqual(self.launch("notes", rev="2"), (EMPTY, ""))

    def test_each_run_brings_a_newer_one(self):
        self.ran("notes", "monday")
        self.ran("notes", "tuesday")
        self.assertEqual(self.launch("notes")[0], page("tuesday"))

    def test_what_lies_on_top_of_an_app_is_not_its_picture(self):
        self.do("run notes 1")
        self.draw("list")
        self.do("overlay 1")
        self.draw("volume")
        self.do("input")
        self.do("overlay 0")
        self.draw("list")
        self.do("input")
        self.assertEqual(self.launch("notes")[0], page("list"))

    def test_the_lock_screen_is_neither_kept_nor_shown(self):
        self.ran("standby", "clock")
        self.assertIsNone(self.launch("standby"))

    def test_without_memory_the_older_picture_does(self):
        self.ran("notes", "monday")
        self.do("no_memory 1")
        self.ran("notes", "a much longer name of a day")
        self.assertEqual(self.launch("notes")[0], page("monday"))
        self.do("no_memory 0")


class ThePlace(Recent):
    def test_an_app_that_says_where_it_is_gets_it_back_with_the_picture_of_that_page(self):
        self.ran("notes", "list")
        self.draw("entry", title="t_entry")
        self.assertEqual(self.do("place entry-7")["rc"], 0)
        self.assertEqual(self.do("where notes")["place"], "entry-7")
        self.assertEqual(self.launch("notes"), (page("entry"), "t_entry"))

    def test_the_input_after_it_does_not_take_another_picture(self):
        self.do("run notes 1")
        self.draw("entry")
        self.do("place entry-7")
        self.draw("menu")
        self.do("input")
        self.assertEqual(self.launch("notes")[0], page("entry"))

    def test_a_place_that_does_not_fit_is_refused_and_the_one_before_it_stays(self):
        self.do("run notes 1")
        self.draw("entry")
        self.assertEqual(self.do("place " + "x" * 31)["rc"], 0)
        self.assertEqual(self.do("place " + "y" * 32)["rc"], -1)
        self.assertEqual(self.do("where notes")["place"], "x" * 31)

    def test_an_app_that_is_removed_leaves_nothing(self):
        self.ran("notes", "list")
        self.do("place here")
        self.do("drop notes")
        self.assertEqual(self.do("where notes")["place"], "")
        self.assertEqual(self.launch("notes"), (EMPTY, ""))


class HowMany(Recent):
    def test_the_one_that_ran_longest_ago_makes_room(self):
        self.ran("a", "pa")
        self.ran("b", "pb")
        self.ran("a", "pa2")
        self.ran("c", "pc")                                         # two are remembered: b goes
        self.assertEqual([self.launch(x)[0] for x in "abc"], [page("pa2"), EMPTY, page("pc")])

    def test_a_device_that_remembers_none_shows_nothing_before_the_app(self):
        self.do("room 0")
        self.ran("a", "pa")
        self.assertIsNone(self.launch("a"))
        self.assertEqual(self.do("run a 1")["rc"], 0)
        self.assertEqual(self.do("place here")["rc"], -1)


if __name__ == "__main__":
    unittest.main()
