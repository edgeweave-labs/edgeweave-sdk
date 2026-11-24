"""Board packs in the model library: a folder with a board.toml is one board; any other folder holds <id>.toml files."""
import tempfile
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


if __name__ == "__main__":
    unittest.main()
