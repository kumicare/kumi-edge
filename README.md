# Kumi Edge

雲端接手先讀 [AGENTS.md](AGENTS.md) → [Phase 0 路線圖](docs/ROADMAP.md) → [認領流程](docs/DEVELOPMENT.md) → [測試與實機驗收](docs/TESTING.md)。未取得自己的 Issue 與工作階段前請勿開發。

ESP32 和 ESP32-S3 各自接收小米門磁的藍牙廣播，解密後經 Wi-Fi 和 MQTT TLS 送到 kumi-center，再由它發 LINE。正式韌體是 [edge_receiver](firmware/edge_receiver/README.md)，兩板共用原始碼，各自編譯。它已通過本機測試，**尚未在實體板子上測試**。

## 第一次使用板子

依序照做：[備份與燒錄](tools/flash/README.md) → [放入設定](tools/provision/README.md) → [逐板測試](docs/phase0/single-board.md) → [雙板測試](docs/phase0/acceptance.md)。不要直接用 `pio run -t upload`，它不會檢查板子上保存的資料。

## 目錄

| 位置 | 用途 |
| --- | --- |
| [firmware/edge_receiver](firmware/edge_receiver/README.md) | 正式韌體 |
| [firmware/components](firmware/components/) | 正式韌體的模組：接收、解密、佇列、網路、發布、設定 |
| [firmware/ble_probe](firmware/ble_probe/src/) | 舊的測試韌體，只掃描，用於比對兩板的廣播 |
| [scripts](scripts/) | Mac 雙板比對與攝影機測試 |
| [tests](tests/) | 韌體模組與工具的測試 |
| [legacy/python-bridge](legacy/python-bridge/) | 舊 Mac BLE → MQTT 實作、依賴、工具與測試 |
| [contracts](contracts/) | 跨語言 MQTT 事件契約 |
| [deploy/mosquitto](deploy/mosquitto/) | Broker 部署與維運 |
| [tools/flash](tools/flash/README.md)、[tools/provision](tools/provision/README.md) | 備份與燒錄、放入設定 |
| [tools/acceptance](tools/acceptance/README.md) | 驗收對帳，只輸出數量 |
| [tools/camera](tools/camera/) | 攝影機轉接工具 |
| [docs](docs/PROJECT_CONTEXT.md) | 專案現況、[架構](docs/ARCHITECTURE.md#door-plan)與驗收 |

舊的 Python bridge 只作參考，它的 v1 事件不能用於新的 kumi-center。
根目錄的 `.env`、`.local/` 與虛擬環境保留原位，不進 Git。
