#include "fake_flash.hpp"
#include "outbox.hpp"

#include <cassert>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

using kumi::DeliveryState;
using kumi::FakeFlash;
using kumi::ObservationView;
using kumi::Outbox;
using kumi::OutboxStatus;

Outbox::Config test_config(size_t capacity = 2) {
    Outbox::Config config;
    config.capacity = capacity;
    config.acked_history = capacity;
    config.max_erases = 10000;
    return config;
}

std::vector<uint8_t> bytes_of(const char *text) {
    return std::vector<uint8_t>(text, text + std::strlen(text));
}

void assert_view(const ObservationView &view, const char *id, const char *payload,
                 DeliveryState state) {
    assert(view.id_len == std::strlen(id));
    assert(std::memcmp(view.id, id, view.id_len) == 0);
    assert(view.payload_len == std::strlen(payload));
    assert(std::memcmp(view.payload, payload, view.payload_len) == 0);
    assert(view.state == state);
}

void test_persist_before_send_and_replay() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);

    const auto id = bytes_of("obs-1");
    const auto payload = bytes_of("{\"observationId\":\"obs-1\",\"n\":1}");
    assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) == OutboxStatus::Ok);

    ObservationView first{};
    assert(box.peek_pending(&first) == OutboxStatus::Ok);
    assert_view(first, "obs-1", "{\"observationId\":\"obs-1\",\"n\":1}", DeliveryState::Pending);
    const uint64_t sequence = first.sequence;
    std::vector<uint8_t> first_id(first.id, first.id + first.id_len);
    std::vector<uint8_t> first_payload(first.payload, first.payload + first.payload_len);

    ObservationView retry{};
    assert(box.peek_pending(&retry) == OutboxStatus::Ok);
    assert(retry.sequence == sequence);
    assert(retry.id_len == first_id.size());
    assert(std::memcmp(retry.id, first_id.data(), first_id.size()) == 0);
    assert(retry.payload_len == first_payload.size());
    assert(std::memcmp(retry.payload, first_payload.data(), first_payload.size()) == 0);

    assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    ObservationView again{};
    assert(box.get(id.data(), id.size(), &again) == OutboxStatus::Ok);
    assert(again.payload_len == first_payload.size());
    assert(std::memcmp(again.payload, first_payload.data(), first_payload.size()) == 0);
    assert(flash.user_nvs_intact());
}

void test_reboot_persistence() {
    FakeFlash flash;
    const auto id = bytes_of("obs-reboot");
    const auto payload = bytes_of("stable-bytes");
    {
        Outbox box(flash, test_config());
        assert(box.open() == OutboxStatus::Ok);
        assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) ==
               OutboxStatus::Ok);
    }

    Outbox recovered(flash, test_config());
    assert(recovered.open() == OutboxStatus::Ok);
    ObservationView view{};
    assert(recovered.peek_pending(&view) == OutboxStatus::Ok);
    assert_view(view, "obs-reboot", "stable-bytes", DeliveryState::Pending);
    assert(flash.user_nvs_intact());
}

void test_torn_write_recovery() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);

    const auto kept_id = bytes_of("kept");
    const auto kept_payload = bytes_of("keep-me");
    assert(box.enqueue(kept_id.data(), kept_id.size(), kept_payload.data(), kept_payload.size()) ==
           OutboxStatus::Ok);

    const auto torn_id = bytes_of("torn");
    const auto torn_payload = bytes_of("partial");
    flash.tear_next_write_after(20);
    assert(box.enqueue(torn_id.data(), torn_id.size(), torn_payload.data(), torn_payload.size()) ==
           OutboxStatus::StorageError);

    Outbox recovered(flash, test_config());
    assert(recovered.open() == OutboxStatus::Ok);
    ObservationView view{};
    assert(recovered.get(kept_id.data(), kept_id.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "kept", "keep-me", DeliveryState::Pending);
    assert(recovered.get(torn_id.data(), torn_id.size(), &view) == OutboxStatus::NotFound);
    assert(recovered.pending_count() == 1);

    flash.clear_faults();
    assert(recovered.enqueue(torn_id.data(), torn_id.size(), torn_payload.data(),
                             torn_payload.size()) == OutboxStatus::Ok);
    assert(recovered.pending_count() == 2);
    assert(flash.user_nvs_intact());
}

void test_torn_puback_keeps_pending() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);
    const auto id = bytes_of("ack-torn");
    const auto payload = bytes_of("payload-a");
    assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) == OutboxStatus::Ok);

    flash.tear_next_write_after(12);
    assert(box.mark_broker_acked(id.data(), id.size()) == OutboxStatus::StorageError);

    Outbox recovered(flash, test_config());
    assert(recovered.open() == OutboxStatus::Ok);
    ObservationView view{};
    assert(recovered.get(id.data(), id.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "ack-torn", "payload-a", DeliveryState::Pending);
    assert(flash.user_nvs_intact());
}

void test_overflow_is_explicit() {
    FakeFlash flash;
    Outbox box(flash, test_config(2));
    assert(box.open() == OutboxStatus::Ok);

    const auto a = bytes_of("a");
    const auto b = bytes_of("b");
    const auto c = bytes_of("c");
    const auto pa = bytes_of("payload-a");
    const auto pb = bytes_of("payload-b");
    const auto pc = bytes_of("payload-c");
    assert(box.enqueue(a.data(), a.size(), pa.data(), pa.size()) == OutboxStatus::Ok);
    assert(box.enqueue(b.data(), b.size(), pb.data(), pb.size()) == OutboxStatus::Ok);
    assert(box.enqueue(c.data(), c.size(), pc.data(), pc.size()) == OutboxStatus::Overflow);
    assert(box.overflowed());
    assert(box.overflow_count() == 1);
    assert(box.occupied_count() == 2);
    assert(box.pending_count() == 2);

    ObservationView view{};
    assert(box.get(a.data(), a.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "a", "payload-a", DeliveryState::Pending);
    assert(box.get(b.data(), b.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "b", "payload-b", DeliveryState::Pending);
    assert(box.get(c.data(), c.size(), &view) == OutboxStatus::NotFound);

    assert(box.mark_broker_acked(a.data(), a.size()) == OutboxStatus::Ok);
    assert(box.enqueue(c.data(), c.size(), pc.data(), pc.size()) == OutboxStatus::Ok);

    Outbox recovered(flash, test_config(2));
    assert(recovered.open() == OutboxStatus::Ok);
    assert(recovered.overflow_count() >= 1);
    assert(recovered.get(b.data(), b.size(), &view) == OutboxStatus::Ok);
    assert(recovered.get(c.data(), c.size(), &view) == OutboxStatus::Ok);
    assert(flash.user_nvs_intact());
}

void test_puback_is_not_backend_commit() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);
    const auto id = bytes_of("obs-ack");
    const auto payload = bytes_of("same-bytes");
    assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) == OutboxStatus::Ok);

    assert(box.mark_backend_committed(id.data(), id.size()) == OutboxStatus::InvalidArgument);
    ObservationView pending{};
    assert(box.get(id.data(), id.size(), &pending) == OutboxStatus::Ok);
    assert(pending.state == DeliveryState::Pending);

    assert(box.mark_broker_acked(id.data(), id.size()) == OutboxStatus::Ok);
    ObservationView acked{};
    assert(box.get(id.data(), id.size(), &acked) == OutboxStatus::Ok);
    assert_view(acked, "obs-ack", "same-bytes", DeliveryState::BrokerAcked);
    assert(box.pending_count() == 0);
    assert(box.broker_acked_count() == 1);
    assert(box.occupied_count() == 1);
    assert(box.peek_pending(&acked) == OutboxStatus::Empty);

    Outbox recovered(flash, test_config());
    assert(recovered.open() == OutboxStatus::Ok);
    ObservationView after{};
    assert(recovered.get(id.data(), id.size(), &after) == OutboxStatus::Ok);
    assert_view(after, "obs-ack", "same-bytes", DeliveryState::BrokerAcked);
    assert(recovered.broker_acked_count() == 1);

    assert(recovered.mark_backend_committed(id.data(), id.size()) == OutboxStatus::Ok);
    assert(recovered.get(id.data(), id.size(), &after) == OutboxStatus::NotFound);
    assert(recovered.occupied_count() == 0);
    assert(flash.user_nvs_intact());
}

void test_same_id_conflict_keeps_original() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);
    const auto id = bytes_of("obs-dup");
    const auto original = bytes_of("original");
    const auto changed = bytes_of("changed");
    assert(box.enqueue(id.data(), id.size(), original.data(), original.size()) == OutboxStatus::Ok);
    assert(box.enqueue(id.data(), id.size(), changed.data(), changed.size()) ==
           OutboxStatus::Conflict);
    ObservationView view{};
    assert(box.get(id.data(), id.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "obs-dup", "original", DeliveryState::Pending);
}

void test_capacity_and_wear_and_nvs() {
    FakeFlash flash;
    Outbox::Config config = test_config(2);
    config.max_erases = 10000;
    Outbox box(flash, config);
    assert(box.open() == OutboxStatus::Ok);

    for (int i = 0; i < 40; ++i) {
        const std::string id = "n" + std::to_string(i);
        const std::string payload = "p" + std::to_string(i);
        assert(box.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(),
                           reinterpret_cast<const uint8_t *>(payload.data()),
                           payload.size()) == OutboxStatus::Ok);
        assert(box.mark_broker_acked(reinterpret_cast<const uint8_t *>(id.data()), id.size()) ==
               OutboxStatus::Ok);
        assert(box.mark_backend_committed(reinterpret_cast<const uint8_t *>(id.data()),
                                          id.size()) == OutboxStatus::Ok);
    }
    assert(box.occupied_count() == 0);
    assert(box.erase_count() > 0);
    assert(flash.erase_ops() == box.erase_count());
    assert(flash.user_nvs_intact());

    const auto live_id = bytes_of("live");
    const auto live_payload = bytes_of("still-here");
    assert(box.enqueue(live_id.data(), live_id.size(), live_payload.data(), live_payload.size()) ==
           OutboxStatus::Ok);
    Outbox after_compact(flash, config);
    assert(after_compact.open() == OutboxStatus::Ok);
    ObservationView live{};
    assert(after_compact.get(live_id.data(), live_id.size(), &live) == OutboxStatus::Ok);
    assert_view(live, "live", "still-here", DeliveryState::Pending);

    Outbox::Config no_wear = test_config(2);
    no_wear.max_erases = 0;
    FakeFlash blank;
    Outbox blocked(blank, no_wear);
    assert(blocked.open() == OutboxStatus::Ok);
    const auto id1 = bytes_of("w1");
    const auto id2 = bytes_of("w2");
    const auto p1 = bytes_of("one");
    const auto p2 = bytes_of("two");
    assert(blocked.enqueue(id1.data(), id1.size(), p1.data(), p1.size()) == OutboxStatus::Ok);
    assert(blocked.mark_broker_acked(id1.data(), id1.size()) == OutboxStatus::Ok);
    assert(blocked.mark_backend_committed(id1.data(), id1.size()) == OutboxStatus::Ok);
    assert(blocked.enqueue(id2.data(), id2.size(), p2.data(), p2.size()) == OutboxStatus::Ok);
    assert(blocked.mark_broker_acked(id2.data(), id2.size()) == OutboxStatus::Ok);
    // Further state records eventually require compaction, which must stop at the wear bound.
    OutboxStatus last = OutboxStatus::Ok;
    for (int i = 0; i < 64 && last == OutboxStatus::Ok; ++i) {
        const std::string id = "z" + std::to_string(i);
        last = blocked.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(), p1.data(),
                               p1.size());
        if (last == OutboxStatus::Ok)
            last =
                blocked.mark_broker_acked(reinterpret_cast<const uint8_t *>(id.data()), id.size());
        if (last == OutboxStatus::Ok)
            last = blocked.mark_backend_committed(reinterpret_cast<const uint8_t *>(id.data()),
                                                  id.size());
    }
    assert(last == OutboxStatus::WearLimit);
    ObservationView view{};
    assert(blocked.get(id2.data(), id2.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "w2", "two", DeliveryState::BrokerAcked);
    assert(blank.user_nvs_intact());
    assert(blank.erase_ops() == 0);
}

void test_puback_does_not_block_new_pending() {
    FakeFlash flash;
    Outbox box(flash, test_config(2));
    assert(box.open() == OutboxStatus::Ok);
    const auto payload = bytes_of("door");
    for (int i = 0; i < 3; ++i) {
        const std::string id = "p" + std::to_string(i);
        assert(box.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(), payload.data(),
                           payload.size()) == OutboxStatus::Ok);
        assert(box.mark_broker_acked(reinterpret_cast<const uint8_t *>(id.data()), id.size()) ==
               OutboxStatus::Ok);
        ObservationView view{};
        assert(box.get(reinterpret_cast<const uint8_t *>(id.data()), id.size(), &view) ==
               OutboxStatus::Ok);
        assert(view.state == DeliveryState::BrokerAcked);
    }
    const auto next = bytes_of("p3");
    assert(box.enqueue(next.data(), next.size(), payload.data(), payload.size()) ==
           OutboxStatus::Ok);
    assert(box.pending_count() == 1);

    Outbox recovered(flash, test_config(2));
    assert(recovered.open() == OutboxStatus::Ok);
    const auto after = bytes_of("p4");
    assert(recovered.enqueue(after.data(), after.size(), payload.data(), payload.size()) ==
           OutboxStatus::Ok);
    assert(flash.user_nvs_intact());
}

void test_wear_budget_survives_reboot() {
    FakeFlash flash;
    Outbox::Config config = test_config(2);
    config.max_erases = 8;
    for (int boot = 0; boot < 6; ++boot) {
        Outbox box(flash, config);
        const OutboxStatus opened = box.open();
        if (opened == OutboxStatus::WearLimit)
            break;
        assert(opened == OutboxStatus::Ok);
        for (int i = 0; i < 20; ++i) {
            const std::string id = "w" + std::to_string(boot) + "-" + std::to_string(i);
            const auto payload = bytes_of("x");
            OutboxStatus status = box.enqueue(reinterpret_cast<const uint8_t *>(id.data()),
                                              id.size(), payload.data(), payload.size());
            if (status == OutboxStatus::WearLimit)
                break;
            if (status != OutboxStatus::Ok)
                break;
            status = box.mark_broker_acked(reinterpret_cast<const uint8_t *>(id.data()), id.size());
            if (status != OutboxStatus::Ok)
                break;
            status =
                box.mark_backend_committed(reinterpret_cast<const uint8_t *>(id.data()), id.size());
            if (status != OutboxStatus::Ok)
                break;
        }
    }
    assert(flash.erase_ops() <= config.max_erases);
    assert(flash.user_nvs_intact());
}

void test_open_rejects_tight_slot_budget() {
    FakeFlash flash(8 * 1024, 4096);
    Outbox::Config config = test_config(7);
    Outbox box(flash, config);
    assert(box.open() == OutboxStatus::InvalidArgument);
}

void test_torn_first_header_reformats() {
    FakeFlash flash;
    flash.tear_next_write_after(4);
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::StorageError);
    flash.clear_faults();
    Outbox recovered(flash, test_config());
    assert(recovered.open() == OutboxStatus::Ok);
    assert(recovered.pending_count() == 0);
    assert(recovered.reformat_count() >= 1);
    const auto id = bytes_of("after-tear");
    const auto payload = bytes_of("ok");
    assert(recovered.enqueue(id.data(), id.size(), payload.data(), payload.size()) ==
           OutboxStatus::Ok);
    assert(flash.user_nvs_intact());
}

void damage_headers(FakeFlash &flash) {
    const uint8_t zeros[16]{};
    assert(flash.write(0, zeros, sizeof(zeros)));
    assert(flash.write(flash.size() / 2, zeros, sizeof(zeros)));
}

void test_overflow_does_not_erase() {
    FakeFlash flash;
    Outbox box(flash, test_config(2));
    assert(box.open() == OutboxStatus::Ok);
    const auto a = bytes_of("oa");
    const auto b = bytes_of("ob");
    const auto extra = bytes_of("ox");
    const auto payload = bytes_of("full");
    assert(box.enqueue(a.data(), a.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    assert(box.enqueue(b.data(), b.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    const uint32_t erases_before = flash.erase_ops();
    for (int i = 0; i < 32; ++i) {
        assert(box.enqueue(extra.data(), extra.size(), payload.data(), payload.size()) ==
               OutboxStatus::Overflow);
    }
    assert(flash.erase_ops() == erases_before);
    assert(box.pending_count() == 2);
    assert(box.overflow_count() == 32);
}

void test_salvage_honors_retired_records() {
    FakeFlash flash;
    Outbox box(flash, test_config(2));
    assert(box.open() == OutboxStatus::Ok);
    const auto payload = bytes_of("door");
    const auto a = bytes_of("ra");
    const auto b = bytes_of("rb");
    const auto c = bytes_of("rc");
    assert(box.enqueue(a.data(), a.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    assert(box.mark_broker_acked(a.data(), a.size()) == OutboxStatus::Ok);
    assert(box.enqueue(b.data(), b.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    assert(box.mark_broker_acked(b.data(), b.size()) == OutboxStatus::Ok);
    assert(box.enqueue(c.data(), c.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    assert(box.mark_broker_acked(c.data(), c.size()) == OutboxStatus::Ok);
    ObservationView view{};
    assert(box.get(a.data(), a.size(), &view) == OutboxStatus::NotFound);

    damage_headers(flash);
    Outbox recovered(flash, test_config(2));
    assert(recovered.open() == OutboxStatus::Ok);
    assert(recovered.get(a.data(), a.size(), &view) == OutboxStatus::NotFound);
    assert(recovered.pending_count() == 0);
    assert(recovered.broker_acked_count() <= 2);
}

void test_cross_bank_salvage_matches_live_state() {
    FakeFlash flash(64 * 1024, 4096);
    Outbox::Config config = test_config(4);
    config.acked_history = 2;
    Outbox box(flash, config);
    assert(box.open() == OutboxStatus::Ok);
    const auto payload = bytes_of("door");
    std::vector<std::string> ids;
    for (int step = 0; step < 80; ++step) {
        const std::string id = "id" + std::to_string(step);
        ids.push_back(id);
        assert(box.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(), payload.data(),
                           payload.size()) == OutboxStatus::Ok);
        if (step >= 2) {
            const std::string &acked = ids[static_cast<size_t>(step - 2)];
            assert(box.mark_broker_acked(reinterpret_cast<const uint8_t *>(acked.data()),
                                         acked.size()) == OutboxStatus::Ok);
        }

        FakeFlash copy(64 * 1024, 4096);
        copy.restore_bytes(flash.bytes());
        damage_headers(copy);
        Outbox recovered(copy, config);
        assert(recovered.open() == OutboxStatus::Ok);
        assert(recovered.pending_count() == box.pending_count());
        assert(recovered.broker_acked_count() == box.broker_acked_count());
        for (const std::string &known : ids) {
            ObservationView live{};
            ObservationView salvaged{};
            const OutboxStatus live_status =
                box.get(reinterpret_cast<const uint8_t *>(known.data()), known.size(), &live);
            const OutboxStatus salvaged_status = recovered.get(
                reinterpret_cast<const uint8_t *>(known.data()), known.size(), &salvaged);
            assert(live_status == salvaged_status);
            if (live_status == OutboxStatus::Ok) {
                assert(live.state == salvaged.state);
                assert(live.payload_len == salvaged.payload_len);
                assert(std::memcmp(live.payload, salvaged.payload, live.payload_len) == 0);
            }
        }
    }
    assert(flash.user_nvs_intact());
}

void test_salvage_many_ids_after_header_damage() {
    FakeFlash flash(256 * 1024, 4096);
    Outbox::Config config = test_config(8);
    config.acked_history = 8;
    Outbox box(flash, config);
    assert(box.open() == OutboxStatus::Ok);
    const auto payload = bytes_of("bulk");
    for (int i = 0; i < 80; ++i) {
        const std::string id = "s" + std::to_string(i);
        assert(box.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(), payload.data(),
                           payload.size()) == OutboxStatus::Ok);
        assert(box.mark_broker_acked(reinterpret_cast<const uint8_t *>(id.data()), id.size()) ==
               OutboxStatus::Ok);
    }
    damage_headers(flash);
    Outbox recovered(flash, config);
    assert(recovered.open() == OutboxStatus::Ok);
    assert(recovered.pending_count() == 0);
    assert(recovered.broker_acked_count() <= 8);
    assert(flash.user_nvs_intact());
}

void test_observation_v1_fixtures_and_limits() {
    // Representative compact observation-v1 records from contracts/observations/fixtures/.
    const std::vector<std::pair<const char *, const char *>> fixtures = {
        {"00000000-0000-4000-8000-00000000a002",
         "{\"contractVersion\":\"observation-v1\",\"observationId\":"
         "\"00000000-0000-4000-8000-00000000a002\",\"deviceId\":\"front-door\","
         "\"gatewayId\":\"gateway-a\",\"bootId\":\"00000000-0000-4000-8000-00000000a0b1\","
         "\"bootCounter\":1,\"sequence\":1,\"sensorType\":\"DOOR_CONTACT\",\"eventType\":\"OPEN\","
         "\"clockQuality\":\"SYNCED\",\"observedAt\":\"2026-01-01T00:00:01Z\","
         "\"monotonicMs\":1500,\"rssi\":-58,\"frameEvidence\":{\"digestAlg\":\"SHA-256\","
         "\"digest\":\"ce9ea8adf4bbf1e7902f58940fe29ee865f73466869daa07093a9eb7f8256adc\","
         "\"authenticated\":true,\"sensorFrameCounter\":10,\"sensorExtendedCounter\":0},"
         "\"source\":\"SYNTHETIC_OBSERVATION\"}"},
        {"00000000-0000-4000-8000-00000000a060",
         "{\"contractVersion\":\"observation-v1\",\"observationId\":"
         "\"00000000-0000-4000-8000-00000000a060\",\"deviceId\":\"front-door\","
         "\"gatewayId\":\"gateway-a\",\"bootId\":\"00000000-0000-4000-8000-00000000a0b1\","
         "\"bootCounter\":1,\"sequence\":1,\"sensorType\":\"DOOR_CONTACT\","
         "\"eventType\":\"CLOSED\",\"clockQuality\":\"SYNCED\","
         "\"observedAt\":\"2026-01-01T00:05:00Z\",\"monotonicMs\":10000,\"rssi\":-66,"
         "\"frameEvidence\":{\"digestAlg\":\"SHA-256\","
         "\"digest\":\"16526b6d5291ed95a75b282a6b16f93d33815c42ad03b6be1544cda8745cfdb3\","
         "\"authenticated\":true,\"sensorFrameCounter\":255,\"sensorExtendedCounter\":0},"
         "\"source\":\"SYNTHETIC_OBSERVATION\"}"},
    };

    FakeFlash flash(128 * 1024, 4096);
    {
        Outbox box(flash, test_config(4));
        assert(box.open() == OutboxStatus::Ok);
        for (const auto &item : fixtures) {
            const auto id = bytes_of(item.first);
            const auto payload = bytes_of(item.second);
            assert(payload.size() > 512);
            assert(payload.size() <= Outbox::kMaxPayloadLen);
            assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) ==
                   OutboxStatus::Ok);
        }
    }

    // Reopen, verify byte-for-byte readback, and ack every fixture.
    Outbox recovered(flash, test_config(4));
    assert(recovered.open() == OutboxStatus::Ok);
    for (const auto &item : fixtures) {
        const auto id = bytes_of(item.first);
        ObservationView view{};
        assert(recovered.get(id.data(), id.size(), &view) == OutboxStatus::Ok);
        assert_view(view, item.first, item.second, DeliveryState::Pending);
        assert(recovered.mark_broker_acked(id.data(), id.size()) == OutboxStatus::Ok);
    }
    assert(recovered.pending_count() == 0);

    // Schema maximum-length compact JSON observation (825 bytes).
    const std::string max_device(100, 'd');
    const std::string max_gateway(100, 'g');
    const std::string max_digest(64, 'a');
    const std::string max_obs =
        "{\"contractVersion\":\"observation-v1\",\"observationId\":"
        "\"00000000-0000-4000-8000-000000000000\",\"deviceId\":\"" +
        max_device + "\",\"gatewayId\":\"" + max_gateway +
        "\",\"bootId\":\"00000000-0000-4000-8000-000000000000\","
        "\"bootCounter\":18446744073709551615,\"sequence\":4294967295,"
        "\"sensorType\":\"DOOR_CONTACT\",\"eventType\":\"LEFT_OPEN\","
        "\"clockQuality\":\"SYNCED\",\"observedAt\":\"2026-12-31T23:59:59.999999+00:00\","
        "\"monotonicMs\":18446744073709551615,\"rssi\":-127,"
        "\"frameEvidence\":{\"digestAlg\":\"SHA-256\",\"digest\":\"" +
        max_digest +
        "\",\"authenticated\":false,\"sensorFrameCounter\":255,"
        "\"sensorExtendedCounter\":16777215},\"source\":\"SYNTHETIC_OBSERVATION\"}";
    assert(max_obs.size() == 825);
    assert(max_obs.size() <= Outbox::kMaxPayloadLen);

    const auto max_id = bytes_of("00000000-0000-4000-8000-000000000000");
    assert(recovered.enqueue(max_id.data(), max_id.size(),
                             reinterpret_cast<const uint8_t *>(max_obs.data()),
                             max_obs.size()) == OutboxStatus::Ok);

    // Exact kMaxPayloadLen fits; kMaxPayloadLen + 1 is rejected without altering existing records.
    const auto exact_id = bytes_of("exact-max");
    const std::vector<uint8_t> exact_payload(Outbox::kMaxPayloadLen, 'M');
    assert(recovered.enqueue(exact_id.data(), exact_id.size(), exact_payload.data(),
                             exact_payload.size()) == OutboxStatus::Ok);

    const auto over_id = bytes_of("over-max");
    const std::vector<uint8_t> over_payload(Outbox::kMaxPayloadLen + 1, 'X');
    assert(recovered.enqueue(over_id.data(), over_id.size(), over_payload.data(),
                             over_payload.size()) == OutboxStatus::InvalidArgument);

    ObservationView view{};
    assert(recovered.get(over_id.data(), over_id.size(), &view) == OutboxStatus::NotFound);
    assert(recovered.get(max_id.data(), max_id.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "00000000-0000-4000-8000-000000000000", max_obs.c_str(),
                DeliveryState::Pending);
    assert(recovered.get(exact_id.data(), exact_id.size(), &view) == OutboxStatus::Ok);
    assert(view.payload_len == exact_payload.size());
    assert(std::memcmp(view.payload, exact_payload.data(), exact_payload.size()) == 0);
    assert(recovered.pending_count() == 2);
}

void test_legacy_v1_slot_format_rejected() {
    auto v1_crc32 = [](const uint8_t *data, size_t len) -> uint32_t {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) {
                const uint32_t mask = static_cast<uint32_t>(-(crc & 1u));
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        return ~crc;
    };
    auto put_u16 = [](uint8_t *p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    };
    auto put_u32 = [](uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
        p[2] = static_cast<uint8_t>(v >> 16);
        p[3] = static_cast<uint8_t>(v >> 24);
    };

    FakeFlash flash(128 * 1024, 4096);
    // Write a valid v1 bank header (KBNK = 0x4B4E424B, generation = 1, commit = 0xC3).
    uint8_t hdr[16]{};
    put_u32(hdr, 0x4B4E424Bu);
    put_u32(hdr + 4, 1);
    put_u32(hdr + 8, v1_crc32(hdr + 4, 4));
    hdr[12] = 0xC3;
    assert(flash.write(0, hdr, sizeof(hdr)));

    // Write a valid v1 observation record (OBX1 = 0x3158424F, 576-byte slot, commit = 0xC3).
    constexpr size_t kLegacySlotSize = 576;
    constexpr size_t kLegacyRecordHeader = 24;
    std::vector<uint8_t> slot(kLegacySlotSize, 0xFF);
    const std::string legacy_id = "legacy-obs-1";
    const std::string legacy_payload = "old-v1-bytes";
    put_u32(slot.data(), 0x3158424Fu);
    put_u32(slot.data() + 8, 1);
    put_u32(slot.data() + 12, 0);
    slot[16] = static_cast<uint8_t>(DeliveryState::Pending);
    slot[17] = static_cast<uint8_t>(legacy_id.size());
    put_u16(slot.data() + 18, static_cast<uint16_t>(legacy_payload.size()));
    std::memcpy(slot.data() + kLegacyRecordHeader, legacy_id.data(), legacy_id.size());
    std::memcpy(slot.data() + kLegacyRecordHeader + Outbox::kMaxIdLen, legacy_payload.data(),
                legacy_payload.size());
    const size_t crc_len = kLegacyRecordHeader - 8 + Outbox::kMaxIdLen + legacy_payload.size();
    put_u32(slot.data() + 4, v1_crc32(slot.data() + 8, crc_len));
    slot[kLegacySlotSize - 1] = 0xC3;
    assert(flash.write(16, slot.data(), slot.size()));

    // Opening with v2 format must ignore the legacy v1 records and reformat cleanly.
    Outbox box(flash, test_config(4));
    assert(box.open() == OutboxStatus::Ok);
    assert(box.pending_count() == 0);
    assert(box.reformat_count() >= 1);
    ObservationView view{};
    assert(box.get(reinterpret_cast<const uint8_t *>(legacy_id.data()), legacy_id.size(), &view) ==
           OutboxStatus::NotFound);

    // New v2 records work normally after reformat.
    const auto new_id = bytes_of("v2-obs-1");
    const auto new_payload = bytes_of("fresh-v2-bytes");
    assert(box.enqueue(new_id.data(), new_id.size(), new_payload.data(), new_payload.size()) ==
           OutboxStatus::Ok);
    Outbox reopened(flash, test_config(4));
    assert(reopened.open() == OutboxStatus::Ok);
    assert(reopened.get(new_id.data(), new_id.size(), &view) == OutboxStatus::Ok);
    assert_view(view, "v2-obs-1", "fresh-v2-bytes", DeliveryState::Pending);
}

void test_all_fixtures_from_file(const char *path) {
    std::ifstream in(path);
    assert(in.is_open());
    std::vector<std::pair<std::string, std::string>> rows;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        const size_t tab = line.find('\t');
        assert(tab != std::string::npos);
        rows.emplace_back(line.substr(0, tab), line.substr(tab + 1));
    }
    assert(!rows.empty());

    // Process each fixture observation individually: enqueue, reopen, verify
    // byte-for-byte readback, and ack.
    for (const auto &row : rows) {
        FakeFlash flash(128 * 1024, 4096);
        assert(row.second.size() <= Outbox::kMaxPayloadLen);
        {
            Outbox box(flash, test_config(4));
            assert(box.open() == OutboxStatus::Ok);
            assert(box.enqueue(reinterpret_cast<const uint8_t *>(row.first.data()),
                               row.first.size(),
                               reinterpret_cast<const uint8_t *>(row.second.data()),
                               row.second.size()) == OutboxStatus::Ok);
        }
        Outbox recovered(flash, test_config(4));
        assert(recovered.open() == OutboxStatus::Ok);
        ObservationView view{};
        assert(recovered.get(reinterpret_cast<const uint8_t *>(row.first.data()), row.first.size(),
                             &view) == OutboxStatus::Ok);
        assert_view(view, row.first.c_str(), row.second.c_str(), DeliveryState::Pending);
        assert(recovered.mark_broker_acked(reinterpret_cast<const uint8_t *>(row.first.data()),
                                           row.first.size()) == OutboxStatus::Ok);
        assert(recovered.pending_count() == 0);
    }
}

void write_v2_slot_for_test(FakeFlash &flash, size_t offset, uint64_t seq, DeliveryState state,
                            const char *id, const char *payload) {
    auto crc32_fn = [](const uint8_t *data, size_t len) -> uint32_t {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) {
                const uint32_t mask = static_cast<uint32_t>(-(crc & 1u));
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        return ~crc;
    };
    auto put_u16 = [](uint8_t *p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    };
    auto put_u32 = [](uint8_t *p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
        p[2] = static_cast<uint8_t>(v >> 16);
        p[3] = static_cast<uint8_t>(v >> 24);
    };
    constexpr size_t kHdr = 24;
    std::vector<uint8_t> slot(Outbox::kSlotSize, 0xFF);
    const size_t id_len = std::strlen(id);
    const size_t payload_len = std::strlen(payload);
    put_u32(slot.data(), 0x3258424Fu);
    put_u32(slot.data() + 8, static_cast<uint32_t>(seq));
    put_u32(slot.data() + 12, static_cast<uint32_t>(seq >> 32));
    slot[16] = static_cast<uint8_t>(state);
    slot[17] = static_cast<uint8_t>(id_len);
    put_u16(slot.data() + 18, static_cast<uint16_t>(payload_len));
    std::memcpy(slot.data() + kHdr, id, id_len);
    std::memcpy(slot.data() + kHdr + Outbox::kMaxIdLen, payload, payload_len);
    const size_t crc_len = kHdr - 8 + Outbox::kMaxIdLen + payload_len;
    put_u32(slot.data() + 4, crc32_fn(slot.data() + 8, crc_len));
    slot[Outbox::kSlotSize - 1] = 0xC3;
    assert(flash.write(offset, slot.data(), slot.size()));
}

void test_salvage_power_loss_preserves_pending() {
    FakeFlash base(64 * 1024, 4096);
    const std::vector<std::pair<std::string, std::string>> records = {
        {"pl-1", std::string(400, 'A')},
        {"pl-2", std::string(600, 'B')},
        {"pl-3", std::string(700, 'C')},
    };
    {
        Outbox box(base, test_config(4));
        assert(box.open() == OutboxStatus::Ok);
        for (const auto &r : records) {
            assert(box.enqueue(reinterpret_cast<const uint8_t *>(r.first.data()), r.first.size(),
                               reinterpret_cast<const uint8_t *>(r.second.data()),
                               r.second.size()) == OutboxStatus::Ok);
        }
    }
    damage_headers(base);

    // Fail at every write point during salvage; reopening must preserve all Pending records.
    for (int cut = 0; cut <= 16; ++cut) {
        FakeFlash flash(64 * 1024, 4096);
        flash.restore_bytes(base.bytes());
        Outbox interrupted(flash, test_config(4));
        flash.fail_writes_after(cut);
        (void)interrupted.open();
        flash.clear_faults();

        Outbox recovered(flash, test_config(4));
        assert(recovered.open() == OutboxStatus::Ok);
        assert(recovered.pending_count() == records.size());
        for (const auto &r : records) {
            ObservationView view{};
            assert(recovered.get(reinterpret_cast<const uint8_t *>(r.first.data()), r.first.size(),
                                 &view) == OutboxStatus::Ok);
            assert_view(view, r.first.c_str(), r.second.c_str(), DeliveryState::Pending);
        }
    }
}

void test_split_bank_salvage_and_power_loss() {
    const size_t kSize = 64 * 1024;
    const size_t kBank = kSize / 2;
    FakeFlash base(kSize, 4096);
    // Bank 0 holds only "bank0-a"; bank 1 holds only "bank1-b". Both headers are damaged.
    write_v2_slot_for_test(base, 16, 1, DeliveryState::Pending, "bank0-a", "payload-from-bank-0");
    write_v2_slot_for_test(base, kBank + 16, 2, DeliveryState::Pending, "bank1-b",
                           "payload-from-bank-1");

    for (int cut = 0; cut <= 20; ++cut) {
        FakeFlash flash(kSize, 4096);
        flash.restore_bytes(base.bytes());
        Outbox interrupted(flash, test_config(4));
        flash.fail_writes_after(cut);
        (void)interrupted.open();
        flash.clear_faults();

        Outbox recovered(flash, test_config(4));
        assert(recovered.open() == OutboxStatus::Ok);
        assert(recovered.pending_count() == 2);
        ObservationView view{};
        assert(recovered.get(reinterpret_cast<const uint8_t *>("bank0-a"), 7, &view) ==
               OutboxStatus::Ok);
        assert_view(view, "bank0-a", "payload-from-bank-0", DeliveryState::Pending);
        assert(recovered.get(reinterpret_cast<const uint8_t *>("bank1-b"), 7, &view) ==
               OutboxStatus::Ok);
        assert_view(view, "bank1-b", "payload-from-bank-1", DeliveryState::Pending);
    }
}

void test_view_lifetime_documented_by_copy() {
    FakeFlash flash;
    Outbox box(flash, test_config());
    assert(box.open() == OutboxStatus::Ok);
    const auto id = bytes_of("view-1");
    const auto payload = bytes_of("first");
    assert(box.enqueue(id.data(), id.size(), payload.data(), payload.size()) == OutboxStatus::Ok);
    ObservationView view{};
    assert(box.peek_pending(&view) == OutboxStatus::Ok);
    std::vector<uint8_t> copied_id(view.id, view.id + view.id_len);
    std::vector<uint8_t> copied_payload(view.payload, view.payload + view.payload_len);
    const auto id2 = bytes_of("view-2");
    const auto payload2 = bytes_of("second");
    assert(box.enqueue(id2.data(), id2.size(), payload2.data(), payload2.size()) ==
           OutboxStatus::Ok);
    ObservationView again{};
    assert(box.get(copied_id.data(), copied_id.size(), &again) == OutboxStatus::Ok);
    assert(again.payload_len == copied_payload.size());
    assert(std::memcmp(again.payload, copied_payload.data(), copied_payload.size()) == 0);
}

} // namespace

int main(int argc, char **argv) {
    test_persist_before_send_and_replay();
    test_reboot_persistence();
    test_torn_write_recovery();
    test_torn_puback_keeps_pending();
    test_overflow_is_explicit();
    test_puback_is_not_backend_commit();
    test_same_id_conflict_keeps_original();
    test_capacity_and_wear_and_nvs();
    test_puback_does_not_block_new_pending();
    test_wear_budget_survives_reboot();
    test_open_rejects_tight_slot_budget();
    test_torn_first_header_reformats();
    test_view_lifetime_documented_by_copy();
    test_overflow_does_not_erase();
    test_salvage_honors_retired_records();
    test_salvage_many_ids_after_header_damage();
    test_cross_bank_salvage_matches_live_state();
    test_observation_v1_fixtures_and_limits();
    test_legacy_v1_slot_format_rejected();
    test_salvage_power_loss_preserves_pending();
    test_split_bank_salvage_and_power_loss();
    if (argc > 1)
        test_all_fixtures_from_file(argv[1]);
    return 0;
}
