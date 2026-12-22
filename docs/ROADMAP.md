# Phase 0 · 雙板門磁到 LINE

[里程碑](https://github.com/kumicare/kumi-edge/milestone/1)管理工作狀態。此文件只描述順序與驗收界線。

目標是在同一房間的 ESP32、ESP32-S3 各自用 Wi-Fi 發送觀測，經 Hostinger 上的 MQTT TLS、kumi-center 和 LINE Messaging API，讓指定家屬在與 Bot 的私人對話中收到開關通知。驗收期間不依賴 Mac bridge。正式韌體是 [edge_receiver](../firmware/edge_receiver/README.md)，已通過本機模擬與兩款板子的編譯，**尚未在實體板子上測試**。舊 Mac bridge 的全鏈路紀錄不能替代它的驗收。

| 順序 | Issue | 完成條件 |
| --- | --- | --- |
| 建立工作流程 | #1、#3 | PR #2 人工合併，雙板 CI、認領競爭測試通過 |
| 可平行的雲端工作 | #4 解碼、#5 網路與時鐘、#6 待送佇列、#7 觀測契約、#8 設定及健康 | 各模組限自己的目錄，合成資料測試通過 |
| 發布與後端 | #9 MQTT、#10 外部整合 | #9 等 #5–8。#10 等 #7，由維護者協調其他 repo 和 VPS |
| 組裝 | #11 | #4–9 完成，兩款正式韌體皆可編譯 |
| 本機驗收 | #12、#13 | #10 和 #11 完成後，先[逐板測試](phase0/single-board.md)，再[雙板實測至手機](phase0/acceptance.md) |

#10、#12、#13 由人負責，不會自動開放給雲端 Agent。板子只發送 observation-v1，不使用舊的 v1 topic。整體通過條件見 [TESTING](TESTING.md)。百次循環和七天穩定性留至後續可靠度驗收，攝影機不在本階段。
