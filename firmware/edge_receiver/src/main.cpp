#include "ble_radio.hpp"
#include "ble_receiver.hpp"
#include "esp_mqtt_transport.hpp"
#include "esp_network.hpp"
#include "esp_nvs_store.hpp"
#include "esp_observation.hpp"
#include "esp_partition_storage.hpp"
#include "esp_watchdog.hpp"
#include "pipeline.hpp"
#include "provisioning.hpp"
#include "psa_aes_ccm.hpp"
#include "safe_start.hpp"

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#if CONFIG_LOG_MAXIMUM_LEVEL > 2
#error "ESP-IDF logs above WARN can contain addresses and host names"
#endif

namespace {

using namespace kumi;

constexpr std::uint32_t kOwnerStackBytes = 8192;
constexpr UBaseType_t kOwnerPriority = 5;    // above the network workers
constexpr unsigned kReportsPerStackLog = 12; // once a minute
constexpr TickType_t kTickDelay = pdMS_TO_TICKS(20);

#if CONFIG_IDF_TARGET_ESP32S3
constexpr auto kTarget = settings::BoardTarget::esp32s3;
#else
constexpr auto kTarget = settings::BoardTarget::esp32;
#endif

// Set by time_server.py. The settings format has no field for it.
constexpr char kTimeServer[] = KUMI_SNTP_SERVER;
static_assert(sizeof(kTimeServer) > 1, "without a time server nothing is ever sent");

// The console UART. After begin() ESP-IDF logs use the same driver.
class Uart final : public edge::SerialPort {
  public:
    bool begin() {
        // 180 ms of input at 115200 baud. A request that arrives during a longer stall is
        // damaged. The checksum catches that, and the installer can send it again.
        constexpr int kRxBytes = 2048;
        constexpr int kTxBytes = 2048;
        if (uart_driver_install(kPort, kRxBytes, kTxBytes, 0, nullptr, 0) != ESP_OK)
            return false;
        uart_vfs_dev_use_driver(kPort);
        return ready_ = true;
    }
    std::size_t read(std::uint8_t *out, std::size_t capacity) override {
        const int len = ready_ ? uart_read_bytes(kPort, out, capacity, 0) : 0;
        return len > 0 ? static_cast<std::size_t>(len) : 0;
    }
    void write(const char *text, std::size_t len) override {
        if (ready_)
            (void)uart_write_bytes(kPort, text, len);
    }
    void finish() {
        if (ready_)
            (void)uart_wait_tx_done(kPort, pdMS_TO_TICKS(1000));
    }

  private:
    static constexpr auto kPort = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
    bool ready_ = false;
} uart;

settings::EspNvsStore store;
EspPartitionStorage flash;
network::EspNetwork net{kTimeServer};
publisher::EspMqttTransport mqtt;
ble::BleReceiver receiver;
edge::BleRadio radio{receiver};

struct EspBoard final : pipeline::Board {
    settings::StoreStatus open_store() override {
        (void)flash.bind(); // a missing partition is reported by the outbox
        return store.begin();
    }
    // Only the pipeline calls this, and only in lab_network mode.
    bool start_network() override { return net.begin() && mqtt.begin(); }
} board;

// One line per call. Used by the owner task only.
void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_line(const char *format, ...) {
    static char text[pipeline::kStatusTextMax + 8];
    va_list args;
    va_start(args, format);
    const int len = std::vsnprintf(text, sizeof(text) - 2, format, args);
    va_end(args);
    if (len < 0)
        return;
    const std::size_t used = std::min(static_cast<std::size_t>(len), sizeof(text) - 3);
    std::memcpy(text + used, "\r\n", 2);
    uart.write(text, used + 2);
}

device::RestartReason restart_reason(esp_reset_reason_t reason) {
    switch (reason) {
    case ESP_RST_POWERON:
        return device::RestartReason::power_on;
    case ESP_RST_SW:
        return device::RestartReason::software;
    case ESP_RST_TASK_WDT:
    case ESP_RST_INT_WDT:
    case ESP_RST_WDT:
        return device::RestartReason::watchdog;
    default:
        return device::RestartReason::unknown;
    }
}

// Returns nullptr after a start that a person or this app asked for.
const char *crash_reason(esp_reset_reason_t reason) {
    switch (reason) {
    case ESP_RST_POWERON:
    case ESP_RST_EXT:
    case ESP_RST_SW:
    case ESP_RST_DEEPSLEEP:
    case ESP_RST_USB:
    case ESP_RST_JTAG:
        return nullptr;
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return "watchdog";
    case ESP_RST_BROWNOUT:
        return "brownout";
    default:
        return "other";
    }
}

[[noreturn]] void restart() {
    uart.finish();
    esp_restart();
}

// Returns when the normal start is due.
void hold_after_crash(const char *reason, observation::Sha256 &sha256,
                      settings::ImageBuffer &image) {
    if (board.open_store() != settings::StoreStatus::Ok)
        return; // the pipeline reports that and starts no radio
    // On the heap, which is still unused, because its outbox is needed only here.
    const std::unique_ptr<edge::SafeStart> safe(
        new (std::nothrow) edge::SafeStart(uart, flash, store, sha256, image, kTarget));
    if (!safe)
        return;
    log_line("SAFE_START reason=%s radio_starts_in_s=%u", reason,
             static_cast<unsigned>(edge::SafeStart::kHoldMs / 1000));
    for (;;) {
        switch (safe->tick(static_cast<edge::Millis>(esp_timer_get_time() / 1000))) {
        case edge::SafeStart::Step::Restart:
            restart();
        case edge::SafeStart::Step::Start:
            return;
        case edge::SafeStart::Step::Wait:
            vTaskDelay(kTickDelay);
        }
    }
}

// Never used stack in bytes, per task. ESP-IDF takes this snapshot with interrupts
// disabled, so a task that ends meanwhile is safe, but do not do it often.
void log_stacks() {
    static TaskStatus_t tasks[32];
    static char text[640];
    const UBaseType_t count = uxTaskGetSystemState(tasks, 32, nullptr);
    std::size_t used = 0;
    text[0] = '\0';
    for (UBaseType_t i = 0; i < count && used < sizeof(text); ++i)
        used += std::snprintf(text + used, sizeof(text) - used, " %s=%u", tasks[i].pcTaskName,
                              static_cast<unsigned>(tasks[i].usStackHighWaterMark));
    log_line("STACK_LEFT tasks=%u%s", static_cast<unsigned>(count), text);
}

void log_resources(std::int64_t longest_tick_ms) {
    constexpr std::uint32_t kHeap = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    log_line("MEMORY heap_free=%u heap_min=%u heap_largest=%u longest_tick_ms=%d",
             static_cast<unsigned>(heap_caps_get_free_size(kHeap)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(kHeap)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(kHeap)),
             static_cast<int>(longest_tick_ms));
    const ble::Status scan = receiver.status();
    log_line("SCAN scanning=%d host_beats=%u advertisements=%u rejected=%u dropped=%u "
             "scan_starts=%u host_resets=%u scan_error=%d",
             scan.scanning, static_cast<unsigned>(scan.host_beats),
             static_cast<unsigned>(scan.advertisements), static_cast<unsigned>(scan.rejected),
             static_cast<unsigned>(scan.dropped), static_cast<unsigned>(scan.scan_starts),
             static_cast<unsigned>(scan.host_resets), scan.scan_error);
}

void run_owner(void *) {
    static PsaAesCcm crypto;
    static observation::PsaSha256 sha256;
    static observation::EspRandomSource random;
    static device::EspTaskWatchdog watchdog;
    static settings::ImageBuffer image;
    static pipeline::Pipeline owner({board, store, flash, radio, crypto, sha256, random,
                                     net.clock(), net.wifi(), mqtt, watchdog});
    static edge::PipelineRecorder recorder(owner);
    static edge::Provisioning provisioning(uart, recorder, store, sha256, image, kTarget);
    static char text[pipeline::kStatusTextMax];

    (void)uart.begin(); // without it the board is silent, but it still captures
    const esp_reset_reason_t reason = esp_reset_reason();
    log_line("BOOT target=%s build=%.8s reset_code=%d time_server=%s", device::to_string(kTarget),
             esp_app_get_elf_sha256_str(), static_cast<int>(reason),
             KUMI_SNTP_DEFAULT ? "default" : "custom");
    owner.health().set_restart_reason(restart_reason(reason));
    if (const char *crash = crash_reason(reason))
        hold_after_crash(crash, sha256, image);
    owner.start(image, kTarget);
    if (!owner.settings().ok() && settings::format_report(owner.settings(), text, sizeof(text)))
        log_line("SETTINGS %s", text);

    std::int64_t longest_us = 0;
    unsigned reports = 0;
    for (;;) {
        const std::int64_t begin_us = esp_timer_get_time();
        const bool report_due = owner.tick();
        longest_us = std::max(longest_us, esp_timer_get_time() - begin_us);
        if (provisioning.tick(static_cast<edge::Millis>(esp_timer_get_time() / 1000)))
            restart();
        if (report_due) {
            // The app never formats it: the content may be events that were not sent.
            if (owner.status().outbox == OutboxStatus::Corrupt)
                log_line("ERROR outbox content is unknown and was kept, no events are stored");
            if (pipeline::format_status(owner.status(), text, sizeof(text)))
                log_line("%s", text);
            if (owner.health().format_heartbeat(text, sizeof(text)))
                log_line("%s", text);
            log_resources(longest_us / 1000);
            if (reports++ % kReportsPerStackLog == 1)
                log_stacks();
        }
        vTaskDelay(kTickDelay);
    }
}

} // namespace

extern "C" void app_main() {
    static StaticTask_t task;
    static StackType_t stack[kOwnerStackBytes / sizeof(StackType_t)];
    xTaskCreateStatic(run_owner, "kumi_owner", kOwnerStackBytes, nullptr, kOwnerPriority, stack,
                      &task);
}
