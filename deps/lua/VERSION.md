# Vendored Lua

- 版本：Lua 5.4.8（2025 年發布的 5.4 系列）
- 來源：https://www.lua.org/ftp/lua-5.4.8.tar.gz
- sha256：`4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae`
- 授權：MIT（全文在 `LICENSE`，原始說明在 `README.upstream`）
- 收錄範圍：`src/` 下的核心與標準函式庫原始碼；**不含** `lua.c`、`luac.c`（我們有自己的 `runtime/rt_core.c`（可攜核心）與 `runtime/rt_linux.c`（Linux 平台）；裝置版見 `firmware/idf/common/ew_runtime`）。
  `liolib`、`loslib`、`ldblib`、`loadlib` 雖然在目錄裡，`weave-rt` 不會開啟它們（沙箱）。

## 我們的修改

兩項，原始碼裡以 `edgeweave:` 註記；換版本時要重新套上（第一項 Lua 5.5 已內建同樣的做法，換到 5.5 就不必）。

- **內建程式庫的位元碼留在 flash 執行**：`lua_load` 多一種模式 `"B"`，函式的指令直接指向呼叫端給的緩衝區，不複製；緩衝區必須對齊 4 位元組，而且活得比函式久。
  位元碼裡的指令因此補齊到 4 位元組邊界，格式編號由 0 改為 1，官方 `luac` 的檔案會被拒收。
  Lua 程式自己呼叫 `load`、`loadfile` 不能用 `"B"`。動到的檔案：`ldump.c`、`lundump.c`、`lundump.h`、`ldo.c`、`lfunc.c`、`lobject.h`、`lbaselib.c`；測試是 `tests/c/lua_flash_test.c`。
- **C 堆疊依位址檢查**：`lua_setcstackend(L, end)` 告訴 Lua「這個 task 的 C 堆疊最低可以用到哪個位址」，巢狀呼叫、協程、剖析器每進一層就比對一次，快用完時丟出原本就有的 `C stack overflow` 錯誤。
  原本只數層數（`LUAI_MAXCCALLS`，200 層），200 層要上百 KB，小晶片的 task 堆疊放不下，遞迴太深的 app 會讓整台裝置當機。沒有設定就和原版一樣。
  動到的檔案：`lua.h`、`lstate.h`、`lstate.c`、`ldo.c`；測試是 `tests/test_solo.py` 的 `TheStackOfTheTaskEnds`。
