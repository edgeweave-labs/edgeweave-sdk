"""The device side converts text and bytes by the name of a field alone (runtime/embed_apps.py `bytes_field_names`), so one name must not be bytes in one place of the contract
and something else in another. The build of every firmware refuses such a contract; this says it here, before a board is built with it."""
import unittest

import contract
from runtime import embed_apps


class FieldNames(unittest.TestCase):
    def test_no_name_is_bytes_in_one_place_and_something_else_in_another(self):
        names = embed_apps.bytes_field_names(contract.load())          # raises EmbedError with the names
        self.assertIn("data", names)

    def test_a_clash_is_named(self):
        c = {"types": {}, "capabilities": {"a": {"spec": {}, "methods": {"m": {"args": {"data": "bytes"}, "result": {}}, "n": {"args": {"data": "bool?"}, "result": {}}}}}}
        with self.assertRaises(embed_apps.EmbedError) as cm:
            embed_apps.bytes_field_names(c)
        self.assertIn("data", str(cm.exception))


if __name__ == "__main__":
    unittest.main()
