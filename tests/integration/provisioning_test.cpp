// The serial settings exchange of the main app, with the merged pipeline and settings
// components on the simulated board of tests/pipeline.
#include "../pipeline/rig.hpp"
#include "provisioning.hpp"
#include "safe_start.hpp"

#include <cstdio>
#include <cstdlib>

using namespace rig;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("%s:%d: %s\n", __func__, __LINE__, #condition);                            \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr std::size_t kBytesPerTick = 230;  // 20 ms at 115200 baud
constexpr std::size_t kDriverBuffer = 2048; // as in main.cpp
constexpr char kReady[] = "\r\nkumi-prov ready version=1 target=esp32\r\n";

struct Port final : edge::SerialPort {
    std::deque<std::uint8_t> wire; // sent and not yet arrived
    std::deque<std::uint8_t> in;   // in the UART driver, which drops what does not fit
    std::string out;
    void arrive() {
        for (std::size_t i = 0; i < kBytesPerTick && !wire.empty(); ++i) {
            if (in.size() < kDriverBuffer)
                in.push_back(wire.front());
            wire.pop_front();
        }
    }
    std::size_t read(std::uint8_t *data, std::size_t capacity) override {
        std::size_t len = 0;
        for (; len < capacity && !in.empty(); ++len) {
            data[len] = in.front();
            in.pop_front();
        }
        return len;
    }
    void write(const char *text, std::size_t len) override { out.append(text, len); }
};

// One boot of the app: the loop in main.cpp without its log output.
struct App {
    Node node;
    Port port;
    edge::PipelineRecorder recorder{*node.pipe};
    edge::Provisioning provisioning;
    bool restarted = false;

    explicit App(World &world)
        : node(world), provisioning(port, recorder, world.store, node.sha256, node.scratch,
                                    settings::BoardTarget::esp32) {
        node.start();
    }
    void tick(int count = 1) {
        for (int i = 0; i < count && !restarted; ++i) {
            node.tick();
            port.arrive();
            restarted = provisioning.tick(node.clock.now);
        }
    }
    void send(const test::Bytes &bytes) {
        port.wire.insert(port.wire.end(), bytes.begin(), bytes.end());
    }
    // Returns the text after the checksum, or "" without exactly one result.
    std::string request(const test::Bytes &image) {
        port.out.clear();
        send(image);
        tick(200);
        return result(port.out, image);
    }
    static std::string result(const std::string &out, const test::Bytes &image) {
        char expected[40];
        std::snprintf(expected, sizeof(expected), "\r\nkumi-prov result crc=%02x%02x%02x%02x ",
                      image[7], image[8], image[9], image[10]);
        const std::size_t at = out.find(expected);
        if (at == std::string::npos || out.find("result") != out.rfind("result"))
            return "";
        const std::size_t start = at + std::strlen(expected);
        return out.substr(start, out.find("\r\n", start) - start);
    }
};

test::Values capture_only() { return values().set(Field::Mode, std::string(1, '\x01')); }
test::Values other_network() {
    return values()
        .set(Field::WifiSsid, "new-ssid")
        .set(Field::WifiPassword, "new-wifi-password")
        .set(Field::MqttPassword, "new-mqtt-password");
}

bool has(const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
}
int count(const std::string &text, const std::string &part) {
    int found = 0;
    for (std::size_t at = 0; (at = text.find(part, at)) != std::string::npos; at += part.size())
        ++found;
    return found;
}
using Saved = std::map<std::string, test::Bytes>;
Saved saved(const World &world) {
    Saved out;
    for (const auto &item : world.store.flash)
        out[item.first] = item.second.bytes;
    return out;
}
std::vector<std::string> pending(World &world) {
    FakeFlash copy(world.flash.chip.size());
    copy.restore_bytes(world.flash.chip.bytes());
    Outbox outbox(copy, Outbox::Config{});
    CHECK(outbox.open() == OutboxStatus::Ok);
    std::vector<std::string> out;
    ObservationView view;
    while (outbox.peek_pending(&view) == OutboxStatus::Ok) {
        out.emplace_back(view.payload, view.payload + view.payload_len);
        const std::string id(view.id, view.id + view.id_len);
        CHECK(outbox.mark_broker_acked(reinterpret_cast<const std::uint8_t *>(id.data()),
                                       id.size()) == OutboxStatus::Ok);
    }
    return out;
}
std::vector<std::string> delivered(const World &world) {
    std::vector<std::string> out;
    for (const auto &message : world.broker.accepted)
        out.push_back(message.payload);
    return out;
}
void forget_settings(World &world) {
    for (const char *key : {"active", "profile_0", "profile_1"})
        world.store.remove(key);
}

void test_announcement() {
    World world;
    App app(world);
    app.tick(99); // 1.98 s
    CHECK(app.port.out.empty());
    app.tick(2);
    CHECK(app.port.out == kReady);
    app.tick(500);
    CHECK(count(app.port.out, kReady) == 11);
    // Any input makes it wait until an older request must have timed out.
    app.port.out.clear();
    for (int i = 0; i < 300; ++i) {
        app.send({'x'});
        app.tick();
    }
    CHECK(app.port.out.empty());
    app.tick(99);
    CHECK(app.port.out.empty());
    app.tick(2);
    CHECK(app.port.out == kReady);
}

void test_blank_board() {
    World world;
    world.store.flash.clear();
    world.store.cache.clear();
    {
        App app(world);
        app.tick(150);
        CHECK(app.node.status().capture == Capture::NoSettings);
        CHECK(app.node.radio.starts == 0 && has(app.port.out, kReady));
        // Without settings only the boot counter is stored.
        CHECK(saved(world).size() == 2 && world.store.flash.count("boot_a") == 1 &&
              world.store.flash.count("boot_b") == 1);
        CHECK(app.request(values().image()) == "profile=ok store=ok");
        CHECK(app.restarted);
        for (const auto &item : values().map)
            CHECK(item.second.size() < 5 || !has(app.port.out, item.second));
    }
    App app(world);
    app.node.hear(0);
    app.tick(100);
    CHECK(app.node.status().capture == Capture::Running && delivered(world).size() == 1);
}

void test_same_route_keeps_the_records() {
    World world(capture_only());
    std::vector<std::string> before;
    {
        App app(world);
        for (int i = 0; i < 3; ++i) {
            app.node.hear(i);
            app.tick(20);
        }
        CHECK(app.node.wifi.calls == 0 && app.node.mqtt.connects == 0);
        // Ten frames wait in the radio queue when the request is complete.
        test::Bytes image = other_network().image();
        const std::uint8_t last = image.back();
        image.pop_back();
        app.send(image);
        app.tick(50);
        for (int i = 3; i < 13; ++i)
            app.node.hear(i);
        app.send({last});
        app.tick(200);
        CHECK(app.restarted && has(app.port.out, "profile=ok store=ok"));
        CHECK(app.node.status().stored == 13 && app.node.radio.queue.empty());
        before = pending(world);
        CHECK(before.size() == 13);
    }
    App app(world); // now in lab_network mode
    app.tick(1000);
    CHECK(delivered(world) == before);
    CHECK(app.node.wifi.ssid == "new-ssid");
}

void test_other_route_is_refused_while_records_wait() {
    for (const Field field : {Field::GatewayId, Field::HomeId, Field::DeviceId, Field::MqttHost}) {
        World world;
        App app(world);
        app.node.offline();
        app.node.hear(0);
        app.tick(20);
        const Saved before = saved(world);
        CHECK(app.request(values().set(field, "other").image()) == "refused=outbox_pending");
        CHECK(!app.restarted && saved(world) == before);
        // Capture goes on, and so does the announcement.
        app.node.hear(1);
        app.tick(150);
        CHECK(app.node.status().stored == 2 && has(app.port.out, kReady));
        app.node.online();
        app.tick(1000);
        CHECK(app.node.status().pending == 0);
        CHECK(app.request(values().set(field, "other").image()) == "profile=ok store=ok");
        CHECK(app.restarted);
    }
}

// The route fingerprint exists twice. With a record stored, the pipeline has saved its own,
// and the same settings are accepted only if the copy in Provisioning gives the same value.
void test_both_route_fingerprints_agree() {
    const auto check = [](test::Values v) {
        v.set(Field::SensorBindkey, std::string(reinterpret_cast<const char *>(kKey), 16));
        World world(v);
        App app(world);
        app.node.offline();
        app.node.hear(0);
        app.tick(20);
        CHECK(app.node.status().pending == 1 && world.store.flash.count("route") == 1);
        CHECK(app.request(v.image()) == "profile=ok store=ok");
    };
    check(values());
    check(test::largest_values());
    for (const Field field : {Field::GatewayId, Field::HomeId, Field::DeviceId, Field::MqttHost})
        check(values().set(field, "x"));
}

struct Safe {
    World &world;
    HostSha256 sha256;
    settings::ImageBuffer image;
    Port port;
    edge::SafeStart start;
    Millis now = 300;
    using Step = edge::SafeStart::Step;
    explicit Safe(World &w)
        : world(w), start(port, w.flash, w.store, sha256, image, settings::BoardTarget::esp32) {}
    Step tick(Millis ms) {
        Step step = Step::Wait;
        for (const Millis end = now + ms; now < end && step == Step::Wait; now += 20) {
            port.arrive();
            step = start.tick(now);
        }
        return step;
    }
    Step request(const test::Bytes &bytes) {
        port.out.clear();
        port.wire.insert(port.wire.end(), bytes.begin(), bytes.end());
        return tick(4000);
    }
};

// The first 30 s after a crash. No pipeline exists, so nothing can start the radio.
void test_safe_start() {
    using Step = Safe::Step;
    World world(capture_only());
    {
        App app(world);
        app.node.hear(0);
        app.tick(20);
    }
    const Saved before = saved(world);
    const test::Bytes outbox = world.flash.chip.bytes();
    const int changes = world.flash.changes;
    {
        Safe safe(world);
        CHECK(safe.tick(29980) == Step::Wait);
        CHECK(count(safe.port.out, kReady) == 28);
        CHECK(safe.tick(100) == Step::Start);
    }
    const test::Bytes other = values().set(Field::HomeId, "other").image();
    {
        Safe safe(world);
        CHECK(safe.request(other) == Step::Wait);
        CHECK(App::result(safe.port.out, other) == "refused=outbox_pending");
        // Noise makes it wait longer, but not for ever.
        while (safe.now < 59000) {
            safe.port.wire.push_back('x');
            CHECK(safe.tick(1000) == Step::Wait);
        }
        safe.port.wire.push_back('x');
        CHECK(safe.tick(2000) == Step::Start);
    }
    {
        // A request just before the end is still answered.
        Safe safe(world);
        CHECK(safe.tick(29500) == Step::Wait);
        CHECK(safe.request(other) == Step::Wait || has(safe.port.out, "result"));
        CHECK(App::result(safe.port.out, other) == "refused=outbox_pending");
    }
    {
        // Unreadable at first, then readable again.
        Safe safe(world);
        world.flash.fail_reads = 1 << 30;
        CHECK(safe.request(values().image()) == Step::Wait);
        CHECK(App::result(safe.port.out, values().image()) == "refused=outbox_unknown");
        world.flash.fail_reads = 0;
        CHECK(safe.tick(3000) == Step::Wait);
        // Up to here nothing was written.
        CHECK(world.flash.changes == changes && world.flash.chip.bytes() == outbox);
        CHECK(saved(world) == before);
        CHECK(safe.request(values().image()) == Step::Restart);
        CHECK(App::result(safe.port.out, values().image()) == "profile=ok store=ok");
        CHECK(world.flash.chip.bytes() == outbox);
    }
    const auto records = pending(world);
    App app(world); // now in lab_network mode
    app.tick(1000);
    CHECK(records.size() == 1 && delivered(world) == records);
}

// Frames that are still in the radio queue count as well.
void test_queued_frames_block_another_route() {
    World world(capture_only());
    App app(world);
    app.tick(20);
    test::Bytes image = values().set(Field::GatewayId, "other").image();
    app.send(image);
    app.tick(static_cast<int>(image.size() / kBytesPerTick));
    for (int i = 0; i < 6; ++i)
        app.node.hear(i);
    app.tick(200);
    CHECK(has(app.port.out, "refused=outbox_pending") && app.node.status().pending == 6);
}

void test_old_route_can_return() {
    World world(capture_only());
    {
        App app(world);
        app.node.hear(0);
        app.tick(20);
    }
    const auto before = pending(world);
    world.set(values().set(Field::HomeId, "other")); // for example by other firmware
    {
        App app(world);
        app.tick(20);
        CHECK(app.node.status().route == Route::Changed);
        CHECK(app.request(values().set(Field::HomeId, "third").image()) ==
              "refused=outbox_pending");
        CHECK(app.request(values().set(Field::HomeId, "other").image()) ==
              "refused=outbox_pending");
        CHECK(app.request(values().image()) == "profile=ok store=ok" && app.restarted);
    }
    App app(world);
    app.tick(500);
    CHECK(delivered(world) == before);
}

void test_damaged_settings_can_be_replaced() {
    for (const bool same_route : {true, false}) {
        World world(capture_only());
        {
            App app(world);
            app.node.hear(0);
            app.tick(20);
        }
        world.store.flash["profile_0"].bytes[40] ^= 1;
        world.store.reboot();
        App app(world);
        app.tick(150);
        CHECK(app.node.pipe->settings().status == settings::ProfileStatus::Corrupt);
        CHECK(app.node.status().capture == Capture::NoSettings && has(app.port.out, kReady));
        CHECK(app.node.status().pending == 1);
        if (same_route) {
            CHECK(app.request(values().image()) == "profile=ok store=ok" && app.restarted);
        } else {
            CHECK(app.request(values().set(Field::DeviceId, "x").image()) ==
                  "refused=outbox_pending");
        }
    }
    World world(capture_only());
    {
        App app(world);
        app.node.hear(0);
        app.tick(20);
    }
    forget_settings(world);
    world.store.remove("route"); // nobody knows where the record belongs
    App app(world);
    app.tick(20);
    CHECK(app.request(values().image()) == "refused=outbox_pending");
}

void test_unknown_outbox_state_is_refused() {
    {
        World world;
        App app(world);
        world.flash.fail_reads = 1 << 30;
        world.flash.fail_changes = 1 << 30;
        app.node.offline();
        app.tick(20);
        CHECK(app.node.status().outbox != OutboxStatus::Ok && app.node.status().pending == 0);
        CHECK(app.request(values().image()) == "refused=outbox_unknown" && !app.restarted);
    }
    World world;
    App app(world);
    app.node.offline();
    app.tick(20);
    // A write fails, and the record waits in RAM until the outbox opens again.
    app.node.hear(0);
    world.flash.fail_changes = 1;
    app.tick(1);
    CHECK(app.node.status().waiting);
    CHECK(app.request(values().image()) == "refused=outbox_unknown");
    CHECK(!app.restarted && pending(world).size() == 1);
}

// Data of an older format may be events that were never sent.
void test_foreign_outbox_is_kept() {
    World world;
    test::Bytes old = world.flash.chip.bytes();
    for (std::size_t i = 0; i < 5000; ++i)
        old[i] = static_cast<std::uint8_t>(i * 7);
    world.flash.chip.restore_bytes(old);
    App app(world);
    app.tick(20);
    app.node.hear(0);
    app.tick(1000);
    CHECK(app.node.status().outbox == OutboxStatus::Corrupt);
    CHECK(has(app.port.out, kReady));
    CHECK(app.request(values().image()) == "refused=outbox_unknown" && !app.restarted);
    CHECK(world.flash.chip.bytes() == old);
}

void test_invalid_settings_change_nothing() {
    World world;
    App app(world);
    app.tick(20);
    const Saved before = saved(world);
    CHECK(app.request(values().set(Field::Target, std::string(1, '\x02')).image()) ==
          "profile=invalid store=ok invalid=target");
    // The longest possible report still fits the 512 bytes that the installer reads.
    const std::string all = app.request(test::image_from_payload({}));
    CHECK(has(all, "missing=board_id,") && has(all, "sensor_bindkey") && all.size() < 440);
    app.node.hear(0);
    app.tick(100);
    CHECK(!app.restarted && saved(world) == before && app.node.status().stored == 1);
}

void test_largest_request() {
    World world;
    App app(world);
    const test::Bytes image = test::largest_values().image();
    CHECK(image.size() == settings::kMaxImageLen);
    CHECK(app.request(image) == "profile=ok store=ok" && app.restarted);
}

// The installer has to learn about a broken transfer without sending anything more.
void test_interrupted_request() {
    World world;
    App app(world);
    test::Bytes image = values().image();
    image.resize(image.size() / 2);
    app.send(image);
    app.tick(150);
    CHECK(count(app.port.out, "kumi-prov error timed_out\r\n") == 1);
    CHECK(app.request(values().image()) == "profile=ok store=ok");
}

void test_noise_changes_nothing() {
    World world;
    App app(world);
    app.tick(20);
    const Saved before = saved(world);
    std::uint32_t random = 7;
    const auto next = [&random] { return random = random * 1103515245u + 12345u, random >> 16; };
    const test::Bytes image = other_network().image();
    for (int round = 0; round < 300; ++round) {
        test::Bytes noise(next() % 300);
        for (std::uint8_t &byte : noise)
            byte = static_cast<std::uint8_t>(next());
        test::Bytes damaged = image;
        damaged[5 + next() % (damaged.size() - 5)] ^= static_cast<std::uint8_t>(1 + next() % 255);
        if (round % 3 == 0)
            damaged.resize(next() % damaged.size());
        app.send(noise);
        app.send(damaged);
        app.tick(static_cast<int>(next() % 150));
    }
    app.tick(500);
    CHECK(!app.restarted && saved(world) == before && !has(app.port.out, "result"));
    CHECK(has(app.port.out, "kumi-prov error bad_checksum\r\n"));
    CHECK(has(app.port.out, "kumi-prov error timed_out\r\n"));
    app.node.hear(0);
    app.tick(500);
    CHECK(app.node.status().stored == 1);
    CHECK(app.request(image) == "profile=ok store=ok" && app.restarted);
}

// The store may already name the new profile, so the old one must not go on in RAM.
void test_failed_save_restarts() {
    int failures = 0;
    for (int at = 0; at < 40; ++at) {
        World world;
        App app(world);
        app.tick(20);
        world.store.arm(test::Inject::ErrorAfter, at);
        const std::string result = app.request(values().set(Field::HomeId, "x").image());
        CHECK(app.restarted && app.node.status().capture == Capture::Stopped);
        if (!world.store.fired)
            break;
        failures += has(result, "profile=store_failed store=failed");
        world.store.reboot();
        App next(world);
        next.node.hear(0);
        next.tick(100);
        CHECK(next.node.status().capture == Capture::Running);
    }
    CHECK(failures > 5);
}

} // namespace

int main() {
    test_announcement();
    test_blank_board();
    test_same_route_keeps_the_records();
    test_other_route_is_refused_while_records_wait();
    test_both_route_fingerprints_agree();
    test_safe_start();
    test_queued_frames_block_another_route();
    test_old_route_can_return();
    test_damaged_settings_can_be_replaced();
    test_unknown_outbox_state_is_refused();
    test_foreign_outbox_is_kept();
    test_invalid_settings_change_nothing();
    test_largest_request();
    test_interrupted_request();
    test_noise_changes_nothing();
    test_failed_save_restarts();
}
