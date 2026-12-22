# Wi-Fi and SNTP adapters

`connectivity::WifiAdapter` over `esp_wifi` (station only) and
`connectivity::ClockAdapter` over `esp_timer` and lwIP SNTP. Retries, backoff and
readiness stay in `connectivity::Connectivity`.

## Use

```cpp
static kumi::network::EspNetwork network{"ntp.example"};
static kumi::connectivity::Connectivity connectivity{network.wifi(), network.clock(), credentials};

network.begin();     // once at startup, before the first tick()
connectivity.tick(); // regularly, from the one owner task
```

Allocate everything statically and never destroy it. The strings in `credentials`
and the SNTP server name are borrowed and must stay valid and unchanged.
`begin()` starts the TCP/IP stack and the default event loop. An event loop that the
application already created is fine. The adapters must be the only users of
`esp_wifi`, the default station interface and SNTP.

## Tasks

| Task | Work |
| --- | --- |
| Owner | Stores the wanted attempt under a spinlock and wakes the worker. Reads snapshots. Never waits. |
| `kumi_net` worker (4 KiB stack, priority 4) | All driver, interface and SNTP start and stop calls. Every wait of our own is bounded. |
| Event loop (`sys_evt`) | Updates the link snapshot under the spinlock. Makes no driver call. |
| TCP/IP task | The SNTP callback: records the completion time under the spinlock. |

There is no queue between them. The worker reads one slot with the newest wanted
attempt; attempts that were replaced before it looked are skipped.

## Events of an older attempt

Wi-Fi, IP and SNTP notifications do not say which attempt caused them. An event
counts only while two numbers match: `wanted_`, set by the owner, and `live_`, set by
the worker.

1. A cancel or a new attempt changes `wanted_`. Events are ignored from that moment.
2. The worker stops the radio, waits for `STA_STOP`, then posts its own marker event
   and waits for it to come out. The loop is one FIFO, so everything posted earlier
   has come out too, and the default handler has stopped DHCP.
3. Only then does it set `live_` and connect. If the stop fails or the marker does not
   come out, the attempt reports `offline` and the radio stays off. The next attempt
   tries again.
4. DHCP can post one last `GOT_IP` while it is being stopped. That event is ahead of the next
   `STA_CONNECTED`, and an address counts only after `STA_CONNECTED`.

SNTP works the same way: the worker sets `live_` only after lwIP reports the old client as
disabled. The callback and the stop run in the same task, so no callback is left.

`offline` and `bad_credentials` are final for an attempt. A reconnect or a new address
cannot hide a disconnect; only a new attempt can go online. Because events can be
lost, the worker also checks association and address every 5 s while online.

## Rules

- Online means associated and holding an IPv4 address. It does not mean internet access.
- `bad_credentials` means a rejected login, a handshake timeout before the first
  address, or credentials that do not fit. A weak signal can cause the same timeout.
- With a password, only WPA2 or WPA3 networks are accepted. An open or WPA1 network
  with the same name is not.
- The driver logs the SSID under the tag `wifi`, so that tag is set to
  `ESP_LOG_NONE` before each attempt. If that does not work, there is no attempt. Do not
  raise this tag later; `esp_log_level_set("*", ...)` also resets it.
- Credentials stay in RAM: `nvs_enable = 0` and `WIFI_STORAGE_RAM`. This does not erase
  credentials that other firmware stored earlier.
- `unix_seconds` is the current system clock. `completed_at_ms` is fixed at the first reply of an
  attempt; later lwIP polls set the system clock but do not count as a new sync.
- SNTP is not authenticated. A synchronized clock is not proof of the correct time.

Unsafe options stop the build: `CONFIG_LOG_TAG_LEVEL_IMPL_NONE`,
`CONFIG_ESP_WIFI_DEBUG_PRINT`, `CONFIG_ESP_WIFI_ENABLE_ROAMING_APP`, or no IPv4.
`CONFIG_LWIP_SNTP_MAXIMUM_STARTUP_DELAY` (5 s by default) must stay well below
`Config::sync_timeout_ms` (10 s). lwIP repeats a lost request only after 15 s, so in practice the
state machine's next attempt does that.

## ESP-IDF 6.1.1

Paths are relative to `components/`. Recheck these before changing the version.

- Handlers run in the task `sys_evt`, in FIFO order: `esp_event/default_event_loop.c:98`,
  `esp_event/esp_event.c:693`.
- The default `STA_STOP` handler stops DHCP in the TCP/IP task before it returns:
  `esp_wifi/src/wifi_default.c:85`, `esp_netif/lwip/esp_netif_lwip.c:1329`.
- DHCP posts `GOT_IP` without waiting, so a full loop drops it: `esp_netif_lwip.c:1532`.
- `LOST_IP` comes from a timer, 120 s after the address is lost by default, and that timer survives
  a reconnect: `esp_netif_lwip.c:1562`, `:1601`.
- The SNTP callback runs in the TCP/IP task after the clock is set: `lwip/apps/sntp/sntp.c:40`,
  `lwip/lwip/src/apps/sntp/sntp.c:457`.
- `esp_sntp_stop()` only queues the stop: `lwip/apps/sntp/sntp.c:187`. `esp_netif_sntp_deinit()` waits
  for it, but clears a pointer that a running callback reads: `esp_netif/lwip/esp_netif_sntp.c:35`, `:144`.
- The storage default is flash: `esp_wifi/include/esp_wifi.h:1135`, `:374`.
- `esp_log_level_set("*", ...)` clears all tag levels: `log/src/log_level/tag_log_level/tag_log_level.c:40`.

The Wi-Fi driver itself is a binary library. The source does not show that
`esp_wifi_stop()` posts its last event before it returns, which is why the
worker waits for `STA_STOP` and also works without it.

## Tests

`python -m unittest discover -s tests` runs the host tests against a scripted ESP-IDF.
`tests/network/idf_app` is the compile check for both boards. Nothing here has run on
a board or against a real access point or time server.
