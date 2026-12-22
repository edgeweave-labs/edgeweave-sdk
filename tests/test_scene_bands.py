"""weave_render_rows: a part of the picture is exactly that part of what weave_render draws (a device without room for a whole framebuffer draws and sends the picture in pieces)."""
import random
import unittest

from scene.binding import lib

SPEC = {"width": 200, "height": 120, "palette": ["white", "black", "red", "yellow"], "font_tiers": ["small", "medium", "large"], "max_elements": 40, "max_mask_bytes": 5000,
        "max_image_bytes": 5000}
COLORS = SPEC["palette"]


def random_element(rnd):
    kind = rnd.choice(["text", "rect", "rect", "polyline", "mask", "image"])
    if kind == "text":
        tier = rnd.choice(SPEC["font_tiers"])
        cw, ch = lib().tier_metrics(tier)
        text = "".join(chr(rnd.randrange(0x21, 0x7F)) for _ in range(rnd.randrange(1, 200 // cw + 1)))
        return {"kind": kind, "x": rnd.randrange(0, 200 - cw * len(text) + 1), "y": rnd.randrange(0, 120 - ch + 1), "text": text, "tier": tier, "color": rnd.choice(COLORS)}
    if kind == "polyline":
        s = rnd.randrange(1, 9)
        return {"kind": kind, "stroke": s, "color": rnd.choice(COLORS), "points": [v for _ in range(rnd.randrange(2, 7)) for v in (rnd.randrange(0, 201 - s), rnd.randrange(0, 121 - s))]}
    w, h = rnd.randrange(1, 90), rnd.randrange(1, 60)
    e = {"kind": kind, "x": rnd.randrange(0, 201 - w), "y": rnd.randrange(0, 121 - h), "w": w, "h": h}
    if kind == "image":
        return e | {"bpp": 2, "bits": rnd.randbytes((w * 2 + 7) // 8 * h)}
    e["color"] = rnd.choice(COLORS)
    if kind == "mask":
        return e | {"bits": rnd.randbytes((w + 7) // 8 * h)}
    return e | {"filled": rnd.random() < 0.5, "radius": rnd.randrange(0, min(8, min(w, h) // 2) + 1)}


class Bands(unittest.TestCase):
    def test_every_piece_is_that_part_of_the_whole_picture(self):
        rnd = random.Random(11)
        for i in range(150):
            sc = {"background": rnd.choice(COLORS), "elements": [random_element(rnd) for _ in range(rnd.randrange(1, 12))]}
            r, whole = lib().render(SPEC, sc)
            self.assertTrue(r.ok, r.message)
            rows = rnd.choice([1, 7, 16, 119, 120])
            pieces = b"".join(lib().render_rows(SPEC, sc, y, min(rows, 120 - y)) for y in range(0, 120, rows))
            self.assertEqual(pieces, whole, "scene %d, %d rows" % (i, rows))

    def test_rows_outside_the_screen_or_a_buffer_too_small_are_refused(self):
        sc = {"background": "white", "elements": []}
        for y, rows in ((-1, 5), (0, 0), (116, 5), (0, 121)):
            self.assertIsNone(lib().render_rows(SPEC, sc, y, rows), (y, rows))
        self.assertIsNone(lib().render_rows(SPEC, sc, 0, 5, room=999))


if __name__ == "__main__":
    unittest.main()
