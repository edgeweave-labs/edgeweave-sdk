# Offline fonts

A device must show Chinese text without a connection, so the font is part of the firmware image: it is updated and rolled back together with the
firmware, and is read from flash without using RAM.

This folder contains **no font file and no generated `.ewf` file**. A product's build generates them from Noto Sans CJK TC Bold, installed on the build
machine, with `tools/ewfont.py` of the EdgeWeave platform. The license is in [LICENSE-font](LICENSE-font) (SIL OFL 1.1 with the copyright line).

| File | Size | Characters | Used for | Flash, about |
| --- | --- | --- | --- | --- |
| `ew_text16.ewf` | 16 px | Standard set (5,564) | Body text, lists | 246 KB |
| `ew_text28.ewf` | 28 px | Standard set (5,564) | Titles, large choices | 659 KB |
| `ew_digits96.ewf` | 96 px | `0-9 : / . % -` and space (16) | The clock, large digits | 6 KB |

- The **standard set** is the first plane of Big5 (5,401 common characters), ASCII, full-width punctuation, and every character the system apps of the
  product use. A character the font cannot draw is an error of the generator, never a silent blank.
- The glyphs are drawn the way the Hub's `raster.text` draws them (Pillow, no anti-aliasing) and cut to their ink. The format `EWF1` is described at the top of
  `tools/ewfont.py`; [`ew_font`](../ew_font) reads it. A board with little room converts it with `firmware/tools/ewf_pack.py` to `EWF2`, which is
  lossless and about 20 percent smaller for the standard set.
- A missing character is drawn as a hollow box and counted by `ew_text_render`.
- The output is deterministic: the same font file, Pillow version and system apps give the same bytes.
