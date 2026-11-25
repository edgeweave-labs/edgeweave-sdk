"""The external power state of the status bar (UI-CHARGE): one value from the platform (ew_status.charging), drawn by chrome.c, reported by sys.status.get.
The drawing itself is driven through a real system layer in the product repository's host simulation; here: the contract field and the wiring that keeps one owner."""
import re
import unittest
from pathlib import Path

import contract

SYS = Path(__file__).resolve().parent.parent / "firmware" / "ew_system"


def code(name):
    return (SYS / name).read_text(encoding="utf-8")


class ChargingIsOneValueFromThePlatform(unittest.TestCase):
    def test_sys_status_get_has_an_optional_charging_field(self):
        res = contract.load()["capabilities"]["sys.status"]["methods"]["get"]["result"]
        self.assertEqual(res.get("charging"), "bool?")

    def test_the_status_struct_carries_it_and_unknown_is_minus_one(self):
        self.assertRegex(code("ew_system.h"), r"int charging;")
        for name in ("chrome.c", "prov_apps.c"):
            self.assertIn("st.charging = -1;", code(name), name)

    def test_the_bar_and_sys_status_read_the_same_cache(self):
        chrome = code("chrome.c")
        self.assertIn("s->bat_charging = st->charging", chrome)
        self.assertIn("ew_chrome_note_status(s, &st)", code("prov_apps.c"))
        self.assertIn("d->charging", chrome)
        self.assertRegex(chrome, r"fnv\(h, \(uint32_t\)d->charging\)")      # a change of it is a change of the bar: the bar redraws, nothing else does

    def test_the_system_layer_never_reads_a_charger_itself(self):
        for p in sorted(SYS.glob("*.[ch]")):
            self.assertNotRegex(code(p.name), r"\b(usb_present|vbus_stat|chg_stat)\b", p.name)

    def test_a_flip_of_the_platform_check_redraws_only_the_bar(self):
        self.assertIn("void ew_system_charging_changed(ew_system *s);", code("ew_system.h"))
        sysc = code("ew_system.c")
        m = re.search(r"case EW_EV_CHARGE:(.*?)break;", sysc, re.S)
        self.assertIsNotNone(m)
        self.assertIn("ew_chrome_resample(s)", m.group(1))
        self.assertIn("ew_chrome_refresh(s, 0)", m.group(1))        # not forced: nothing is drawn when the bar is the same


if __name__ == "__main__":
    unittest.main()
