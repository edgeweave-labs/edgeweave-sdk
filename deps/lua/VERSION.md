# Vendored Lua

- 版本：Lua 5.4.8（2025 年發布的 5.4 系列）
- 來源：https://www.lua.org/ftp/lua-5.4.8.tar.gz
- sha256：`4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae`
- 授權：MIT（全文在 `LICENSE`，原始說明在 `README.upstream`）
- 收錄範圍：`src/` 下的核心與標準函式庫原始碼；**不含** `lua.c`、`luac.c`（我們有自己的 `runtime/rt_core.c`（可攜核心）與 `runtime/rt_linux.c`（Linux 平台）；裝置版見 `firmware/idf/common/ew_runtime`）。
  沒有任何修改。`liolib`、`loslib`、`ldblib`、`loadlib` 雖然在目錄裡，`weave-rt` 不會開啟它們（沙箱）。
