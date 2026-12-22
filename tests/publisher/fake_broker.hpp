#pragma once
#include "publisher.hpp"
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace fake {

using namespace kumi::publisher;

struct Message {
    std::string client_id;
    std::string topic;
    std::string payload;
    Attempt attempt;
    PacketId packet_id;
};

// In-memory broker. It answers through transport events and opens no socket.
struct Broker {
    enum class Link { Accept, Silent, NetworkDown, TlsBroken };

    std::string certificate_host = "broker.test";
    std::string certificate_issuer = "-----BEGIN CERTIFICATE-----\nSYNTHETIC-CA\n";
    Link link = Link::Accept;
    std::uint8_t connack_reason = 0;
    std::uint8_t puback_reason = 0;
    bool drop_puback = false;
    bool enforce_acl = false;
    std::map<std::string, std::string> acl; // client ID -> the only topic it may publish

    std::vector<Message> received; // every PUBLISH that reached the broker
    std::vector<Message> accepted; // only the ones it took responsibility for
};

class Transport : public MqttTransport {
  public:
    explicit Transport(Broker &broker) : broker_(broker) {}

    void disconnect() override {
        ++disconnects;
        connected_ = false;
    }

    PacketId publish(const char *topic, const std::uint8_t *payload, std::size_t len) override {
        if (refuse_publish || !connected_)
            return -1;
        const Message message{client_id_, topic, std::string(payload, payload + len), attempt_,
                              ++last_packet_id_};
        broker_.received.push_back(message);
        std::uint8_t reason = broker_.puback_reason;
        const auto allowed = broker_.acl.find(client_id_);
        if (broker_.enforce_acl &&
            (allowed == broker_.acl.end() || allowed->second != message.topic))
            reason = 0x87;
        if (reason == 0x00 || reason == 0x10)
            broker_.accepted.push_back(message);
        if (!broker_.drop_puback)
            push(EventKind::Puback, message.packet_id, reason);
        return message.packet_id;
    }

    bool poll_event(TransportEvent *out) override {
        if (events.empty())
            return false;
        *out = events.front();
        events.pop_front();
        return true;
    }

    void push(EventKind kind, PacketId packet_id = 0, std::uint8_t reason = 0) {
        events.push_back({attempt_, kind, packet_id, reason});
    }
    Attempt attempt() const { return attempt_; }
    PacketId last_packet_id() const { return last_packet_id_; }

    std::deque<TransportEvent> events;
    bool refuse_publish = false;
    int connects = 0;
    int disconnects = 0;

  protected:
    void start_connect(Attempt attempt, const BrokerConfig &config) override {
        ++connects;
        attempt_ = attempt;
        client_id_ = config.client_id;
        connected_ = false;
        switch (broker_.link) {
        case Broker::Link::Silent:
            return;
        case Broker::Link::NetworkDown:
            return push(EventKind::NetworkFailed);
        case Broker::Link::TlsBroken:
            return push(EventKind::TlsFailed);
        case Broker::Link::Accept:
            break;
        }
        if (broker_.certificate_host != config.host ||
            (!config.use_certificate_bundle && broker_.certificate_issuer != config.ca_pem))
            return push(EventKind::CertificateRejected);
        if (broker_.connack_reason)
            return push(EventKind::ConnectRefused, 0, broker_.connack_reason);
        connected_ = true;
        push(EventKind::Connected);
    }

  private:
    Broker &broker_;
    std::string client_id_;
    Attempt attempt_ = 0;
    PacketId last_packet_id_ = 0;
    bool connected_ = false;
};

struct Clock : MonotonicClock {
    Millis now = 1000;
    Millis monotonic_ms() const override { return now; }
};

} // namespace fake
