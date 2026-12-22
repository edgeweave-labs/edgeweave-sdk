# EdgeWeave SDK

EdgeWeave 讓小裝置分享自己的能力。裝置告訴 **Hub** 自己有什麼，例如螢幕、按鍵、麥克風、溫度計；用 Lua 寫的 App 就能使用，不管 App 跑在裝置上還是 Hub 上。

這個 SDK 是裝置、App 與 Hub 共用的底層：能力契約、可攜的韌體核心、畫面渲染、App 執行環境，以及 ESP-IDF 元件。Hub、命令列與工作台在
[EdgeWeave 平台](https://github.com/edgeweave-labs/edgeweave)，平台另有自己的授權，禁止商用。

執行與除錯裝置需要實體板子；電腦上的測試只涵蓋和板子無關的部分。

目前還沒有正式版，介面仍會改，請固定用某一個提交。裝置系統層在 ESP32-S3 板子上實際跑過；其他 ESP32 系列只確認能編譯與連結，還沒上實機。

```sh
sudo apt install build-essential git python3 python3-pil fonts-noto-cjk fonts-liberation
git clone --recurse-submodules https://github.com/edgeweave-labs/edgeweave-sdk.git
cd edgeweave-sdk
make              # 契約產生檔、渲染器、App 執行環境
make test         # SDK 自己的測試，不需要 Hub、板子或平台
```

完整說明見英文版 [README.md](README.md)。授權：Apache-2.0（[LICENSE](LICENSE)）；Lua 與字型保留各自的授權，見 [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt)。
