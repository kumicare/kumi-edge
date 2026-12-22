#include "fake_store.hpp"
#include "image_builder.hpp"
#include "settings.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>

namespace {

using namespace kumi::settings;
using test::Bytes;
using test::Durability;
using test::FakeStore;
using test::Inject;
using test::valid_values;
using test::Values;

constexpr auto kTarget = BoardTarget::esp32;
constexpr Inject kInjections[] = {Inject::ErrorBefore, Inject::ErrorAfter, Inject::CutBefore,
                                  Inject::CutAfter};
constexpr Durability kDurabilities[] = {Durability::AtWrite, Durability::AtCommit};

std::string text_of(const ProfileReport &report) {
    char text[kReportTextMax];
    assert(format_report(report, text, sizeof(text)));
    return text;
}

std::string inspect_text(const Bytes &image, BoardTarget target = kTarget) {
    return text_of(inspect(image.data(), image.size(), target));
}
std::string inspect_text(const Values &values) { return inspect_text(values.image()); }

bool wiped(const ImageBuffer &buffer) {
    for (std::size_t i = 0; i < kMaxImageLen; ++i) {
        if (buffer.data()[i] != 0)
            return false;
    }
    return true;
}

ProfileReport save(FakeStore &store, const Bytes &image, BoardTarget target = kTarget) {
    ImageBuffer buffer;
    assert(image.size() <= kMaxImageLen);
    std::copy(image.begin(), image.end(), buffer.data());
    const ProfileReport report = save_profile(store, buffer, image.size(), target);
    assert(wiped(buffer));
    return report;
}

ProfileReport load(FakeStore &store, Profile &profile) {
    ImageBuffer buffer;
    const int writes = store.writes;
    const ProfileReport report = profile.load(store, buffer, kTarget);
    assert(wiped(buffer));
    assert(store.writes == writes);
    assert(report.ok() == profile.ready());
    return report;
}

std::string str(kumi::device::BytesView view) {
    return {reinterpret_cast<const char *>(view.data), view.size};
}

// Compares every field, so a mixed profile cannot pass.
bool holds(const Profile &profile, Values v) {
    const auto &d = profile.device();
    return profile.ready() && d.identity().board_id == v[Field::BoardId] &&
           d.identity().gateway_id == v[Field::GatewayId] &&
           d.identity().mqtt_client_id == v[Field::MqttClientId] &&
           static_cast<char>(d.identity().target) == v[Field::Target][0] &&
           profile.home_id() == v[Field::HomeId] && profile.device_id() == v[Field::DeviceId] &&
           static_cast<char>(profile.mode()) == v[Field::Mode][0] &&
           d.wifi_ssid() == v[Field::WifiSsid] &&
           str(d.wifi_password()) == v[Field::WifiPassword] &&
           d.mqtt_host() == v[Field::MqttHost] && d.mqtt_port() == 8883 &&
           d.mqtt_username() == v[Field::MqttUsername] &&
           str(d.mqtt_password()) == v[Field::MqttPassword] &&
           d.use_certificate_bundle() == (v[Field::TrustSource] == "\x02") &&
           d.tls_ca_pem_cstr() == v[Field::CaPem] &&
           d.tls_client_cert_pem_cstr() == v[Field::ClientCertPem] &&
           d.tls_client_key_pem_cstr() == v[Field::ClientKeyPem] &&
           str(d.sensor_bindkey()) == v[Field::SensorBindkey] && !d.insecure_mqtt_port();
}

void test_round_trip() {
    Values bundle = valid_values("bundle");
    bundle.set(Field::TrustSource, "\x02").set(Field::Mode, "\x02").drop(Field::CaPem);
    for (const Values &values : {valid_values(), bundle, test::largest_values()}) {
        FakeStore store;
        assert(save(store, values.image()).ok());
        assert(store.flash.size() == 2);
        store.reboot();
        const auto profile = std::make_unique<Profile>();
        assert(text_of(load(store, *profile)) == "profile=ok store=ok");
        assert(holds(*profile, values));
        // Borrowed by C APIs, so the terminator matters.
        const auto password = profile->device().mqtt_password();
        assert(password.data[password.size] == 0);
        profile->clear();
        assert(!profile->ready() && profile->mode() == Mode::Unset && !*profile->home_id());
    }
    assert(test::largest_values().drop(Field::CaPem).image().size() < kMaxImageLen);
    assert(test::largest_values().image().size() == kMaxImageLen);
}

void test_absent_profile_names_every_required_field() {
    FakeStore store;
    const auto profile = std::make_unique<Profile>();
    assert(text_of(load(store, *profile)) ==
           "profile=absent store=ok missing=board_id,gateway_id,home_id,device_id,target,mode,"
           "wifi_ssid,wifi_password,mqtt_host,mqtt_port,mqtt_client_id,mqtt_username,"
           "mqtt_password,trust_source,sensor_bindkey");
    assert(store.flash.empty());
}

void test_each_missing_field_is_named() {
    for (std::size_t i = 0; i < kFieldCount; ++i) {
        const Field field = static_cast<Field>(i);
        if (field == Field::ClientCertPem || field == Field::ClientKeyPem)
            continue;
        const std::string expected =
            std::string("profile=invalid store=ok missing=") + to_string(field);
        assert(inspect_text(valid_values().drop(field)) == expected);
        assert(inspect_text(valid_values().set(field, "")) == expected);
    }
    // A half client certificate names the other half.
    assert(inspect_text(valid_values().set(Field::ClientCertPem, test::pem("X"))) ==
           "profile=invalid store=ok missing=client_key_pem");
    assert(inspect_text(valid_values().set(Field::ClientKeyPem, test::pem("X"))) ==
           "profile=invalid store=ok missing=client_cert_pem");
}

void expect_invalid(Field field, const std::string &value) {
    Values values = valid_values();
    values[Field::ClientCertPem] = values[Field::ClientKeyPem] = test::pem("X");
    assert(inspect_text(values) == "profile=ok store=ok");
    assert(inspect_text(values.set(field, value)) ==
           std::string("profile=invalid store=ok invalid=") + to_string(field));
}

void test_each_invalid_field_is_named() {
    const Values largest = test::largest_values();
    for (const auto &item : largest.map) {
        // One byte too long, with otherwise acceptable content.
        std::string longer = item.second;
        longer.insert(longer.size() / 2, 1, 'A');
        expect_invalid(item.first, longer);
        // Embedded and trailing NUL. Binary fields reject it by length.
        std::string nul = valid_values()[item.first];
        if (nul.empty())
            nul = test::pem("X");
        expect_invalid(item.first, nul + '\0');
        if (item.first != Field::SensorBindkey) {
            nul[nul.size() / 2] = '\0';
            expect_invalid(item.first, nul);
        }
    }
    for (const Field field :
         {Field::BoardId, Field::GatewayId, Field::HomeId, Field::DeviceId, Field::MqttClientId}) {
        for (const char *bad : {"a/b", "a+b", "a#", "a b", "a.b", "\xC3\xA9"})
            expect_invalid(field, bad);
    }
    for (const char *bad : {"mqtts://broker.test", "broker test", "broker.test:8883", "a_b"})
        expect_invalid(Field::MqttHost, bad);
    for (const std::string &bad : {std::string("\x07\x5B"), std::string("\0\0", 2),
                                   std::string("\x22"), std::string("\x22\xB4")})
        expect_invalid(Field::MqttPort, bad);
    for (const std::string &bad :
         {std::string(1, '\0'), std::string("\x03"), std::string("\xFF")}) {
        expect_invalid(Field::Mode, bad);
        expect_invalid(Field::Target, bad);
    }
    expect_invalid(Field::Target, "\x02"); // a profile made for the other board
    for (const Field field : {Field::CaPem, Field::ClientCertPem, Field::ClientKeyPem}) {
        expect_invalid(field, "SYNTHETIC");
        expect_invalid(field, " " + test::pem("X"));
        expect_invalid(field, "-----BEGIN SYNTHETIC-----\ntruncated");
    }
    expect_invalid(Field::SensorBindkey, std::string(16, '\0'));
    expect_invalid(Field::SensorBindkey, std::string(15, 'k'));

    // Trust source and CA PEM have to agree.
    assert(inspect_text(valid_values().set(Field::TrustSource, "\x02")) ==
           "profile=invalid store=ok invalid=ca_pem");
    assert(inspect_text(valid_values().set(Field::TrustSource, "\x03").drop(Field::CaPem)) ==
           "profile=invalid store=ok invalid=trust_source");
}

void test_all_problems_are_reported_together_without_values() {
    Values values = valid_values("leak");
    values.drop(Field::HomeId).drop(Field::WifiPassword);
    values.set(Field::MqttHost, "leak host").set(Field::MqttPort, "\x07\x5B");
    values[Field::MqttPassword] += std::string("\0leak", 5);
    const std::string text = inspect_text(values);
    assert(text == "profile=invalid store=ok missing=home_id,wifi_password "
                   "invalid=mqtt_host,mqtt_port,mqtt_password");
    assert(text.find("leak") == std::string::npos);
}

void test_damaged_images_are_never_accepted() {
    const Bytes good = valid_values().image();
    assert(inspect(good.data(), good.size(), kTarget).ok());
    for (std::size_t i = 0; i < good.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            Bytes bad = good;
            bad[i] = static_cast<std::uint8_t>(bad[i] ^ (1 << bit));
            assert(!inspect(bad.data(), bad.size(), kTarget).ok());
        }
        assert(inspect(good.data(), i, kTarget).status == ProfileStatus::Corrupt);
    }
    Bytes longer = good;
    longer.push_back(0);
    assert(inspect(longer.data(), longer.size(), kTarget).status == ProfileStatus::Corrupt);
    assert(inspect(nullptr, 0, kTarget).status == ProfileStatus::Corrupt);

    // Correct checksum, broken structure.
    const Bytes payload = valid_values().payload();
    const auto corrupt = [](const Bytes &body) {
        return inspect_text(test::image_from_payload(body)) == "profile=corrupt store=ok";
    };
    Bytes duplicate = payload;
    test::append_field(duplicate, 1, "board-two");
    assert(corrupt(duplicate));
    for (const std::uint8_t tag : {0, 19, 33, 255}) {
        Bytes unknown = payload;
        test::append_field(unknown, tag, "x");
        assert(corrupt(unknown));
    }
    Bytes overrun = payload;
    overrun.insert(overrun.end(), {17, 0, 1});
    assert(corrupt(overrun));
    Bytes cut_header = payload;
    cut_header.insert(cut_header.end(), {17, 0});
    assert(corrupt(cut_header));
    assert(inspect_text(test::image_from_payload(payload, 2)) ==
           "profile=unsupported_version store=ok");
}

void test_random_payloads_do_not_crash() {
    std::mt19937 random(33);
    const Bytes payload = test::largest_values().payload();
    for (int round = 0; round < 3000; ++round) {
        Bytes body = payload;
        for (int edits = 0; edits < 3; ++edits)
            body[random() % (round % 2 ? 200 : body.size())] = static_cast<std::uint8_t>(random());
        body.resize(random() % (body.size() + 1));
        const Bytes image = test::image_from_payload(body);
        FakeStore store;
        const auto profile = std::make_unique<Profile>();
        const bool saved = save(store, image).ok();
        assert(load(store, *profile).ok() == saved);
    }
}

void test_invalid_image_never_reaches_the_store() {
    FakeStore store;
    assert(save(store, valid_values().image()).ok());
    const int calls = store.calls;
    Bytes damaged = valid_values("two").image();
    damaged.back() ^= 1;
    assert(!save(store, damaged).ok());
    assert(!save(store, valid_values("two").drop(Field::HomeId).image()).ok());
    assert(!save(store, valid_values("two").image(), BoardTarget::esp32s3).ok());
    assert(!save(store, valid_values("two").set(Field::Target, std::string(1, '\0')).image(),
                 BoardTarget::unset)
                .ok());
    assert(store.calls == calls);
    const auto profile = std::make_unique<Profile>();
    assert(load(store, *profile).ok() && holds(*profile, valid_values()));
}

// Returns true if the save was interrupted by a power loss.
bool interrupted_save(FakeStore &store, const Values &values, ProfileReport *report) {
    try {
        *report = save(store, values.image());
        return false;
    } catch (const test::PowerLoss &) {
        return true;
    }
}

// Interrupts the save at every store call and checks what the next boot loads.
void interrupt_every_call(Inject inject, Durability durability, bool had_profile, bool leftover,
                          std::size_t torn) {
    const Values old_values = valid_values("old");
    const Values new_values = valid_values("new");
    int at = 0;
    for (bool fired = true; fired; ++at) {
        FakeStore store(durability);
        if (had_profile)
            assert(save(store, old_values.image()).ok());
        if (leftover) { // from an earlier save that stopped before switching slots
            const Bytes other = valid_values("mix").image();
            assert(store.write_blob(had_profile ? "profile_1" : "profile_0", other.data(),
                                    other.size()) == StoreStatus::Ok);
            assert(store.commit() == StoreStatus::Ok);
        }
        store.arm(inject, at);
        store.torn = torn;
        ProfileReport report;
        const bool cut = interrupted_save(store, new_values, &report);
        fired = store.fired;
        if (!cut) {
            assert(report.ok() == !fired);
            assert(fired == (report.status == ProfileStatus::StoreFailed));
        }
        store.reboot();
        const auto profile = std::make_unique<Profile>();
        const ProfileReport loaded = load(store, *profile);
        const bool is_new = holds(*profile, new_values);
        const bool is_old = holds(*profile, old_values);
        assert(is_new || (had_profile ? is_old : loaded.status == ProfileStatus::Absent));
        if (!cut && report.ok())
            assert(is_new);
        // Whatever happened, the board can be provisioned again.
        assert(save(store, test::largest_values().image()).ok());
        assert(load(store, *profile).ok() && holds(*profile, test::largest_values()));
        assert(store.flash.size() == 2); // the selector and one slot
    }
    assert(at == 11); // 10 store calls, and one run without a fault
}

void test_interrupted_save_keeps_one_complete_profile() {
    for (const Durability durability : kDurabilities) {
        for (const bool had_profile : {false, true}) {
            for (const bool leftover : {false, true}) {
                for (const Inject inject : kInjections)
                    interrupt_every_call(inject, durability, had_profile, leftover, 0);
                interrupt_every_call(Inject::CutLost, durability, had_profile, leftover, 0);
                for (std::size_t torn = 0; torn < valid_values("new").image().size(); torn += 13)
                    interrupt_every_call(Inject::CutTorn, durability, had_profile, leftover, torn);
            }
        }
    }
}

// The order is what makes a save safe: the new slot is durable and checked before
// the switch, and the switch before the old slot goes. The first erase keeps a
// leftover from an interrupted save from needing room for a third image.
void test_save_order() {
    FakeStore store;
    assert(save(store, valid_values("old").image()).ok());
    store.log.clear();
    assert(save(store, valid_values("new").image()).ok());
    assert(store.log == "read active\nerase profile_1\nwrite profile_1\ncommit\nread profile_1\n"
                        "write active\ncommit\nread active\nerase profile_0\ncommit\n");
}

void test_saves_alternate_slots() {
    FakeStore store;
    const auto profile = std::make_unique<Profile>();
    for (int i = 0; i < 6; ++i) {
        const Values values = valid_values(std::to_string(i) + "-n");
        assert(save(store, values.image()).ok());
        assert(store.flash.size() == 2);
        assert(store.flash.count(i % 2 ? "profile_1" : "profile_0") == 1);
        store.reboot();
        assert(load(store, *profile).ok() && holds(*profile, values));
    }
}

void test_save_is_verified_by_reading_back() {
    const auto profile = std::make_unique<Profile>();
    for (const char *key : {"*", "profile_1", "active"}) {
        FakeStore store;
        assert(save(store, valid_values("old").image()).ok());
        store.drop_writes = key;
        assert(save(store, valid_values("new").image()).status == ProfileStatus::StoreFailed);
        assert(load(store, *profile).ok() && holds(*profile, valid_values("old")));
    }
}

void test_unreadable_store_is_reported() {
    const auto profile = std::make_unique<Profile>();
    FakeStore store;
    store.arm(Inject::ErrorBefore, 0);
    assert(text_of(load(store, *profile)) == "profile=store_failed store=failed");
    store.reboot();
    store.put_u64("active", 2);
    assert(text_of(load(store, *profile)) == "profile=corrupt store=ok");
    store.put_u64("active", 1);
    assert(text_of(load(store, *profile)) == "profile=corrupt store=ok");
    store.put_u64("profile_1", 7);
    assert(text_of(load(store, *profile)) == "profile=store_failed store=wrong_type");
    const Bytes huge(kMaxImageLen + 1, 0xA5);
    assert(store.write_blob("profile_1", huge.data(), huge.size()) == StoreStatus::Ok);
    assert(text_of(load(store, *profile)) == "profile=store_failed store=too_long");
    assert(store.write_blob("profile_1", huge.data(), 0) == StoreStatus::Ok);
    assert(text_of(load(store, *profile)) == "profile=corrupt store=ok");
    assert(store.write_blob("active", huge.data(), 1) == StoreStatus::Ok);
    assert(text_of(load(store, *profile)) == "profile=store_failed store=wrong_type");
    // A failed load leaves nothing of an earlier profile behind.
    assert(save(store, valid_values().image()).ok() && load(store, *profile).ok());
    store.arm(Inject::ErrorBefore, 0);
    assert(!load(store, *profile).ok());
    assert(!profile->ready() && !*profile->home_id() && !*profile->device().mqtt_host());
}

void test_boot_counter_counts_from_one() {
    FakeStore store;
    for (std::uint64_t boot = 1; boot <= 5; ++boot) {
        const BootCounter counter = next_boot_counter(store);
        assert(counter.ok() && counter.value == boot && counter.store == StoreStatus::Ok);
        store.reboot();
    }
}

void test_boot_counter_failures_never_repeat_a_value() {
    for (const Durability durability : kDurabilities) {
        for (const Inject inject : kInjections) {
            for (const std::uint64_t boots_before : {0, 1, 4}) {
                int at = 0;
                for (bool fired = true; fired; ++at) {
                    FakeStore store(durability);
                    std::uint64_t used = 0;
                    for (std::uint64_t i = 0; i < boots_before; ++i)
                        used = next_boot_counter(store).value;
                    assert(used == boots_before);
                    store.arm(inject, at);
                    try {
                        const BootCounter counter = next_boot_counter(store);
                        assert(counter.ok() == !store.fired);
                        if (counter.ok()) {
                            assert(counter.value > used);
                            used = counter.value;
                        } else {
                            assert(counter.value == 0 && counter.store != StoreStatus::Ok);
                            assert(counter.status == (at < 2 ? BootCounterStatus::ReadFailed
                                                             : BootCounterStatus::WriteFailed));
                        }
                    } catch (const test::PowerLoss &) {
                    }
                    fired = store.fired;
                    store.reboot();
                    const BootCounter after = next_boot_counter(store);
                    assert(after.ok() && after.value > used);
                }
                assert(at == 8); // 2 reads, 2 writes, commit, 2 checks, and one run without a fault
            }
        }
    }
}

void test_boot_counter_survives_random_faults() {
    std::mt19937 random(8);
    for (int run = 0; run < 200; ++run) {
        FakeStore store(kDurabilities[run % 2]);
        std::uint64_t used = 0;
        for (int boot = 0; boot < 40; ++boot) {
            if (random() % 2)
                store.arm(kInjections[random() % 4], static_cast<int>(random() % 8));
            try {
                const BootCounter counter = next_boot_counter(store);
                if (counter.ok()) {
                    assert(counter.value > used);
                    used = counter.value;
                }
            } catch (const test::PowerLoss &) {
            }
            store.reboot();
        }
        assert(used > 0);
    }
}

void test_boot_counter_survives_one_lost_copy() {
    for (const char *lost : {"boot_a", "boot_b"}) {
        FakeStore store;
        for (int i = 0; i < 3; ++i)
            assert(next_boot_counter(store).ok());
        store.remove(lost);
        assert(next_boot_counter(store).value == 4);
        assert(store.flash.size() == 2);
    }
}

void test_boot_counter_overflow_and_wrong_type() {
    for (const std::uint64_t last : {kMaxBootCounter, UINT64_MAX}) {
        FakeStore store;
        store.put_u64("boot_a", last);
        store.put_u64("boot_b", 5);
        const int writes = store.writes;
        const BootCounter counter = next_boot_counter(store);
        assert(counter.status == BootCounterStatus::Overflow && counter.value == 0);
        assert(store.writes == writes);
    }
    FakeStore store;
    store.put_u64("boot_a", kMaxBootCounter - 1);
    assert(next_boot_counter(store).value == kMaxBootCounter);
    assert(next_boot_counter(store).status == BootCounterStatus::Overflow);

    const std::uint8_t byte = 1;
    assert(store.write_blob("boot_b", &byte, 1) == StoreStatus::Ok);
    const BootCounter counter = next_boot_counter(store);
    assert(counter.status == BootCounterStatus::ReadFailed);
    assert(counter.store == StoreStatus::WrongType);

    FakeStore silent;
    silent.drop_writes = "boot_b";
    assert(next_boot_counter(silent).status == BootCounterStatus::WriteFailed);
}

// Feeds everything and returns the last event other than None.
RequestEvent feed(RequestParser &parser, const Bytes &bytes, Millis now = 0) {
    RequestEvent last = RequestEvent::None;
    for (const std::uint8_t byte : bytes) {
        const RequestEvent event = parser.push(byte, now);
        if (event != RequestEvent::None)
            last = event;
    }
    return last;
}

void test_parser_accepts_requests_in_a_noisy_stream() {
    const auto buffer = std::make_unique<ImageBuffer>();
    RequestParser parser(*buffer);
    Bytes noise{0, 0xFF, 'K', 0xA5, 0xA5, 'K', 0xA5, 'K', 'C', 0xA5};
    noise.insert(noise.end(), 5000, 'x');
    noise.push_back(0xA5); // directly before the real one
    for (const Values &values : {valid_values(), test::largest_values()}) {
        const Bytes image = values.image();
        assert(feed(parser, noise) == RequestEvent::None);
        for (std::size_t i = 0; i < image.size(); ++i) {
            assert(parser.length() == 0);
            assert(parser.push(image[i], i) ==
                   (i + 1 == image.size() ? RequestEvent::Ready : RequestEvent::None));
        }
        assert(parser.length() == image.size());
        assert(std::equal(image.begin(), image.end(), buffer->data()));
        // Later input cannot change a request that waits for its owner.
        assert(feed(parser, valid_values("two").image(), 1000000) == RequestEvent::None);
        assert(parser.poll(2000000) == RequestEvent::None);
        assert(std::equal(image.begin(), image.end(), buffer->data()));

        FakeStore store;
        assert(save_profile(store, *buffer, parser.length(), kTarget).ok());
        parser.reset();
        assert(parser.length() == 0 && wiped(*buffer));
    }
}

void test_parser_rejects_bad_requests_and_recovers() {
    const auto buffer = std::make_unique<ImageBuffer>();
    RequestParser parser(*buffer);
    const Bytes good = valid_values().image();

    Bytes bad = good;
    bad[40] ^= 1;
    Bytes version = test::image_from_payload(valid_values().payload(), 2);
    Bytes too_long = test::image_from_payload(Bytes(kMaxPayloadLen + 1, 'x'));
    Bytes far_too_long = test::image_from_payload(Bytes(0xFFFF, 'x'));
    const struct {
        const Bytes &request;
        RequestEvent event;
    } cases[] = {{bad, RequestEvent::BadChecksum},
                 {version, RequestEvent::UnsupportedVersion},
                 {too_long, RequestEvent::TooLong},
                 {far_too_long, RequestEvent::TooLong}};
    for (const auto &item : cases) {
        assert(feed(parser, item.request) == item.event);
        assert(parser.length() == 0 && wiped(*buffer));
        assert(feed(parser, good) == RequestEvent::Ready);
        parser.reset();
    }
    // An empty payload is a complete request. Validation then names the fields.
    const Bytes empty = test::image_from_payload({});
    assert(feed(parser, empty) == RequestEvent::Ready && parser.length() == kImageHeaderLen);
    assert(!inspect(buffer->data(), parser.length(), kTarget).missing.empty());
}

void test_parser_drops_abandoned_requests() {
    const auto buffer = std::make_unique<ImageBuffer>();
    RequestParser parser(*buffer);
    const Bytes good = valid_values().image();
    const Bytes half(good.begin(), good.begin() + 200);
    constexpr Millis kIdle = RequestParser::kIdleTimeoutMs;

    assert(feed(parser, half, 100) == RequestEvent::None);
    assert(parser.poll(100 + kIdle - 1) == RequestEvent::None);
    assert(parser.poll(100 + kIdle) == RequestEvent::TimedOut);
    assert(wiped(*buffer) && parser.poll(100 + 9 * kIdle) == RequestEvent::None);

    // Without poll(), the next request still starts cleanly.
    assert(feed(parser, half, 100) == RequestEvent::None);
    assert(parser.push(good[0], 100 + kIdle) == RequestEvent::TimedOut);
    assert(feed(parser, Bytes(good.begin() + 1, good.end()), 100 + kIdle) == RequestEvent::Ready);
    parser.reset();

    // A slow sender is fine, and a stray first byte is not worth a report.
    Millis now = 0;
    for (const std::uint8_t byte : half)
        assert(parser.push(byte, now += kIdle - 1) == RequestEvent::None);
    parser.reset();
    assert(parser.push(0xA5, 0) == RequestEvent::None);
    assert(parser.poll(kIdle) == RequestEvent::None && wiped(*buffer));
}

void test_report_text_is_bounded() {
    ProfileReport report;
    report.status = ProfileStatus::UnsupportedVersion;
    report.store = StoreStatus::NewVersionFound;
    for (std::size_t i = 0; i < kFieldCount; ++i)
        (i % 2 ? report.missing : report.invalid).add(static_cast<Field>(i));
    const std::string text = text_of(report);
    for (std::size_t capacity = 0; capacity <= text.size() + 1; ++capacity) {
        std::vector<char> out(capacity + 1, '#');
        assert(format_report(report, out.data(), capacity) == (capacity == text.size() + 1));
        assert(out[capacity] == '#');
        if (capacity > 0)
            assert(std::strlen(out.data()) == (capacity == text.size() + 1 ? text.size() : 0));
    }
    assert(!format_report(report, nullptr, 0));
}

void test_names_are_distinct() {
    std::map<std::string, int> names;
    for (std::size_t i = 0; i < kFieldCount; ++i)
        ++names[to_string(static_cast<Field>(i))];
    assert(names.size() == kFieldCount && names.count("unknown") == 0);
    assert(std::string(to_string(Mode::LabNetwork)) == "lab_network");
    assert(std::string(to_string(BootCounterStatus::Overflow)) == "overflow");
    assert(std::string(to_string(RequestEvent::BadChecksum)) == "bad_checksum");
}

// Lets the Python test check the format against its own encoder.
int inspect_stdin() {
    Bytes image;
    for (int c = std::getchar(); c != EOF; c = std::getchar())
        image.push_back(static_cast<std::uint8_t>(c));
    std::puts(inspect_text(image).c_str());
    return 0;
}

} // namespace

int main(int argc, char **) {
    if (argc > 1)
        return inspect_stdin();
    test_round_trip();
    test_absent_profile_names_every_required_field();
    test_each_missing_field_is_named();
    test_each_invalid_field_is_named();
    test_all_problems_are_reported_together_without_values();
    test_damaged_images_are_never_accepted();
    test_random_payloads_do_not_crash();
    test_invalid_image_never_reaches_the_store();
    test_interrupted_save_keeps_one_complete_profile();
    test_save_order();
    test_saves_alternate_slots();
    test_save_is_verified_by_reading_back();
    test_unreadable_store_is_reported();
    test_boot_counter_counts_from_one();
    test_boot_counter_failures_never_repeat_a_value();
    test_boot_counter_survives_random_faults();
    test_boot_counter_survives_one_lost_copy();
    test_boot_counter_overflow_and_wrong_type();
    test_parser_accepts_requests_in_a_noisy_stream();
    test_parser_rejects_bad_requests_and_recovers();
    test_parser_drops_abandoned_requests();
    test_report_text_is_bounded();
    test_names_are_distinct();
    std::puts("settings tests passed");
}
