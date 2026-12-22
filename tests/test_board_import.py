"""What a board profile may hold (contract/boardprofile.py) and that the file an import saves is the one that was validated (contract/boardlib.py)."""
import json
import re
import tempfile
import time
import tomllib
import unittest
from pathlib import Path
from unittest import mock

import contract
from contract import boardlib as lib, boardprofile as bp

HEAD = 'id = "x1"\nname = "x"\nchip = "none"\n'
CAP = '\n[[capability]]\nid = "t"\nkind = "sense.temperature"\n'
# The string of `source` ends in a line that looks like the field `status`. Whoever replaces that line moves the end of the string, and what was the text of `revision` becomes fields.
MOVED = HEAD + 'source = """\nstatus = """\nrevision = """\nhomepage = "javascript:alert(1)"\nstatus = "draft"\nrevision = """\n# """\n' + CAP


def screen(**spec):
    s = {"width": 200, "height": 100, "palette": ["white", "black"], "font_tiers": ["small"], "max_elements": 4, "max_mask_bytes": 50, "refresh": "fast", "sleepy": False}
    s.update(spec)
    return {"id": "s", "kind": "display.scene", "spec": s}


class ImportTests(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-board-import-")
        self.addCleanup(d.cleanup)
        self.mine = Path(d.name)

    def put(self, text, **kw):
        return lib.import_text(text, [(self.mine, lib.MINE)], self.mine, **kw)

    def saved(self, model):
        return tomllib.loads((self.mine / (model + ".toml")).read_text(encoding="utf-8"))

    def test_what_is_saved_is_what_was_validated_and_the_status(self):
        self.assertEqual(lib.check_text(MOVED)[1], [])
        self.put(MOVED)
        self.assertEqual(self.saved("x1"), {**tomllib.loads(MOVED), "status": "draft"})
        self.assertNotIn("homepage", self.saved("x1"))

    def test_the_same_for_the_id(self):
        text = 'name = "x"\nchip = "none"\nsource = """\nid = """\nrevision = """\nhomepage = "javascript:alert(1)"\nrevision = """\n# """\nid = "x1"\n' + CAP
        self.put(text, model_id="x2")
        self.assertEqual(self.saved("x2"), {**tomllib.loads(text), "id": "x2", "status": "draft"})

    def test_a_line_in_a_text_is_not_the_field(self):
        text = HEAD + 'source = """\nstatus = "verified"\n"""\nstatus = "verified"  # mine\n' + CAP
        self.put(text)
        self.assertEqual(self.saved("x1"), {**tomllib.loads(text), "status": "draft"})
        self.assertIn('status = "draft"  # mine', (self.mine / "x1.toml").read_text(encoding="utf-8"))

    def test_an_edit_that_cannot_be_made_is_refused_and_nothing_is_saved(self):
        with self.assertRaises(lib.LibraryError) as cm:
            self.put(HEAD + '"status" = "draft"\n' + CAP)                # the key in quotes: a second one in front of the tables would be one too many
        self.assertIn(cm.exception.code, ("edit_failed", "invalid"))
        self.assertEqual(list(self.mine.iterdir()), [])

    def test_a_name_with_a_line_feed_behind_it_is_no_name(self):
        for text, kw in ((HEAD.replace('"x1"', '"x1\\n"') + CAP, {}), (HEAD + CAP, {"model_id": "x1\n"})):
            with self.subTest(kw), self.assertRaises(lib.LibraryError):
                self.put(text, **kw)
        self.assertEqual(list(self.mine.iterdir()), [])


class RuleTests(unittest.TestCase):
    def codes(self, *caps):
        return [(p["path"], p["code"]) for p in bp.validate({"id": "x", "name": "x", "chip": "none", "capability": list(caps)})]

    def test_every_pattern_ends_where_the_text_ends(self):
        """`$` of Python also matches before a line feed at the end; in the schema it says the end."""
        patterns = re.findall(r'"pattern": "((?:[^"\\]|\\.)*)"', bp.SCHEMA_PATH.read_text(encoding="utf-8"))
        self.assertGreater(len(patterns), 5)
        for p in patterns:
            self.assertNotIn("$", json.loads('"%s"' % p)[:-1], p)                      # only at the end: that is what check_schema translates
        node = {"type": "string", "pattern": "^[a-z]+$"}
        self.assertEqual(bp.check_schema("abc", node, node), [])
        self.assertEqual([x["code"] for x in bp.check_schema("abc\n", node, node)], ["pattern"])

    def test_a_screen_has_a_size_and_colours_and_its_picture_fits_into_a_message(self):
        self.assertEqual(self.codes(screen()), [])
        self.assertEqual(self.codes(screen(width=1000, height=1000)), [])
        at = "capability[0].spec."
        for spec, want in ((dict(width=0), [(at + "width", "min")]), (dict(height=-1), [(at + "height", "min")]), (dict(width=5000, height=1), [(at + "width", "max")]),
                           (dict(palette=[]), [(at + "palette", "min_items")]), (dict(palette=["white"] * 257), [(at + "palette", "max_items")]),
                           (dict(width=1001, height=1000), [(at + "pixels", "max")])):
            with self.subTest(str(spec)[:60]):
                self.assertEqual(self.codes(screen(**spec)), want)

    def test_a_board_has_at_most_64_capabilities(self):
        caps = [{"id": "t%d" % i, "kind": "sense.temperature"} for i in range(65)]
        self.assertEqual(self.codes(*caps[:64]), [])
        self.assertEqual(self.codes(*caps), [("capability", "max_items")])

    def test_the_limits_are_asked_the_same_way_for_a_declaration(self):
        self.assertEqual(contract.checker().limits("display.scene", screen()["spec"]), [])
        self.assertEqual(contract.checker().limits("display.scene", screen(width=0)["spec"]), [("width", "min", {"min": 1, "got": 0})])
        self.assertEqual(contract.checker().limits("sense.temperature", {}), [])
        self.assertEqual(contract.checker().limits("plugin.kind", {"width": 0}), [])


class FolderTests(unittest.TestCase):
    """`board.toml` in a folder says: this folder is one board pack. My models are never a pack, whatever a model there is called."""

    def setUp(self):
        d = tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-board-import-")
        self.addCleanup(d.cleanup)
        self.mine = Path(d.name)
        lib.import_text(HEAD + CAP, [(self.mine, lib.MINE)], self.mine)

    def test_a_model_may_not_be_called_like_the_file_of_a_pack(self):
        for kw, text in (({}, HEAD.replace('"x1"', '"board"')), ({"model_id": "board"}, HEAD)):
            with self.assertRaises(lib.LibraryError) as cm:
                lib.import_text(text + CAP, [(self.mine, lib.MINE)], self.mine, **kw)
            self.assertEqual(cm.exception.code, "reserved_id")

    def test_one_that_is_there_already_does_not_hide_the_others(self):
        (self.mine / "board.toml").write_text(HEAD.replace('"x1"', '"board"') + CAP, encoding="utf-8")
        folders = [(self.mine, lib.MINE)]
        self.assertEqual([e["id"] for e in lib.list_models(folders)], ["board", "x1"])
        self.assertEqual(lib.find_model("x1", folders)[1]["name"], "x")
        self.assertEqual([lib.file_for(self.mine, i, lib.MINE).name for i in ("x1", "board")], ["x1.toml", "board.toml"])


class EditTests(unittest.TestCase):
    """An import writes the id and the status into the text it was given. It finds the one line that is the key, whatever else looks like it."""

    def setUp(self):
        d = tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-board-import-")
        self.addCleanup(d.cleanup)
        self.mine = Path(d.name)

    def take(self, text):
        r = lib.import_text(text, [], self.mine, model_id="other", force=True)
        saved = Path(r["path"]).read_text(encoding="utf-8")
        return saved, bp.parse_toml(saved)[0]

    def test_a_value_that_is_not_a_number_is_kept(self):
        saved, data = self.take(HEAD + "x_offset = nan\nx_list = [1.0, nan, -nan]\n" + CAP + "[x_more]\na = nan\n")
        self.assertEqual((data["id"], data["status"]), ("other", "draft"))
        self.assertNotEqual(data["x_offset"], data["x_offset"])
        self.assertIn("x_list = [1.0, nan, -nan]", saved)

    def test_lines_that_look_like_the_key_or_a_table_stay_what_they_are(self):
        look = 'x_note = """\n%s"""\nx_rows = [\n  [1, 2],\n[3, 4]]\nx_q = \'\'\'\nid = "no"\'\'\'\'\nx_e = "a \\" # [" # status = 1\n' % ('id = 1\nstatus = 1\n[id]\n' * 20)
        for text in (look + HEAD, HEAD + look):
            saved, data = self.take(text + CAP)
            self.assertEqual((data["id"], data["status"]), ("other", "draft"))
            before = bp.parse_toml(text + CAP)[0]
            self.assertEqual({k: v for k, v in data.items() if k not in ("id", "status")}, {k: v for k, v in before.items() if k not in ("id", "status")})

    def test_a_value_of_several_lines_is_replaced_whole(self):
        for value in ("\'\'\'\ndraft\'\'\'", '"""\\\n  draft"""'):
            saved, data = self.take(HEAD + "status = %s  # mine\n" % value + CAP)
            self.assertEqual(data["status"], "draft")
            self.assertIn('\nstatus = "draft"  # mine\n', saved)

    def test_the_text_is_read_three_times_whatever_is_in_it(self):
        """Once as it came, once behind each edit. It was up to twenty-five times, some seconds of the processor for the longest file that is taken."""
        text = HEAD + 'x_note = """\n%s"""\nx_big = [%s]\n' % ("id = 1\nstatus = 1\n" * 20, "1," * 50_000) + CAP
        real, long = bp.parse_toml, []

        def counted(t):
            if len(t) > 1000:
                long.append(len(t))
            return real(t)
        with mock.patch.object(bp, "parse_toml", counted):
            lib.import_text(text, [], self.mine, model_id="other")
        self.assertLessEqual(len(long), 3)


class LongTextTests(unittest.TestCase):
    """Whoever sends a file chooses what is in it. The work grows with the length of the text and not with its square: a program that serves everybody reads it in its one loop."""

    def test_the_work_grows_with_the_length_and_not_with_its_square(self):
        n = 32_000                                                              # an eighth of the longest file that is taken
        shapes = {
            "a run of blanks inside a value": 'id = [1,%s2]\n' % (" " * n),
            "a run of blanks behind a value": 'id = "a"%s# x\n' % (" " * n),
            "a run of blanks in front of the key": '%sid = "a"\n' % (" " * n),
            "a run of blanks behind the key": 'id%s= "a"\n' % (" " * n),
            "empty lines": '%sid = "a"\n' % ("\n" * n),
            "a text full of lines that look like the key": 'x = """\n%s"""\nid = "a"\n' % ("id = 1\n" * (n // 7)),
            "a text full of lines that look like a table": 'x = """\n%s"""\nid = "a"\n' % ("[id]\n" * (n // 5)),
            "backslashes": 'id = "%s"\n' % ("\\\\" * (n // 2)),
        }
        for what, text in shapes.items():
            with self.subTest(what):
                self.assertIsNotNone(bp.parse_toml(text)[0], "the text of this case must be TOML")
                t0 = time.process_time()
                try:
                    lib.set_top_level(text, "id", '"b"')
                except lib.LibraryError:
                    pass
                self.assertLess(time.process_time() - t0, 1)              # of the processor, not of the clock; with the square it is 10 to 20


if __name__ == "__main__":
    unittest.main()
