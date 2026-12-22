"""weave.ui `pressed`: a tap belongs to the picture the finger saw. The runtime gives a touch the number of the picture that was finished on the panel when the finger came down (`seen`) and a show its own
number (`mark`); here both are set by hand: `at(n)` = the finger came down while picture n was on the panel."""
import unittest

from tests.support_rt import run_lua
from tests.test_ui_keyboard import PRELUDE

SETUP = PRELUDE + r'''
local mark, seen = 0, nil
screen.show = function() mark = mark + 1 weave._mark = mark return { ok = true } end
weave._seen = function() return seen end
local ui = U.new(screen, text)
local function page(view, spots)                     -- { { id, x }, ... }: buttons of 100 px in one row
  ui:clear_hotspots(view)
  for _, s in ipairs(spots) do ui:hotspot(s[2], 0, 100, 50, s[1], function(_, x) weave.log("did " .. view .. "." .. s[1] .. " at " .. x) end) end
  ui:flush()
end
local function at(n, x) seen = n ui:tap(x, 10) end
'''


def did(body):
    return [x for x in run_lua(SETUP + body) if x.startswith("did ")]


class Pressed(unittest.TestCase):
    def test_a_press_on_the_page_before_does_nothing_on_this_one(self):
        self.assertEqual(did('page("ask:net", { { "allow", 0 } }) at(1, 5) page("ask:mic", { { "allow", 0 } }) at(1, 5) at(1, 5) at(2, 6)'),
                         ["did ask:net.allow at 5", "did ask:mic.allow at 6"])

    def test_the_same_button_pressed_again_before_its_picture_is_there_counts(self):
        self.assertEqual(len(did('page("p", { { "plus", 0 } }) for i = 1, 5 do at(1, 5) page("p", { { "plus", 0 } }) end')), 5)

    def test_a_thing_that_moved_is_still_what_was_pressed(self):
        self.assertEqual(did('page("list", { { "other", 0 } }) page("list", { { "home", 0 }, { "other", 200 } }) at(1, 7)'), ["did list.other at 207"])

    def test_two_things_with_one_name_are_not_guessed(self):
        self.assertEqual(did('page("l", { { "x", 0 } }) page("l", { { "a", 0 }, { "x", 200 }, { "x", 300 } }) at(1, 7)'), [])

    def test_a_spot_that_was_empty_then_does_nothing(self):
        self.assertEqual(did('page("l", { { "a", 0 } }) page("l", { { "a", 0 }, { "b", 200 } }) at(1, 207) at(2, 207)'), ["did l.b at 207"])

    def test_the_picture_the_app_was_opened_with_is_its_first_one(self):
        """The system shows the app's last picture before it runs: no show of this run has its number yet."""
        self.assertEqual(did('mark = 10 page("l", { { "a", 0 } }) at(9, 5)'), ["did l.a at 5"])

    def test_a_press_older_than_what_is_remembered_does_nothing(self):
        self.assertEqual(did('for i = 1, 12 do page("p" .. i, { { "a", 0 } }) end at(2, 5) at(12, 5)'), ["did p12.a at 5"])

    def test_without_the_number_nothing_is_judged(self):
        self.assertEqual(did('page("p", { { "a", 0 } }) page("q", { { "b", 0 } }) at(nil, 5)'), ["did q.b at 5"])

    def test_a_page_that_is_drawn_again_and_again_is_remembered_once(self):
        self.assertEqual([x for x in run_lua(SETUP + 'for i = 1, 30 do page("p", { { "a", 0 } }) end weave.log("n=" .. #ui.shown)') if x.startswith("n=")], ["n=1"])


if __name__ == "__main__":
    unittest.main()
