#pragma once
#include "outbox.hpp"
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace publisher {

using Millis = std::uint64_t;
using Attempt = std::uint64_t;
using PacketId = std::int32_t;

constexpr std::size_t kMaxTopicPartLen = 100; // observation-v1 gatewayId and deviceId limit
constexpr std::size_t kMaxClientIdLen = 48;
constexpr std::size_t kMaxHostLen = 128;
constexpr std::size_t kMaxUsernameLen = 64;
constexpr std::size_t kMaxPasswordLen = 64;

constexpr char kTopicHome[] = "care/observation/v1/home/";
constexpr char kTopicGateway[] = "/gateway/";
constexpr char kTopicDevice[] = "/device/";
constexpr std::size_t kMaxTopicLen = (sizeof(kTopicHome) - 1) + (sizeof(kTopicGateway) - 1) +
                                     (sizeof(kTopicDevice) - 1) + 3 * kMaxTopicPartLen;

// Upper bound of one encoded PUBLISH: topic, payload, and MQTT 5 framing.
constexpr std::size_t kMaxPublishPacketLen = kMaxTopicLen + Outbox::kMaxPayloadLen + 32;

// Borrowed NUL-terminated strings. The caller keeps them alive for as long as
// the Publisher and its transport. Null and "" both mean absent.
//
// Exactly one trust source is required: ca_pem or use_certificate_bundle.
// Hostname verification is always on and has no switch here.
struct BrokerConfig {
    const char *host = nullptr;
    std::uint16_t port = 8883;
    const char *client_id = nullptr;
    const char *username = nullptr;
    const char *password = nullptr;
    const char *ca_pem = nullptr;
    bool use_certificate_bundle = false;
    const char *client_cert_pem = nullptr;
    const char *client_key_pem = nullptr;
};

// Topic identity. Injected, never parsed out of a payload.
struct TopicIdentity {
    const char *home_id = nullptr;
    const char *gateway_id = nullptr;
    const char *device_id = nullptr;
};

struct Policy {
    Millis connect_timeout_ms = 30000;
    Millis puback_timeout_ms = 10000;
    Millis backoff_initial_ms = 1000;
    Millis backoff_max_ms = 60000;
    std::uint32_t stalled_after_failures = 3;
};

enum class ConfigError : std::uint8_t {
    None,
    MissingClientId,
    InvalidClientId,
    InvalidHost,
    InvalidPort,
    MissingTrustAnchor,
    ConflictingTrustAnchors,
    InvalidTrustAnchor,
    IncompleteClientCertificate,
    InvalidCredentials,
    InvalidHomeId,
    InvalidGatewayId,
    InvalidDeviceId,
};

enum class State : std::uint8_t {
    Offline,
    Connecting,
    Connected,
    AwaitingPuback,
    Backoff,
    ConfigInvalid, // terminal: local configuration can never work
};

enum class Fault : std::uint8_t {
    None,
    NetworkFailed,
    TlsFailed,
    CertificateRejected, // CA, hostname or validity check failed
    ConnectTimeout,
    ConnectRefused,
    AuthRejected,
    Disconnected,
    SessionTakenOver, // usually another board using the same client ID
    PubackTimeout,
    PublishDenied, // broker ACL
    PublishRejected,
    PublishNotSent,
    InvalidRecord,
    OutboxReadFailed,
    OutboxWriteFailed,
};

enum class EventKind : std::uint8_t {
    Connected,
    Puback,
    Disconnected,
    NetworkFailed,
    TlsFailed,
    CertificateRejected,
    ConnectRefused,
};

struct TransportEvent {
    Attempt attempt = 0;
    EventKind kind = EventKind::Disconnected;
    PacketId packet_id = 0;
    std::uint8_t reason_code = 0; // MQTT 5 reason code, 0 when the broker sent none
};

// One MQTT 5 connection over verified TLS. Every method returns promptly and is
// called by the owner task only. Implementations collect their own callbacks in
// a bounded queue, tag each event with its attempt, and never reconnect or
// retransmit by themselves: kumi::Outbox is the only durable queue.
class MqttTransport {
  public:
    virtual ~MqttTransport() = default;
    MqttTransport(const MqttTransport &) = delete;
    MqttTransport &operator=(const MqttTransport &) = delete;

    // Replaces any earlier connection. Attempt numbers belong to the transport,
    // so a new Publisher on the same transport cannot reuse an old one.
    Attempt begin_connect(const BrokerConfig &config) {
        if (++last_attempt_ == 0)
            ++last_attempt_;
        start_connect(last_attempt_, config);
        return last_attempt_;
    }

    virtual void disconnect() = 0; // idempotent

    // QoS 1, not retained. Copies topic and payload before returning. Returns
    // the packet ID that the PUBACK will carry, or a value <= 0 if not sent.
    virtual PacketId publish(const char *topic, const std::uint8_t *payload,
                             std::size_t payload_len) = 0;

    virtual bool poll_event(TransportEvent *out) = 0;

  protected:
    MqttTransport() = default;
    virtual void start_connect(Attempt attempt, const BrokerConfig &config) = 0;

  private:
    Attempt last_attempt_ = 0;
};

class MonotonicClock {
  public:
    virtual ~MonotonicClock() = default;
    virtual Millis monotonic_ms() const = 0;
};

// Contains no host, identity, credential, topic or payload.
struct Health {
    State state = State::Offline;
    ConfigError config_error = ConfigError::None;
    // Latest unresolved problem. Connection faults clear on connect. The rest,
    // from SessionTakenOver on, clear once a record is acknowledged and stored.
    Fault fault = Fault::None;
    std::uint8_t reason_code = 0; // MQTT 5 reason behind `fault`, if any
    // Outbox sequence of the record at the head of the queue, 0 if none was read.
    std::uint64_t record_sequence = 0;
    // Consecutive failed deliveries of that record. The queue is strict FIFO, so
    // a stalled head also holds back every later record.
    std::uint32_t record_failures = 0;
    bool record_stalled = false;
    std::uint32_t acked = 0;
    std::uint32_t retries = 0;
    std::uint32_t puback_timeouts = 0;
    std::uint32_t rejected = 0;
    std::uint32_t tls_failures = 0;
    std::uint32_t ignored_events = 0; // stale attempt or wrong packet ID
};

// Sends the oldest pending outbox record, waits for its PUBACK, marks it, then
// moves on. One record in flight. Call every method from the task that owns the
// Outbox. No heap, no locks, no blocking apart from Outbox flash access.
class Publisher {
  public:
    Publisher(Outbox &outbox, MqttTransport &transport, const MonotonicClock &clock,
              const BrokerConfig &broker, const TopicIdentity &identity, const Policy &policy = {});
    Publisher(const Publisher &) = delete;
    Publisher &operator=(const Publisher &) = delete;

    // tick(false) drops the connection and keeps every pending record.
    void tick(bool wifi_ready);

    State state() const { return state_; }
    Health health() const;
    const char *topic() const { return topic_; }

  private:
    static constexpr int kMaxEventsPerTick = 8;
    enum class Wait { Exponential, Maximum };

    void handle(const TransportEvent &event, Millis now);
    void handle_puback(std::uint8_t reason_code, Millis now);
    void connect(Millis now);
    void publish_next(Millis now);
    void fail(Fault fault, Millis now, Wait wait = Wait::Exponential, std::uint8_t reason_code = 0);
    void enter(State state, Millis now);
    void close();
    bool link_up() const { return state_ == State::Connected || state_ == State::AwaitingPuback; }

    Outbox &outbox_;
    MqttTransport &transport_;
    const MonotonicClock &clock_;
    BrokerConfig broker_;
    Policy policy_;
    char topic_[kMaxTopicLen + 1]{};

    State state_ = State::Offline;
    Millis since_ = 0;
    Millis wait_ = 0;
    Millis next_backoff_ = 0;
    Attempt attempt_ = 0;
    PacketId packet_id_ = 0;
    std::uint8_t record_id_[Outbox::kMaxIdLen]{};
    std::size_t record_id_len_ = 0;
    bool record_sent_ = false;
    Health health_{};
};

ConfigError validate(const BrokerConfig &broker, const TopicIdentity &identity);

const char *to_string(State value);
const char *to_string(Fault value);
const char *to_string(ConfigError value);

} // namespace publisher
} // namespace kumi
