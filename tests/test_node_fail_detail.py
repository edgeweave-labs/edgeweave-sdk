"""A round that did not connect says where it got to and the raw reason, and the power record says how many sync windows opened, how many reached the Hub and how long the IP took (contract_version 4).

Before, `woke.fail_log` held a class (`FailCode`) and the milliseconds, and the class `no_ip` was the default of the platform: the radio's real reason was never kept, and "not yet started to connect" was
"no IP" too, so the 17 failures on record could be sorted into "the window came" and "other" and no further. Now (all optional fields, so an older Hub still takes the woke):
- FailEntry.step: where the round got to (FailStep: scan, join, ip, hub_connect, session, auth, announce, link). The platform says it for the part before the Hub (net_fail_detail), node_core knows the rest itself;
- FailEntry.raw: the raw code of the reason (the radio's disconnect reason, the errno of the connect); absent when there is none;
- PowerRecord.syncs_ok: of the sync windows (`syncs`), how many reached the Hub (cumulative since boot, like `syncs`); PowerRecord.ip: the last few windows' time from the radio starting to the IP and whether it was the direct
  join (a list that is cleared once a report is out, like `lat`). A platform that does not report them sends neither, and the woke is what it was.
Driven through build/fw/node-trial-test (tests/c/node_trial_test.c)."""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-trial-test"


class Node:
    def __init__(self):
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line, until=None):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        row = self.proc.stdout.readline()
        if not row:
            raise RuntimeError("node-trial-test ended (%s)" % self.proc.poll())
        e = json.loads(row)
        if until is not None and e["event"] != until:
            raise RuntimeError("expected %s, got %s" % (until, e))
        return e

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
        except OSError:
            pass
        self.proc.wait(timeout=10)
        self.proc.stdout.close()
        self.proc.stdin.close()


class Base(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)
        self.C = contract.load()

    def boot(self, detail=1, power=None):
        n = self.n
        n.ask("trialcfg 0 0", "trialcfg")
        n.ask("pending 0", "pending")
        n.ask("detail %d" % detail, "detail")
        if power is not None:
            n.ask("power %s" % power, "power")
        n.ask("now 1", "now")
        n.ask("boot hooks power_on", "boot")

    def round(self, reason="no_ip", step=None, raw=None, at=1000):
        n = self.n
        n.ask("now %d" % at, "now")
        n.ask("reason %s" % reason, "reason")
        if step is not None:
            n.ask("step %s" % step, "step")
        if raw is not None:
            n.ask("raw %d" % raw, "raw")
        return n.ask("cycle", "cycle")

    def woke(self):
        e = self.n.ask("woke", "woke")
        return cbor.loads(bytes.fromhex(e["hex"])) if e["hex"] else None


class Steps(Base):
    def test_the_platforms_step_and_raw_code_are_kept_with_the_reason(self):
        self.boot()
        self.round("wifi_no_ap", step="scan", at=1000)
        self.round("no_ip", step="ip", raw=205, at=2000)                        # associated, then the radio dropped it: its reason code is kept
        self.round("hub_refused", step="hub_connect", raw=111, at=3000)         # the errno of the connect
        log = self.woke()["fail_log"]
        self.assertEqual([(e["code"], e.get("step"), e.get("raw")) for e in log],
                         [("wifi_no_ap", "scan", None), ("no_ip", "ip", 205), ("hub_refused", "hub_connect", 111)])

    def test_no_ip_is_not_what_a_round_gets_when_nobody_said_why(self):
        """The platform that says nothing about the step or the reason gets `other`, no step and no raw: nothing invented."""
        self.boot(detail=0)
        self.round("other", at=1000)
        log = self.woke()["fail_log"]
        self.assertEqual(log, [{"code": "other", "ms": log[0]["ms"]}])

    def test_the_steps_after_the_network_are_node_cores_own(self):
        """net_connect succeeded and nothing can be sent: the session did not open, and node_core says so itself."""
        self.boot(detail=1)
        self.n.ask("connect 1", "connect")
        self.round("other", step="scan", raw=7)                                 # what the platform would say about a connect that failed is not asked: net_connect did not fail
        log = self.woke()["fail_log"]
        self.assertEqual([(e["code"], e.get("step"), e.get("raw")) for e in log], [("session", "session", None)])

    def test_the_payload_is_what_the_contract_says(self):
        self.boot()
        self.round("wifi_auth", step="join", raw=15)
        v = self.woke()
        contract.checker().check("Wake", v)
        self.assertEqual(self.C["types"]["FailEntry"], {"code": "FailCode", "ms": "int", "step": "FailStep?", "raw": "int?"})
        self.assertEqual(self.C["enums"]["FailStep"][0], "unknown")
        for name in ("scan", "join", "ip", "hub_connect", "session", "auth", "announce", "link"):
            self.assertIn(name, self.C["enums"]["FailStep"])


class Windows(Base):
    def test_the_windows_the_platform_counts_and_the_ip_times_ride_in_the_power_record(self):
        self.boot(power="1 3 4800:0,3900:1,3700:1")
        p = self.woke()["power"]
        self.assertEqual(p["syncs"], 5)
        self.assertEqual(p["syncs_ok"], 3)
        self.assertEqual(p["ip"], [{"ms": 4800, "direct": False}, {"ms": 3900, "direct": True}, {"ms": 3700, "direct": True}])
        contract.checker().check("Wake", self.woke())

    def test_no_ip_yet_is_no_list(self):
        self.boot(power="1 0 -")
        p = self.woke()["power"]
        self.assertEqual(p["syncs_ok"], 0)
        self.assertNotIn("ip", p)

    def test_a_platform_that_does_not_report_the_window_fields_sends_the_record_it_always_did(self):
        self.boot(power="0 0 -")
        p = self.woke()["power"]
        self.assertEqual(p["syncs"], 5)
        self.assertNotIn("syncs_ok", p)
        self.assertNotIn("ip", p)

    def test_the_types_are_in_the_contract_and_the_contract_version_moved(self):
        self.assertEqual(self.C["types"]["PowerRecord"]["syncs_ok"], "int?")
        self.assertEqual(self.C["types"]["PowerRecord"]["ip"], "list<IpEntry>?")
        self.assertEqual(self.C["types"]["IpEntry"], {"ms": "int", "direct": "bool"})
        self.assertEqual(contract.version(), 5)   # the fail fields landed in 4; Manifest.sdk_version (2026-12-20) took the still-unpublished line to 5


class Rounds(Base):
    def test_the_core_counts_the_rounds_that_reached_the_hub(self):
        """The platform asks (node_rounds_ok) to know whether a window reached the Hub: a failed round does not count."""
        self.boot()
        r = self.round("no_ip", step="ip")
        self.assertEqual(r["rounds_ok"], 0)


if __name__ == "__main__":
    unittest.main()
