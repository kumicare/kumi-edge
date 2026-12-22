#include "fake_broker.hpp"
#include "fake_flash.hpp"

#include <cassert>
#include <cstdio>
#include <memory>

namespace {

using namespace kumi::publisher;
using fake::Broker;
using fake::Clock;
using fake::Transport;
using kumi::DeliveryState;
using kumi::FakeFlash;
using kumi::ObservationView;
using kumi::Outbox;
using kumi::OutboxStatus;

constexpr char kCa[] = "-----BEGIN CERTIFICATE-----\nSYNTHETIC-CA\n";
constexpr char kTopicA[] = "care/observation/v1/home/home-1/gateway/gw-a/device/door-1";

BrokerConfig broker_config(const char *client_id = "kumi-gw-a") {
    BrokerConfig config;
    config.host = "broker.test";
    config.client_id = client_id;
    config.username = "synthetic-user";
    config.password = "synthetic-password";
    config.ca_pem = kCa;
    return config;
}

TopicIdentity identity(const char *gateway = "gw-a") { return {"home-1", gateway, "door-1"}; }

Outbox::Config outbox_config() {
    Outbox::Config config;
    config.capacity = 4;
    config.acked_history = 4;
    return config;
}

void put(Outbox &outbox, const std::string &id, const std::string &payload) {
    assert(outbox.enqueue(reinterpret_cast<const uint8_t *>(id.data()), id.size(),
                          reinterpret_cast<const uint8_t *>(payload.data()),
                          payload.size()) == OutboxStatus::Ok);
}

DeliveryState state_of(Outbox &outbox, const std::string &id) {
    ObservationView view;
    assert(outbox.get(reinterpret_cast<const uint8_t *>(id.data()), id.size(), &view) ==
           OutboxStatus::Ok);
    return view.state;
}

struct Gateway {
    explicit Gateway(Broker &broker, BrokerConfig config = broker_config(),
                     TopicIdentity topic = identity())
        : outbox(std::make_unique<Outbox>(flash, outbox_config())), transport(broker) {
        assert(outbox->open() == OutboxStatus::Ok);
        publisher = std::make_unique<Publisher>(*outbox, transport, clock, config, topic);
    }

    void ticks(int count, bool wifi = true) {
        while (count-- > 0)
            publisher->tick(wifi);
    }
    void wait(Millis ms, bool wifi = true) {
        clock.now += ms;
        publisher->tick(wifi);
    }
    Health health() const { return publisher->health(); }
    State state() const { return publisher->state(); }

    FakeFlash flash{64 * 1024};
    std::unique_ptr<Outbox> outbox;
    Transport transport;
    Clock clock;
    std::unique_ptr<Publisher> publisher;
};

void test_publishes_and_marks_in_order() {
    Broker broker;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "{\"n\":1}");
    put(*gw.outbox, "obs-2", "{\"n\":2}");
    gw.ticks(4);

    assert(broker.accepted.size() == 2);
    assert(broker.accepted[0].topic == kTopicA);
    assert(broker.accepted[0].payload == "{\"n\":1}");
    assert(broker.accepted[1].payload == "{\"n\":2}");
    assert(gw.outbox->pending_count() == 0);
    assert(state_of(*gw.outbox, "obs-1") == DeliveryState::BrokerAcked);
    assert(gw.state() == State::Connected);
    assert(gw.health().acked == 2);
    assert(gw.health().retries == 0);
    assert(gw.health().fault == Fault::None);
}

void test_one_record_in_flight() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "one");
    put(*gw.outbox, "obs-2", "two");
    gw.ticks(10);
    assert(broker.received.size() == 1);
    assert(gw.state() == State::AwaitingPuback);
    assert(gw.outbox->pending_count() == 2);
}

void test_maximum_payload_is_unchanged() {
    Broker broker;
    Gateway gw(broker);
    std::string payload(Outbox::kMaxPayloadLen, 'x');
    payload[10] = '\0';
    put(*gw.outbox, "obs-max", payload);
    gw.ticks(3);
    assert(broker.accepted.size() == 1);
    assert(broker.accepted[0].payload == payload);
}

void test_two_gateways_have_own_client_and_topic() {
    Broker broker;
    broker.enforce_acl = true;
    broker.acl["kumi-gw-a"] = kTopicA;
    broker.acl["kumi-gw-b"] = "care/observation/v1/home/home-1/gateway/gw-b/device/door-1";
    Gateway a(broker);
    Gateway b(broker, broker_config("kumi-gw-b"), identity("gw-b"));
    put(*a.outbox, "obs-a", "from-a");
    put(*b.outbox, "obs-b", "from-b");
    a.ticks(3);
    b.ticks(3);
    assert(broker.accepted.size() == 2);
    assert(broker.accepted[0].client_id != broker.accepted[1].client_id);
    assert(broker.accepted[0].topic != broker.accepted[1].topic);
    assert(broker.accepted[1].topic == broker.acl["kumi-gw-b"]);

    // A board that claims the other gateway's topic is denied and keeps its record.
    Gateway imposter(broker, broker_config("kumi-gw-b"), identity("gw-a"));
    put(*imposter.outbox, "obs-c", "wrong-gateway");
    imposter.ticks(3);
    assert(broker.accepted.size() == 2);
    assert(imposter.health().fault == Fault::PublishDenied);
    assert(imposter.outbox->pending_count() == 1);
}

void test_denied_publish_never_acks() {
    Broker broker;
    broker.enforce_acl = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "denied");
    gw.ticks(3);

    assert(broker.received.size() == 1);
    assert(broker.accepted.empty());
    assert(state_of(*gw.outbox, "obs-1") == DeliveryState::Pending);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::PublishDenied);
    assert(gw.health().reason_code == 0x87);
    assert(gw.health().rejected == 1);
    assert(gw.health().acked == 0);

    // Straight to the maximum delay, still visible after reconnecting.
    gw.wait(59999);
    assert(gw.transport.connects == 1);
    gw.wait(1);
    assert(gw.transport.connects == 2);
    broker.drop_puback = true;
    gw.ticks(1);
    assert(gw.state() == State::AwaitingPuback);
    assert(gw.health().fault == Fault::PublishDenied);

    // Fixing the ACL is enough; no restart needed.
    broker.drop_puback = false;
    broker.acl["kumi-gw-a"] = kTopicA;
    gw.wait(10000);
    gw.wait(60000);
    gw.ticks(3);
    assert(broker.accepted.size() == 1);
    assert(broker.accepted[0].payload == "denied");
    assert(gw.outbox->pending_count() == 0);
    assert(gw.health().fault == Fault::None);
}

void test_every_puback_reason_code() {
    for (int reason = 0; reason <= 0xFF; ++reason) {
        Broker broker;
        broker.puback_reason = static_cast<std::uint8_t>(reason);
        Gateway gw(broker);
        put(*gw.outbox, "obs", "payload");
        gw.ticks(3);
        // MQTT 5 defines only these two PUBACK success codes.
        if (reason == 0x00 || reason == 0x10) {
            assert(state_of(*gw.outbox, "obs") == DeliveryState::BrokerAcked);
            assert(gw.health().acked == 1);
            assert(gw.health().fault == Fault::None);
            continue;
        }
        assert(state_of(*gw.outbox, "obs") == DeliveryState::Pending);
        assert(gw.outbox->pending_count() == 1);
        assert(gw.health().acked == 0);
        assert(gw.health().rejected == 1);
        assert(gw.health().record_failures == 1);
        assert(gw.health().fault ==
               (reason == 0x87 ? Fault::PublishDenied : Fault::PublishRejected));
        assert(gw.health().reason_code == reason);
        assert(gw.state() == State::Backoff);
    }
}

void test_tls_failures_never_publish() {
    struct Case {
        void (*prepare)(Broker &);
        Fault fault;
    };
    const Case cases[] = {
        {[](Broker &b) { b.certificate_host = "other.test"; }, Fault::CertificateRejected},
        {[](Broker &b) { b.certificate_issuer = "other-ca"; }, Fault::CertificateRejected},
        {[](Broker &b) { b.link = Broker::Link::TlsBroken; }, Fault::TlsFailed},
    };
    for (const auto &c : cases) {
        Broker broker;
        c.prepare(broker);
        Gateway gw(broker);
        put(*gw.outbox, "obs", "secret-free");
        gw.ticks(2);
        assert(gw.state() == State::Backoff);
        assert(gw.health().fault == c.fault);
        assert(gw.health().tls_failures == 1);
        for (int i = 0; i < 10; ++i) {
            gw.wait(60000);
            gw.ticks(1);
        }
        assert(gw.transport.connects == 11);
        assert(gw.health().tls_failures == 11);
        assert(broker.received.empty());
        assert(gw.outbox->pending_count() == 1);
    }
}

void test_lost_puback_retries_identical_bytes() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    const std::string payload = "{\"observationId\":\"obs-1\",\"observedAt\":null}";
    put(*gw.outbox, "obs-1", payload);
    gw.ticks(2);
    assert(broker.received.size() == 1);
    gw.wait(9999);
    assert(gw.state() == State::AwaitingPuback);
    gw.wait(1);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::PubackTimeout);
    assert(gw.health().puback_timeouts == 1);
    assert(gw.transport.disconnects == 1);
    assert(gw.outbox->pending_count() == 1);

    broker.drop_puback = false;
    gw.wait(1000);
    gw.ticks(3);
    assert(broker.received.size() == 2);
    assert(broker.received[1].payload == payload);
    assert(broker.received[1].topic == broker.received[0].topic);
    assert(broker.received[1].attempt != broker.received[0].attempt);
    assert(gw.outbox->pending_count() == 0);
    assert(gw.health().retries == 1);
    assert(gw.health().fault == Fault::None);
}

void test_retry_after_broker_disconnect() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "payload");
    gw.ticks(2);
    gw.transport.push(EventKind::Disconnected);
    gw.ticks(1);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::Disconnected);
    broker.drop_puback = false;
    gw.wait(1000);
    gw.ticks(3);
    assert(broker.received.size() == 2);
    assert(broker.received[0].payload == broker.received[1].payload);
    assert(gw.outbox->pending_count() == 0);
}

void test_enqueue_while_in_flight() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "first-record");
    gw.ticks(2);
    // These calls overwrite the outbox buffers behind the published view.
    put(*gw.outbox, "obs-2", "SECOND-RECORD-THAT-IS-LONGER");
    assert(state_of(*gw.outbox, "obs-2") == DeliveryState::Pending);

    gw.transport.push(EventKind::Puback, gw.transport.last_packet_id());
    broker.drop_puback = false;
    gw.ticks(1);
    assert(state_of(*gw.outbox, "obs-1") == DeliveryState::BrokerAcked);
    assert(state_of(*gw.outbox, "obs-2") == DeliveryState::Pending);
    gw.ticks(1);
    assert(state_of(*gw.outbox, "obs-2") == DeliveryState::BrokerAcked);
    assert(broker.received.size() == 2);

    // Same overwrite, but the first PUBACK is lost.
    put(*gw.outbox, "obs-3", "third");
    broker.drop_puback = true;
    gw.ticks(1);
    put(*gw.outbox, "obs-4", "fourth-overwrites-buffers");
    gw.wait(10000);
    broker.drop_puback = false;
    gw.wait(1000);
    gw.ticks(2);
    assert(broker.received[2].payload == "third");
    assert(broker.received[3].payload == "third");
}

void test_stale_and_mismatched_pubacks_are_ignored() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "payload");
    gw.ticks(2);
    const Attempt first_attempt = gw.transport.attempt();
    const PacketId first_packet = gw.transport.last_packet_id();
    gw.transport.push(EventKind::Puback, first_packet + 1);
    gw.ticks(1);
    assert(gw.state() == State::AwaitingPuback);
    assert(gw.outbox->pending_count() == 1);

    gw.wait(10000);
    // Late PUBACK during backoff.
    gw.transport.events.push_back({first_attempt, EventKind::Puback, first_packet, 0});
    gw.ticks(1);
    assert(gw.outbox->pending_count() == 1);
    gw.wait(1000);
    gw.ticks(1);
    assert(gw.state() == State::AwaitingPuback);
    // The old attempt must not affect the new one, even with the current packet ID.
    const PacketId packet = gw.transport.last_packet_id();
    gw.transport.events.push_back({first_attempt, EventKind::Puback, packet, 0});
    gw.transport.events.push_back({first_attempt, EventKind::Disconnected, 0, 0});
    gw.ticks(1);
    assert(gw.state() == State::AwaitingPuback);
    assert(gw.outbox->pending_count() == 1);
    assert(gw.health().ignored_events == 4);

    gw.transport.push(EventKind::Puback, packet);
    gw.ticks(1);
    assert(gw.outbox->pending_count() == 0);
    // A duplicate PUBACK has nothing left to acknowledge.
    gw.transport.push(EventKind::Puback, packet);
    gw.ticks(1);
    assert(gw.health().acked == 1);
}

void test_new_publisher_ignores_events_of_the_old_one() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "payload");
    gw.ticks(2);
    gw.transport.push(EventKind::Puback, gw.transport.last_packet_id());
    gw.publisher = std::make_unique<Publisher>(*gw.outbox, gw.transport, gw.clock, broker_config(),
                                               identity());
    gw.ticks(2);
    assert(gw.outbox->pending_count() == 1);
    assert(broker.received.size() == 2);
}

void test_wifi_loss_keeps_record_and_reconnects() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    gw.ticks(3, false);
    assert(gw.transport.connects == 0);
    put(*gw.outbox, "obs-1", "payload");
    gw.ticks(2);
    assert(gw.state() == State::AwaitingPuback);
    gw.ticks(1, false);
    assert(gw.state() == State::Offline);
    assert(gw.transport.disconnects == 1);
    assert(gw.outbox->pending_count() == 1);
    gw.wait(3600000, false);
    assert(gw.transport.connects == 1);

    broker.drop_puback = false;
    gw.ticks(3);
    assert(gw.transport.connects == 2);
    assert(broker.received[1].payload == "payload");
    assert(gw.outbox->pending_count() == 0);

    // A PUBACK that arrived just before Wi-Fi went away still counts.
    broker.drop_puback = true;
    put(*gw.outbox, "obs-2", "payload-2");
    gw.ticks(1);
    gw.transport.push(EventKind::Puback, gw.transport.last_packet_id());
    gw.ticks(1, false);
    assert(gw.outbox->pending_count() == 0);
    assert(gw.state() == State::Offline);
}

void test_wifi_flap_does_not_bypass_backoff() {
    Broker broker;
    broker.connack_reason = 0x87;
    Gateway gw(broker);
    gw.ticks(2);
    assert(gw.health().fault == Fault::AuthRejected);
    gw.wait(1000, false);
    gw.wait(1000);
    assert(gw.transport.connects == 1);
    gw.wait(58000);
    assert(gw.transport.connects == 2);
}

void test_reboot_with_pending_record() {
    Broker broker;
    broker.drop_puback = true;
    Gateway gw(broker);
    const std::string payload = "{\"observationId\":\"obs-1\",\"bootCounter\":7}";
    put(*gw.outbox, "obs-1", payload);
    gw.ticks(2);
    assert(broker.received.size() == 1);

    // Same flash, everything else is gone.
    Outbox recovered(gw.flash, outbox_config());
    assert(recovered.open() == OutboxStatus::Ok);
    Transport transport(broker);
    Clock clock;
    clock.now = 0;
    broker.drop_puback = false;
    Publisher publisher(recovered, transport, clock, broker_config(), identity());
    for (int i = 0; i < 3; ++i)
        publisher.tick(true);
    assert(broker.received.size() == 2);
    assert(broker.received[1].payload == payload);
    assert(broker.received[1].topic == broker.received[0].topic);
    assert(recovered.pending_count() == 0);
}

void test_backoff_grows_and_resets_only_after_puback() {
    Broker broker;
    broker.link = Broker::Link::NetworkDown;
    Gateway gw(broker);
    gw.ticks(2);
    assert(gw.health().fault == Fault::NetworkFailed);
    const Millis delays[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000};
    int connects = 1;
    for (const Millis delay : delays) {
        gw.wait(delay - 1);
        assert(gw.transport.connects == connects);
        gw.wait(1);
        assert(gw.transport.connects == ++connects);
        gw.ticks(1);
        assert(gw.state() == State::Backoff);
    }

    // Connecting alone must not reset the delay.
    broker.link = Broker::Link::Accept;
    gw.wait(60000);
    gw.ticks(1);
    assert(gw.state() == State::Connected);
    assert(gw.health().fault == Fault::None);
    gw.transport.push(EventKind::Disconnected);
    gw.ticks(1);
    ++connects;
    gw.wait(59999);
    assert(gw.transport.connects == connects);
    gw.wait(1);
    assert(gw.transport.connects == ++connects);

    // An accepted PUBACK does.
    put(*gw.outbox, "obs", "payload");
    gw.ticks(3);
    assert(gw.health().acked == 1);
    gw.transport.push(EventKind::Disconnected);
    gw.ticks(1);
    gw.wait(1000);
    assert(gw.transport.connects == ++connects);
}

void test_connect_timeout() {
    Broker broker;
    broker.link = Broker::Link::Silent;
    Gateway gw(broker);
    gw.ticks(1);
    gw.wait(29999);
    assert(gw.state() == State::Connecting);
    gw.wait(1);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::ConnectTimeout);
    assert(gw.transport.disconnects == 1);
}

void test_broker_refusals_retry_forever() {
    struct Case {
        std::uint8_t reason;
        Fault fault;
        Millis delay;
    };
    const Case cases[] = {
        {0x85, Fault::AuthRejected, 60000},  {0x86, Fault::AuthRejected, 60000},
        {0x87, Fault::AuthRejected, 60000},  {0x8A, Fault::AuthRejected, 60000},
        {0x8C, Fault::AuthRejected, 60000},  {0x88, Fault::ConnectRefused, 1000},
        {0x89, Fault::ConnectRefused, 1000},
    };
    for (const auto &c : cases) {
        Broker broker;
        broker.connack_reason = c.reason;
        Gateway gw(broker);
        put(*gw.outbox, "obs", "payload");
        gw.ticks(2);
        assert(gw.state() == State::Backoff);
        assert(gw.health().fault == c.fault);
        assert(gw.health().reason_code == c.reason);
        gw.wait(c.delay - 1);
        assert(gw.transport.connects == 1);
        gw.wait(1);
        assert(gw.transport.connects == 2);
        broker.connack_reason = 0;
        gw.ticks(1);
        gw.wait(60000);
        gw.ticks(3);
        assert(gw.outbox->pending_count() == 0);
    }
}

void test_duplicate_client_id_is_visible() {
    Broker broker;
    Gateway gw(broker);
    gw.ticks(2);
    gw.transport.push(EventKind::Disconnected, 0, 0x8E);
    gw.ticks(1);
    assert(gw.health().fault == Fault::SessionTakenOver);
    gw.wait(59999);
    assert(gw.transport.connects == 1);

    // An ordinary TLS read error on an open link is a disconnect, not a TLS setup fault.
    Gateway other(broker);
    other.ticks(2);
    other.transport.push(EventKind::TlsFailed);
    other.ticks(1);
    assert(other.health().fault == Fault::Disconnected);
    assert(other.health().tls_failures == 0);
}

void test_outbox_write_failure_keeps_pending() {
    Broker broker;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "payload");
    gw.ticks(2);
    gw.flash.fail_writes_after(0);
    gw.ticks(1);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::OutboxWriteFailed);
    assert(gw.health().acked == 0);
    assert(state_of(*gw.outbox, "obs-1") == DeliveryState::Pending);

    // Must not hammer the broker or the flash with duplicates.
    gw.wait(59999);
    assert(gw.transport.connects == 1);
    assert(broker.received.size() == 1);
    gw.flash.clear_faults();
    gw.wait(1);
    gw.ticks(3);
    assert(broker.received.size() == 2);
    assert(broker.received[0].payload == broker.received[1].payload);
    assert(gw.outbox->pending_count() == 0);
    assert(gw.health().fault == Fault::None);
}

void test_bad_record_is_reported_not_dropped() {
    Broker broker;
    Gateway gw(broker);
    put(*gw.outbox, "obs-empty", "");
    put(*gw.outbox, "obs-next", "good");
    gw.ticks(2);
    assert(gw.health().fault == Fault::InvalidRecord);
    assert(gw.health().record_sequence == 1);
    assert(gw.health().record_failures == 1);
    assert(!gw.health().record_stalled);
    for (int i = 0; i < 2; ++i) {
        gw.wait(60000);
        gw.ticks(1);
    }
    assert(gw.health().record_failures == 3);
    assert(gw.health().record_stalled);
    assert(broker.received.empty());
    assert(gw.outbox->pending_count() == 2);
}

void test_rejected_head_becomes_stalled_then_recovers() {
    Broker broker;
    broker.puback_reason = 0x99;
    Gateway gw(broker);
    put(*gw.outbox, "obs-1", "one");
    put(*gw.outbox, "obs-2", "two");
    gw.ticks(3);
    for (int i = 0; i < 2; ++i) {
        gw.wait(60000);
        gw.ticks(2);
    }
    assert(gw.health().record_stalled);
    assert(gw.health().record_sequence == 1);
    assert(gw.health().rejected == 3);
    assert(gw.health().retries == 2);
    assert(gw.outbox->pending_count() == 2);
    broker.puback_reason = 0;
    gw.wait(60000);
    gw.ticks(4);
    assert(gw.outbox->pending_count() == 0);
    assert(!gw.health().record_stalled);
    assert(gw.health().record_failures == 0);
}

void test_unopened_outbox_and_refused_publish() {
    Broker broker;
    FakeFlash flash{64 * 1024};
    Outbox closed(flash, outbox_config());
    Transport transport(broker);
    Clock clock;
    Publisher publisher(closed, transport, clock, broker_config(), identity());
    publisher.tick(true);
    publisher.tick(true);
    assert(publisher.health().fault == Fault::OutboxReadFailed);
    assert(publisher.health().record_failures == 1);

    Gateway gw(broker);
    gw.transport.refuse_publish = true;
    put(*gw.outbox, "obs", "payload");
    gw.ticks(2);
    assert(gw.state() == State::Backoff);
    assert(gw.health().fault == Fault::PublishNotSent);
    gw.transport.refuse_publish = false;
    gw.wait(1000);
    gw.ticks(3);
    assert(gw.outbox->pending_count() == 0);
    assert(gw.health().retries == 0);
}

void test_zero_policy_values_do_not_spin() {
    Broker broker;
    broker.link = Broker::Link::NetworkDown;
    Gateway gw(broker);
    gw.publisher = std::make_unique<Publisher>(*gw.outbox, gw.transport, gw.clock, broker_config(),
                                               identity(), Policy{0, 0, 0, 0, 0});
    gw.ticks(20);
    assert(gw.transport.connects == 1);
}

void test_config_validation() {
    struct Case {
        void (*change)(BrokerConfig &, TopicIdentity &);
        ConfigError error;
    };
    static const std::string long_client(kMaxClientIdLen + 1, 'c');
    static const std::string long_part(kMaxTopicPartLen + 1, 'p');
    static const std::string long_host(kMaxHostLen + 1, 'h');
    static const std::string long_user(kMaxUsernameLen + 1, 'u');
    static const std::string long_password(kMaxPasswordLen + 1, 'w');
    using B = BrokerConfig &;
    using T = TopicIdentity &;
    const Case cases[] = {
        {[](B b, T) { b.client_id = nullptr; }, ConfigError::MissingClientId},
        {[](B b, T) { b.client_id = ""; }, ConfigError::MissingClientId},
        {[](B b, T) { b.client_id = "bad id"; }, ConfigError::InvalidClientId},
        {[](B b, T) { b.client_id = long_client.c_str(); }, ConfigError::InvalidClientId},
        {[](B b, T) { b.host = nullptr; }, ConfigError::InvalidHost},
        {[](B b, T) { b.host = "mqtt://broker.test"; }, ConfigError::InvalidHost},
        {[](B b, T) { b.host = long_host.c_str(); }, ConfigError::InvalidHost},
        {[](B b, T) { b.port = 0; }, ConfigError::InvalidPort},
        {[](B b, T) { b.port = 1883; }, ConfigError::InvalidPort},
        {[](B b, T) { b.ca_pem = nullptr; }, ConfigError::MissingTrustAnchor},
        {[](B b, T) { b.ca_pem = ""; }, ConfigError::MissingTrustAnchor},
        {[](B b, T) { b.use_certificate_bundle = true; }, ConfigError::ConflictingTrustAnchors},
        // esp-mqtt treats the literal "NULL" as "no CA".
        {[](B b, T) { b.ca_pem = "NULL"; }, ConfigError::InvalidTrustAnchor},
        {[](B b, T) { b.client_cert_pem = kCa; }, ConfigError::IncompleteClientCertificate},
        {[](B b, T) { b.client_key_pem = kCa; }, ConfigError::IncompleteClientCertificate},
        {[](B b, T) { b.client_cert_pem = b.client_key_pem = "NULL"; },
         ConfigError::IncompleteClientCertificate},
        {[](B b, T) { b.username = nullptr; }, ConfigError::InvalidCredentials},
        {[](B b, T) { b.username = long_user.c_str(); }, ConfigError::InvalidCredentials},
        {[](B b, T) { b.password = long_password.c_str(); }, ConfigError::InvalidCredentials},
        {[](B, T t) { t.home_id = nullptr; }, ConfigError::InvalidHomeId},
        {[](B, T t) { t.home_id = "a/b"; }, ConfigError::InvalidHomeId},
        {[](B, T t) { t.gateway_id = "+"; }, ConfigError::InvalidGatewayId},
        {[](B, T t) { t.gateway_id = ""; }, ConfigError::InvalidGatewayId},
        {[](B, T t) { t.device_id = "#"; }, ConfigError::InvalidDeviceId},
        {[](B, T t) { t.device_id = long_part.c_str(); }, ConfigError::InvalidDeviceId},
    };
    for (const auto &c : cases) {
        auto config = broker_config();
        auto topic = identity();
        c.change(config, topic);
        assert(validate(config, topic) == c.error);
        Broker broker;
        Gateway gw(broker, config, topic);
        put(*gw.outbox, "obs", "payload");
        for (int i = 0; i < 5; ++i)
            gw.wait(60000);
        assert(gw.state() == State::ConfigInvalid);
        assert(gw.health().config_error == c.error);
        assert(gw.transport.connects == 0);
        assert(gw.outbox->pending_count() == 1);
    }

    auto bundle = broker_config();
    bundle.ca_pem = "";
    bundle.use_certificate_bundle = true;
    assert(validate(bundle, identity()) == ConfigError::None);
    auto mutual = broker_config();
    mutual.username = mutual.password = "";
    mutual.client_cert_pem = mutual.client_key_pem = kCa;
    assert(validate(mutual, identity()) == ConfigError::None);

    const std::string longest(kMaxTopicPartLen, 'p');
    Broker broker;
    Gateway gw(broker, broker_config(), {longest.c_str(), longest.c_str(), longest.c_str()});
    assert(std::strlen(gw.publisher->topic()) == kMaxTopicLen);
    assert(gw.publisher->topic() ==
           "care/observation/v1/home/" + longest + "/gateway/" + longest + "/device/" + longest);
}

void test_names_are_distinct() {
    assert(std::string(to_string(Fault::PublishDenied)) == "publish_denied");
    assert(std::string(to_string(State::AwaitingPuback)) == "awaiting_puback");
    assert(std::string(to_string(ConfigError::MissingTrustAnchor)) == "missing_trust_anchor");
}

} // namespace

int main() {
    test_publishes_and_marks_in_order();
    test_one_record_in_flight();
    test_maximum_payload_is_unchanged();
    test_two_gateways_have_own_client_and_topic();
    test_denied_publish_never_acks();
    test_every_puback_reason_code();
    test_tls_failures_never_publish();
    test_lost_puback_retries_identical_bytes();
    test_retry_after_broker_disconnect();
    test_enqueue_while_in_flight();
    test_stale_and_mismatched_pubacks_are_ignored();
    test_new_publisher_ignores_events_of_the_old_one();
    test_wifi_loss_keeps_record_and_reconnects();
    test_wifi_flap_does_not_bypass_backoff();
    test_reboot_with_pending_record();
    test_backoff_grows_and_resets_only_after_puback();
    test_connect_timeout();
    test_broker_refusals_retry_forever();
    test_duplicate_client_id_is_visible();
    test_outbox_write_failure_keeps_pending();
    test_bad_record_is_reported_not_dropped();
    test_rejected_head_becomes_stalled_then_recovers();
    test_unopened_outbox_and_refused_publish();
    test_zero_policy_values_do_not_spin();
    test_config_validation();
    test_names_are_distinct();
    std::puts("publisher tests passed");
}
