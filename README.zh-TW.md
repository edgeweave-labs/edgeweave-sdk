# EdgeWeave SDK

EdgeWeave 平台與所有裝置共用的底層：能力契約、BorrowLink 主機端用戶端（`link/`）、App runtime（`runtime/`）、場景渲染（`scene/`）、
節點韌體核心（`firmware/node_core`）、各板子共用的 ESP-IDF 元件（`firmware/idf/common`）、Linux 測試平台層（`firmware/host`）、離線字型讀取（`firmware/ew_font`）、
通用的裝置系統層（`firmware/ew_system`），以及子模組 `deps/borrowlink`（傳輸協定）與 `deps/molt`（OTA／救援）。

板子與裝置產品是**下游**：各自一個 repo（`edgeweave-board-<id>`、`edgeweave-metalio`），用子模組 `deps/edgeweave-sdk` 固定一個 SDK 版本。
平台（`edgeweave`：Hub、CLI、工作台、模擬）也一樣。這個 repo 不 import、也不建置任何下游。

```sh
git clone --recurse-submodules git@github.com:edgeweave-labs/edgeweave-sdk.git
cd edgeweave-sdk
make              # 契約產生檔、scene／runtime 的共用函式庫與 host 版
make test         # SDK 自己的測試（不需要 Hub、板子或平台）
make check-clean
```

契約演進規則：只有對方宣告的 `contract_version` 比本地新時，才收下並忽略不認得的選用欄位（每個節點、每種欄位只記一次 log）；測試與 CI 維持全嚴格。細節見 [docs/capability-contract.md](docs/capability-contract.md#evolution-rule)。

授權：Apache-2.0（[LICENSE](LICENSE)）。
