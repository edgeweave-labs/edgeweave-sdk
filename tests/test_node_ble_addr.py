"""A device reports its own Bluetooth address in its manifest (0-6a; contract_version 4, the optional field `ble` of Manifest).

The host's Bluetooth bridge looks only for the devices that have a Bluetooth address in the Hub's list, and the address could only be registered by hand: the Metalio's borrowed-network link never came up because nobody
had registered it (the host was not looking for it at all). The Hub now registers an address that the manifest carries (the platform's hub/devices.py reads manifest["ble"]); this is the device's half: the platform gives the
address it advertises with (node_platform.ble_addr), node_core puts it in the manifest, and what is not an address the Hub takes ("AA:BB:CC:DD:EE:FF": upper case, colons) is left out rather than recorded there as a problem.
Driven through build/fw/node-trial-test (the `manifest` and `bleaddr` commands)."""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-trial-test"
ADDR = "A4:CF:12:9B:7E:2D"


class Node:
    def __init__(self):
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        return json.loads(self.proc.stdout.readline())

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
        except OSError:
            pass
        self.proc.wait(timeout=10)
        self.proc.stdout.close()
        self.proc.stdin.close()


class Manifest(unittest.TestCase):
    def manifest(self, bleaddr=None):
        n = Node()
        self.addCleanup(n.close)
        if bleaddr is not None:
            n.ask("bleaddr %s" % bleaddr)
        n.ask("boot hooks power_on")
        return cbor.loads(bytes.fromhex(n.ask("manifest")["hex"]))

    def test_a_platform_that_gives_its_address_has_it_in_the_manifest(self):
        m = self.manifest(ADDR)
        self.assertEqual(m["ble"], ADDR)
        contract.checker().check("Manifest", m)                       # the contract takes it: ble is a declared optional field

    def test_a_platform_that_does_not_give_one_sends_no_field_at_all(self):
        m = self.manifest()
        self.assertNotIn("ble", m)
        contract.checker().check("Manifest", m)

    def test_a_platform_that_cannot_say_sends_nothing_not_an_empty_string(self):
        self.assertNotIn("ble", self.manifest("fail"))

    def test_what_the_hub_would_not_take_is_left_out(self):
        for bad in ("a4:cf:12:9b:7e:2d", "A4-CF-12-9B-7E-2D", "A4:CF:12:9B:7E", "A4:CF:12:9B:7E:2D:00", "A4CF129B7E2D", "G4:CF:12:9B:7E:2D", "A4:CF:12:9B:7E:2"):
            with self.subTest(bad=bad):
                self.assertNotIn("ble", self.manifest(bad), bad)

    def test_the_rest_of_the_manifest_is_the_same_with_and_without_it(self):
        a, b = self.manifest(ADDR), self.manifest()
        b2 = dict(a)
        del b2["ble"]
        for k in ("auth", "name", "board", "caps", "contract_version"):
            self.assertEqual(a[k], b[k], k)
        self.assertEqual(sorted(b2), sorted(b))

    def test_the_contract_version_did_not_move(self):
        self.assertEqual(contract.version(), 5, "ble itself did not move the version (it went into the unpublished 4); Manifest.sdk_version took it to 5 before anything published")

    def test_the_field_is_defined_once_in_the_contract(self):
        self.assertEqual(contract.base()["types"]["Manifest"]["ble"], "text?")


if __name__ == "__main__":
    unittest.main()
