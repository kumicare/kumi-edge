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
| build_release.sh    | 在 Mac 打包要放到 VPS 的檔案，並印出 SHA-256          |
| fetch_account.sh    | 在 Mac 取得一塊板子的帳號，存到 `.local/`             |
| install.sh          | 全新 VPS 初次安裝；遇既有資料拒絕覆蓋；不啟動 broker  |

其他程式和 `che` 使用同一個帳號，所以 **root 不執行、也不讀取 `/home/che` 內未經核對的檔案**。唯一的例外是
[下方第 1 步](#既有-vps-換成新帳號)的打包檔：root 先複製，再用 Mac 顯示的 SHA-256 核對自己的副本。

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

  這只在 `network_mode: host` 時有效，因為 127.0.0.1 必須是 VPS 本身。kumi-center 的 `deploy/compose.yaml`
  目前就是 host networking；若改成 bridge network，就連不到 8884。

- **Listener 設定不會隨 SIGHUP 重新載入**，單獨執行 `docker compose up -d` 也不會重建沒有變更的 container。
  修改 `mosquitto.conf` 後，以 root 重建並確認 listener：

  ```sh
  cd /opt/kumi-care/mosquitto
  docker compose stop
  docker compose up -d --force-recreate
  ss -lnt | grep ':888[34]'
  ```

## 板子帳號操作

在 VPS 的 root shell（`ssh -t kumi`，再 `sudo -i`）執行。密碼隨機產生，不會出現在參數、輸出或 log。

```sh
cd /opt/kumi-care/mosquitto
python3 -I gateway_account.py add gateway-a      # 建立；可重複執行，不改既有密碼
python3 -I gateway_account.py rotate gateway-a   # 換密碼；舊密碼立即失效
python3 -I gateway_account.py revoke gateway-a   # 刪除帳號、ACL 規則與密碼檔
```

- 這份腳本由換帳號的第 2 步或 install.sh 放在這裡。非 root 可以修改它或 broker 目錄時，它會拒絕執行。
- `-I` 讓 Python 不從目前目錄載入模組，不要省略。
- 要更新腳本，重做換帳號的第 1 步，再執行
  `install -m 644 "/opt/kumi-care/packages/$hash/gateway_account.py" /opt/kumi-care/mosquitto/`。

- 只接受 `gateway-` 開頭的 ID，不會改到其他帳號。狀態不明確時拒絕執行，不改檔案。
- Broker 執行中會重新載入（SIGHUP），只中斷密碼已失效的連線；未執行則不會啟動它。
- 輪替後，板子要寫入新密碼才能再連線。離線期間 outbox 最多保留 16 筆，請先準備好板子再輪替。
- 中途失敗時，重跑同一個指令。若顯示 `broker was not reloaded`，用 `add`（或 `revoke`）重跑，否則舊密碼仍有效。

### 檢查權限

```sh
python3 -I /opt/kumi-care/mosquitto/gateway_account.py check gateway-a gateway-b
```

必須全部 PASS（每塊板子 7 項）。它確認：

- 板子能寫自己的 topic，後端收得到；寫別塊板子、其他裝置和舊 v1 topic 都被拒絕。
- 板子訂閱 `#` 與 `$SYS/#` 後什麼都沒收到，而同一批訊息後端有收到。
- 板子冒用後端的 client ID 時，後端的 session 不受影響。
- ACL 檔中該板子只有預期的那一條規則。沒有流量的 topic 只能靠這一項發現。

它用真實帳號送出 `acl-check-…` 測試訊息，所以**只能在 kumi-center 停止時執行**；新版 kumi-center
連過線之後，測試訊息會留在它的佇列並被隔離。執行期間，已連線的板子會短暫斷線後重連。

### 把密碼放進板子

在 Mac 的 kumi-edge 目錄執行。指令只含檔案路徑，密碼不會進入 shell history，也不會在 VPS 的 `/home/che`
留下副本：

```sh
bash deploy/mosquitto/fetch_account.sh gateway-a
```

畫面不會顯示 sudo 的提示，直接輸入 `che` 的密碼再按 Enter。內容完整才會寫入 `.local/gateway-a.env`（權限 600）；
失敗時會說明原因，原有的檔案不變。

讓設定工具直接讀 `.local/gateway-a.env`。如果工具要求貼上密碼，用剪貼簿，不要打在指令裡：

```sh
sed -n 's/^MQTT_PASSWORD=//p' .local/gateway-a.env | tr -d '\n' | pbcopy
pbcopy < /dev/null   # 貼上後清除；剪貼簿歷史工具要另外清
```

不要用 `export MQTT_PASSWORD=…`、`echo` 或把密碼當參數。板子連線成功後刪除 `.local/gateway-a.env`。

## 既有 VPS 換成新帳號

順序很重要：舊 kumi-center 執行時啟動 broker，佇列中的舊事件可能送到 LINE；broker 執行時改設定或移動資料，
新 listener 不會開啟，舊資料也仍在使用。先完成資料庫備份與 migration。下列指令在任何檢查失敗時都會停止。

1. 把檔案放到只有 root 能寫的目錄。在 Mac 的 kumi-edge 目錄打包，並記下印出的 SHA-256：

   ```sh
   bash deploy/mosquitto/build_release.sh
   scp .local/kumi-broker.tar kumi:
   ```

   進入 VPS 的 root shell（`ssh -t kumi`，再 `sudo -i`），第 1 到 3 步都用同一個。貼上 **Mac 畫面上**的
   SHA-256，不要用 VPS 上算出來的值：

   ```sh
   hash=貼上Mac顯示的SHA-256
   ```

   複製、核對後解開。核對的是 root 的副本，原檔之後再被改也沒有影響。沒有顯示 `OK` 就停止：

<!-- test: unpack -->
```sh
bash -s "$hash" <<'EOF'
set -eu
umask 022
mkdir -p /opt/kumi-care
cd /opt/kumi-care
install -d -m 700 packages
next=$(mktemp -d packages/next.XXXXXX)
trap 'rm -r "${next:?}"' EXIT
cp /home/che/kumi-broker.tar "$next/release.tar"
echo "$1  $next/release.tar" | sha256sum -c --strict -
mkdir "$next/files"
tar -xf "$next/release.tar" -C "$next/files" --no-same-owner --no-same-permissions
test -d "packages/$1" || mv "$next/files" "packages/$1"
EOF
```

2. 先確認所有輸入都只有 root 能改，再停止 kumi-center 與 broker（已停止也可以），備份，換上新設定，移除停用的帳號，
   並移開舊佇列。舊事件存在 client ID `kumi-center-main-v1` 之下，回退版在 8883 讀不到它；移開是第二層保護，
   避免之後連 broker 設定也回退時，舊事件送到 LINE：

<!-- test: migrate -->
```sh
bash -s "$hash" <<'EOF'
set -eu
files=/opt/kumi-care/packages/$1
cd /opt/kumi-care/mosquitto
# 連結的權限一律是 777，所以也會被拒絕。config、certs、data 屬於 broker 的使用者 1883
unsafe=$(find / /opt /opt/kumi-care /opt/kumi-care/packages . -maxdepth 0 \( ! -user root -o -perm /022 \) &&
  find "$files" compose.yaml .env ca admin admin/backend.env \( ! -user root -o -perm /022 \) &&
  find config config/acl config/mosquitto.conf config/passwords certs \
    \( ! -user root ! -user 1883 -o -perm /022 \) &&
  find data -maxdepth 0 \( ! -user root ! -user 1883 -o -perm /022 \)) ||
  { echo '停止：缺少上列檔案或目錄，沒有改任何檔案。' >&2; exit 1; }
if test -n "$unsafe"; then
  printf '停止：非 root 可以修改下列項目，沒有改任何檔案。\n%s\n' "$unsafe" >&2; exit 1
fi
for file in acl mosquitto.conf gateway_account.py; do
  test -s "$files/$file" || { echo "停止：缺少 $files/$file，沒有改任何檔案。" >&2; exit 1; }
done
if test -e config.before-gateways || test -e data.before-gateways; then
  echo '停止：已有備份，先確認上次做到哪一步。沒有改任何檔案。' >&2; exit 1
fi
if test "$(grep -c '^MQTT_PORT=' admin/backend.env)" != 1; then
  echo '停止：admin/backend.env 必須剛好有一行 MQTT_PORT。沒有改任何檔案。' >&2; exit 1
fi
# 從這裡開始，失敗時服務已經停止
changed='沒有改任何檔案'
trap '[ "$?" = 0 ] || echo "停止：已對 kumi-center 與 broker 執行停止指令，$changed。先確認狀態。" >&2' EXIT
docker stop kumi-center || true
docker compose stop
running=$(docker ps --format '{{.Names}}')
if printf '%s\n' "$running" | grep -qxE 'kumi-center|kumi-care-mosquitto'; then
  echo 'kumi-center 或 broker 仍在執行。' >&2; exit 1
fi
changed='檔案可能只更新了一部分，備份是 *.before-gateways'
cp -a config config.before-gateways
cp -p admin/backend.env admin/backend.env.before-gateways
mv data data.before-gateways
install -d -o 1883 -g 1883 -m 750 data
install -m 644 "$files/gateway_account.py" gateway_account.py
install -o 1883 -g 1883 -m 640 "$files/acl" config/acl
install -o 1883 -g 1883 -m 640 "$files/mosquitto.conf" config/mosquitto.conf
sed -i -e '/^door-sensor:/d' -e '/^care-observer:/d' config/passwords
# 新版 kumi-center 從這裡取得 port
sed -i 's/^MQTT_PORT=.*/MQTT_PORT=8884/' admin/backend.env
grep -qx 'MQTT_PORT=8884' admin/backend.env
python3 -I /opt/kumi-care/mosquitto/gateway_account.py add gateway-a
python3 -I /opt/kumi-care/mosquitto/gateway_account.py add gateway-b
ls -ln config   # acl、mosquitto.conf、passwords 必須是 1883 1883、-rw-r-----
EOF
```

3. 啟動 broker，先確認兩個 listener，再檢查權限。失敗時這段指令會停止 broker，不要繼續。測試過的版本是 2.1.4：

<!-- test: start -->
```sh
bash <<'EOF'
set -eu
cd /opt/kumi-care/mosquitto
# 任何一步失敗都會停止 broker
step='啟動 broker'
trap '[ "$?" = 0 ] || { echo "停止：$step 失敗" >&2; docker compose stop; }' EXIT
docker compose up -d --force-recreate
sleep 3
step='讀取 listener'
listeners=$(ss -lnt)
step='開啟 8883'
printf '%s\n' "$listeners" | grep -q '0\.0\.0\.0:8883 '
step='開啟 8884'
printf '%s\n' "$listeners" | grep -q '127\.0\.0\.1:8884 '
step='權限檢查'
python3 -I /opt/kumi-care/mosquitto/gateway_account.py check gateway-a gateway-b
docker exec kumi-care-mosquitto mosquitto -h | head -1
EOF
```

4. 部署新版 kumi-center：client ID `kumi-center-main-v2`、port 8884、上述 `extra_hosts`。確認它連到正確的
   listener；沒有結果就停止部署，因為連到 8883 會和回退版共用 session：

   ```sh
   docker logs --since 5m kumi-care-mosquitto | grep 'as kumi-center-main-v2'
   ```

   接著用 synthetic 資料確認兩塊板子的紀錄都存入且沒有 LINE 通知，再接上板子。

   完成後刪除 VPS 上的舊檔案 `/home/che/kumi-care-deploy`（若存在）與 `/home/che/kumi-broker.tar`。

全新 VPS：做完第 1 步後，在同一個 root shell 執行下列指令，再從第 3 步開始：

```sh
bash "/opt/kumi-care/packages/$hash/install.sh"
```

## 回退

- **只回退 kumi-center**：先停新版，再用原本的設定（port 8883、舊 client ID）啟動舊版。Broker 不用改，`acl` 保留了
  v1 讀取規則。舊版在 8883 使用名為 `care-backend` 的 session，不會動到新版的佇列；新版回來後會收到期間的紀錄
  （上限 1000 筆）。這段期間沒有門的通知。
- **回退 broker 設定**：在 root shell 執行下列指令。這會停止兩個服務，恢復 `door-sensor`，並停用板子帳號。
  新的 `data` 會保留使用；不要放回 `data.before-gateways`，裡面有舊事件。之後才啟動舊版 kumi-center。

<!-- test: rollback -->
```sh
bash <<'EOF'
set -eu
cd /opt/kumi-care/mosquitto
if test -e config.gateways || ! test -e config.before-gateways; then
  echo '停止：沒有備份，或已經回退過。沒有改任何檔案。' >&2; exit 1
fi
# 從這裡開始，失敗時服務已經停止
changed='沒有改任何檔案'
trap '[ "$?" = 0 ] || echo "停止：已對 kumi-center 與 broker 執行停止指令，$changed。先確認狀態。" >&2' EXIT
docker stop kumi-center || true
docker compose stop
running=$(docker ps --format '{{.Names}}')
if printf '%s\n' "$running" | grep -qxE 'kumi-center|kumi-care-mosquitto'; then
  echo 'kumi-center 或 broker 仍在執行。' >&2; exit 1
fi
changed='檔案可能只回退了一部分'
cp -a config.before-gateways config.restored
mv config config.gateways
mv config.restored config
cp -p admin/backend.env.before-gateways admin/backend.env
docker compose up -d --force-recreate
EOF
```

- **回退期結束後**：刪除 `acl` 中這一行（repo 與 VPS 都要），再執行 `python3 -I /opt/kumi-care/mosquitto/gateway_account.py add gateway-a` 重新載入
  （ACL 可以用 SIGHUP 載入，不需要停止 broker）。
  確認後刪除 `config.before-gateways`、`data.before-gateways` 與 `admin/backend.env.before-gateways`。

  ```text
  topic read care/v1/home/main/device/+/event
  ```

- **停止服務（保留資料）**：`sudo docker compose --project-directory /opt/kumi-care/mosquitto down`。
  只有此部署新增過規則時，才執行 `sudo ufw delete allow 8883/tcp`。

## 更新 server 憑證

到期：**2027-10-01 02:33:23 UTC**。CA 有效期 10 年，leaf 365 天，沒有自動續期。用原 CA 重簽同一把 key，板子不用改。以 root 執行。
新憑證先寫在只有 root 能改的 `ca/`，因為 `certs/` 屬於 broker 的使用者：

<!-- test: renew -->
```sh
bash <<'EOF'
set -eu
umask 077
cd /opt/kumi-care/mosquitto
openssl x509 -req -in ca/server.csr -CA ca/ca.crt -CAkey ca/ca.key -CAcreateserial \
  -days 365 -sha256 -extfile ca/server.ext -out ca/server.crt.next
openssl verify -CAfile ca/ca.crt -verify_hostname kumi.kumiland.cloud ca/server.crt.next
if test -L certs/server.crt; then
  echo '停止：certs/server.crt 是連結，沒有更新憑證。' >&2; exit 1
fi
cp -p certs/server.crt ca/server.crt.previous
install -T -o 1883 -g 1883 -m 640 ca/server.crt.next certs/server.crt
rm ca/server.crt.next
running=$(docker ps --format '{{.Names}}')
if printf '%s\n' "$running" | grep -qx kumi-care-mosquitto; then
  docker kill --signal HUP kumi-care-mosquitto
else
  echo 'Broker 未執行，下次啟動時使用新憑證。'
fi
EOF
```

SIGHUP 會為兩個 listener 載入新憑證，不中斷現有連線。確認新的到期日，然後更新本節日期：

```sh
openssl s_client -connect kumi.kumiland.cloud:8883 -servername kumi.kumiland.cloud </dev/null 2>/dev/null |
  openssl x509 -noout -enddate
```

若新憑證有問題，在 broker 目錄放回舊憑證，再送一次 SIGHUP：

```sh
install -T -o 1883 -g 1883 -m 640 ca/server.crt.previous certs/server.crt
docker kill --signal HUP kumi-care-mosquitto
```

## 測試

`python -m unittest discover -s tests` 會測 ACL 檔與帳號腳本，不需要 Docker。真實 broker 測試要指定本機已有的 image：

```sh
docker pull eclipse-mosquitto:2
KUMI_MOSQUITTO_IMAGE=eclipse-mosquitto:2 python -m unittest tests.mosquitto.test_broker tests.mosquitto.test_migration
```

核對檔案與安裝的測試以 root 在沒有網路的臨時 container 執行，要指定本機已有的 Debian 或 Ubuntu image，
內含 bash、Python 3、OpenSSL：

```sh
KUMI_DEPLOY_TEST_IMAGE=... python -m unittest tests.mosquitto.test_release
```

未指定時會顯示為 skipped。標有 `<!-- test: … -->` 的指令區塊會由測試直接執行，修改後請重跑。測試只在 127.0.0.1 啟動臨時 container，結束後移除。

官方參考：[設定文件](https://mosquitto.org/man/mosquitto-conf-5.html)、
[認證方式](https://mosquitto.org/documentation/authentication-methods/)。
