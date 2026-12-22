# Acceptance records (historical)

**These are old records, not instructions for the current firmware.** Everything about the door here was measured in
October 2026 with the Mac bridge and v1 events, or in December 2026 with the passive probe. It proves nothing about
`firmware/edge_receiver`, observation-v1 or the two-board path.

| Looking for | Go to |
| --- | --- |
| Steps and results for one board (#12) | [phase0/single-board.md](phase0/single-board.md) |
| Steps and results for both boards (#13) | [phase0/acceptance.md](phase0/acceptance.md) |
| Rules of the gate | [TESTING.md](TESTING.md#local-physical-gate-for-the-maintainer) |

Status on 2026-12-23: the new firmware and the observation support in kumi-center exist and pass their tests on a
computer. No real board has run the new firmware yet.

## Camera transport experiment — 2026-10-02

- Extractor inventory: `mxiang.camera.c500os`, region `tw`; private values are in
  ignored root `.env` (0600), preserving unrelated settings.
- Upstream go2rtc v1.9.14 release verified, then source patched to add the Taiwan
  API endpoint/UI option. Region regression tests passed. See architecture for
  patch and exact upstream commit. User completed cloud login; no login secret
  belongs in documentation. The `tw` device list remained empty, but explicitly
  configuring the extractor DID/IP successfully streamed the device.
- VPS has FFmpeg/FFprobe. RTSP is sent through a temporary loopback SSH reverse
  tunnel; no public RTSP port was opened and no Xiaomi credential sent to VPS.
- Primary 15-second decode PASS: HEVC, 848x480, advertised 20 fps; sampling at
  1 fps produced 15 frames and 15 distinct hashes. Evidence:
  `.local/camera/probes/20261002T023041233544Z/report.json`.
- After stopping/restarting go2rtc with persisted configuration, secondary
  15-second decode PASS with the same format and 15 distinct decoded frames.
  Evidence: `.local/camera/probes/20261002T023207381527Z/report.json`.
- Primary after restart: 60-second decode PASS, 60 sampled frames / 60 distinct
  hashes, decoder exit 0. Evidence:
  `.local/camera/probes/20261002T023344133913Z/report.json`.
- Visual evidence: first immediate JPEG was gray; sampling after 5 seconds
  produced a recognizable entrance image (primary) and living-room image
  (secondary/channel=2), with camera timestamps matching the session minute.
  VPS-decoded JPEGs returned to Mac are `.local/camera/vps-primary-after5s.jpg`
  and `.local/camera/vps-secondary-after5s.jpg`. They are private household images.
  A five-second warmup is now used in the probe; it is not a guaranteed maximum
  time to a valid image. Lens labels are based on observed views, not a verified
  fixed-versus-PTZ hardware mapping.
- A probe PASS establishes sampled decoding only. Visual validation is separate;
  hashes alone do not establish useful imagery or an acceptable stream delay.
- Probe upgraded (warmup option, per-frame luma non-flat check in PASS, `--snapshot`,
  30 s progress). Latest-version primary 15 s PASS: 848x480, 15/15 decoded,
  non-flat; snapshot shows the entrance. Evidence:
  `.local/camera/probes/20261002T023904860483Z/`.
- Resolution: `subtype=3` gives 2560x1440 HEVC 20 fps on both channels; 4/5 fail;
  default and `sd` are 848x480. HD 30 s PASS, 30/30 decoded, 30 distinct, 30
  non-flat: secondary `20261002T024914400144Z`, primary `20261002T025030769541Z`.
  Both HD snapshots were inspected by the agent: real living-room and entrance scenes,
  camera OSD minute matching capture time. A HD probe at 02:49 (`20261002T024903917593Z`)
  FAILED because the operator killed its SSH session; it is not a camera fault.
- Camera OSD was 1-3 s ahead of the NTP-synced VPS clock across snapshots, so it is
  not a latency measurement.
- 30-minute HD primary continuity (`20261002T025144998590Z`): **FAIL by the strict
  criterion**, but the decode was continuous: 1800/1800 sampled frames, 1800 distinct,
  decoder exit 0, no disconnect, elapsed 1818 s. 4 sampled frames (at ~110, 664, 775,
  997 s) were uniform mid-gray (luma ~128, range <24) and coincided with 10 HEVC
  "Could not find ref with POC" decoder errors, i.e. missing reference data produced
  gray frames. SSH and RTSP/TCP are lossless, so the loss is most likely between camera
  and go2rtc. This is unproven. The criterion was not relaxed; an ETL consumer must drop
  flat or corrupted frames instead of treating every decoded frame as valid.
- Mac go2rtc process restart (clean SIGTERM, same binary/config): all four streams
  reloaded from config, no re-login, listeners still loopback only. HD 15 s PASS on both
  channels with 15/15 non-flat frames and real-scene snapshots: primary
  `20261002T032334699113Z`, secondary `20261002T032501316325Z`. This covers a clean
  restart only, not a crash, a Mac reboot or a sleep/wake cycle.
- Deliberate scene-change latency, network-loss recovery, cloud-session expiry and
  ESP32-S3 feasibility remain **NOT YET VERIFIED**. No recognition or LINE rules
  were changed.
- Existing 20 bridge/acceptance unit tests pass; these do not test camera streaming.

This experiment does not alter the physical door acceptance limits below.

## Gates of the Mac bridge (October 2026)

The table shows the state at that time. The account and topic rules of the broker have changed since, see
[the broker guide](../deploy/mosquitto/README.md).

| Gate                         | Evidence / current state                                                                                                    |
| ---------------------------- | --------------------------------------------------------------------------------------------------------------------------- |
| BLE reception/decrypt/OPEN   | Experimentally validated; user previously saw 5 real broker ACKs                                                            |
| TLS/auth/ACL                 | PASS: external TLS 1.3 chain/hostname, anonymous/wrong-password rejected, publisher topic ACL; no public 1883               |
| QoS 1, no retained event     | PASS: VPS publisher/subscriber and late-subscription checks                                                                 |
| Observer least privilege     | PASS: independent front-door read-only account, MQTT 5 publish denial                                                       |
| Persist before publish       | PASS: SQLite committed record survives abrupt process exit                                                                  |
| Restart ambiguity            | PASS: real broker replay reuses identical eventId/envelope after simulated exit between PUBACK and local acknowledgement    |
| Network interruption         | PASS: 12-second local TCP-proxy outage preserves pending event; Paho reconnect delivers original event to real VPS observer |
| Physical OPEN/CLOSED         | One real OPEN/CLOSED cycle PASS; user stopped; 10-cycle gate NOT COMPLETED                                                  |
| Spring Boot / care DB / LINE | Not implemented at that time. kumi-center followed later and has its own records                                            |

Real transport evidence: `.local/transport/20261001T030030570321Z/report.json`. This is synthetic
evidence, never substituted for physical CLOSED validation. Reports contain private event timing and
stay under ignored `.local/`.

## One-command physical check of the Mac bridge (historical)

**Do not use this for #12 or #13.** It starts the old Mac bridge, which sends v1 events. The new kumi-center does not
accept them.

Stop any older bridge first. Keep the door closed initially, then run from kumi-edge:

```sh
.venv/bin/python legacy/python-bridge/scripts/acceptance_session.py
```

The launcher loads the private .env without executing it as shell code, starts a TLS subscriber
first, then starts the bridge. Enter bindkey locally when prompted. Wait for ble_scanning before
moving the magnet/door. Perform exactly 10 cycles: OPEN, wait at least 5 seconds, CLOSED, wait at
least 5 seconds. After the last CLOSED wait another 5 seconds, then Ctrl+C once. The launcher stops
both processes and writes `.local/acceptance/<session>/report.json`; the latest path is stored in
`.local/acceptance/latest`. Limit per session is 30 minutes.

PASS requires:

- Exactly 10 OPEN and 10 CLOSED in alternating order after ID deduplication.
- One optional initial CLOSED baseline is excluded from cycle counting.
- Matching bridge ACK eventId, eventType, sequence and occurredAt for each event.
- Sequence contiguous within this test, no conflicting payloads for the same ID.
- Valid contract, QoS 1 and non-retained receipt; no invalid messages/disconnects.
- Bridge receive-to-subscriber delay between 0 and 5 seconds on this Mac.
- Both bridge and observer exit cleanly.

Duplicate deliveries with the SAME eventId and SAME payload are counted and allowed by QoS 1. A new
ID for an extra OPEN/CLOSED fails the exact cycle test. Synthetic events never count toward physical
acceptance. PASS is only a short physical test result, not a guarantee against future missed BLE
events.

If FAIL: preserve the report and event capture; do not delete outbox to hide a failure. Review
extra/missing transitions, restart conditions and subscription health before repeating. The observer
source timestamps and bridge log allow localized diagnosis. No bindkeys/passwords/raw BLE
advertisements enter reports.

## Automated checks of the Mac bridge (historical)

The last two commands contact the live broker with accounts that the current broker setup removes.

```sh
(cd legacy/python-bridge && ../../.venv/bin/python -m unittest discover -s tests -v)
.venv/bin/python legacy/python-bridge/scripts/check_mqtt_external.py
.venv/bin/python legacy/python-bridge/scripts/verify_transport.py
```

The final command sends clearly synthetic envelopes, performs retry/replay tests, and never stops
the VPS broker. Avoid running synthetic probes during the physical test window. Broker
restart/power-loss tests are not claimed here.

## User-requested stopping point

One physical cycle in session 20261001T030358340291Z was observed and verified: OPEN sequence 1,
CLOSED sequence 2; both event IDs/types/sequences/timestamps match bridge ACK logs. No duplicate
delivery, max latency 0.163198 seconds. User said to stop here. progress-snapshot.json records this
limited result. The 10-cycle gate remains incomplete; do not present the one-cycle PASS as
completion of the full plan. The manually started acceptance process was not terminated by the
agent; operator can use Ctrl+C to stop it.

<a id="dual-ble"></a>
## ESP32 + ESP32-S3 雙接收實驗（2026-12-20，歷史紀錄）

這是 `ble_probe` 的比對實驗，不是正式韌體的驗收。燒錄請改用 [tools/flash](../tools/flash/README.md)，
不要使用下方的 `--target upload`，它不會檢查板子上保存的資料。

測試程式位於 `firmware/ble_probe`。兩板使用相同 ESP-IDF C++ 原始碼，分別建置。
只被動掃描，無須 BLE 配對金鑰，不發布 MQTT，不觸發 LINE。測試韌體會取代原程式，
燒錄前應先對照晶片、序列埠、Flash 大小，將各板完整 Flash 私下備份並 verify-flash。
勿將備份上傳或跨板還原。串口速率採 115200。

從 repo 根目錄執行（Python 需安裝 PlatformIO、pyserial）：

```sh
pio run -d firmware/ble_probe
# 先核對目前埠名與板型，完成備份後才執行以下燒錄步驟
pio run -d firmware/ble_probe -e esp32 --target upload --upload-port /dev/cu.usbserial-0001
pio run -d firmware/ble_probe -e esp32s3 --target upload --upload-port /dev/cu.usbserial-120
python3 scripts/compare_ble.py --esp32 /dev/cu.usbserial-0001 --esp32s3 /dev/cu.usbserial-120 --seconds 120
```

等 ready=True，再人工操作開、關並記下各次時間。兩次動作相隔至少 5 秒。
先做一次，後續再做 10 組。若只有一台收到，先交換擺位並檢查供電。
兩台都沒有時，先比對 seen 是否持續增加，再用原 Mac 工具確認附近有目標廣播。

- HEALTH 的 active、seen、drops 分別是掃描狀態、所有廣播累計數、應用層丟棄數。
  drops=0 不代表無線電零漏接。
- FRAME 只傳目標服務 FE95、產品 098B 的服務資料 SHA-256 前 96 位與 RSSI。
  PAIR 表示兩路串口在 500 ms 內出現相同內容，以 Mac 單調時鐘比對。
  同一內容可能重播，配對數不等於開關次數，也不能證明同一個無線封包。
- 結束碼 0 要求兩板健康、有收訊並且至少配對一次。這只驗證同型號廣播重疊，
  尚未驗證特定門磁身分、OPEN/CLOSED 或通知。不要把附近其他同型號設備算入實體驗收。
- 本機測試：`.venv/bin/python -m unittest discover -s tests` 及
  `clang++ -std=c++17 tests/door_ad_test.cpp -o .local/door_ad_test && .local/door_ad_test`。

### 2026-12-20 實機結果

ESP-IDF 6.1.1、PlatformIO espressif32 9.0.0。兩板原 Flash 均已先完整備份並比對，
測試映像寫入驗證成功。測試開始後 70 秒內觀察到兩波匹配：

| 時間 | 相同內容配對次數 | Mac 讀取時間差 |
| --- | ---: | ---: |
| 第 49–50 秒 | 5 | 0–230 ms |
| 第 58–59 秒 | 9 | 12–86 ms |

此區間 ESP32 收到 16 筆，ESP32-S3 收到 36 筆，雙方佇列丟棄數均為 0。
結論限於雙板可以同時收到相同門磁廣播內容。未做解密、身分與方向認定或通知，
重播不能視為獨立門磁事件，未用來估計漏接率。正式 10 組循環改用新韌體，見 [phase0/acceptance.md](phase0/acceptance.md)。長時間驗收仍待辦。
