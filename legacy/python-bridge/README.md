# Mac Python bridge

以下指令從 `kumi-edge` 根目錄執行。保留舊版作為 MQTT 上報與韌體對照。私有設定、虛擬環境及待送佇列仍在根目錄。

## 啟動 bridge

目前 Mac 的 `.env` 與 CA 已備妥，**不要用範例覆蓋現有 `.env`**。

```sh
set -a
source .env
set +a
.venv/bin/python legacy/python-bridge/mqtt_bridge.py
```

`BLE_BINDKEY` 留空時會隱藏輸入提示；也可在私有 `.env` 設定。 macOS 需允許執行終端機使用 Bluetooth。事件以 QoS 1、retain=false 發布，
`mqtt_ack` 只代表 broker 確認收到，不代表後端入庫。

新環境才需要執行一次：

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r legacy/python-bridge/requirements.txt
# .env 不存在時才建立，再用編輯器填入設定。
test -e .env || (umask 077; cp .env.example .env)
```

## 測試

```sh
# 本機測試，不連外
(cd legacy/python-bridge && ../../.venv/bin/python -m unittest discover -s tests -v)

# 真實開關門驗收（先停掉舊 bridge）
.venv/bin/python legacy/python-bridge/scripts/acceptance_session.py
```

驗收工具會同時啟動 bridge 與唯讀 subscriber。門先關閉，等 `ble_scanning` 後做 10 次開／關、每個狀態停至少 5 秒，最後等 5 秒再 Ctrl+C 產生報告。
具體驗收條件與網路測試見 [ACCEPTANCE.md](../../docs/ACCEPTANCE.md)。

outbox 上限 1000 筆待送事件；網路中斷、重啟會保留原 eventId 重送。 容量／磁碟錯誤會停止 bridge。Mac 休眠或程式未運行時無法接收 BLE。

## 不使用 Docker 提取 bindkey

本機已保留獨立 `.venv-extractor`；工具整理後的新路徑是：

```sh
.venv-extractor/bin/python tools/xiaomi-token-extractor/token_extractor.py
```

需要重建此獨立環境時：

```sh
python3 -m venv .venv-extractor
.venv-extractor/bin/python -m pip install -r tools/xiaomi-token-extractor/requirements.txt
```

輸出可能含秘密，勿貼出完整結果。將門磁 BLE bindkey 填入 `.env`。 BLE 診斷可執行 `.venv/bin/python
legacy/python-bridge/tools/ble/scan_xiaomi.py`；診斷輸出可能含 裝置識別與原始廣播，勿放入版本控制。
