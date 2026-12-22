"""Contract evolution rule (docs/capability-contract.md, "Evolution rule"): the reader is lenient only towards a newer peer.

- Known fields: type, required and enum checks stay strict, whatever the peer declares.
- Unknown fields: accepted and ignored only when the peer declared a contract_version newer than ours; one log line per node and kind of field.
  The same version (or older, or undeclared) with an undefined field is a mistake and is refused as before.
- Without a declared peer version (apps' tests, CI, everything that is not "a node sent this") the checker is fully strict.
"""
import copy
import unittest

import contract
from contract import types as T

C = {"version": 3, "colors": ["black", "white"], "enums": {"Mode": ["a", "b"]},
     "types": {"Thing": {"id": "int", "mode": "Mode", "note": "text?", "sub": "Sub?", "items": "list<Sub>?"}, "Sub": {"x": "int"}},
     "capabilities": {}}


def checker(**kw):
    return T.Checker(C, **kw)


class Strict(unittest.TestCase):
    def setUp(self):
        T.forget_unknown_fields()

    def test_the_default_checker_refuses_an_unknown_field(self):
        with self.assertRaisesRegex(ValueError, "多出未定義的欄位 extra"):
            checker().check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_a_peer_with_the_same_version_is_refused(self):
        with self.assertRaises(ValueError):
            checker(peer="n1", peer_version=3).check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_an_older_peer_is_refused(self):
        with self.assertRaises(ValueError):
            checker(peer="n1", peer_version=2).check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_a_peer_that_declared_nothing_is_refused(self):
        with self.assertRaises(ValueError):
            checker(peer="n1", peer_version=None).check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_a_declared_version_that_is_not_a_number_does_not_count(self):
        for bad in (True, "9", 9.5, -1, None, [9]):
            with self.assertRaises(ValueError, msg=repr(bad)):
                checker(peer="n1", peer_version=bad).check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_known_fields_are_strict_whatever_the_peer_declares(self):
        ck = checker(peer="n1", peer_version=99)
        for bad in ({"id": "1", "mode": "a"}, {"mode": "a"}, {"id": 1, "mode": "zzz"}, {"id": 1, "mode": "a", "note": 5}, {"id": True, "mode": "a"}):
            with self.assertRaises(ValueError, msg=repr(bad)):
                ck.check("Thing", dict(bad, extra=1))


class Newer(unittest.TestCase):
    def setUp(self):
        T.forget_unknown_fields()
        self.ck = checker(peer="node-a", peer_version=4)

    def test_an_unknown_field_of_a_newer_peer_is_accepted_and_dropped(self):
        out = self.ck.check("Thing", {"id": 1, "mode": "a", "extra": {"deep": [1, 2]}})
        self.assertEqual(out, {"id": 1, "mode": "a"})

    def test_unknown_fields_in_nested_structures_and_lists_too(self):
        out = self.ck.check("Thing", {"id": 1, "mode": "b", "sub": {"x": 1, "y": 2}, "items": [{"x": 1, "z": 3}, {"x": 2}]})
        self.assertEqual(out, {"id": 1, "mode": "b", "sub": {"x": 1}, "items": [{"x": 1}, {"x": 2}]})

    def test_a_bare_fields_check_tolerates_too(self):
        self.assertEqual(self.ck.fields(C["types"]["Sub"], {"x": 1, "new": 2}, "spec"), {"x": 1})

    def test_one_log_line_per_node_and_kind_of_field(self):
        with self.assertLogs("edgeweave.contract", "INFO") as cm:
            for _ in range(5):
                self.ck.check("Thing", {"id": 1, "mode": "a", "extra": 1})
            self.ck.check("Thing", {"id": 1, "mode": "a", "extra": 2, "other": 3})          # another field: one more line
            checker(peer="node-b", peer_version=4).check("Thing", {"id": 1, "mode": "a", "extra": 1})   # another node: one more line
            self.ck.check("Thing", {"id": 1, "mode": "a", "sub": {"x": 1, "extra": 1}})     # same name, another type: one more line
        lines = [r.getMessage() for r in cm.records]
        self.assertEqual(len(lines), 4, lines)
        self.assertIn("node-a", lines[0])
        self.assertIn("Thing.extra", lines[0])
        self.assertIn("Sub.extra", lines[3])

    def test_the_log_is_not_a_failure(self):
        with self.assertLogs("edgeweave.contract", "INFO"):
            self.ck.check("Thing", {"id": 1, "mode": "a", "extra": 1})

    def test_for_peer_derives_a_tolerant_checker_from_a_strict_one(self):
        strict = checker()
        with self.assertRaises(ValueError):
            strict.check("Thing", {"id": 1, "mode": "a", "extra": 1})
        with self.assertLogs("edgeweave.contract", "INFO"):
            self.assertEqual(strict.for_peer("n9", 7).check("Thing", {"id": 1, "mode": "a", "extra": 1}), {"id": 1, "mode": "a"})
        self.assertFalse(strict.tolerant)

    def test_lenient_and_tolerant_combine(self):
        """lenient (Lua inputs) and tolerant (a newer node) are independent switches"""
        ck = T.Checker(C, lenient=True, peer="n1", peer_version=4)
        with self.assertLogs("edgeweave.contract", "INFO"):
            self.assertEqual(ck.check("Thing", {"id": 1.0, "mode": "a", "extra": 1}), {"id": 1, "mode": "a"})


class RealContract(unittest.TestCase):
    """The shipped contract: the Manifest carries the declared version, and the strict checker of the SDK is what everything uses by default."""

    def setUp(self):
        T.forget_unknown_fields()
        self.base = {"auth": "", "name": "n", "node_id": 1, "boot_id": "b", "board": "x", "caps": []}

    def test_the_manifest_may_declare_a_contract_version(self):
        out = contract.checker().check("Manifest", dict(self.base, contract_version=contract.version()))
        self.assertEqual(out["contract_version"], contract.version())

    def test_a_manifest_without_it_is_fine(self):
        self.assertNotIn("contract_version", contract.checker().check("Manifest", self.base))

    def test_declared_version_reads_only_a_real_integer(self):
        self.assertEqual(contract.declared_version({"contract_version": 5}), 5)
        self.assertEqual(contract.declared_version({"contract_version": 0}), 0)
        for v in ({}, {"contract_version": "5"}, {"contract_version": True}, {"contract_version": -1}, {"contract_version": 1.5}, None, [], "x"):
            self.assertIsNone(contract.declared_version(v), repr(v))

    def test_a_newer_node_with_a_field_this_hub_does_not_know(self):
        """the scenario of the rule: new firmware, older Hub (a field added to a node-originated structure)"""
        raw = dict(self.base, contract_version=contract.version() + 1, future_field=[1, 2])
        peer_ck = contract.checker(peer=raw["name"], peer_version=contract.declared_version(raw))
        with self.assertLogs("edgeweave.contract", "INFO"):
            out = peer_ck.check("Manifest", raw)
        self.assertNotIn("future_field", out)
        with self.assertRaises(ValueError):                           # the same message without the declaration: strict
            contract.checker().check("Manifest", raw)

    def test_the_default_checker_is_not_tolerant(self):
        self.assertFalse(contract.checker().tolerant)
        self.assertFalse(contract.checker(lenient=True).tolerant)

class FirmwareBeginDefer(unittest.TestCase):
    """UI-UPDATE: `sys.firmware.begin` answers with an optional `defer` (the device does not take the update now, and why). It is a field a device sends to the Hub, so the contract version was raised:
    a Hub built against the contract before it (simulated: the shipped contract with its version one lower and the field removed) must tolerate the field from a device that declares the newer version,
    and must still refuse an unknown field from a device that declares its own version. The new `error` prefix `ota_cancelled:` is no field at all."""

    def setUp(self):
        T.forget_unknown_fields()
        self.new = contract.load()
        self.begin = self.new["capabilities"]["sys.firmware"]["methods"]["begin"]
        self.assertIn("defer", self.begin["result"])
        self.old = copy.deepcopy(self.new)
        self.old["version"] = self.new["version"] - 1                                  # the Hub that predates the field
        del self.old["capabilities"]["sys.firmware"]["methods"]["begin"]["result"]["defer"]
        self.result = {"ok": False, "error": "ota_deferred: waiting for the owner", "defer": "ask"}

    def hub(self, peer_version, peer="pda-1"):
        return T.Checker(self.old, peer=peer, peer_version=peer_version)

    def test_the_version_was_raised_with_the_field(self):
        self.assertGreaterEqual(self.new["version"], 2)

    def test_an_older_hub_tolerates_defer_from_a_device_that_declares_the_newer_version(self):
        with self.assertLogs("edgeweave.contract", "INFO"):
            out = self.hub(self.new["version"]).fields(self.old["capabilities"]["sys.firmware"]["methods"]["begin"]["result"], self.result, "result")
        self.assertEqual(out, {"ok": False, "error": "ota_deferred: waiting for the owner"})        # accepted, the field ignored

    def test_the_same_hub_refuses_an_unknown_field_from_a_device_that_declares_its_own_version(self):
        old_result = self.old["capabilities"]["sys.firmware"]["methods"]["begin"]["result"]
        for declared in (self.old["version"], self.old["version"] - 1, None):
            with self.assertRaisesRegex(ValueError, "defer", msg=repr(declared)):
                self.hub(declared).fields(old_result, self.result, "result")
        with self.assertRaises(ValueError):
            self.hub(self.new["version"]).fields(old_result, dict(self.result, ok="yes"), "result")      # known fields stay strict whatever the device declares

    def test_the_current_hub_takes_defer_from_a_device_of_its_own_version(self):
        ck = T.Checker(self.new, peer="pda-1", peer_version=self.new["version"])
        self.assertEqual(ck.fields(self.begin["result"], self.result, "result"), self.result)
        with self.assertRaises(ValueError):
            ck.fields(self.begin["result"], dict(self.result, defer=5), "result")

    def test_a_cancelled_chunk_is_a_plain_failure_to_an_older_hub(self):
        """The reply of a chunk after the owner cancelled: ok=false and an error text, no new field: the strict checker of the older Hub passes it."""
        chunk = self.old["capabilities"]["sys.firmware"]["methods"]["chunk"]["result"]
        reply = {"ok": False, "error": "ota_cancelled: the owner cancelled the update on the device"}
        self.assertEqual(self.hub(None).fields(chunk, reply, "result"), reply)


class SdkVersionManifest(unittest.TestCase):
    """Manifest.sdk_version（契約 v5）：新 Hub 驗證它、舊 Hub（v4）只在對方宣告較新版本時容忍略過——升版號是部署順序的關鍵。"""

    def setUp(self):
        T.forget_unknown_fields()
        self.manifest = {"auth": "", "name": "n1", "node_id": 7, "boot_id": "b", "board": "unit",
                         "caps": [], "contract_version": 5, "sdk_version": "abc123def456"}

    def old_contract(self):
        old = copy.deepcopy(contract.load())
        old["version"] = 4
        old["types"]["Manifest"].pop("sdk_version", None)
        return old

    def test_the_current_contract_takes_sdk_version(self):
        got = contract.checker(peer="n1", peer_version=5).check("Manifest", dict(self.manifest))
        self.assertEqual(got["sdk_version"], "abc123def456")

    def test_an_older_hub_tolerates_sdk_version_from_a_newer_peer(self):
        got = T.Checker(self.old_contract(), peer="n1", peer_version=5).check("Manifest", dict(self.manifest))
        self.assertNotIn("sdk_version", got)                     # 略過：能力仍以 caps 宣告為準，版別只是記錄

    def test_an_older_hub_at_the_same_version_refuses_it(self):
        with self.assertRaises(ValueError):
            T.Checker(self.old_contract(), peer="n1", peer_version=4).check("Manifest", dict(self.manifest))

    def test_a_manifest_without_sdk_version_is_fine_everywhere(self):
        m = {k: v for k, v in self.manifest.items() if k != "sdk_version"}
        self.assertNotIn("sdk_version", contract.checker().check("Manifest", dict(m)))
        self.assertNotIn("sdk_version", T.Checker(self.old_contract(), peer="n1", peer_version=5).check("Manifest", dict(m)))


if __name__ == "__main__":
    unittest.main()
