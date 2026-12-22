// The main app on the host: real BLE receiver, pipeline, settings and provisioning over a
// scripted NimBLE host, access point and broker. One process is one boot. The two flash
// partitions are files, so a new process is a restart after a power cut.
//   board_sim DIR TARGET serial        real time, the UART is stdin and stdout
//   board_sim DIR TARGET COMMAND...    simulated time, see run_script()
#include "../pipeline/rig.hpp"
#include "ble_radio.hpp"
#include "provisioning.hpp"

#include "esp_timer.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <poll.h>
#include <unistd.h>

using namespace kumi;
using pipeline::Millis;

ble_hs_cfg_t ble_hs_cfg{};

namespace {

rig::Clock board_clock;

struct Nimble {
    std::deque<std::vector<std::uint8_t>> queue;
    ble_npl_event beat{};
    ble_npl_event_fn *on_beat = nullptr;
    Millis beat_at = 0;
    ble_gap_event_fn *on_event = nullptr;
    void *argument = nullptr;
} nimble;

void step(Millis ms) {
    board_clock.now += ms;
    if (nimble.beat_at != 0 && board_clock.now >= nimble.beat_at)
        nimble.on_beat(&nimble.beat);
}

// A legacy advertisement as the sensor sends it: flags, then the service data.
void advertise(const std::uint8_t *frame, std::size_t len) {
    std::vector<std::uint8_t> data = {2,    1,    6,   static_cast<std::uint8_t>(len + 3),
                                      0x16, 0x95, 0xfe};
    data.insert(data.end(), frame, frame + len);
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISC;
    event.disc.data = data.data();
    event.disc.length_data = static_cast<std::uint8_t>(data.size());
    event.disc.rssi = -60;
    if (nimble.on_event) // nothing is heard before the scan starts
        nimble.on_event(&event, nimble.argument);
}

struct SystemRandom final : observation::RandomSource {
    std::ifstream source{"/dev/urandom", std::ios::binary};
    bool fill(std::uint8_t *out, std::size_t len) override {
        return static_cast<bool>(
            source.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(len)));
    }
};

struct Stdio final : edge::SerialPort {
    bool closed = false;
    std::size_t read(std::uint8_t *out, std::size_t capacity) override {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (closed || poll(&input, 1, 0) <= 0)
            return 0;
        const ssize_t len = ::read(STDIN_FILENO, out, capacity);
        closed = len <= 0;
        return closed ? 0 : static_cast<std::size_t>(len);
    }
    void write(const char *text, std::size_t len) override {
        closed = closed || ::write(STDOUT_FILENO, text, len) != static_cast<ssize_t>(len);
    }
};

struct Board final : pipeline::Board {
    settings::StoreStatus open_store() override { return settings::StoreStatus::Ok; }
    bool start_network() override { return true; }
};

struct Sim {
    std::string dir;
    settings::BoardTarget target;
    rig::Flash flash;
    test::FakeStore store;
    Board board;
    ble::BleReceiver receiver;
    edge::BleRadio radio{receiver};
    HostAesCcm crypto;
    HostSha256 sha256;
    SystemRandom random;
    rig::Wifi wifi;
    fake::Broker broker;
    fake::Transport mqtt{broker};
    rig::Watchdog watchdog;
    settings::ImageBuffer image;
    pipeline::Pipeline owner{
        {board, store, flash, radio, crypto, sha256, random, board_clock, wifi, mqtt, watchdog}};
    Stdio port;
    edge::PipelineRecorder recorder{owner};
    edge::Provisioning provisioning{port, recorder, store, sha256, image, target};

    Sim(const char *path, settings::BoardTarget chip) : dir(path), target(chip) {
        std::ifstream outbox(dir + "/outbox", std::ios::binary);
        if (outbox)
            flash.chip.restore_bytes({std::istreambuf_iterator<char>(outbox), {}});
        std::ifstream nvs(dir + "/nvs", std::ios::binary);
        std::string key;
        bool is_number = false;
        for (std::size_t len = 0; nvs >> key >> is_number >> len;) {
            nvs.get();
            std::vector<std::uint8_t> bytes(len);
            nvs.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(len));
            store.flash[key] = {is_number, bytes};
        }
        store.reboot();
        // The broker that the saved settings describe.
        settings::Profile profile;
        if (profile.load(store, image, target).ok()) {
            broker.certificate_host = profile.device().mqtt_host();
            broker.certificate_issuer = profile.device().tls_ca_pem_cstr();
        }
        owner.start(image, target);
    }
    void save() {
        std::ofstream outbox(dir + "/outbox", std::ios::binary);
        const auto &bytes = flash.chip.bytes();
        outbox.write(reinterpret_cast<const char *>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
        std::ofstream nvs(dir + "/nvs", std::ios::binary);
        for (const auto &item : store.flash) {
            nvs << item.first << ' ' << item.second.is_number << ' ' << item.second.bytes.size()
                << '\n';
            nvs.write(reinterpret_cast<const char *>(item.second.bytes.data()),
                      static_cast<std::streamsize>(item.second.bytes.size()));
        }
    }
    void run_serial() {
        using namespace std::chrono;
        auto last = steady_clock::now();
        for (bool restart = false; !restart && !port.closed;) {
            usleep(5000);
            const auto now = steady_clock::now();
            step(static_cast<Millis>(duration_cast<milliseconds>(now - last).count()));
            last = now;
            (void)owner.tick();
            restart = provisioning.tick(board_clock.now);
        }
    }
    void run_script(int count, char **commands) {
        for (int i = 0; i < count; ++i) {
            const std::string command = commands[i];
            const int number = std::atoi(command.substr(command.find(':') + 1).c_str());
            if (command == "offline" || command == "online") {
                wifi.link = command == "online" ? connectivity::LinkStatus::online
                                                : connectivity::LinkStatus::offline;
            } else if (command.rfind("hear:", 0) == 0) {
                advertise(kFrames[number], kFrameLen);
            } else if (command.rfind("run:", 0) == 0) {
                for (int ms = 0; ms < number; ms += 20) {
                    step(20);
                    (void)owner.tick();
                }
            } else if (command == "report") {
                report();
            } else {
                std::exit(64);
            }
        }
    }
    // What is stored, what the broker has, and what was started.
    void report() {
        FakeFlash copy(flash.chip.size());
        copy.restore_bytes(flash.chip.bytes());
        Outbox outbox(copy, Outbox::Config{});
        ObservationView view;
        for (bool more = outbox.open() == OutboxStatus::Ok;
             more && outbox.peek_pending(&view) == OutboxStatus::Ok;) {
            std::printf("pending %.*s\n", static_cast<int>(view.payload_len),
                        reinterpret_cast<const char *>(view.payload));
            const std::string id(view.id, view.id + view.id_len);
            more = outbox.mark_broker_acked(reinterpret_cast<const std::uint8_t *>(id.data()),
                                            id.size()) == OutboxStatus::Ok;
        }
        for (const auto &message : broker.accepted)
            std::printf("sent %s %s\n", message.topic.c_str(), message.payload.c_str());
        char text[pipeline::kStatusTextMax];
        (void)pipeline::format_status(owner.status(), text, sizeof(text));
        std::printf("network wifi=%d clock=%d mqtt=%d\n%s\n", wifi.calls, board_clock.calls,
                    mqtt.connects, text);
        (void)owner.health().format_heartbeat(text, sizeof(text));
        std::printf("%s\n", text);
    }
};

} // namespace

// ESP-IDF calls of the BLE receiver.
std::int64_t esp_timer_get_time() { return static_cast<std::int64_t>(board_clock.now) * 1000; }
void portENTER_CRITICAL(portMUX_TYPE *) {}
void portEXIT_CRITICAL(portMUX_TYPE *) {}
QueueHandle_t xQueueCreateStatic(UBaseType_t, UBaseType_t, std::uint8_t *, StaticQueue_t *control) {
    return control;
}
BaseType_t xQueueSend(QueueHandle_t, const void *item, TickType_t) {
    if (nimble.queue.size() == ble::kQueueLength)
        return pdFALSE;
    const auto *bytes = static_cast<const std::uint8_t *>(item);
    nimble.queue.emplace_back(bytes, bytes + sizeof(ble::Sample));
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t, void *out, TickType_t) {
    if (nimble.queue.empty())
        return pdFALSE;
    std::memcpy(out, nimble.queue.front().data(), sizeof(ble::Sample));
    nimble.queue.pop_front();
    return pdTRUE;
}
void *ble_npl_event_get_arg(ble_npl_event *event) { return event->arg; }
int ble_npl_callout_init(ble_npl_callout *, ble_npl_eventq *, ble_npl_event_fn *function,
                         void *argument) {
    nimble.on_beat = function;
    nimble.beat.arg = argument;
    return 0;
}
ble_npl_error_t ble_npl_callout_reset(ble_npl_callout *, ble_npl_time_t ms) {
    nimble.beat_at = board_clock.now + ms;
    return BLE_NPL_OK;
}
ble_npl_time_t ble_npl_time_ms_to_ticks32(std::uint32_t ms) { return ms; }
esp_err_t nimble_port_init() { return ESP_OK; }
ble_npl_eventq *nimble_port_get_dflt_eventq() { return nullptr; }
void nimble_port_run() {}
void nimble_port_freertos_deinit() {}
esp_err_t esp_nimble_enable(void *) {
    ble_hs_cfg.sync_cb();
    return ESP_OK;
}
int ble_gap_disc(std::uint8_t, std::int32_t, const ble_gap_disc_params *,
                 ble_gap_event_fn *function, void *argument) {
    nimble.on_event = function;
    nimble.argument = argument;
    return 0;
}
int ble_gap_disc_active() { return nimble.on_event != nullptr; }
int ble_hs_synced() { return 1; }

int main(int argc, char **argv) {
    if (argc < 4)
        return 64;
    const std::string target = argv[2];
    static Sim sim(argv[1], target == "esp32s3" ? settings::BoardTarget::esp32s3
                                                : settings::BoardTarget::esp32);
    if (std::string(argv[3]) == "serial")
        sim.run_serial();
    else
        sim.run_script(argc - 3, argv + 3);
    sim.save();
}
