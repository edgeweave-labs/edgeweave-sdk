"""firmware/tools/stack_budget.py on a RISC-V image (ESP32-C2, C3, C5, C6, C61, H2, P4): the same question as on Xtensa, read from `addi sp,sp,-N` instead of `entry`.
The texts are what `objdump -C -d --no-show-raw-insn` of riscv32-esp-elf prints (the instruction forms were taken from linked ESP-IDF v5.5.3 images)."""
import unittest

from tests.test_stack_budget import CONFIG, Run

HEAD = "\nimage.elf:     file format elf32-littleriscv\n\n"


def fn(addr, name, *body):
    """One function: every instruction is two or four bytes in reality; the tests only need increasing addresses. `{+n}` in the text is the address and symbol of this function's instruction n."""
    lines = ["%08x <%s>:" % (addr, name)]
    for i, ins in enumerate(body):
        for n in range(len(body)):
            ins = ins.replace("{+%d}" % n, "%x <%s+0x%x>" % (addr + 4 * n, name, 4 * n) if n else "%x <%s>" % (addr, name))
        lines.append("%8x:\t%s" % (addr + 4 * i, ins))
    return "\n".join(lines) + "\n"


def call(name):
    return "jal\t42000000 <%s>" % name


def far(name):
    return ("auipc\tra,0xfe37b", "jalr\t736(ra) # 40389366 <%s>" % name)


def leaf(addr, name, frame, *body):
    return fn(addr, name, "addi\tsp,sp,-%d" % frame, "sw\tra,12(sp)", *body, "lw\tra,12(sp)", "addi\tsp,sp,%d" % frame, "ret")


EVENT_LOOP = leaf(0x42000100, "esp_event_loop_run_task", 32, call("esp_event_loop_run")) + leaf(0x42000200, "esp_event_loop_run", 80)


def handler(*body, frame=32):
    return HEAD + EVENT_LOOP + leaf(0x42001000, "(anonymous namespace)::wifi_event(void*, char const*, long, void*)", frame, *body)


class RiscV(unittest.TestCase):
    def frames(self, image, config=CONFIG, *extra):
        r = Run(self, image, config, *extra)
        self.assertIsNotNone(r.out, r.err)
        return r.out["rows"][0]

    def test_near_and_far_calls_are_followed_and_a_frame_that_is_too_big_fails(self):
        image = handler(call("scan_done")) + leaf(0x42001100, "scan_done", 2032, *far("make_order")) + leaf(0x42001200, "make_order", 512)
        r = Run(self, image, CONFIG)
        self.assertEqual(r.code, 1, r.err)
        row = r.out["rows"][0]
        self.assertEqual((row["base"], row["frames"]), (32 + 80, 32 + 2032 + 512))
        self.assertIn("scan_done:2032", row["path"])
        self.assertEqual(row["indirect"], 0)

    def test_a_frame_beyond_an_immediate_is_the_sum_of_its_steps(self):
        # 5808 bytes: addi takes at most 2047, so the compiler moves the pointer twice; the second step comes from a register
        big = fn(0x42001100, "scan_done", "addi\tsp,sp,-2032", "sw\tra,2028(sp)", "lui\tt0,0xfffff", "addi\tt0,t0,320 # fffff140 <__heap_end+0x1>", "add\tsp,sp,t0", "li\tt0,-16", "add\tsp,sp,t0", "ret")
        self.assertEqual(self.frames(handler(call("scan_done")) + big)["frames"], 32 + 2032 + (4096 - 320) + 16)

    def test_paths_that_exclude_each_other_are_not_added(self):
        # shrink wrapping: the early return has no frame, and two branches have one of their own each
        two = fn(0x42001100, "scan_done", "beqz\ta0,{+5}", "addi\tsp,sp,-64", "sw\tra,60(sp)", "addi\tsp,sp,64", "ret", "addi\tsp,sp,-48", "sw\tra,44(sp)", "addi\tsp,sp,48", "ret")
        self.assertEqual(self.frames(handler(call("scan_done")) + two)["frames"], 32 + 64)

    def test_the_code_after_an_epilogue_still_has_its_frame(self):
        # block order is the compiler's: the epilogue in the middle must not make the cold part behind it look frameless
        f = fn(0x42001100, "scan_done", "addi\tsp,sp,-64", "bnez\ta0,{+4}", "addi\tsp,sp,64", "ret", "addi\tsp,sp,-16", "jal\t42001200 <deep>", "addi\tsp,sp,16", "j\t{+2}")
        self.assertEqual(self.frames(handler(call("scan_done")) + f + leaf(0x42001200, "deep", 100))["frames"], 32 + 64 + 16 + 100)

    def test_push_and_pop_of_the_compressed_extension(self):
        f = fn(0x42001100, "scan_done", "cm.push\t{ra, s0-s3}, -48", "addi\tsp,sp,-32", "addi\tsp,sp,32", "cm.popret\t{ra, s0-s3}, 48")
        self.assertEqual(self.frames(handler(call("scan_done")) + f)["frames"], 32 + 48 + 32)

    def test_a_tail_call_is_a_call(self):
        near = fn(0x42001100, "scan_done", "j\t42001200 <deep>")
        far_tail = fn(0x42001100, "scan_done", "auipc\tt1,0x1", "jr\t256(t1) # 42001200 <deep>")
        for f in (near, far_tail):
            self.assertEqual(self.frames(handler(call("scan_done")) + f + leaf(0x42001200, "deep", 400))["frames"], 32 + 400)

    def test_a_pointer_in_a_variable_is_named_and_a_known_address_is_followed(self):
        via = handler("lui\ta5,0x3fc8d", "lw\ta5,1348(a5) # 3fc8d544 <esp_log_vprint_func>", "jalr\ta5") + leaf(0x42002100, "vprintf", 800)
        self.assertEqual((self.frames(via)["frames"], self.frames(via)["indirect"]), (32, 1))
        row = self.frames(via, CONFIG + '[[edge]]\nvia = "esp_log_vprint_func"\nto = ["vprintf"]\n')
        self.assertEqual((row["frames"], row["indirect"]), (32 + 800, 0))
        addr = handler("lui\ta5,0x42002", "addi\ta5,a5,256 # 42002100 <vprintf>", "mv\ts1,a5", "jalr\ts1") + leaf(0x42002100, "vprintf", 800)
        self.assertEqual(self.frames(addr)["frames"], 32 + 800)

    def test_a_register_that_was_overwritten_no_longer_holds_the_pointer(self):
        image = handler("lui\ta5,0x42002", "addi\ta5,a5,256 # 42002100 <vprintf>", "lw\ta5,0(a0)", "jalr\ta5") + leaf(0x42002100, "vprintf", 800)
        row = self.frames(image)
        self.assertEqual((row["frames"], row["indirect"]), (32, 1))

    def test_a_switch_is_not_a_call_and_a_jump_through_a_pointer_after_the_epilogue_is(self):
        self.assertEqual(self.frames(handler("lw\ta5,0(a5)", "jr\ta5"))["indirect"], 0)                       # the frame is still there: a jump table
        tail = handler(call("scan_done")) + fn(0x42001100, "scan_done", "addi\tsp,sp,-16", "addi\tsp,sp,16", "lw\ta5,0(a0)", "jr\ta5")
        self.assertEqual(self.frames(tail)["indirect"], 1)

    def test_a_frame_whose_size_is_only_known_at_run_time_is_reported(self):
        row = self.frames(handler(call("scan_done")) + fn(0x42001100, "scan_done", "addi\tsp,sp,-16", "sub\tsp,sp,a5", "addi\tsp,s0,-16", "ret"))
        self.assertEqual((row["frames"], row["dynamic"]), (32 + 16, ["scan_done"]))

    def test_code_behind_a_call_that_never_returns_is_not_reached_from_it(self):
        """heap_caps_free of a real image: the assert in the middle has a frame of its own, and what follows it is the loop that jumps back above it."""
        free = fn(0x42001100, "scan_done", "beqz\ta0,{+8}", "lw\ta5,48(a5)", "bnez\ta5,{+6}", "addi\tsp,sp,-16", "sw\tra,12(sp)", call("__assert_func"), "lw\ta5,32(a5)", "j\t{+2}", "ret")
        for never in (free, free.replace("__assert_func", "my_fatal")):                                      # my_fatal: a function the tool does not know as one that never returns
            row = self.frames(handler(call("scan_done")) + never + leaf(0x42001200, "my_fatal", 0))
            self.assertLessEqual(row["frames"], 32 + 2 * 16)
        self.assertEqual(self.frames(handler(call("scan_done")) + free)["frames"], 32 + 16)

    def test_an_image_without_a_single_frame_is_refused(self):
        r = Run(self, HEAD + fn(0x42001000, "wifi_event", "ret"), CONFIG)
        self.assertEqual(r.code, 2)
        self.assertIn("no function with a stack frame", r.err)


if __name__ == "__main__":
    unittest.main()
