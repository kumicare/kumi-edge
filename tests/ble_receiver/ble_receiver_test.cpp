// Runs the real receiver against a scripted NimBLE host. The host task, its timer and
// the radio are stepped by hand, so every interleaving below is deterministic.
#include "ble_receiver.hpp"
#include "service_data.hpp"

#include "../../firmware/ble_probe/src/door_ad.hpp"
#include "device.hpp"
#include "host_adapters.hpp"
#include "host_aes_ccm.hpp"

#include "esp_timer.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include <sys/wait.h>
#include <unistd.h>

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using namespace kumi::ble;
using kumi::observation::ClockSnapshot;
using Bytes = std::vector<std::uint8_t>;

ble_hs_cfg_t ble_hs_cfg{};

namespace {

enum class Context { owner, host };

struct World {
    Context context = Context::owner;
    int locks_held = 0;
    std::int64_t now_us = 5000000;
    std::vector<std::string> calls;

    std::deque<Bytes> queue;
    std::size_t queue_capacity = 0, queue_item = 0;
    TickType_t last_wait = 0;

    bool fail_port_init = false, fail_callout_init = false, fail_callout_reset = false;
    bool fail_task = false;
    void (*host_task)(void *) = nullptr;
    bool host_stuck = false; // the task exists but handles nothing
    std::deque<std::function<void()>> host_events;

    ble_npl_event_fn *beat_function = nullptr;
    ble_npl_event beat_event{};
    bool beat_armed = false, beat_queued = false;
    std::int64_t beat_at_us = 0;

    bool controller_answers = true, synced = false, scanning = false;
    int scan_result = 0, scan_calls = 0;
    ble_gap_event_fn *gap_function = nullptr;
    void *gap_argument = nullptr;
};
World world;

void in_host(const std::function<void()> &work) {
    assert(world.context == Context::owner);
    world.context = Context::host;
    work();
    assert(world.locks_held == 0);
    world.context = Context::owner;
}

void run_host() {
    while (!world.host_stuck && !world.host_events.empty()) {
        const auto event = world.host_events.front();
        world.host_events.pop_front();
        in_host(event);
    }
}

// Time passes in 10 ms steps. A due timer posts its event once, like ble_npl_eventq_put().
void advance(std::uint32_t ms) {
    for (std::uint32_t step = 0; step < ms; step += 10) {
        world.now_us += 10000;
        if (world.beat_armed && world.now_us >= world.beat_at_us) {
            world.beat_armed = false;
            if (!world.beat_queued) {
                world.beat_queued = true;
                world.host_events.push_back([] {
                    world.beat_queued = false;
                    world.beat_function(&world.beat_event);
                });
            }
        }
        run_host();
    }
}

// ble_hs_sync()
void sync_host() {
    if (!world.controller_answers)
        return;
    world.synced = true;
    ble_hs_cfg.sync_cb();
}

void end_scan() {
    world.scanning = false;
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISC_COMPLETE;
    world.gap_function(&event, world.gap_argument);
}

// ble_hs_reset(): the scan ends first, then the reset callback, then a new sync.
void reset_host() {
    in_host([] {
        world.synced = false;
        if (world.scanning)
            end_scan();
        ble_hs_cfg.reset_cb(BLE_HS_ETIMEOUT_HCI);
        sync_host();
    });
}

// The advertisement lives only during the callback, so ASan catches a kept pointer.
void advertise(const Bytes &data, std::int8_t rssi = -60) {
    assert(world.scanning);
    in_host([&] {
        const Bytes copy(data);
        ble_gap_event event{};
        event.type = BLE_GAP_EVENT_DISC;
        event.disc.data = copy.data();
        event.disc.length_data = static_cast<std::uint8_t>(copy.size());
        event.disc.rssi = rssi;
        assert(world.gap_function(&event, world.gap_argument) == 0);
    });
}

// Synthetic vector shared with tests/door_decoder. Not a device secret.
constexpr std::uint8_t kKey[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
const Bytes kOpen = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                     0x5d, 0x21, 0x4d, 0x00, 0x00, 0x00, 0x00, 0x59, 0x9d, 0x0c, 0xd3};

Bytes service(std::size_t size, std::uint8_t fill = 7) {
    Bytes out(size, fill);
    out[2] = 0x8b;
    out[3] = 0x09;
    return out;
}
Bytes field(const Bytes &data) {
    Bytes out = {static_cast<std::uint8_t>(data.size() + 3), 0x16, 0x95, 0xfe};
    out.insert(out.end(), data.begin(), data.end());
    return out;
}
Bytes with_flags(const Bytes &data) {
    Bytes out = {2, 1, 6};
    const Bytes tail = field(data);
    out.insert(out.end(), tail.begin(), tail.end());
    return out;
}
bool holds(const Sample &sample, const Bytes &data) {
    return Bytes(sample.data, sample.data + sample.size) == data;
}

BleReceiver receiver; // one per process, see main()

void start() {
    assert(receiver.begin());
    in_host(sync_host);
    assert(receiver.status().scanning);
}

void begins_in_order_and_once() {
    Sample sample;
    assert(!receiver.receive(sample)); // before begin()
    assert(receiver.begin());
    const std::vector<std::string> expected = {"queue", "port", "callout", "arm", "task"};
    assert(world.calls == expected);
    assert(world.queue_capacity == kQueueLength && world.queue_item == sizeof(Sample));
    assert(!receiver.status().scanning && world.scan_calls == 0); // only after the sync
    in_host(sync_host);
    assert(receiver.status().scanning && receiver.status().scan_starts == 1);

    assert(!receiver.begin());
    static BleReceiver other;
    assert(!other.begin());
    assert(world.calls == expected);
    advertise(field(kOpen)); // the first object still works
    assert(receiver.receive(sample) && !other.receive(sample));
}

void failed_begin_starts_no_task() {
    bool *const failures[] = {&world.fail_port_init, &world.fail_callout_init,
                              &world.fail_callout_reset, &world.fail_task};
    for (bool *failure : failures) {
        const pid_t child = fork();
        if (child == 0) {
            *failure = true;
            assert(!receiver.begin());
            assert(!receiver.begin());
            assert(world.host_task == nullptr);
            _exit(0);
        }
        int result = 0;
        assert(waitpid(child, &result, 0) == child && result == 0);
    }
}

void filters_other_advertisements() {
    start();
    Bytes other_uuid = field(kOpen), other_type = field(kOpen), other_product = field(kOpen);
    other_uuid[2] = 0x96;
    other_type[1] = 0x21;
    other_product[6] = 0x8c;
    Bytes cut = field(kOpen);
    cut.pop_back();
    for (const Bytes &data :
         {Bytes{}, Bytes{0}, Bytes{2, 1, 6}, other_uuid, other_type, other_product, cut})
        advertise(data);
    Sample sample;
    assert(!receiver.receive(sample));
    assert(receiver.status().advertisements == 7);
    assert(receiver.status().rejected == 0 && receiver.status().dropped == 0);

    advertise(with_flags(kOpen), -71);
    assert(receiver.receive(sample) && holds(sample, kOpen) && sample.rssi_dbm == -71);
    in_host([] {
        ble_gap_event event{};
        event.type = 19; // any other event type carries no advertisement here
        assert(world.gap_function(&event, world.gap_argument) == 0);
    });
    assert(!receiver.receive(sample) && receiver.status().advertisements == 8);
}

void parser_matches_the_probe() {
    std::uint32_t random = 1;
    const auto next = [&random] { return random = random * 1103515245u + 12345u, random >> 16; };
    int found = 0;
    for (int round = 0; round < 20000; ++round) {
        Bytes data = with_flags(service(4 + next() % 24));
        for (std::uint32_t changes = next() % 3; changes > 0; --changes)
            data[next() % data.size()] = static_cast<std::uint8_t>(next());
        data.resize(next() % 4 ? data.size() : next() % data.size());
        const auto ours = find_door_service(data.data(), data.size());
        const auto probe = door_service(data.data(), data.size());
        assert(ours.bytes == probe.bytes && ours.size == probe.size);
        found += ours.bytes != nullptr;
    }
    assert(found > 1000 && found < 19000);
}

void enforces_length_limits() {
    start();
    Sample sample;
    std::uint32_t rejected = 0;
    for (std::size_t size = 5; size <= 40; ++size) {
        const Bytes data = service(size);
        advertise(field(data));
        const bool accepted = size >= 18 && size <= 27;
        assert(receiver.receive(sample) == accepted);
        if (accepted)
            assert(holds(sample, data));
        else
            ++rejected;
        assert(receiver.status().rejected == rejected);
    }
}

void full_queue_drops_the_new_sample() {
    start();
    for (std::uint8_t i = 0; i < kQueueLength + 5; ++i)
        advertise(field(service(22, i)));
    assert(receiver.status().dropped == 5);
    assert(receiver.status().host_beats == 0); // advertisements are not the heartbeat
    Sample sample;
    for (std::uint8_t i = 0; i < kQueueLength; ++i)
        assert(receiver.receive(sample) && holds(sample, service(22, i)));
    assert(!receiver.receive(sample));
    advertise(field(kOpen)); // and it recovers
    assert(receiver.receive(sample) && holds(sample, kOpen));
    assert(receiver.status().dropped == 5);
}

void keeps_the_reception_time_and_clock() {
    start();
    Sample sample;
    advertise(field(kOpen));
    assert(!world.queue.empty());
    const std::uint64_t first = static_cast<std::uint64_t>(world.now_us) / 1000;
    ClockSnapshot clock;
    clock.synced = true;
    clock.unix_ms = 1800000000123;
    clock.anchor_monotonic_ms = first;
    clock.valid_until_ms = first + 60000;
    receiver.set_clock(clock);
    advance(500);
    advertise(field(kOpen));
    receiver.set_clock({});
    advance(700);
    advertise(field(kOpen));
    advance(4000); // the owner is late

    assert(receiver.receive(sample));
    assert(sample.monotonic_ms == first && !sample.clock.synced); // not changed by a later sync
    assert(receiver.receive(sample));
    assert(sample.monotonic_ms == first + 500 && sample.clock.synced);
    assert(sample.clock.unix_ms == clock.unix_ms);
    assert(sample.clock.anchor_monotonic_ms == clock.anchor_monotonic_ms);
    assert(sample.clock.valid_until_ms == clock.valid_until_ms);
    assert(receiver.receive(sample));
    assert(sample.monotonic_ms == first + 1200 && !sample.clock.synced);
}

void receive_waits_only_when_asked() {
    start();
    Sample sample;
    assert(!receiver.receive(sample) && world.last_wait == 0);
    assert(!receiver.receive(sample, 20) && world.last_wait == 2);
}

void sample_becomes_an_observation() {
    start();
    advertise(with_flags(kOpen), -58);
    Sample sample;
    assert(receiver.receive(sample));

    kumi::HostAesCcm crypto;
    const kumi::DoorDecoder decoder(crypto);
    HostSha256 sha256;
    FakeRandom random;
    kumi::observation::ObservationWriter writer(decoder, sha256, random);
    kumi::observation::BootConfig config;
    config.device_id = "synthetic-door";
    config.gateway_id = "synthetic-gateway";
    config.boot_counter = 1;
    assert(writer.begin(config) == kumi::observation::Status::Ok);
    kumi::observation::Record record;
    const auto result = writer.write(sample.reception(), kKey, sizeof(kKey), &record);
    assert(result.status == kumi::observation::Status::Ok);
    const std::string json(record.payload, record.payload + record.payload_len);
    for (const char *part :
         {"\"OPEN\"", "\"XIAOMI_BLE\"", "\"rssi\":-58", "\"monotonicMs\":5000", "\"UNSYNCED\""})
        assert(json.find(part) != std::string::npos);
}

// The owner needs every repeat: an earlier copy may not have been stored.
void delivers_every_repeat() {
    start();
    for (int i = 0; i < 12; ++i) {
        advertise(field(kOpen), static_cast<std::int8_t>(-50 - i));
        Sample sample;
        assert(receiver.receive(sample) && holds(sample, kOpen));
        assert(sample.rssi_dbm == -50 - i);
    }
    assert(receiver.status().dropped == 0);
}

void scans_again_after_a_host_reset() {
    start();
    advertise(field(kOpen));
    reset_host();
    assert(receiver.status().host_resets == 1);
    assert(receiver.status().scanning && receiver.status().scan_starts == 2);
    advertise(field(service(22)));
    Sample sample; // the sample from before the reset is still there
    assert(receiver.receive(sample) && holds(sample, kOpen));
    assert(receiver.receive(sample) && holds(sample, service(22)));
}

void waits_for_a_controller_that_does_not_answer() {
    start();
    world.controller_answers = false;
    reset_host();
    const int calls = world.scan_calls;
    const std::uint32_t beats = receiver.status().host_beats;
    advance(5000);
    assert(world.scan_calls == calls); // no scan command without sync
    assert(!receiver.status().scanning);
    assert(receiver.status().host_beats == beats + 5); // the host task itself is alive
    world.controller_answers = true;
    in_host(sync_host);
    assert(receiver.status().scanning);
}

void restarts_a_scan_that_ended() {
    start();
    in_host(end_scan);
    assert(!receiver.status().scanning && receiver.status().scan_starts == 1);
    advance(kHeartbeatMs);
    assert(receiver.status().scanning && receiver.status().scan_starts == 2);
    assert(receiver.status().host_resets == 0);
    advance(5000);
    assert(world.scan_calls == 2); // a running scan is left alone
}

void retries_a_scan_that_cannot_start() {
    assert(receiver.begin());
    world.scan_result = BLE_HS_ETIMEOUT_HCI;
    in_host(sync_host);
    advance(3000);
    assert(world.scan_calls == 4 && !receiver.status().scanning);
    assert(receiver.status().scan_starts == 0);
    assert(receiver.status().scan_error == BLE_HS_ETIMEOUT_HCI);
    world.scan_result = 0;
    advance(kHeartbeatMs);
    assert(receiver.status().scanning && receiver.status().scan_error == 0);
}

struct TestClock : kumi::device::Clock {
    kumi::device::Millis monotonic_ms() const override {
        return static_cast<kumi::device::Millis>(world.now_us) / 1000;
    }
};
struct TestWatchdog : kumi::device::Watchdog {
    int feeds = 0;
    bool arm(kumi::device::Millis) override { return true; }
    void feed() override { ++feeds; }
    bool expired() const override { return false; }
};

// The wiring from the README, with the real DeviceHealth.
struct Owner {
    kumi::device::DeviceConfig config;
    TestClock clock;
    TestWatchdog watchdog;
    kumi::device::DeviceHealth health{config, clock, watchdog};
    std::uint32_t beats = 0;

    Owner() { health.start_scanner(); }
    void run(std::uint32_t ms) {
        for (std::uint32_t step = 0; step < ms; step += 100) {
            advance(100);
            const Status status = receiver.status();
            if (status.scanning && status.host_beats != beats)
                health.note_scan_activity();
            beats = status.host_beats;
            health.tick();
        }
    }
    kumi::device::ScannerHealth scanner() const { return health.snapshot().scanner; }
};

void a_quiet_sensor_is_not_a_dead_host() {
    start();
    Owner owner;
    owner.run(600000); // ten minutes without one advertisement
    assert(receiver.status().advertisements == 0);
    assert(receiver.status().host_beats == 600);
    assert(owner.scanner() == kumi::device::ScannerHealth::scanning);
}

void a_dead_host_stops_the_heartbeat() {
    start();
    Owner owner;
    owner.run(5000);
    const std::uint32_t beats = receiver.status().host_beats;
    assert(beats == 5);
    world.host_stuck = true; // the timer still fires and the owner still runs
    owner.run(20000);
    assert(receiver.status().host_beats == beats);
    assert(receiver.status().scanning); // NimBLE still says so, which is not enough
    assert(owner.scanner() == kumi::device::ScannerHealth::stalled);
    const int feeds = owner.watchdog.feeds;
    owner.run(1000);
    assert(owner.watchdog.feeds == feeds);

    world.host_stuck = false;
    owner.run(2000);
    assert(receiver.status().host_beats > beats);
    assert(owner.scanner() == kumi::device::ScannerHealth::scanning);
}

void a_scan_that_never_returns_is_a_stall() {
    start();
    Owner owner;
    world.scan_result = BLE_HS_ETIMEOUT_HCI;
    in_host(end_scan);
    owner.run(20000);
    assert(receiver.status().host_beats == 20); // the host is alive but deaf
    assert(owner.scanner() == kumi::device::ScannerHealth::stalled);
}

void a_lost_timer_reads_as_a_dead_host() {
    start();
    advance(2000);
    world.fail_callout_reset = true;
    advance(kHeartbeatMs);
    const std::uint32_t beats = receiver.status().host_beats;
    advance(10000);
    assert(receiver.status().host_beats == beats);
}

} // namespace

// ESP-IDF
std::int64_t esp_timer_get_time() { return world.now_us; }
void portENTER_CRITICAL(portMUX_TYPE *lock) {
    assert(!lock->held);
    lock->held = true;
    ++world.locks_held;
}
void portEXIT_CRITICAL(portMUX_TYPE *lock) {
    assert(lock->held);
    lock->held = false;
    --world.locks_held;
}

QueueHandle_t xQueueCreateStatic(UBaseType_t length, UBaseType_t item, std::uint8_t *storage,
                                 StaticQueue_t *control) {
    assert(storage && control);
    world.calls.push_back("queue");
    world.queue_capacity = length;
    world.queue_item = item;
    return control;
}
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait) {
    assert(queue && world.context == Context::host && world.locks_held == 0);
    assert(wait == 0); // the callback never waits
    if (world.queue.size() >= world.queue_capacity)
        return pdFALSE;
    const auto *bytes = static_cast<const std::uint8_t *>(item);
    world.queue.emplace_back(bytes, bytes + world.queue_item);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait) {
    assert(queue && world.context == Context::owner && world.locks_held == 0);
    world.last_wait = wait;
    if (world.queue.empty())
        return pdFALSE;
    std::memcpy(item, world.queue.front().data(), world.queue_item);
    world.queue.pop_front();
    return pdTRUE;
}

esp_err_t nimble_port_init() {
    world.calls.push_back("port");
    return world.fail_port_init ? ESP_FAIL : ESP_OK;
}
ble_npl_eventq *nimble_port_get_dflt_eventq() {
    static ble_npl_eventq queue;
    return &queue;
}
int ble_npl_callout_init(ble_npl_callout *, ble_npl_eventq *queue, ble_npl_event_fn *function,
                         void *argument) {
    // Without a queue the timer task would run the function, not the host task.
    assert(queue == nimble_port_get_dflt_eventq());
    world.calls.push_back("callout");
    world.beat_function = function;
    world.beat_event.arg = argument;
    return world.fail_callout_init ? -1 : 0;
}
ble_npl_error_t ble_npl_callout_reset(ble_npl_callout *, ble_npl_time_t ticks) {
    if (world.context == Context::owner)
        world.calls.push_back("arm");
    if (world.fail_callout_reset)
        return BLE_NPL_ERROR;
    world.beat_armed = true;
    world.beat_at_us = world.now_us + std::int64_t{ticks} * 1000;
    return BLE_NPL_OK;
}
ble_npl_time_t ble_npl_time_ms_to_ticks32(std::uint32_t ms) { return ms; }
void *ble_npl_event_get_arg(ble_npl_event *event) { return event->arg; }
esp_err_t esp_nimble_enable(void *task) {
    assert(ble_hs_cfg.sync_cb && ble_hs_cfg.reset_cb);
    world.calls.push_back("task");
    if (world.fail_task)
        return ESP_ERR_NO_MEM;
    world.host_task = reinterpret_cast<void (*)(void *)>(task);
    return ESP_OK;
}
void nimble_port_run() {}
void nimble_port_freertos_deinit() {}

int ble_gap_disc(std::uint8_t address, std::int32_t duration, const ble_gap_disc_params *params,
                 ble_gap_event_fn *function, void *argument) {
    assert(world.context == Context::host && world.locks_held == 0);
    assert(world.synced);
    assert(address == BLE_OWN_ADDR_PUBLIC && duration == BLE_HS_FOREVER);
    assert(params->passive && !params->filter_duplicates && !params->limited);
    assert(!params->disable_observer_mode && params->filter_policy == 0);
    assert(params->window >= 4 && params->window <= params->itvl);
    ++world.scan_calls;
    if (world.scanning)
        return BLE_HS_EALREADY;
    if (world.scan_result != 0)
        return world.scan_result;
    world.scanning = true;
    world.gap_function = function;
    world.gap_argument = argument;
    return 0;
}
int ble_gap_disc_active() { return world.scanning; }
int ble_hs_synced() { return world.synced; }

int main() {
    void (*const tests[])() = {
        begins_in_order_and_once,
        failed_begin_starts_no_task,
        filters_other_advertisements,
        parser_matches_the_probe,
        enforces_length_limits,
        full_queue_drops_the_new_sample,
        keeps_the_reception_time_and_clock,
        receive_waits_only_when_asked,
        sample_becomes_an_observation,
        delivers_every_repeat,
        scans_again_after_a_host_reset,
        waits_for_a_controller_that_does_not_answer,
        restarts_a_scan_that_ended,
        retries_a_scan_that_cannot_start,
        a_quiet_sensor_is_not_a_dead_host,
        a_dead_host_stops_the_heartbeat,
        a_scan_that_never_returns_is_a_stall,
        a_lost_timer_reads_as_a_dead_host,
    };
    // NimBLE and the receiver are process-wide, so each test gets its own process.
    int failed = 0;
    for (const auto test : tests) {
        const pid_t child = fork();
        if (child == 0) {
            test();
            _exit(0);
        }
        int result = 1;
        if (child < 0 || waitpid(child, &result, 0) != child || result != 0)
            ++failed;
    }
    std::printf("tests=%zu failed=%d\n", sizeof(tests) / sizeof(tests[0]), failed);
    return failed != 0;
}
