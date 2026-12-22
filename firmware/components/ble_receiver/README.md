# BLE receiver

Passive NimBLE scan for MCCGQ02HL door advertisements on ESP32 and ESP32-S3. It copies
each matching advertisement into a bounded queue for the owner task. It never decodes,
logs, writes flash, sends a scan request or connects.

## Parts

- `BleReceiver` (`ble_receiver.hpp`): NimBLE start, scan, queue, clock snapshot, counters.
- `Sample` (`sample.hpp`): one reception. `reception()` is the input for `ObservationWriter`.

## Use

```cpp
static kumi::ble::BleReceiver receiver; // static, never destroyed

// Startup, in this order.
nvs_flash_init();         // the radio calibration uses it; never erase it on an error
receiver.begin();         // false: only a reboot can try again
writer.begin(config);     // its random numbers need the running radio
health.start_scanner();

// Every tick of the owner task.
receiver.set_clock(snapshot); // {} as soon as the clock is no longer trusted
kumi::ble::Sample sample;
for (int i = 0; i < 4 && receiver.receive(sample); ++i) {
    // Skip a repeat that is already stored, then write() and enqueue().
}
const kumi::ble::Status status = receiver.status();
if (status.scanning && status.host_beats != last_beats)
    health.note_scan_activity();
last_beats = status.host_beats;
health.set_drop_count(status.dropped);
```

`receive(sample, wait_ms)` can also be the owner's idle wait. The time is rounded down to
FreeRTOS ticks, so less than one tick does not wait.

## Health

| Situation | `host_beats` | `scanning` | `advertisements` |
| --- | --- | --- | --- |
| Healthy | grows | true | grows |
| Sensor or room is quiet | grows | true | may stand still |
| Host task hangs or ended | stands still | may still be true | stands still |
| Controller does not answer, or the scan cannot start | grows | false | stands still |

A NimBLE timer posts an event to the host's own queue every second, and only the host task
counts it. The owner must see `host_beats` change and `scanning` be true; one of them is
not enough. The same event restarts a scan that ended or could not start, so a gap is
normally at most about one second. After a host reset the scan restarts on the next sync.

A controller that stops delivering but still answers looks like a quiet room.
`advertisements` counts every device, so in a home with other BLE devices a long
standstill is a hint. This component does not act on it.

## Repeats

The sensor sends each frame several times, and every matching advertisement is delivered.
Do not filter repeats in the callback: only the owner knows whether an earlier copy was
authenticated and stored, and until then each repeat is another chance. The owner must
filter them, because each stored record uses one of 16 outbox slots.

## Limits

- Service data of 18 to 27 bytes: the decoder's minimum, and what a 31-byte legacy
  advertisement can hold. Other lengths from this sensor model count as `rejected`.
- The queue holds 32 samples in static RAM. When it is full the new sample is lost and counts as
  `dropped`. Repeats use queue space too, so do not block the owner for long.
- `dropped` is not the total loss. NimBLE has 8 buffers for advertisements and drops
  silently without a free one, and so can the controller. The radio also misses frames.
- `monotonic_ms` is the time in the callback. If the host task was held up, for example by
  a flash erase, it is later than the radio reception.
- `clock` is the mapping at that moment. A later `set_clock()` does not change it.
- Samples are only in RAM until the outbox stores them.

## sdkconfig

The app must set:

```
CONFIG_BT_ENABLED=y
CONFIG_BT_NIMBLE_ENABLED=y
CONFIG_BT_NIMBLE_ROLE_OBSERVER=y
CONFIG_BT_NIMBLE_ROLE_CENTRAL=n
CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=n
CONFIG_BT_NIMBLE_ROLE_BROADCASTER=n
CONFIG_BT_NIMBLE_SECURITY_ENABLE=n
```

With Wi-Fi in the same app, also:

```
# Both boards
CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y
CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y
CONFIG_BT_NIMBLE_PINNED_TO_CORE_1=y
# sdkconfig.defaults.esp32
CONFIG_BTDM_CTRL_PINNED_TO_CORE_1=y
CONFIG_BTDM_CTRL_FULL_SCAN_SUPPORTED=y
# sdkconfig.defaults.esp32s3
CONFIG_BT_CTRL_PINNED_TO_CORE_1=y
```

Espressif requires software coexistence and recommends separate cores for Wi-Fi and
Bluetooth ([coexistence guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-guides/coexist.html)).
By default all of them run on core 0. Which of the two gets core 1 is our choice. Full
scan (ESP32 only) lets BLE use the rest of a scan window that Wi-Fi interrupted. It and
software coexistence are defaults; state them so that nobody turns them off.

Other roles, `CONFIG_BT_NIMBLE_EXT_ADV`,
`CONFIG_BT_NIMBLE_HOST_QUEUE_CONG_CHECK` and `CONFIG_BT_NIMBLE_LOG_LEVEL_DEBUG` stop the
build. Leave `CONFIG_BT_HCI_LOG_DEBUG_EN` off, because it keeps raw advertisements in RAM.
Without NimBLE the component has no sources, and an app that uses it does not link.

Wi-Fi and BLE share one radio, so Wi-Fi cuts scan windows short. Gaps in reception are
normal and do not affect `host_beats`. The scan listens all the time (50 ms window in a
50 ms interval), like the probe. The guide gives no window, interval or Wi-Fi power save
value. Keep the power save default (`WIFI_PS_MIN_MODEM`) until it has been measured. If
Wi-Fi or TLS suffers, reduce the window in `start_scan()` and measure missed frames again.

## ESP-IDF 6.1.1

Paths are relative to `components/bt/host/nimble/nimble/`. Recheck these before changing
the version.

- The timer only puts its event into the queue, and `nimble_port_run()` runs it in the host task:
  `porting/npl/freertos/src/npl_os_freertos.c:962`, `porting/nimble/src/nimble_port.c:501`.
- A reset ends the scan, calls `reset_cb`, then syncs and calls `sync_cb`:
  `nimble/host/src/ble_hs.c:532`-`563`, `:521`. `reset_cb` is skipped for sync retries (`:557`).
- An HCI timeout schedules that reset: `nimble/host/src/ble_hs_hci.c:656`-`659`.
- `ble_gap_disc_active()` reads one variable and is safe from another task:
  `nimble/host/src/ble_gap.c:8744`-`8753`.
- A passive scan sets no own address: `ble_gap.c:8695`. The observer mode accepts
  advertisements without flags: `ble_gap.c:2753`.
- With extended advertising, reports arrive as another event type: `ble_gap.c:2112`.
- Without a free buffer an advertisement is dropped silently: `../esp-hci/src/esp_nimble_hci.c:311`-`318`.
- `nimble_port_freertos_init()` aborts if there is no memory for the task:
  `porting/npl/freertos/src/nimble_port_freertos.c:88`-`95`.
- `xQueueSend()` with wait 0 returns at once when the queue is full:
  `components/freertos/FreeRTOS-Kernel/queue.c:1061`.

## Tests

`python -m unittest discover -s tests` runs the receiver against a scripted NimBLE host.
`tests/ble_receiver/idf_app` is the compile check for both boards.

Only a real radio can show: that the observer-only build receives this sensor (the probe
also had the central role enabled), how often it repeats a frame, queue losses
during a flash erase, scan loss next to Wi-Fi and TLS, the host task's stack use, and that
a hung controller or host really looks as in the table above.
