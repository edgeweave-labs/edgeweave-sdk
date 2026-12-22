# 離線中文字型

裝置斷線也要顯示中文，所以字型編進**韌體映像**（跟著韌體 OTA 一起更新、一起回滾，放 flash 唯讀區、以 mmap 讀，不佔 RAM），不放 `sys` 分區（理由見 `SPEC-METALIO.md` §4.1-6 與 `docs/superpowers/plans/2026-11-24-metalio-wave2.md`「與 spec 不一致的地方」1）。

這個目錄**不放字型檔，也不放產生出來的 `.ewf`**（兩者都不進 git）：建置時 `tools/ewfont.py` 從主機上的 Noto Sans CJK TC Bold 產生，由 `firmware/idf/common/ew_fonts` 嵌進映像。授權在 `LICENSE-font`（SIL OFL 1.1 全文＋著作權行）。

## 字型與字級

| 檔 | 字級 | 字集 | 用途 | 大小（約） |
| --- | --- | --- | --- | --- |
| `ew_text16.ewf` | 16 px | 標準字集（5,564 字） | 內文、清單 | 246 KB |
| `ew_text28.ewf` | 28 px | 標準字集（5,564 字） | 標題、大選項 | 659 KB |
| `ew_digits96.ewf` | 96 px | `0-9 : / . % -` 與空白（16 字） | 待機頁時鐘、關機畫面大字 | 6 KB |

- 字型：**Noto Sans CJK TC Bold**，SIL Open Font License 1.1。Hub 的 `raster.text` 第一順位也是 Bold，所以裝置與 Hub 的字看起來一樣。
- **標準字集**＝Big5 第一字面（常用字區，5,401 字）＋ASCII＋全形標點與符號＋`firmware/sysapps/` 底下所有 `.lua`／`.toml` 出現的字（工具掃描；系統畫面用到的字保證都有）。字集裡有字型畫不出來的字，工具會報錯、不會默默產生空白字。
- 點陣化方式和 `hostnode/raster.py` 一樣（Pillow、`fontmode = "1"`、無反鋸齒），再裁到墨的外框；字距取字型字距的整數（四捨五入）。格式 `EWF1` 寫在 `tools/ewfont.py` 檔頭，讀取在 `firmware/ew_font`；app 槽不寬裕的板子建置時再用 `firmware/tools/ewf_pack.py` 轉成緊排的 `EWF2`（無損，標準字集約小兩成）。
- 缺字：`ew_text_render` 畫一個空心方框並回報缺字數，不當機。
- 不做避頭點：Hub 的 `raster.text` 沒有，先求兩邊斷行一致（兩邊用 `tests/data/raster_wrap_vectors.json` 同一組向量），之後兩邊同一個任務一起加。
- 映像太大時的退路：主映像超過 3.25 MB 時，28 px 改成只收 3,000 字（`tools/ewfont.py build --px 28 --count 3000`，依 Big5 順序截，必要字一定留）。

## 產生

```sh
# 用 /usr/bin/python3（有 Pillow）；bin/weave device build metalio 的建置會自己做這件事
/usr/bin/python3 tools/ewfont.py build --px 16 --set std    --out /var/tmp/ew_text16.ewf
/usr/bin/python3 tools/ewfont.py build --px 28 --set std    --out /var/tmp/ew_text28.ewf
/usr/bin/python3 tools/ewfont.py build --px 96 --set digits --out /var/tmp/ew_digits96.ewf
```

產生是決定性的：同一個字型檔、同一版 Pillow、同一份 `firmware/sysapps/`，輸出逐位元組相同。

## 驗證用的 sha256（2026-11-24；`firmware/sysapps/` 還沒有內容時）

來源字型 `NotoSansCJK-Bold.ttc`（Fedora `google-noto-sans-cjk-fonts`）、Pillow 12.3.0：

```
faa5f3656a78b2e2d450d27fe8382c778bc2b6bb5ea29c986664a6a435056ceb  NotoSansCJK-Bold.ttc
06f6f32044d3b02e4f47e1a803a9f4b4d85e5289dd3033c413803fbf604cd345  ew_text16.ewf
1fb2b5955f11d85463be85cc6844af9f1f9f8408a4374a601f1cd90240f8d106  ew_text28.ewf
df74385b17347da9b7481bf9a50be0a293ff61ae2a9d22431a798e27247d3555  ew_digits96.ewf
```

加了系統 app 之後標準字集可能多幾個字，兩個 text 檔的 sha256 會變；字型版本或 Pillow 版本換了也會變，這幾行只是「同一組輸入得到同一組輸出」的紀錄。
