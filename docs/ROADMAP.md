# 路線圖

此文件只描述順序與驗收界線，工作狀態以 GitHub issue 為準。目前的 milestone 編號在 [scripts/milestone.txt](../scripts/milestone.txt)。

## Phase 1A · 辨識實驗（目前階段，到 2027-01-10）

[里程碑](https://github.com/kumicare/kumi-edge/milestone/2)。目標是量出兩個數字：影像辨識的準確度，以及開門到辨識完成的秒數。**這一期只做實驗，辨識結果只作紀錄，不新增、不更改、也不阻擋任何通知。** Phase 0 的門磁路徑維持原樣。

另一片 ESP32-S3 攝影機板自己接收門磁的 BLE 廣播，開門時拍照，依[照片上傳契約](../contracts/photo-upload/README.md)用 HTTPS 傳到伺服器。照片接收和辨識屬於 kumi-center。

| 順序 | Issue | 完成條件 |
| --- | --- | --- |
| 工具 | #59 | 認領工具、佇列和看板使用 Phase 1A 的 milestone |
| 邊界和契約 | #60 | 文件寫明界線，契約有合成範例和測試 |
| 攝影機韌體 | #61、#62 | 開門觸發拍照、加密上傳，主機端測試和編譯通過 |
| 實機 | #64 | 需要攝影機板，由人燒錄和測試 |

達標門檻是門檻成員認對 95% 以上，且 6 秒內完成。秒數的量法見[契約](../contracts/photo-upload/README.md#measuring-the-seconds)。真實照片不進入這個 repo、issue、log 或 CI，做完決定後，照片和所有衍生資料都要刪除，範圍見[決策](DECISIONS.md#phase-1a-decisions)。

## Phase 0 · 雙板門磁到 LINE（2026-12-27 結束）

[里程碑](https://github.com/kumicare/kumi-edge/milestone/1)。目標是 ESP32、ESP32-S3 各自用 Wi-Fi 發送觀測，經 Hostinger 上的 MQTT TLS、kumi-center 和 LINE Messaging API，讓指定的收件人在與 Bot 的私人對話中收到開關通知，不依賴 Mac bridge。韌體是 [edge_receiver](../firmware/edge_receiver/README.md)。

負責人以實際運作和拔電測試的結果結束這一期：兩片板子接牆上電源運作，拔掉任一片，另一片仍會通知，插回後自動恢復。**尚未驗證：**有電但斷網時的補送，以及 `report.py both` 的正式驗收，它沒有 PASSED 紀錄。

| 順序 | Issue | 完成條件 |
| --- | --- | --- |
| 建立工作流程 | #1、#3 | PR #2 人工合併，雙板 CI、認領競爭測試通過 |
| 可平行的雲端工作 | #4 解碼、#5 網路與時鐘、#6 待送佇列、#7 觀測契約、#8 設定及健康 | 各模組限自己的目錄，合成資料測試通過 |
| 發布與後端 | #9 MQTT、#10 外部整合 | #9 等 #5–8。#10 等 #7，由維護者協調其他 repo 和 VPS |
| 組裝 | #11 | #4–9 完成，兩款正式韌體皆可編譯 |
| 本機驗收 | #12、#13 | #10 和 #11 完成後，先[逐板測試](phase0/single-board.md)，再[雙板實測至手機](phase0/acceptance.md) |

#10、#12、#13 由人負責。板子只發送 observation-v1，不使用舊的 v1 topic。整體通過條件見 [TESTING](TESTING.md)。百次循環和七天穩定性留至後續可靠度驗收，攝影機不在本階段。
