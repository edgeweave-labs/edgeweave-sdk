"""firmware/idf/common/ew_ble_gatt (the BorrowLink GATT carriage, NimBLE) is not built for the host with the real NimBLE, so the rules that were each paid for on hardware are pinned in its source text; what happens
between its two tasks when the central changes is run in tests/test_ble_gatt.py
(the guards moved here from the lcd349 board pack when the component became the SDK's): the UUIDs are the ones of PROTOCOL.md, the characteristics are what BlueZ's bridge needs, the NimBLE
callback never takes the mutex, the receive queue is deep enough, a disconnect advertises again, and the component knows no board."""
import re
import unittest

from tests.support import ROOT

COMP = ROOT / "firmware" / "idf" / "common" / "ew_ble_gatt"
SRC = (COMP / "ew_ble_gatt.cpp").read_text(encoding="utf-8")
HDR = (COMP / "include" / "ew_ble_gatt.h").read_text(encoding="utf-8")
PROTOCOL = ROOT / "deps" / "borrowlink" / "docs" / "PROTOCOL.md"


def code(text):
    return "\n".join(l.split("//")[0] for l in text.splitlines())


def init_to_uuid(byte_list):
    """The 16 little-endian bytes of BLE_UUID128_INIT -> the canonical upper-case string."""
    h = "".join("%02X" % b for b in reversed(byte_list))
    return "%s-%s-%s-%s-%s" % (h[0:8], h[8:12], h[12:16], h[16:20], h[20:32])


class Uuids(unittest.TestCase):
    def test_the_bytes_are_the_protocols_uuids(self):
        fw = {}
        for name in ("kSvcUuid", "kCtrlUuid", "kRelUuid"):
            m = re.search(name + r"\s*=\s*BLE_UUID128_INIT\(([^)]*)\)", SRC)
            self.assertIsNotNone(m, name)
            fw[name] = init_to_uuid([int(x.strip(), 16) for x in m.group(1).split(",")])
        proto = {}
        for line in PROTOCOL.read_text(encoding="utf-8").splitlines():
            m = re.match(r"\|\s*(BorrowLink Service|Control|Reliable Data)\s*\|\s*([0-9A-Fa-f-]{36})\s*\|", line)
            if m:
                proto[m.group(1)] = m.group(2).upper()
        self.assertEqual(proto["BorrowLink Service"], fw["kSvcUuid"])
        self.assertEqual(proto["Control"], fw["kCtrlUuid"])
        self.assertEqual(proto["Reliable Data"], fw["kRelUuid"])

    def test_the_flags_are_what_the_hosts_bridge_needs(self):
        # BlueZ's AcquireNotify needs notify or indicate, its AcquireWrite only knows write-without-response (without it: NotSupported, found on hardware)
        for anchor in ("&kCtrlUuid", "&kRelUuid"):
            i = SRC.find(".uuid = reinterpret_cast<const ble_uuid_t *>(" + anchor)
            self.assertNotEqual(i, -1, anchor)
            block = SRC[i:i + 700]
            for flag in ("BLE_GATT_CHR_F_INDICATE", "BLE_GATT_CHR_F_WRITE", "BLE_GATT_CHR_F_WRITE_NO_RSP"):
                self.assertIn(flag, block, anchor)
            self.assertIn(".min_key_size = 16", block, anchor)         # encrypted access (PROTOCOL.md 6)


class Guards(unittest.TestCase):
    def case_body(self, label):
        m = re.search(r"case " + label + r":(.*?)(?=\n    case |\n    default:)", SRC, re.S)
        self.assertIsNotNone(m, label)
        return m.group(1)

    def test_notify_tx_callback_never_takes_the_lock(self):
        # ble_gatts_indicate_custom sends NOTIFY_TX synchronously in the caller's task while pump_tx_locked holds the (not recursive) mutex: taking it here locks the loop for good
        body = code(self.case_body("BLE_GAP_EVENT_NOTIFY_TX"))
        self.assertNotIn("xSemaphoreTake", body)
        self.assertNotIn("pump_tx_locked", body)

    def test_a_disconnect_advertises_again(self):
        self.assertIn("readvertise_if_wanted()", self.case_body("BLE_GAP_EVENT_DISCONNECT"))

    def test_busy_is_set_before_the_indication_goes_out(self):
        body = re.search(r"void pump_tx_locked\(\) \{(.*?)\n\}", SRC, re.S).group(1)
        self.assertLess(body.index("g_indicate_busy = true"), body.index("ble_gatts_indicate_custom"))

    def test_the_receive_queue_holds_a_whole_ota_chunk_and_overflow_is_counted_and_refused(self):
        t = code(SRC)
        m = re.search(r"constexpr int kRxQueueDepth = (\d+);", t)
        self.assertIsNotNone(m)
        self.assertGreaterEqual(int(m.group(1)), 24, "a chunk of the OTA is 8 frames and a show a few more: 8 slots always overflowed")
        self.assertIn("g_rx_lost", t)
        self.assertIn("INSUFFICIENT_RES", t)      # a full queue is still an ATT error: Write With Response makes the bridge send the frame again

    def test_unencrypted_writes_are_refused(self):
        self.assertIn("BLE_ATT_ERR_INSUFFICIENT_AUTHEN", code(SRC))

    def test_advertising_at_start_is_the_boards_choice(self):
        body = re.search(r"void on_sync\(\) \{(.*?)\n\}", SRC, re.S).group(1)
        self.assertIn("g_cfg.advertise_at_start", body)

    def test_a_started_component_can_be_stopped_and_started_again(self):
        stop = re.search(r"void ew_ble_deinit\(void\) \{(.*?)\n\}", SRC, re.S).group(1)
        for call in ("ble_gap_adv_stop", "ble_gap_terminate", "nimble_port_stop", "nimble_port_deinit"):
            self.assertIn(call, stop)
        self.assertLess(stop.index("nimble_port_stop"), stop.index("nimble_port_deinit"))
        init = re.search(r"bool ew_ble_init\(const ew_ble_cfg \*cfg\) \{(.*?)\n\}", SRC, re.S).group(1)
        self.assertIn("xQueueReset(g_rx)", init)               # a new window starts from empty queues
        self.assertIn("if (g_rx == nullptr)", init)           # and the queues and the mutex are made only once

    def test_the_host_task_has_one_owner_that_deletes_it(self):
        # esp_nimble_disable (what nimble_port_freertos_deinit calls) does vTaskDelete(host_task_h); the host task deleting itself as well, or ew_ble_deinit calling it after the task is gone,
        # is a second delete of a freed TCB (hardware: LoadProhibited at 0x4 in uxListRemove when the radio was switched off)
        host = code(re.search(r"void host_task\(void \*\) \{(.*?)\n\}", SRC, re.S).group(1))
        stop = code(re.search(r"void ew_ble_deinit\(void\) \{(.*?)\n\}", SRC, re.S).group(1))
        self.assertNotIn("vTaskDelete", code(SRC))                                       # nothing in the component deletes a task by hand
        self.assertEqual(host.count("nimble_port_freertos_deinit"), 1)                    # the host task removes itself, once, after nimble_port_run returned
        self.assertLess(host.index("nimble_port_run"), host.index("nimble_port_freertos_deinit"))
        self.assertEqual(stop.count("nimble_port_freertos_deinit"), 1)                    # ew_ble_deinit only as the guarded fallback when the host never left nimble_port_run
        guard = stop[:stop.index("nimble_port_freertos_deinit")].rsplit("if (", 1)[1]
        self.assertIn("rc != 0", guard)
        self.assertIn("!g_host_left_run", guard)

    def test_init_failure_paths_leave_no_host_task_to_delete(self):
        init = code(re.search(r"bool ew_ble_init\(const ew_ble_cfg \*cfg\) \{(.*?)\n\}", SRC, re.S).group(1))
        self.assertNotIn("nimble_port_freertos_deinit", init)                             # the host task is made last, after every path that can fail and calls only nimble_port_deinit
        made = init.index("nimble_port_freertos_init")
        self.assertEqual(init[made:].count("return fail("), 0)
        self.assertLess(init.index("g_host_left_run = false"), made)


class Contract(unittest.TestCase):
    def test_every_function_of_the_header_is_defined(self):
        names = re.findall(r"^(?:bool|int|void|uint32_t|uint16_t) (ew_ble_\w+)\(", HDR, re.M)
        self.assertGreaterEqual(len(names), 13)
        for n in names:
            self.assertRegex(SRC, r"(?m)^(?:bool|int|void|uint32_t|uint16_t) " + n + r"\(", n)

    def test_the_component_knows_no_board_and_never_touches_ota(self):
        text = (SRC + HDR).lower()
        for word in ("lcd349", "metalio", "e1002", "epd154", "esp_ota_", "esp_partition", "molt::", "remote_log"):
            self.assertNotIn(word, text, word)

    def test_the_role_is_a_parameter_and_the_zero_value_is_the_one_that_exists(self):
        self.assertRegex(HDR, r"EW_BLE_ROLE_PERIPHERAL = 0, EW_BLE_ROLE_CENTRAL = 1")
        self.assertRegex(HDR, r"int role;")
        init = re.search(r"bool ew_ble_init\(const ew_ble_cfg \*cfg\) \{(.*?)\n\}", SRC, re.S).group(1)
        self.assertIn("cfg->role != EW_BLE_ROLE_PERIPHERAL", init)

    def test_the_carriage_knows_no_profile(self):
        text = (SRC + HDR).lower()
        for word in ("http", "proxy", "borrow_net", "nonce", "net.http"):
            self.assertNotIn(word, text, word)

    def test_the_header_names_the_required_sdkconfig(self):
        for opt in ("CONFIG_BT_NIMBLE_NVS_PERSIST", "CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING", "CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=512"):
            self.assertIn(opt, HDR)


if __name__ == "__main__":
    unittest.main()
