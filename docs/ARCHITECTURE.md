# Architecture

## Data flow

Current target: MCCGQ02HL -> BLE -> two boards with [edge_receiver](../firmware/edge_receiver/README.md) -> TLS MQTT /
Mosquitto -> kumi-center -> Supabase PostgreSQL -> deterministic rules -> LINE. The boards send
[observation-v1](../contracts/observations/README.md). This path has not been tested with real boards yet, see
[ROADMAP](ROADMAP.md).

The rest of this section, "Event contract", "Durable delivery" and "Limits and failure behavior" describe the Mac bridge
with v1 events. They are kept as a reference.

MVP target: MCCGQ02HL -> BLE -> Mac Python bridge -> TLS MQTT / VPS Mosquitto -> Spring Boot
ingestion -> Supabase PostgreSQL -> deterministic rules -> LINE. Hermes reads history for summaries
outside the critical alert path. The single-node port preserves v1. Dual reception requires a separate observation contract. Camera identity/rules remain deferred; a user-authorized camera transport
experiment is described below.

## Camera transport experiment (2026-10-02)

Scope: validate C500 Dual -> Mac -> VPS image extraction and decoding before any
recognition or LINE rule changes. Existing extractor output identifies the Taiwan
device as `mxiang.camera.c500os`, cloud region `tw`. Private inventory is stored in
the ignored root `.env` as `XIAOMI_CAMERA_MODEL`, `XIAOMI_CAMERA_DID`,
`XIAOMI_CAMERA_IP`, `XIAOMI_CAMERA_TOKEN`, `XIAOMI_CAMERA_MAC`,
`XIAOMI_CAMERA_NAME`, and `XIAOMI_CAMERA_REGION`; file permissions are 0600.
This inventory is from the existing extractor session, not a fresh camera health check.

Experimental adapter: upstream go2rtc v1.9.14, Mac arm64, downloaded with release
asset digest verification into `.local/camera/`. API binds to 127.0.0.1:11984,
RTSP to 127.0.0.1:18554; WebRTC listener disabled. Cloud credentials belong only in
the ignored 0600 go2rtc configuration. Device token is not proof of stream access.
The experimental build adds `tw` to the regional cloud endpoint mapping and Taiwan
to the UI; reproducible patch: `tools/camera/go2rtc-v1.9.14-tw.patch`, applied to
upstream commit `b5948cfb25404cc5cb37b166ecaa2dca20b11d4b`. The region routing
regression test is `tools/camera/go2rtc-taiwan_test.go` (copy into upstream
`internal/xiaomi/` before `go test ./internal/xiaomi`). Binary is
`.local/camera/go2rtc-src/go2rtc-tw`. The logged-in cloud session is retained in the
private config. Device listing still returned no sources for Taiwan, but an
explicit URL using extractor inventory successfully streamed; the empty inventory
is not evidence that streaming is unsupported. Avoid `streams: {}` when editing
through this version's API: configuration persistence failed even though the
in-memory stream was added; explicit block-style stream entries were saved instead.
Upstream documents a cloud key exchange and local camera connection; short real-device probes now decode two different views successfully. Authentication
lifetime, network reconnection and sustained reliability remain unverified.

`scripts/camera_vps_probe.py --stream <configured-stream> --seconds 15` opens a
temporary SSH reverse forward to the VPS loopback and uses its installed FFmpeg to
decode video. It persists restricted metadata/frame-hash evidence on the VPS under
`~/.local/state/kumi-camera-probes/` and a local report in `.local/camera/probes/`.
It sends no Xiaomi credentials to the VPS and opens no public camera listener.
Options: `--warmup N` (default 5 s skipped before sampling; the first frame after
connect can be gray) and `--snapshot` (one post-warmup JPEG returned over SSH stdout
to `.local/camera/probes/<run>/snapshot.jpg`, 0600; never stored on the VPS). Each
sampled frame also gets ffmpeg `signalstats` luma; a frame whose luma range is below
24 counts as flat. PASS requires decoder exit 0 and at least `seconds-1` sampled
frames that are both decoded and non-flat. Remote progress is printed to stderr
every 30 s. Probe PASS means decoded, non-flat samples were obtained; it does not
establish correct scene content (human snapshot check, recorded as
`visual_validation: NOT_CHECKED`), low latency, restart recovery or safety.

Stream quality (measured 2026-10-02 on `mxiang.camera.c500os`): default/`hd` maps to
upstream quality `2` and yields HEVC 848x480 at 20 fps; `subtype=sd` is the same
848x480; `subtype=3` yields HEVC 2560x1440 at 20 fps on both channels; `subtype=4`
and `5` fail to start. Configured streams: `c500_primary` / `c500_secondary`
(848x480) and `c500_primary_hd` / `c500_secondary_hd` (`&subtype=3`). Channel 1 shows
the entrance and `channel=2` the living room; fixed-versus-PTZ lens mapping is not
verified. The camera OSD clock was observed 1-3 s ahead of the NTP-synced VPS, so
OSD time cannot measure transport latency; that needs a deliberate physical scene
change timed against an external clock.
ESP32-S3 replacement is a separate later feasibility evaluation, not a promised
drop-in replacement for this network/video adapter.

## Event contract

Topic: care/v1/home/{homeId}/device/{deviceId}/event, QoS 1, retain false. Envelope: eventId (UUID),
deviceId, sensorType=DOOR_CONTACT, eventType=OPEN|CLOSED|LEFT_OPEN, occurredAt (UTC ISO-8601),
source=XIAOMI_BLE, sequence (increasing integer persisted in the bridge outbox), rssi (diagnostic
only). Timestamp is bridge reception time, not sensor-clock time. Sequence survives restart of the
same outbox, but a new/reset outbox starts again; never use it as a global unique identifier.
Backend deduplicates eventId.

## Durable delivery

Bridge reuses the authenticated decryptor and persists each normalized event before publishing.
SQLite outbox (.local/outbox.sqlite3) uses synchronous=FULL, monotonic sequence and a process lock;
it binds to one topic so config changes cannot replay old household data to a new topic. No BLE keys
or raw advertisements are stored: frame dedup uses SHA-256, with 2048 acknowledged records retained.
A pending event survives process restart with the same UUID/timestamp/payload. A FIFO worker uses
QoS1, retain=false and retries only after timeout; one Paho in-flight message is reused across
reconnects. Puback -> mark acknowledged. Crash after broker receipt but before local commit can
replay the same eventId; backend idempotency is required. PUBACK is not backend persistence
confirmation.

## Limits and failure behavior

TLS uses system roots or MQTT_CA_CERT and always verifies host/certificate. Up to 1000 pending
events are stored; full/disk error is explicit and stops the bridge rather than continuing to claim
healthy capture. The event exceeding capacity is NOT saved. SQLite disk work occurs in the BLE
callback for the MVP; throughput is suitable for door transitions, not high-frequency telemetry.
Network waits run off the BLE event loop. A stopped/asleep Mac cannot receive BLE. Very old repeats
outside the retained dedup history may create a new event ID; sensor counter resets/wrap and
long-duration reliability remain empirical work.

## Broker and backend boundary

Deployed broker: authenticated 8883, no public 1883, publish-only credential for this exact topic,
separate backend read credential. Future backend: validate, deduplicate and persist before rule
evaluation; notification behind a service. No bridge Supabase/LINE credentials. Future schema
changes use kumi-center/sql.

## Decisions retained for future work

- Keep one bindkey/logical sensor per bridge process. Preserve the working legacy/python-bridge/decrypt_xiaomi.py
  reference and replace the edge implementation later without changing the vendor-independent
  backend topic/contract.
- Use Paho 2.x, QoS 1 plus backend idempotency; QoS 2 is unnecessary for this MVP.
- SQLite is a local transport outbox, not the care domain database. Reuse existing managed Supabase
  Free PostgreSQL; assess retention/availability/backup in M4.
- Keep Spring Boot a modular monolith. No Kafka, Kubernetes or early microservices.
- No direct bridge-to-LINE path and no final safety decisions by Hermes/LLMs. Missing sensor events
  never establish safety; this remains auxiliary care.
- Synthetic tests are clearly marked and excluded from physical acceptance and future care alert
  rules. Never disable TLS checks to make connectivity pass.

<a id="door-plan"></a>
## ESP32 系列門磁重寫計畫（2026-12-20 的計畫）

第 1 到 3 節是當時的計畫。韌體與後端已依此完成程式，現況見 [PROJECT_CONTEXT](PROJECT_CONTEXT.md)，
實體驗收見 [ROADMAP](ROADMAP.md)。

目標是讓既有 ESP32 與 ESP32-S3 同時接收同一顆 MCCGQ02HL，任一節點收到即可處理。
保留米家備援，Mac Python bridge 作對照與回退。只移植 BLE 到 MQTT 的工作。
Mosquitto、Spring Boot、資料庫、LINE 和攝影機仍在各自原有的平台。

### 1. 先建立實測基準

- 確認兩塊板的 Flash、PSRAM、供電與擺位。使用同一個固定版本的 ESP-IDF。
- 人工記錄每次開關及時間，先完成 10 組實體循環。Mac 同步觀察，人工紀錄作分母。
- 核對同一動作是否重播相同廣播、連續不同動作能否區分、計數器重置與回繞的行為。
  不保存原始廣播、配對資訊或家庭資料。無法可靠關聯時，先維持單一正式發布端。

### 2. 單板相容版本

當時只有 `firmware/ble_probe/`，它是獨立的 ESP-IDF C++ 接收測試，正式移植再按以下責任拆分。
`main/` 負責啟動與組裝，`components/` 依下列責任拆分。

| 模組 | 工作與驗收 |
|---|---|
| BLE 接收、門磁解讀 | NimBLE 掃描回呼只入有界佇列。背景任務驗證並轉成 OPEN、CLOSED、LEFT_OPEN，與 Python 參考結果比對 |
| 時間與儲存 | UTC 同步前保留開機代號與單調時間，無法還原時標記時間未知。使用可復原的 Flash 佇列，測試斷電、寫滿與磨耗 |
| Wi-Fi、MQTT | 獨立任務重連，TLS 驗證 CA 及主機名，QoS 1、retain=false。重送沿用原 UUID 與完整內容，收到 PUBACK 後才標記 broker 已收 |
| 設備健康 | Watchdog、心跳、上次有效 BLE 時間、佇列深度、丟棄數與重啟原因。感測器健康和節點在線分開呈現 |

兩板共用程式。Kconfig 選功能，CMake 按條件納入元件及依賴。以獨立建置目錄、
韌體大小報告和 link map 驗證未選模組未連入。兩款晶片共用原始碼，分別產生 esp32 與 esp32s3 韌體，不可混燒。
NVS 保存各板設定，分別配置 gatewayId、MQTT client ID 與憑證，私密資料不進 Git 或日誌。
單板先對照 [v1 契約](../contracts/sensor-event-v1.schema.json)，測試環境隔離正式推播。

### 3. 雙板接收與後端去重

- 分清感測器 deviceId（兩板相同）和接收器 gatewayId（各自唯一）。
  建議新增版本化的接收紀錄 topic，ACL 限各板只能發布自己的紀錄。保留既有 v1。
- 每筆接收紀錄使用穩定 observationId 處理同板重送，另存 gatewayId、bootId、
  sequence、RSSI、接收時間及時間品質。跨板關聯依第一階段驗證的感測器事件特徵。
  不以本機 UUID、單一短計數器或固定秒數合併。沒有可靠識別依據時只做對照測試。
- kumi-center 以資料庫唯一約束及交易處理同時到達的兩筆觀察。第一筆有效觀察立即建事件
  與通知，不等待另一板。第二筆補充來源，保留獨立接收統計。延遲補傳不可覆蓋較新的門狀態。
  現有 v1 同 ID 異內容會隔離，禁止把兩份不同 RSSI 的紀錄直接共用同一 v1 eventId。
- 正式切換前另行規劃 kumi-center/sql migration、center parser、broker ACL 與回退。
  測試期間只讓一條路徑發正式通知。回退時先切回單一 Python 發布端並核對待送紀錄。

### 4. 放行條件

- 測 A/B 同收、單板漏接、雙板漏接、快速開關、亂序、斷網補傳、重啟與儲存不足。
  驗證同一動作一筆邏輯事件、至多一筆通知工作，不合併不同動作。合成事件不得通知家屬。
- 累計至少 100 組人工核對的開關，連續觀察 7 天。逐項記錄 A、B、聯集漏接率、
  重複通知數、P95 延遲，分開核對 broker、資料庫、LINE 接受與手機實收。
  目標為測試期間零漏失、零重複，任何缺口均先追查。
- 雙板同時漏接無法靠後端補回。共用電源、Wi-Fi、broker 仍有共同故障風險。
  短期通過不保證永久零漏失。
