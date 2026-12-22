"""Board packs in the model library: a folder with a board.toml is one board; any other folder holds <id>.toml files."""
import tempfile
import tomllib
import unittest
from pathlib import Path

from contract import boardlib

PROFILE = '''id = "%s"
name = "Pack test board"
chip = "esp32s3"
status = "verified"

[[capability]]
id = "screen"
kind = "display.scene"
[capability.spec]
width = 64
height = 32
palette = ["black", "white"]
font_tiers = ["small"]
refresh = "slow"
sleepy = false
max_elements = 8
max_mask_bytes = 64
'''


def profile_text(board_id, status="verified", todo=()):
    text = PROFILE % board_id
    text = text.replace('status = "verified"', 'status = "%s"' % status)
    if todo:
        text = text.replace('status = "%s"\n' % status,
                            'status = "%s"\ntodo = [%s]\n' % (status, ", ".join('"%s"' % t for t in todo)))
    return text


class Packs(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.pack = self.root / "edgeweave-board-x"
        self.pack.mkdir()
        (self.pack / "board.toml").write_text(PROFILE % "pack-board", encoding="utf-8")
        (self.pack / "other.toml").write_text(PROFILE % "ignored", encoding="utf-8")        # not a profile: a pack has exactly one
        self.plain = self.root / "boards"
        self.plain.mkdir()
        (self.plain / "plain-board.toml").write_text(PROFILE % "plain-board", encoding="utf-8")

    def test_a_pack_is_its_board_toml_and_nothing_else(self):
        self.assertEqual([p.name for p in boardlib.board_files(self.pack)], ["board.toml"])

    def test_a_plain_folder_lists_its_toml_files(self):
        self.assertEqual([p.name for p in boardlib.board_files(self.plain)], ["plain-board.toml"])

    def test_a_missing_folder_is_empty(self):
        self.assertEqual(boardlib.board_files(self.root / "nope"), [])

    def test_file_for_matches_by_the_id_inside_a_pack(self):
        self.assertEqual(boardlib.file_for(self.pack, "pack-board"), self.pack / "board.toml")
        self.assertIsNone(boardlib.file_for(self.pack, "plain-board"))
        self.assertEqual(boardlib.file_for(self.plain, "plain-board"), self.plain / "plain-board.toml")

    def test_list_models_sees_packs_and_folders_in_order(self):
        rows = boardlib.list_models([(self.plain, boardlib.BUILTIN), (self.pack, boardlib.BUILTIN)])
        self.assertEqual([r["id"] for r in rows], ["plain-board", "pack-board"])


class WriteSide(unittest.TestCase):
    """import_text / verify: the write side of the model library (mine_dir only, temp folders)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.mine = self.root / "mine"
        self.mine.mkdir()
        self.plain = self.root / "boards"
        self.plain.mkdir()
        (self.plain / "plain-board.toml").write_text(profile_text("plain-board"), encoding="utf-8")
        self.builtin = [(self.plain, boardlib.BUILTIN)]
        self.mine_folders = [(self.mine, boardlib.MINE)]

    def saved(self, board_id):
        return tomllib.loads((self.mine / (board_id + ".toml")).read_text(encoding="utf-8"))

    def import_into_mine(self, text, **kw):
        return boardlib.import_text(text, self.builtin, self.mine, **kw)

    def test_import_lands_as_draft_by_default(self):
        r = self.import_into_mine(profile_text("new-board"))
        self.assertEqual(r["status"], "draft")
        self.assertFalse(r["replaced"])
        self.assertEqual(r["todo_count"], 0)
        self.assertTrue((self.mine / "new-board.toml").is_file())
        self.assertEqual(self.saved("new-board")["status"], "draft")
        self.assertEqual(self.saved("new-board")["id"], "new-board")

    def test_import_trusts_verified_only_when_valid_and_without_todo(self):
        r = self.import_into_mine(profile_text("trusted-board"), trust_status=True)
        self.assertEqual(r["status"], "verified")
        self.assertEqual(self.saved("trusted-board")["status"], "verified")

    def test_import_with_todo_never_lands_verified(self):
        r = self.import_into_mine(profile_text("draft-todo-board", status="draft", todo=["pins.epd.busy"]), trust_status=True)
        self.assertEqual(r["status"], "draft")
        self.assertEqual(r["todo_count"], 1)
        self.assertEqual(self.saved("draft-todo-board")["status"], "draft")

    def test_import_verified_with_todo_is_invalid_and_writes_nothing(self):
        with self.assertRaises(boardlib.LibraryError) as cm:
            self.import_into_mine(profile_text("bad-board", todo=["pins.epd.busy"]), trust_status=True)
        self.assertEqual(cm.exception.code, "invalid")
        self.assertIn("verified_with_todo", [p["code"] for p in cm.exception.problems])
        self.assertFalse((self.mine / "bad-board.toml").exists())

    def test_import_refuses_existing_mine_without_force_and_replaces_with_force(self):
        self.import_into_mine(profile_text("new-board"))
        with self.assertRaises(boardlib.LibraryError) as cm:
            self.import_into_mine(profile_text("new-board"))
        self.assertEqual(cm.exception.code, "exists")
        renamed = profile_text("new-board").replace("Pack test board", "Renamed board")
        r = self.import_into_mine(renamed, force=True)
        self.assertTrue(r["replaced"])
        self.assertEqual(self.saved("new-board")["name"], "Renamed board")

    def test_import_refuses_an_id_taken_by_a_builtin_model(self):
        with self.assertRaises(boardlib.LibraryError) as cm:
            self.import_into_mine(profile_text("plain-board"))
        self.assertEqual(cm.exception.code, "id_taken")
        self.assertEqual(cm.exception.params.get("origin"), boardlib.BUILTIN)
        self.assertFalse((self.mine / "plain-board.toml").exists())

    def test_import_renames_the_id_when_model_id_is_given(self):
        r = self.import_into_mine(profile_text("orig-board"), model_id="renamed-board")
        self.assertEqual(r["id"], "renamed-board")
        self.assertEqual(self.saved("renamed-board")["id"], "renamed-board")
        self.assertFalse((self.mine / "orig-board.toml").exists())

    def test_import_rejects_an_unsafe_id(self):
        with self.assertRaises(boardlib.LibraryError) as cm:
            self.import_into_mine(profile_text("new-board"), model_id="Bad Id")
        self.assertEqual(cm.exception.code, "bad_id")

    def test_import_rejects_invalid_text_and_writes_nothing(self):
        with self.assertRaises(boardlib.LibraryError) as cm:
            self.import_into_mine("this is not [ toml")
        self.assertEqual(cm.exception.code, "invalid")
        self.assertEqual(list(self.mine.glob("*.toml")), [])

    def test_check_text_reports_problems_for_garbage(self):
        data, problems = boardlib.check_text("this is not [ toml")
        self.assertIsNone(data)
        self.assertTrue(problems)

    def test_verify_marks_a_valid_mine_model_verified(self):
        self.import_into_mine(profile_text("new-board", status="draft"))
        r = boardlib.verify("new-board", self.mine_folders)
        self.assertEqual(r["status"], "verified")
        self.assertEqual(self.saved("new-board")["status"], "verified")

    def test_verify_refuses_a_model_with_todo_and_leaves_the_file_alone(self):
        self.import_into_mine(profile_text("todo-board", status="draft", todo=["pins.epd.busy"]))
        before = (self.mine / "todo-board.toml").read_text(encoding="utf-8")
        with self.assertRaises(boardlib.LibraryError) as cm:
            boardlib.verify("todo-board", self.mine_folders)
        self.assertEqual(cm.exception.code, "verify_has_todo")
        self.assertEqual(cm.exception.params.get("count"), 1)
        self.assertEqual((self.mine / "todo-board.toml").read_text(encoding="utf-8"), before)
        self.assertEqual(self.saved("todo-board")["status"], "draft")

    def test_verify_refuses_a_builtin_model_and_an_unknown_id(self):
        with self.assertRaises(boardlib.LibraryError) as cm:
            boardlib.verify("plain-board", self.builtin)
        self.assertEqual(cm.exception.code, "verify_not_mine")
        with self.assertRaises(boardlib.LibraryError) as cm:
            boardlib.verify("no-such-board", self.mine_folders)
        self.assertEqual(cm.exception.code, "not_found")

    def test_set_top_level_replaces_one_line_and_adds_before_the_tables(self):
        sample = 'id = "x" # keep me\nstatus = "draft"\n\n[[capability]]\nid = "screen"\n'
        self.assertEqual(boardlib.set_top_level(sample, "id", '"y"'),
                         'id = "y" # keep me\nstatus = "draft"\n\n[[capability]]\nid = "screen"\n')
        self.assertEqual(boardlib.set_top_level(sample, "todo", '["pins.x"]'),
                         'id = "x" # keep me\nstatus = "draft"\ntodo = ["pins.x"]\n\n[[capability]]\nid = "screen"\n')


if __name__ == "__main__":
    unittest.main()
