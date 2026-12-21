# Kumi Edge

雲端接手先讀 [AGENTS.md](AGENTS.md) → [Phase 0 路線圖](docs/ROADMAP.md) → [認領流程](docs/DEVELOPMENT.md) → [測試與實機驗收](docs/TESTING.md)。未取得自己的 Issue 與工作階段前請勿開發。

目前使用 [ESP-IDF C++ 韌體](firmware/ble_probe/src/main.cpp)驗證 ESP32 和 ESP32-S3 能否同時接收小米門磁廣播。兩板共用原始碼，各自編譯。測試韌體只掃描，不解密或推播。

## 重新接上兩塊板子

已燒錄的板子通電即開始掃描。從 repo 根目錄查看目前序列埠，若名稱有變動，請依板型調整下列參數。

```sh
.local/edge-tools/bin/python -m serial.tools.list_ports -v
.local/edge-tools/bin/python scripts/compare_ble.py --esp32 /dev/cu.usbserial-0001 --esp32s3 /dev/cu.usbserial-120 --seconds 120
```

上述指令使用這台 Mac 的工具環境。其他環境只需安裝 pyserial 即可比對。
等兩板都顯示 `ready True` 再開關門。`PAIR` 表示收到相同廣播，重播可能產生多筆。詳見[驗收紀錄](docs/ACCEPTANCE.md#dual-ble)。

## 目錄

| 位置 | 用途 |
| --- | --- |
| [firmware/ble_probe/src](firmware/ble_probe/src/) | C++ 掃描、門磁廣播解析 |
| [scripts](scripts/) | Mac 雙板比對與攝影機測試 |
| [tests](tests/) | C++ 封包與雙板比對測試 |
| [legacy/python-bridge](legacy/python-bridge/) | 舊 Mac BLE → MQTT 實作、依賴、工具與測試 |
| [contracts](contracts/) | 跨語言 MQTT 事件契約 |
| [deploy/mosquitto](deploy/mosquitto/) | Broker 部署與維運 |
| [tools/camera](tools/camera/) | 攝影機轉接工具 |
| [docs](docs/PROJECT_CONTEXT.md) | 專案現況、[架構](docs/ARCHITECTURE.md#door-plan)與驗收 |

目前要送出 MQTT 事件仍需啟動 [Python bridge](legacy/python-bridge/README.md)。由 kumi-center 負責入庫及 LINE 通知。
根目錄的 `.env`、`.local/` 與虛擬環境保留原位，不進 Git。
