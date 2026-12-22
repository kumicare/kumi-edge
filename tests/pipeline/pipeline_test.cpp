#include "rig.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>

using namespace rig;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("%s:%d: %s\n", __func__, __LINE__, #condition);                            \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

test::Values capture_only() { return values().set(Field::Mode, std::string(1, '\x01')); }

bool has(const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
}

// id -> payload of everything pending, read through a separate Outbox object.
std::map<std::string, std::string> pending(World &world) {
    std::map<std::string, std::string> out;
    FakeFlash copy(world.flash.chip.size());
    copy.restore_bytes(world.flash.chip.bytes());
    Outbox outbox(copy, Outbox::Config{});
    if (outbox.open() != OutboxStatus::Ok)
        return out;
    ObservationView view;
    while (outbox.peek_pending(&view) == OutboxStatus::Ok) {
        const std::string id(view.id, view.id + view.id_len);
        out[id] = std::string(view.payload, view.payload + view.payload_len);
        if (outbox.mark_broker_acked(reinterpret_cast<const std::uint8_t *>(id.data()),
                                     id.size()) != OutboxStatus::Ok)
            break;
    }
    return out;
}

void test_start_order() {
    World world;
    Node node(world);
    node.boot();
    CHECK(node.status().capture == Capture::Running);
    // Counter first, then settings, then the route. Nothing random before the radio runs.
    const std::string &log = world.store.log;
    CHECK(log.find("write boot_a") < log.find("read active"));
    CHECK(log.find("read active") < log.find("write route"));
    CHECK(node.radio.starts == 1);
    CHECK(world.random.calls > 0 && node.random_without_radio == 0);
    CHECK(node.network_starts == 1);
    node.hear(0);
    node.tick();
    CHECK(has(pending(world).begin()->second, "\"bootCounter\":1,"));
    Node next(world);
    next.boot();
    next.hear(1);
    next.tick();
    CHECK(has(next.text(), "pending=2/16"));
}

void test_capture_only_never_starts_the_network() {
    World world(capture_only());
    Node node(world);
    node.boot();
    for (int i = 0; i < 5; ++i) {
        node.hear(i);
        node.tick(1000, 1000);
    }
    CHECK(node.status().stored == 5 && node.status().pending == 5);
    CHECK(node.network_starts == 0 && node.wifi.calls == 0 && node.clock.calls == 0);
    CHECK(node.mqtt.connects == 0 && node.mqtt.disconnects == 0);
    CHECK(world.broker.received.empty());
    CHECK(has(node.text(), "mode=capture_only capture=running"));
}

void test_missing_settings() {
    World world;
    world.store.remove("profile_0");
    world.store.remove("profile_1");
    world.store.remove("active");
    Node node(world);
    node.boot();
    node.hear(0);
    node.tick(100);
    CHECK(node.status().capture == Capture::NoSettings);
    CHECK(node.pipe->settings().missing.has(Field::SensorBindkey));
    CHECK(node.radio.starts == 0 && node.network_starts == 0 && node.status().pending == 0);
    CHECK(node.wifi.calls == 0 && node.mqtt.connects == 0);
    CHECK(node.watchdog.feeds > 0); // waiting for settings is not a hang
}

void test_store_and_counter_failures_stop_capture() {
    {
        World world;
        Node node(world);
        node.store_opens = settings::StoreStatus::NoFreePages;
        node.boot();
        node.hear(0);
        node.tick(200);
        CHECK(node.status().capture == Capture::NoBootCounter);
        CHECK(world.store.log.empty() && node.radio.starts == 0 && node.network_starts == 0);
        CHECK(has(node.text(), "store=no_free_pages"));
    }
    World world;
    {
        Node node(world);
        node.boot();
        node.hear(0);
        node.offline();
        node.tick();
    }
    CHECK(pending(world).size() == 1);
    world.store.drop_writes = "boot_b";
    Node node(world);
    node.boot();
    node.hear(1);
    node.tick(500);
    CHECK(node.status().capture == Capture::NoBootCounter);
    CHECK(node.radio.starts == 0 && node.status().stored == 0);
    // Older records carry a saved counter and may still go out.
    CHECK(world.broker.accepted.size() == 1 && node.status().pending == 0);
}

void test_offline_capture_and_recovery() {
    World world;
    Node node(world);
    node.offline();
    node.boot();
    for (int i = 0; i < 4; ++i) {
        node.hear(i);
        node.tick(50);
    }
    const auto before = pending(world);
    CHECK(before.size() == 4 && world.broker.received.empty());
    CHECK(node.mqtt.connects == 0);
    // The first copy of each record gets no PUBACK, so everything is sent again.
    world.broker.drop_puback = true;
    node.online();
    node.tick(3000);
    CHECK(!world.broker.received.empty() && node.status().pending == 4);
    CHECK(pending(world) == before);
    world.broker.drop_puback = false;
    node.tick(10000);
    CHECK(node.status().pending == 0);
    std::map<std::string, std::string> sent;
    for (const auto &message : world.broker.received) {
        CHECK(message.topic ==
              "care/observation/v1/home/home-one/gateway/gateway-one/device/door-one");
        CHECK(message.client_id == "client-one");
        const std::size_t at = message.payload.find("\"observationId\":\"") + 17;
        const auto known = sent.emplace(message.payload.substr(at, 36), message.payload);
        CHECK(known.first->second == message.payload);
    }
    CHECK(sent == before);
    CHECK(node.wifi.ssid == "synthetic-ssid-one");
    CHECK(node.wifi.password == "synthetic-wifi-secret-one");
}

void test_unsynced_clock() {
    World world;
    Node node(world);
    node.clock.answers = false;
    node.boot();
    node.hear(0);
    node.tick(3000);
    CHECK(node.status().wifi_ready && !node.status().clock_ready);
    CHECK(node.mqtt.connects == 0 && node.status().pending == 1);
    CHECK(has(node.text(), "wifi=1 clock=0"));

    node.clock.answers = true;
    for (int i = 0; i < 5000 && !node.status().clock_ready; ++i)
        node.tick();
    CHECK(node.status().clock_ready);
    node.hear(1);
    const Millis heard = node.clock.now;
    node.tick(500);
    CHECK(world.broker.accepted.size() == 2);
    // Synchronizing later does not date the earlier reception.
    CHECK(has(world.broker.accepted[0].payload, "\"observedAt\":null"));
    CHECK(has(world.broker.accepted[0].payload, "\"UNSYNCED\""));
    char utc[32];
    const unsigned second = static_cast<unsigned>(heard / 1000);
    std::snprintf(utc, sizeof(utc), "T00:%02u:%02u.", second / 60, second % 60);
    char early[32]; // whole seconds only, so up to 1 s early
    std::snprintf(early, sizeof(early), "T00:%02u:%02u.", (second - 1) / 60, (second - 1) % 60);
    const std::string &late = world.broker.accepted[1].payload;
    CHECK(has(late, "\"SYNCED\"") && (has(late, utc) || has(late, early)));
}

void test_lost_time_server() {
    World world;
    Node node(world);
    node.boot();
    node.tick(10);
    CHECK(node.status().clock_ready);
    node.clock.answers = false;
    node.tick(3600, 1000); // one hour: Connectivity drops the clock and cannot get it back
    node.tick(600, 1000);
    node.hear(0);
    node.tick(200);
    CHECK(world.broker.accepted.size() == 1);
    CHECK(has(world.broker.accepted[0].payload, "\"SYNCED\""));
    node.tick(3600, 1000);
    node.hear(1);
    node.tick(200);
    CHECK(world.broker.accepted.size() == 2);
    CHECK(has(world.broker.accepted[1].payload, "\"UNSYNCED\""));
}

void test_full_outbox() {
    World world;
    Node node(world);
    node.offline();
    node.boot();
    for (int i = 0; i < 16; ++i) {
        node.hear(i);
        node.tick();
    }
    const auto kept = pending(world);
    CHECK(kept.size() == 16);
    for (int copy = 0; copy < 5; ++copy) {
        for (int i = 16; i < 19; ++i) {
            node.hear(i);
            node.tick();
        }
    }
    CHECK(node.status().lost_full == 3); // three events, not fifteen
    CHECK(node.status().stored == 16);
    CHECK(has(node.text(), "pending=16/16") && has(node.text(), "lost_full=3"));
    CHECK(pending(world) == kept);

    node.online();
    node.tick(6000);
    CHECK(node.status().pending == 0 && world.broker.accepted.size() == 16);
    CHECK(node.status().lost_full == 3);
}

void test_repeat_rescues_a_lost_frame() {
    World world;
    Node node(world);
    node.offline();
    node.boot();
    for (int i = 0; i < 17; ++i) {
        node.hear(i);
        node.tick();
    }
    CHECK(node.status().lost_full == 1);
    node.online();
    for (int i = 0; i < 1000 && node.status().pending == 16; ++i) {
        node.hear(16);
        node.tick(1, 100);
    }
    node.hear(16);
    node.tick(300);
    CHECK(node.status().lost_full == 0 && node.status().stored == 17);
    CHECK(world.broker.accepted.size() == 17);
    // The refused try used a sequence number, so the gap stays visible.
    CHECK(has(world.broker.accepted[16].payload, "\"sequence\":18,"));
}

void test_repeated_advertisements() {
    World world(capture_only());
    Node node(world);
    node.boot();
    for (int i = 0; i < 50; ++i) {
        node.hear(0, -60 - i % 5);
        node.tick(1, 2000); // longer in total than the window
    }
    CHECK(node.status().stored == 1 && node.status().repeats == 49);
    node.hear(2); // same state, next counter
    node.tick();
    CHECK(node.status().stored == 2);
    // After the window the same bytes can be a new event of a sensor that was reset.
    node.tick(61, 1000);
    node.hear(0);
    node.tick();
    CHECK(node.status().stored == 3);
    // More frames than the filter remembers: the oldest are forgotten, never a wrong match.
    for (int i = 3; i < 12; ++i) {
        node.hear(i);
        node.tick();
    }
    node.hear(3);
    node.hear(11);
    node.tick(2);
    CHECK(node.status().stored == 13 && node.status().repeats == 50);
}

void test_synthetic_stays_synthetic() {
    World world(capture_only());
    Node node(world);
    CHECK(!node.pipe->inject_synthetic(kFrames[0], kFrameLen, -50));
    node.boot();
    CHECK(node.pipe->inject_synthetic(kFrames[0], kFrameLen, -50));
    CHECK(node.pipe->inject_synthetic(kFrames[0], kFrameLen, -50));
    CHECK(node.status().stored == 1 && node.status().repeats == 1);
    auto records = pending(world);
    CHECK(has(records.begin()->second, "\"SYNTHETIC_OBSERVATION\""));
    CHECK(!has(records.begin()->second, "XIAOMI_BLE"));
    // Test data does not prove that the sensor is alive.
    CHECK(node.pipe->health().snapshot().sensor == device::SensorFreshness::unknown);
    // It must not hide the real event with the same bytes either.
    node.hear(0);
    node.tick();
    CHECK(node.status().stored == 2);
    CHECK(node.pipe->health().snapshot().sensor == device::SensorFreshness::fresh);
    records = pending(world);
    int real = 0;
    for (const auto &record : records)
        real += has(record.second, "\"XIAOMI_BLE\"");
    CHECK(records.size() == 2 && real == 1);
    CHECK(!node.pipe->inject_synthetic(nullptr, 5, -50));
    CHECK(!node.pipe->inject_synthetic(kFrames[0], kMaxFrameLen + 1, -50));
    CHECK(!node.pipe->inject_synthetic(kFrames[0], kFrameLen, 200));
}

void test_other_frames_are_ignored() {
    World world(capture_only());
    Node node(world);
    node.boot();
    std::uint8_t bad[kFrameLen];
    std::memcpy(bad, kFrames[0], kFrameLen);
    bad[kFrameLen - 1] ^= 1;
    node.radio.hear(bad, kFrameLen, node.clock.now);
    node.radio.hear(kFrames[0], 5, node.clock.now);
    node.tick();
    CHECK(node.status().ignored == 2 && node.status().auth_failed == 1);
    CHECK(node.status().stored == 0);
    CHECK(node.pipe->health().snapshot().sensor == device::SensorFreshness::unknown);
    // A bad frame is not remembered, and the genuine one is stored.
    node.hear(0);
    node.tick();
    CHECK(node.status().stored == 1);
}

void test_failed_writes_keep_the_record() {
    for (const std::size_t torn : {0u, 1u, 40u, 1023u}) {
        for (int failures = 1; failures <= 4; ++failures) {
            World world(capture_only());
            Node node(world);
            node.boot();
            node.hear(0);
            node.tick();
            world.flash.torn = torn;
            world.flash.fail_changes = failures;
            node.hear(1);
            node.hear(2);
            node.tick();
            CHECK(node.status().waiting && node.status().outbox == OutboxStatus::StorageError);
            CHECK(has(node.text(), "waiting=1") && !has(node.text(), "storage_faults=0"));
            node.tick(1000);
            CHECK(node.status().stored == 3 && !node.status().waiting);
            CHECK(node.status().pending == 3 && node.status().record_errors == 0);
            const auto stored = pending(world);
            CHECK(stored.size() == 3);
            for (int i = 1; i <= 3; ++i) { // no new record was made for a retry
                int found = 0;
                for (const auto &record : stored)
                    found += has(record.second, "\"sequence\":" + std::to_string(i) + ",");
                CHECK(found == 1);
            }
        }
    }
}

void test_unreadable_flash_is_never_erased() {
    World world(capture_only());
    {
        Node node(world);
        node.boot();
        for (int i = 0; i < 3; ++i) {
            node.hear(i);
            node.tick();
        }
    }
    const auto before = pending(world);
    CHECK(before.size() == 3);
    // Both headers and the first scan unreadable: a bare Outbox would format the bank.
    for (int failures = 1; failures < 12; ++failures) {
        const std::uint32_t erases = world.flash.chip.erase_ops();
        Node node(world);
        world.flash.fail_reads = failures;
        node.boot();
        CHECK(node.status().capture == Capture::NoOutbox);
        node.tick(3000);
        CHECK(world.flash.chip.erase_ops() == erases);
        CHECK(node.status().capture == Capture::Running && node.status().pending == 3);
        CHECK(pending(world) == before);
    }
}

void test_failed_ack_does_not_damage_the_next_record() {
    World world;
    Node node(world);
    node.boot();
    node.tick(20);
    CHECK(node.status().publisher.state == fake::State::Connected);
    world.flash.torn = 500;
    node.hear(0);
    node.tick(1); // stored and published
    CHECK(node.status().pending == 1);
    world.flash.fail_changes = 1;
    node.tick(2); // the PUBACK cannot be saved, and half a slot is written
    CHECK(node.status().publisher.fault == fake::Fault::OutboxWriteFailed);
    node.hear(1);
    node.tick(300);
    CHECK(node.status().pending == 2);
    CHECK(pending(world).size() == 2);
    node.tick(4000);
    CHECK(node.status().pending == 0);
    CHECK(world.broker.accepted.size() == 3); // the first one twice, same bytes
    CHECK(world.broker.accepted[0].payload == world.broker.accepted[1].payload);
}

void test_older_bank_is_not_used_after_a_read_error() {
    World world;
    {
        Node node(world);
        node.boot();
        // Until the first bank is in use again, with an older copy in the second one.
        for (int i = 0; world.flash.chip.erase_ops() < 48; ++i) {
            CHECK(i < 500);
            node.hear(i % kFrameCount);
            node.tick(20);
        }
        node.offline();
        node.tick();
        node.hear(0);
        node.hear(1);
        node.tick(2);
    }
    const auto before = pending(world);
    CHECK(before.size() == 2);
    Node node(world);
    node.offline();
    world.flash.fail_reads = 1; // the header of the newer bank
    node.boot();
    CHECK(node.status().capture == Capture::NoOutbox);
    node.tick(200);
    CHECK(node.status().pending == 2 && pending(world) == before);
}

void test_ack_is_not_written_over_a_failed_record() {
    World world;
    Node node(world);
    node.boot();
    node.tick(20);
    node.hear(0);
    node.tick(); // published, and the PUBACK is waiting
    CHECK(world.broker.received.size() == 1);
    world.flash.fail_changes = 1;
    world.flash.torn = 500;
    node.hear(1);
    node.tick();
    // The rest of that slot is dirty, so the acknowledgement must not claim to be saved.
    CHECK(node.status().publisher.acked == 0);
    CHECK(node.status().publisher.fault == fake::Fault::OutboxWriteFailed);
    node.tick(4000);
    CHECK(node.status().pending == 0 && node.status().stored == 2);
}

void test_power_loss_around_puback() {
    World world;
    std::map<std::string, std::string> before;
    { // before the PUBACK
        Node node(world);
        world.broker.drop_puback = true;
        node.boot();
        node.hear(0);
        node.tick(50);
        CHECK(world.broker.received.size() == 1);
        before = pending(world);
        CHECK(before.size() == 1);
    }
    world.broker.drop_puback = false;
    { // the PUBACK arrived, but power goes while it is being saved
        Node node(world);
        node.boot();
        for (int i = 0; i < 1000 && world.broker.received.size() == 1; ++i)
            node.tick();
        CHECK(world.broker.received.size() == 2);
        world.flash.cut_at = world.flash.changes;
        bool cut = false;
        try {
            node.tick();
        } catch (const PowerLoss &) {
            cut = true;
        }
        CHECK(cut);
        world.flash.cut_at = -1;
        CHECK(pending(world) == before);
    }
    { // after it was saved
        Node node(world);
        node.boot();
        node.tick(500);
        CHECK(node.status().pending == 0);
    }
    CHECK(world.broker.received.size() == 3);
    for (const auto &message : world.broker.received)
        CHECK(message.payload == before.begin()->second);
    Node node(world);
    node.boot();
    node.tick(500);
    CHECK(world.broker.received.size() == 3); // not sent again
}

// Cuts power at every flash change and every store call of a busy run with outages.
void test_power_loss_anywhere() {
    const auto run = [](const std::function<void(World &)> &arm) {
        World world;
        // Only a few free slots are left, so that the run includes a compaction.
        {
            Node node(world);
            node.boot();
            for (int i = 0; i < 24; ++i) {
                node.hear(i);
                node.tick(10);
            }
        }
        world.broker.received.clear();
        std::map<std::string, std::string> promised = pending(world);
        world.flash.changes = 0;
        arm(world);
        bool cut = false;
        for (int boot = 0; boot < 3; ++boot) {
            Node node(world);
            try {
                node.boot();
                for (int i = 0; i < 12; ++i) {
                    if (i % 4 == 2)
                        node.offline();
                    if (i % 4 == 0)
                        node.online();
                    const std::uint32_t stored = node.status().stored;
                    node.hear(24 + (boot * 12 + i) % 36);
                    node.tick(1);
                    if (node.status().stored != stored)
                        for (const auto &record : pending(world))
                            promised.insert(record);
                    node.tick(100);
                }
            } catch (const PowerLoss &) {
                cut = true;
                world.flash.cut_at = -1;
                world.store.reboot();
            }
        }
        world.flash.cut_at = -1;
        world.store.arm(test::Inject::None, 0);
        Node node(world);
        node.boot();
        node.tick(5000);
        CHECK(node.status().pending == 0 && node.status().route == Route::Ok);
        std::map<std::string, std::string> delivered;
        for (const auto &message : world.broker.received) {
            const std::size_t at = message.payload.find("\"observationId\":\"") + 17;
            const auto known = delivered.emplace(message.payload.substr(at, 36), message.payload);
            CHECK(known.first->second == message.payload);
        }
        for (const auto &record : promised)
            CHECK(delivered.count(record.first) == 1 && delivered[record.first] == record.second);
        CHECK(promised.size() >= 12);
        return cut;
    };
    int cuts = 0;
    for (int at = 0;; ++at, ++cuts) {
        if (!run([&](World &world) {
                world.flash.cut_at = at;
                world.flash.torn = static_cast<std::size_t>(at % 3) * 511;
            }))
            break;
    }
    CHECK(cuts > 100);
    for (const auto kind : {test::Inject::CutBefore, test::Inject::CutAfter}) {
        cuts = 0;
        for (int at = 0;; ++at, ++cuts) {
            if (!run([&](World &world) { world.store.arm(kind, at); }))
                break;
        }
        CHECK(cuts > 5);
    }
}

void test_changed_route_holds_the_records() {
    const Field route_fields[] = {Field::GatewayId, Field::HomeId, Field::DeviceId,
                                  Field::MqttHost};
    for (const Field field : route_fields) {
        World world;
        {
            Node node(world);
            node.offline();
            node.boot();
            node.hear(0);
            node.tick();
        }
        const auto before = pending(world);
        CHECK(before.size() == 1);
        world.set(values().set(field, "other"));
        {
            Node node(world);
            node.boot();
            node.hear(1);
            node.tick(5000);
            CHECK(node.status().route == Route::Changed);
            CHECK(node.status().capture == Capture::RouteHeld);
            CHECK(node.mqtt.connects == 0 && world.broker.received.empty());
            CHECK(node.status().stored == 0);
            CHECK(has(node.text(), "capture=route_held route=changed"));
        }
        CHECK(pending(world) == before);
        { // the old settings deliver them
            world.set(values());
            Node node(world);
            node.boot();
            node.tick(500);
            CHECK(world.broker.accepted.size() == 1);
            CHECK(world.broker.accepted[0].payload == before.begin()->second);
        }
        // With nothing pending the new route is accepted.
        world.set(values().set(field, "other"));
        Node node(world);
        node.boot();
        node.hear(1);
        node.tick(500);
        CHECK(node.status().route == Route::Ok && world.broker.accepted.size() == 2);
    }
}

void test_other_settings_keep_the_route() {
    World world(capture_only());
    {
        Node node(world);
        node.boot();
        node.hear(0);
        node.tick();
    }
    world.set(values()
                  .set(Field::WifiSsid, "new-ssid")
                  .set(Field::WifiPassword, "new-wifi-password")
                  .set(Field::MqttPassword, "new-password")
                  .set(Field::CaPem, test::pem("NEW-CA")));
    Node node(world);
    node.boot();
    node.tick(500);
    CHECK(world.broker.accepted.size() == 1);
}

void test_route_storage() {
    World world;
    world.store.drop_writes = "route";
    {
        Node node(world);
        node.boot();
        node.hear(0);
        node.tick(500);
        // Without a saved route no record may exist.
        CHECK(node.status().route == Route::StoreFailed && node.status().stored == 0);
        CHECK(node.mqtt.connects == 0);
        world.store.drop_writes = "";
        node.offline();
        node.tick(300);
        CHECK(node.status().route == Route::Ok && node.status().stored == 1);
    }
    world.store.remove("route"); // for example a replaced NVS partition
    Node node(world);
    node.boot();
    node.tick(1000);
    CHECK(node.status().route == Route::Unknown && node.mqtt.connects == 0);
    CHECK(pending(world).size() == 1);
}

void test_stalled_record_is_visible_and_kept() {
    World world;
    world.broker.puback_reason = 0x87;
    Node node(world);
    node.boot();
    node.hear(0);
    node.hear(1);
    node.tick(12000);
    const pipeline::Status status = node.status();
    CHECK(status.publisher.record_stalled && status.pending == 2);
    CHECK(status.publisher.record_sequence == 1);
    CHECK(has(node.text(), "record_stalled=1 record_sequence=1 "));
    CHECK(has(node.text(), "mqtt_fault=publish_denied mqtt_reason=135"));
    world.broker.puback_reason = 0;
    node.tick(4000);
    CHECK(node.status().pending == 0 && !node.status().publisher.record_stalled);
}

void test_scanner_health_and_watchdog() {
    World world(capture_only());
    Node node(world);
    node.boot();
    node.tick(300, 1000); // silent sensor, living radio
    int feeds = node.watchdog.feeds;
    node.tick(10);
    CHECK(node.watchdog.feeds == feeds + 10);
    // Advertisements do not prove that the host task lives, only its own beats do.
    node.radio.alive = false;
    node.tick(16, 1000);
    feeds = node.watchdog.feeds;
    node.hear(0);
    node.tick(10);
    CHECK(node.watchdog.feeds == feeds);
    CHECK(node.pipe->health().snapshot().scanner == device::ScannerHealth::stalled);
    node.radio.alive = true;
    node.radio.state.scanning = false; // host alive, scan stopped
    node.tick(10);
    CHECK(node.watchdog.feeds == feeds);
    node.radio.state.scanning = true;
    node.tick(10);
    CHECK(node.watchdog.feeds > feeds);

    Node broken(world);
    broken.radio.works = false;
    broken.boot();
    broken.tick(20, 1000);
    CHECK(broken.radio.starts == 1 && broken.status().capture == Capture::RadioFailed);
    CHECK(broken.random_without_radio == 0);
    feeds = broken.watchdog.feeds;
    broken.tick(10);
    CHECK(broken.watchdog.feeds == feeds);
}

void test_work_per_tick_is_bounded() {
    World world(capture_only());
    Node node(world);
    node.boot();
    const std::uint8_t noise[20] = {};
    for (int i = 0; i < 10; ++i)
        node.radio.hear(noise, sizeof(noise), node.clock.now);
    const int pops = node.radio.pops;
    node.tick();
    CHECK(node.radio.pops == pops + Pipeline::kSamplesPerTick);
    node.tick(3);
    for (int i = 0; i < 3; ++i)
        node.hear(i);
    node.tick();
    CHECK(node.status().stored == 1);
    node.tick(2);
    CHECK(node.status().stored == 3);
    // Also when the first of them had to wait for the storage.
    world.flash.fail_changes = 1;
    node.hear(5);
    node.hear(6);
    node.tick();
    CHECK(node.status().waiting);
    while (node.status().waiting)
        node.tick();
    CHECK(node.status().stored == 4);
    node.tick();
    CHECK(node.status().stored == 5);
    for (int i = 0; i < 40; ++i)
        node.hear(4);
    node.tick();
    CHECK(node.status().radio_dropped == 8 && has(node.text(), "radio_dropped=8"));
}

void test_network_and_random_retry() {
    World world;
    Node node(world);
    node.network_works = false;
    world.random.fail = true;
    node.boot();
    node.tick(50);
    CHECK(node.network_starts == 1 && node.wifi.calls == 0 && node.mqtt.connects == 0);
    CHECK(node.status().capture == Capture::RandomFailed);
    node.network_works = true;
    world.random.fail = false;
    node.hear(0);
    node.tick(500);
    CHECK(node.network_starts == 2 && world.broker.accepted.size() == 1);
    CHECK(node.radio.starts == 1);

    world.random.fail = true;
    node.hear(1);
    node.tick();
    CHECK(node.status().record_errors == 1 && !node.status().waiting);
    world.random.fail = false;
    node.hear(1); // the repeat makes up for it
    node.tick(50);
    CHECK(world.broker.accepted.size() == 2);
}

void test_stop_capture() {
    World world(capture_only());
    Node node(world);
    node.boot();
    node.hear(0);
    node.tick();
    node.pipe->stop_capture();
    node.hear(1);
    node.tick(200);
    CHECK(node.status().stored == 1 && node.status().capture == Capture::Stopped);
    CHECK(!node.pipe->inject_synthetic(kFrames[2], kFrameLen, -50));
}

void test_report_is_redacted_and_fits() {
    test::Values v = values();
    World world(v);
    Node node(world);
    int due = 0;
    node.start();
    std::string all;
    for (int i = 0; i < 1000; ++i) {
        node.clock.now += 20;
        if (i % 50 == 0)
            node.hear(i / 50);
        due += node.pipe->tick();
        all += node.text();
    }
    CHECK(due == 4); // every 5 s
    for (const auto &item : v.map) {
        if (item.second.size() > 2)
            CHECK(!has(all, item.second));
    }
    CHECK(!has(all, "observationId"));

    pipeline::Status worst;
    worst.capture = Capture::NoBootCounter;
    worst.route = Route::StoreFailed;
    worst.settings = settings::ProfileStatus::UnsupportedVersion;
    worst.store = settings::StoreStatus::NewVersionFound;
    worst.boot_counter = settings::BootCounterStatus::WriteFailed;
    worst.outbox = OutboxStatus::InvalidArgument;
    worst.mode = settings::Mode::CaptureOnly;
    worst.link_fault = connectivity::LinkFault::bad_credentials;
    worst.pending = worst.capacity = 0xFFFFFFFF;
    for (std::uint32_t *counter :
         {&worst.outbox_damaged, &worst.outbox_dropped, &worst.stored, &worst.repeats,
          &worst.ignored, &worst.auth_failed, &worst.lost_full, &worst.record_errors,
          &worst.radio_dropped, &worst.storage_faults, &worst.publisher.record_failures,
          &worst.publisher.acked, &worst.publisher.retries, &worst.publisher.rejected})
        *counter = 0xFFFFFFFF;
    worst.publisher.state = fake::State::AwaitingPuback;
    worst.publisher.fault = fake::Fault::OutboxWriteFailed;
    worst.publisher.config_error = fake::ConfigError::IncompleteClientCertificate;
    worst.publisher.reason_code = 255;
    worst.publisher.record_sequence = UINT64_MAX;
    char text[kStatusTextMax];
    CHECK(format_status(worst, text, sizeof(text)));
    CHECK(!format_status(worst, text, 100) && text[0] == '\0');
}

// Two boards hear the same frames. Python checks the records against the contract.
void print_two_gateways() {
    test::Values second = values();
    second[Field::GatewayId] = "gateway-two";
    second[Field::MqttClientId] = "client-two";
    World a;
    World b(second, 101);
    Node first(a);
    Node other(b);
    first.boot();
    other.boot();
    for (int i = 0; i < 6; ++i) {
        for (Node *node : {&first, &other}) {
            for (int copy = 0; copy < 3; ++copy)
                node->hear(i, node == &first ? -50 : -80);
            node->tick(100);
        }
    }
    for (World *world : {&a, &b})
        for (const auto &message : world->broker.accepted)
            std::printf("%s %s\n", message.topic.c_str(), message.payload.c_str());
}

} // namespace

int main(int argc, char **) {
    if (argc > 1) {
        print_two_gateways();
        return 0;
    }
    test_start_order();
    test_capture_only_never_starts_the_network();
    test_missing_settings();
    test_store_and_counter_failures_stop_capture();
    test_offline_capture_and_recovery();
    test_unsynced_clock();
    test_lost_time_server();
    test_full_outbox();
    test_repeat_rescues_a_lost_frame();
    test_repeated_advertisements();
    test_synthetic_stays_synthetic();
    test_other_frames_are_ignored();
    test_failed_writes_keep_the_record();
    test_unreadable_flash_is_never_erased();
    test_failed_ack_does_not_damage_the_next_record();
    test_older_bank_is_not_used_after_a_read_error();
    test_ack_is_not_written_over_a_failed_record();
    test_power_loss_around_puback();
    test_power_loss_anywhere();
    test_changed_route_holds_the_records();
    test_other_settings_keep_the_route();
    test_route_storage();
    test_stalled_record_is_visible_and_kept();
    test_scanner_health_and_watchdog();
    test_work_per_tick_is_bounded();
    test_network_and_random_retry();
    test_stop_capture();
    test_report_is_redacted_and_fits();
}
