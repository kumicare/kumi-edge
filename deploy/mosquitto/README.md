# Mosquitto 運維

位置：`kumi.kumiland.cloud:8883`，資料在 VPS `/opt/kumi-care/mosquitto`。2026-10-01 的驗證結果見
[ACCEPTANCE.md](../../docs/ACCEPTANCE.md)。以下每塊板子一個帳號的設定**尚未部署**。

## 維護檔案

| 檔案                | 用途                                                  |
| ------------------- | ----------------------------------------------------- |
| compose.yaml        | digest-pinned image、重啟策略、資源限制與持久化掛載   |
| mosquitto.conf      | 兩個 TLS listener、認證、事件大小與佇列限制           |
| acl                 | 每塊板子只寫自己的 topic，後端只讀                    |
| gateway_account.py  | 新增、輪替、撤銷、檢查板子帳號                        |
| install.sh          | 全新 VPS 初次安裝；遇既有資料拒絕覆蓋；不啟動 broker  |
| prepare-observer.sh | 舊 v1 驗收用的唯讀帳號；v1 停用後不需要               |

## 帳號與權限

| 帳號                     | 權限                                                                             |
| ------------------------ | -------------------------------------------------------------------------------- |
| `gateway-a`、`gateway-b` | 只寫 `care/observation/v1/home/main/gateway/{自己的 ID}/device/front-door`       |
| `care-backend`           | 只讀 `care/observation/v1/home/main/gateway/+/device/+`；回退期間另可讀 v1 topic |

- 舊的 `door-sensor`（Mac bridge）沒有任何規則，沒有帳號能寫 v1 topic。
- **訂閱成功不代表有讀取權限。** Mosquitto 2.1.4 對 ACL 不允許的訂閱仍回覆 granted，之後不送任何訊息，所以
  kumi-center 可能顯示 UP 卻收不到資料。只能用下方的 `check` 或實際收到的訊息確認。
- 禁止匿名，沒有明文 listener。Host networking 讓 UFW INPUT 規則生效；Hostinger 外層防火牆需另外確認。
- 後端密碼在 root-only `admin/backend.env`，板子密碼在 root-only `admin/{gatewayId}.env`。CA 私鑰只留在 VPS
  `ca/ca.key`。`/home/che/.config/kumi-care/ca.crt` 是公開憑證，板子必須信任它。

### 兩個 listener

| Listener         | 使用者                          | Client ID                         |
| ---------------- | ------------------------------- | --------------------------------- |
| `0.0.0.0:8883`   | 板子；回退時的舊版 kumi-center  | broker 一律換成 username          |
| `127.0.0.1:8884` | 同一台 VPS 上的新版 kumi-center | 保留 kumi-center 自己的 client ID |

- 在 8883，帳號只能使用自己的 session。拿到一塊板子的密碼，也踢不掉另一塊板子或 kumi-center，
  也動不到 kumi-center 佇列中的訊息。
- 板子的 `mqtt_client_id` 不影響 broker，仍請設成 gatewayId，和 log 顯示的名稱一致。
- 兩個裝置共用同一個帳號會互相踢掉對方，所以每塊板子要有自己的帳號。
- 兩個 listener 用同一張憑證，所以 kumi-center 必須用 `kumi.kumiland.cloud` 連 8884，並把這個名稱指到本機。
  kumi-center 的 compose.yaml 需要：

  ```yaml
  extra_hosts:
    - "kumi.kumiland.cloud:127.0.0.1"
  ```

- Listener 設定不會隨 SIGHUP 重新載入，修改後要重啟 broker。

## 板子帳號操作

在 VPS 執行。密碼隨機產生，不會出現在參數、輸出或 log。

```sh
cd /home/che/kumi-care-deploy
sudo python3 gateway_account.py add gateway-a      # 建立；可重複執行，不改既有密碼
sudo python3 gateway_account.py rotate gateway-a   # 換密碼；舊密碼立即失效
sudo python3 gateway_account.py revoke gateway-a   # 刪除帳號、ACL 規則與密碼檔
```

- 只接受 `gateway-` 開頭的 ID，不會改到其他帳號。狀態不明確時拒絕執行，不改檔案。
- Broker 執行中會重新載入（SIGHUP），只中斷密碼已失效的連線；未執行則不會啟動它。
- 輪替後，板子要寫入新密碼才能再連線。離線期間 outbox 最多保留 16 筆，請先準備好板子再輪替。
- 中途失敗時，重跑同一個指令。若顯示 `broker was not reloaded`，用 `add`（或 `revoke`）重跑，否則舊密碼仍有效。

### 檢查權限

```sh
sudo python3 gateway_account.py check gateway-a gateway-b
```

必須全部 PASS（每塊板子 7 項）。它確認：

- 板子能寫自己的 topic，後端收得到；寫別塊板子、其他裝置和舊 v1 topic 都被拒絕。
- 板子訂閱 `#` 與 `$SYS/#` 後什麼都沒收到，而同一批訊息後端有收到。
- 板子冒用後端的 client ID 時，後端的 session 不受影響。
- ACL 檔中該板子只有預期的那一條規則。沒有流量的 topic 只能靠這一項發現。

它用真實帳號送出 `acl-check-…` 測試訊息，所以**只能在 kumi-center 停止時執行**；新版 kumi-center
連過線之後，測試訊息會留在它的佇列並被隔離。執行期間，已連線的板子會短暫斷線後重連。

### 把密碼放進板子

在 Mac 的 kumi-edge 目錄執行。指令只含檔案路徑，密碼不會進入 shell history。

```sh
ssh -t kumi 'sudo install -o che -g che -m 600 /opt/kumi-care/mosquitto/admin/gateway-a.env /home/che/.config/kumi-care/'
(umask 077; scp kumi:.config/kumi-care/gateway-a.env .local/)
ssh kumi 'rm .config/kumi-care/gateway-a.env'
```

讓設定工具直接讀 `.local/gateway-a.env`。如果工具要求貼上密碼，用剪貼簿，不要打在指令裡：

```sh
sed -n 's/^MQTT_PASSWORD=//p' .local/gateway-a.env | tr -d '\n' | pbcopy
pbcopy < /dev/null   # 貼上後清除；剪貼簿歷史工具要另外清
```

不要用 `export MQTT_PASSWORD=…`、`echo` 或把密碼當參數。板子連線成功後刪除 `.local/gateway-a.env`。

## 既有 VPS 換成新帳號

順序很重要：舊 kumi-center 執行時啟動 broker，佇列中的舊事件可能送到 LINE。先完成資料庫備份與 migration。

1. 停止舊 kumi-center，確認兩個 container 都沒有執行：

   ```sh
   sudo docker stop kumi-center
   sudo docker ps -a --format '{{.Names}}  {{.Status}}'
   ```

2. 把本目錄的 `acl`、`mosquitto.conf` 與 `gateway_account.py` 放到 `/home/che/kumi-care-deploy/`。執行 `sudo -s`
   進入 root shell（第 2 到 4 步都在裡面），備份後換上新設定，並移除停用的帳號：

   ```sh
   cd /opt/kumi-care/mosquitto
   cp -a config config.before-gateways
   cp -p admin/backend.env admin/backend.env.before-gateways
   install -o 1883 -g 1883 -m 640 /home/che/kumi-care-deploy/acl config/acl
   install -o 1883 -g 1883 -m 640 /home/che/kumi-care-deploy/mosquitto.conf config/mosquitto.conf
   sed -i -e '/^door-sensor:/d' -e '/^care-observer:/d' config/passwords
   sed -i 's/^MQTT_PORT=.*/MQTT_PORT=8884/' admin/backend.env   # 新版 kumi-center 從這裡取得 port
   python3 /home/che/kumi-care-deploy/gateway_account.py add gateway-a
   python3 /home/che/kumi-care-deploy/gateway_account.py add gateway-b
   ls -ln config   # acl、mosquitto.conf、passwords 必須是 1883 1883、-rw-r-----
   ```

3. 移開舊佇列。舊事件存在 client ID `kumi-center-main-v1` 之下，回退版在 8883 讀不到它；移開是第二層保護，
   避免之後連 broker 設定也回退時，舊事件送到 LINE：

   ```sh
   mv data data.before-gateways
   install -d -o 1883 -g 1883 -m 750 data
   ```

4. 啟動 broker 並檢查。`check` 沒有全部 PASS 就停在這裡，執行 `docker compose stop`：

   ```sh
   docker compose up -d
   docker logs --since 1m kumi-care-mosquitto
   ss -lnt | grep ':888[34]'   # 必須是 0.0.0.0:8883 與 127.0.0.1:8884
   docker exec kumi-care-mosquitto mosquitto -h | head -1   # 測試過的版本是 2.1.4
   python3 /home/che/kumi-care-deploy/gateway_account.py check gateway-a gateway-b
   ```

5. 部署新版 kumi-center：client ID `kumi-center-main-v2`、port 8884、上述 `extra_hosts`。確認它連到正確的
   listener；沒有結果就停止部署，因為連到 8883 會和回退版共用 session：

   ```sh
   docker logs --since 5m kumi-care-mosquitto | grep 'as kumi-center-main-v2'
   ```

   接著用 synthetic 資料確認兩塊板子的紀錄都存入且沒有 LINE 通知，再接上板子。

全新 VPS：把整個目錄放到 `/home/che/kumi-care-deploy/`，執行 `sudo bash install.sh`，再從第 4 步開始。

## 回退

- **只回退 kumi-center**：先停新版，再用原本的設定（port 8883、舊 client ID）啟動舊版。Broker 不用改，`acl` 保留了
  v1 讀取規則。舊版在 8883 使用名為 `care-backend` 的 session，不會動到新版的佇列；新版回來後會收到期間的紀錄
  （上限 1000 筆）。這段期間沒有門的通知。
- **回退 broker 設定**：先停 kumi-center 與 broker，再以 root 執行下列指令。這會恢復 `door-sensor`，並移除板子帳號。

  ```sh
  cd /opt/kumi-care/mosquitto
  docker compose stop
  mv config config.gateways && cp -a config.before-gateways config
  cp -p admin/backend.env.before-gateways admin/backend.env
  docker compose up -d
  ```

- **回退期結束後**：刪除 `acl` 中這一行（repo 與 VPS 都要），再執行 `gateway_account.py add gateway-a` 重新載入。
  確認後刪除 `config.before-gateways`、`data.before-gateways` 與 `admin/backend.env.before-gateways`。

  ```text
  topic read care/v1/home/main/device/+/event
  ```

- **停止服務（保留資料）**：`sudo docker compose --project-directory /opt/kumi-care/mosquitto down`。
  只有此部署新增過規則時，才執行 `sudo ufw delete allow 8883/tcp`。

## 更新 server 憑證

到期：**2027-10-01 02:33:23 UTC**。CA 有效期 10 年，leaf 365 天，沒有自動續期。用原 CA 重簽同一把 key，板子不用改。以 root 執行：

```sh
bash <<'EOF'
set -eu
umask 077
cd /opt/kumi-care/mosquitto
openssl x509 -req -in ca/server.csr -CA ca/ca.crt -CAkey ca/ca.key -CAcreateserial \
  -days 365 -sha256 -extfile ca/server.ext -out certs/server.crt.next
openssl verify -CAfile ca/ca.crt -verify_hostname kumi.kumiland.cloud certs/server.crt.next
chown 1883:1883 certs/server.crt.next
chmod 640 certs/server.crt.next
cp -p certs/server.crt certs/server.crt.previous
mv certs/server.crt.next certs/server.crt
docker kill --signal HUP kumi-care-mosquitto
EOF
```

SIGHUP 會載入新憑證，不中斷現有連線。確認新的到期日，然後更新本節日期：

```sh
openssl s_client -connect kumi.kumiland.cloud:8883 -servername kumi.kumiland.cloud </dev/null 2>/dev/null |
  openssl x509 -noout -enddate
```

若新憑證有問題，把 `server.crt.previous` 移回 `server.crt`，再送一次 SIGHUP。

## 測試

`python -m unittest discover -s tests` 會測 ACL 檔與帳號腳本，不需要 Docker。真實 broker 測試要指定本機已有的 image：

```sh
docker pull eclipse-mosquitto:2
KUMI_MOSQUITTO_IMAGE=eclipse-mosquitto:2 python -m unittest discover -s tests -p test_broker.py
```

未指定時會顯示為 skipped。測試只在 127.0.0.1 啟動臨時 container，結束後移除。

官方參考：[設定文件](https://mosquitto.org/man/mosquitto-conf-5.html)、
[認證方式](https://mosquitto.org/documentation/authentication-methods/)。
