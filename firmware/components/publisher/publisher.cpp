#include "publisher.hpp"

#include <cstring>

namespace kumi {
namespace publisher {
namespace {

// MQTT 5 reason codes used for decisions.
constexpr std::uint8_t kSuccess = 0x00;
constexpr std::uint8_t kNoMatchingSubscribers = 0x10;
constexpr std::uint8_t kInvalidClientId = 0x85;
constexpr std::uint8_t kBadCredentials = 0x86;
constexpr std::uint8_t kNotAuthorized = 0x87;
constexpr std::uint8_t kBanned = 0x8A;
constexpr std::uint8_t kBadAuthMethod = 0x8C;
constexpr std::uint8_t kSessionTakenOver = 0x8E;

constexpr std::uint16_t kPlainMqttPort = 1883;
constexpr char kPemBegin[] = "-----BEGIN ";

bool absent(const char *text) { return text == nullptr || *text == '\0'; }

bool fits(const char *text, std::size_t max_len) {
    for (std::size_t i = 0; i <= max_len; ++i) {
        if (text[i] == '\0')
            return true;
    }
    return false;
}

bool alphanumeric(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool valid_token(const char *text, std::size_t max_len) {
    if (absent(text) || !fits(text, max_len))
        return false;
    for (; *text; ++text) {
        if (!alphanumeric(*text) && *text != '_' && *text != '-')
            return false;
    }
    return true;
}

bool valid_host(const char *text) {
    if (absent(text) || !fits(text, kMaxHostLen))
        return false;
    for (; *text; ++text) {
        if (!alphanumeric(*text) && *text != '.' && *text != '-')
            return false;
    }
    return true;
}

bool valid_pem(const char *text) {
    return std::strncmp(text, kPemBegin, sizeof(kPemBegin) - 1) == 0;
}

char *append(char *out, const char *text) {
    const std::size_t len = std::strlen(text);
    std::memcpy(out, text, len);
    return out + len;
}

bool is_link_fault(Fault fault) {
    switch (fault) {
    case Fault::NetworkFailed:
    case Fault::TlsFailed:
    case Fault::CertificateRejected:
    case Fault::ConnectTimeout:
    case Fault::ConnectRefused:
    case Fault::AuthRejected:
    case Fault::Disconnected:
        return true;
    default:
        return false;
    }
}

bool is_auth_reason(std::uint8_t reason) {
    return reason == kInvalidClientId || reason == kBadCredentials || reason == kNotAuthorized ||
           reason == kBanned || reason == kBadAuthMethod;
}

Millis nonzero(Millis value) { return value == 0 ? 1 : value; }

} // namespace

ConfigError validate(const BrokerConfig &broker, const TopicIdentity &identity) {
    if (absent(broker.client_id))
        return ConfigError::MissingClientId;
    if (!valid_token(broker.client_id, kMaxClientIdLen))
        return ConfigError::InvalidClientId;
    if (!valid_host(broker.host))
        return ConfigError::InvalidHost;
    if (broker.port == 0 || broker.port == kPlainMqttPort)
        return ConfigError::InvalidPort;

    const bool has_ca = !absent(broker.ca_pem);
    if (!has_ca && !broker.use_certificate_bundle)
        return ConfigError::MissingTrustAnchor;
    if (has_ca && broker.use_certificate_bundle)
        return ConfigError::ConflictingTrustAnchors;
    if (has_ca && !valid_pem(broker.ca_pem))
        return ConfigError::InvalidTrustAnchor;

    const bool has_cert = !absent(broker.client_cert_pem);
    const bool has_key = !absent(broker.client_key_pem);
    if (has_cert != has_key)
        return ConfigError::IncompleteClientCertificate;
    if (has_cert && (!valid_pem(broker.client_cert_pem) || !valid_pem(broker.client_key_pem)))
        return ConfigError::IncompleteClientCertificate;

    const bool has_user = !absent(broker.username);
    const bool has_password = !absent(broker.password);
    if ((has_password && !has_user) || (has_user && !fits(broker.username, kMaxUsernameLen)) ||
        (has_password && !fits(broker.password, kMaxPasswordLen)))
        return ConfigError::InvalidCredentials;

    if (!valid_token(identity.home_id, kMaxTopicPartLen))
        return ConfigError::InvalidHomeId;
    if (!valid_token(identity.gateway_id, kMaxTopicPartLen))
        return ConfigError::InvalidGatewayId;
    if (!valid_token(identity.device_id, kMaxTopicPartLen))
        return ConfigError::InvalidDeviceId;
    return ConfigError::None;
}

Publisher::Publisher(Outbox &outbox, MqttTransport &transport, const MonotonicClock &clock,
                     const BrokerConfig &broker, const TopicIdentity &identity,
                     const Policy &policy)
    : outbox_(outbox), transport_(transport), clock_(clock), broker_(broker), policy_(policy) {
    policy_.connect_timeout_ms = nonzero(policy_.connect_timeout_ms);
    policy_.puback_timeout_ms = nonzero(policy_.puback_timeout_ms);
    policy_.backoff_initial_ms = nonzero(policy_.backoff_initial_ms);
    if (policy_.backoff_max_ms < policy_.backoff_initial_ms)
        policy_.backoff_max_ms = policy_.backoff_initial_ms;
    next_backoff_ = policy_.backoff_initial_ms;

    health_.config_error = validate(broker, identity);
    if (health_.config_error != ConfigError::None) {
        state_ = State::ConfigInvalid;
        return;
    }
    char *end = append(topic_, kTopicHome);
    end = append(end, identity.home_id);
    end = append(end, kTopicGateway);
    end = append(end, identity.gateway_id);
    end = append(end, kTopicDevice);
    append(end, identity.device_id);
}

void Publisher::tick(bool wifi_ready) {
    if (state_ == State::ConfigInvalid)
        return;
    const Millis now = clock_.monotonic_ms();

    // Events first: a PUBACK that already arrived counts even if Wi-Fi just dropped.
    TransportEvent event;
    for (int i = 0; i < kMaxEventsPerTick && transport_.poll_event(&event); ++i)
        handle(event, now);

    if (!wifi_ready) {
        // Keep waiting out a backoff so that a Wi-Fi flap cannot bypass it.
        if (state_ == State::Connecting || link_up()) {
            close();
            enter(State::Offline, now);
        }
        return;
    }

    switch (state_) {
    case State::Offline:
        connect(now);
        break;
    case State::Backoff:
        if (now - since_ >= wait_)
            connect(now);
        break;
    case State::Connecting:
        if (now - since_ >= policy_.connect_timeout_ms)
            fail(Fault::ConnectTimeout, now);
        break;
    case State::AwaitingPuback:
        if (now - since_ >= policy_.puback_timeout_ms) {
            ++health_.puback_timeouts;
            fail(Fault::PubackTimeout, now);
        }
        break;
    case State::Connected:
        publish_next(now);
        break;
    case State::ConfigInvalid:
        break;
    }
}

void Publisher::handle(const TransportEvent &event, Millis now) {
    // attempt_ is 0 while no connection is wanted, and no attempt has number 0.
    if (event.attempt == 0 || event.attempt != attempt_) {
        ++health_.ignored_events;
        return;
    }
    switch (event.kind) {
    case EventKind::Connected:
        if (state_ != State::Connecting)
            return;
        if (is_link_fault(health_.fault)) {
            health_.fault = Fault::None;
            health_.reason_code = 0;
        }
        enter(State::Connected, now);
        return;
    case EventKind::Puback:
        if (state_ != State::AwaitingPuback || event.packet_id != packet_id_) {
            ++health_.ignored_events;
            return;
        }
        handle_puback(event.reason_code, now);
        return;
    case EventKind::ConnectRefused:
        if (is_auth_reason(event.reason_code))
            fail(Fault::AuthRejected, now, Wait::Maximum, event.reason_code);
        else
            fail(Fault::ConnectRefused, now, Wait::Exponential, event.reason_code);
        return;
    case EventKind::TlsFailed:
    case EventKind::CertificateRejected:
        if (!link_up()) {
            ++health_.tls_failures;
            fail(event.kind == EventKind::TlsFailed ? Fault::TlsFailed : Fault::CertificateRejected,
                 now);
            return;
        }
        break; // a TLS read or write error on an open link is a lost connection
    case EventKind::NetworkFailed:
        if (!link_up()) {
            fail(Fault::NetworkFailed, now);
            return;
        }
        break;
    case EventKind::Disconnected:
        if (event.reason_code == kSessionTakenOver) {
            fail(Fault::SessionTakenOver, now, Wait::Maximum, event.reason_code);
            return;
        }
        if (is_auth_reason(event.reason_code)) {
            fail(Fault::AuthRejected, now, Wait::Maximum, event.reason_code);
            return;
        }
        break;
    }
    fail(Fault::Disconnected, now, Wait::Exponential, event.reason_code);
}

void Publisher::handle_puback(std::uint8_t reason_code, Millis now) {
    // The only PUBACK success codes in MQTT 5. An undefined code proves nothing,
    // so it must not release the record.
    if (reason_code != kSuccess && reason_code != kNoMatchingSubscribers) {
        ++health_.rejected;
        if (reason_code == kNotAuthorized)
            fail(Fault::PublishDenied, now, Wait::Maximum, reason_code);
        else
            fail(Fault::PublishRejected, now, Wait::Exponential, reason_code);
        return;
    }
    // Every attempt costs flash writes and a duplicate publish, so go slowly.
    if (outbox_.mark_broker_acked(record_id_, record_id_len_) != OutboxStatus::Ok) {
        fail(Fault::OutboxWriteFailed, now, Wait::Maximum);
        return;
    }
    ++health_.acked;
    health_.fault = Fault::None;
    health_.reason_code = 0;
    health_.record_failures = 0;
    next_backoff_ = policy_.backoff_initial_ms;
    enter(State::Connected, now);
}

void Publisher::connect(Millis now) {
    attempt_ = transport_.begin_connect(broker_);
    enter(State::Connecting, now);
}

void Publisher::publish_next(Millis now) {
    ObservationView view;
    const OutboxStatus status = outbox_.peek_pending(&view);
    if (status == OutboxStatus::Empty)
        return;
    if (status != OutboxStatus::Ok) {
        ++health_.record_failures;
        fail(Fault::OutboxReadFailed, now, Wait::Maximum);
        return;
    }
    if (view.sequence != health_.record_sequence) {
        health_.record_sequence = view.sequence;
        health_.record_failures = 0;
        record_sent_ = false;
    }
    if (view.id_len == 0 || view.id_len > sizeof(record_id_) || view.payload_len == 0) {
        ++health_.record_failures;
        fail(Fault::InvalidRecord, now, Wait::Maximum);
        return;
    }

    // The view dies at the next Outbox call. Keep the ID; the transport copies
    // the payload, and a retry reads the same stored bytes from flash again.
    std::memcpy(record_id_, view.id, view.id_len);
    record_id_len_ = view.id_len;
    packet_id_ = transport_.publish(topic_, view.payload, view.payload_len);
    if (packet_id_ <= 0) {
        ++health_.record_failures;
        fail(Fault::PublishNotSent, now);
        return;
    }
    if (record_sent_)
        ++health_.retries;
    record_sent_ = true;
    enter(State::AwaitingPuback, now);
}

void Publisher::fail(Fault fault, Millis now, Wait wait, std::uint8_t reason_code) {
    if (state_ == State::AwaitingPuback)
        ++health_.record_failures;
    health_.fault = fault;
    health_.reason_code = reason_code;
    if (wait == Wait::Maximum) {
        wait_ = policy_.backoff_max_ms;
    } else {
        wait_ = next_backoff_;
        next_backoff_ =
            next_backoff_ > policy_.backoff_max_ms / 2 ? policy_.backoff_max_ms : next_backoff_ * 2;
    }
    close();
    enter(State::Backoff, now);
}

void Publisher::enter(State state, Millis now) {
    state_ = state;
    since_ = now;
}

void Publisher::close() {
    transport_.disconnect();
    attempt_ = 0;
    packet_id_ = 0;
}

Health Publisher::health() const {
    Health result = health_;
    result.state = state_;
    result.record_stalled =
        health_.record_failures > 0 && health_.record_failures >= policy_.stalled_after_failures;
    return result;
}

const char *to_string(State value) {
    switch (value) {
    case State::Offline:
        return "offline";
    case State::Connecting:
        return "connecting";
    case State::Connected:
        return "connected";
    case State::AwaitingPuback:
        return "awaiting_puback";
    case State::Backoff:
        return "backoff";
    case State::ConfigInvalid:
        return "config_invalid";
    }
    return "unknown";
}

const char *to_string(Fault value) {
    switch (value) {
    case Fault::None:
        return "none";
    case Fault::NetworkFailed:
        return "network_failed";
    case Fault::TlsFailed:
        return "tls_failed";
    case Fault::CertificateRejected:
        return "certificate_rejected";
    case Fault::ConnectTimeout:
        return "connect_timeout";
    case Fault::ConnectRefused:
        return "connect_refused";
    case Fault::AuthRejected:
        return "auth_rejected";
    case Fault::Disconnected:
        return "disconnected";
    case Fault::SessionTakenOver:
        return "session_taken_over";
    case Fault::PubackTimeout:
        return "puback_timeout";
    case Fault::PublishDenied:
        return "publish_denied";
    case Fault::PublishRejected:
        return "publish_rejected";
    case Fault::PublishNotSent:
        return "publish_not_sent";
    case Fault::InvalidRecord:
        return "invalid_record";
    case Fault::OutboxReadFailed:
        return "outbox_read_failed";
    case Fault::OutboxWriteFailed:
        return "outbox_write_failed";
    }
    return "unknown";
}

const char *to_string(ConfigError value) {
    switch (value) {
    case ConfigError::None:
        return "none";
    case ConfigError::MissingClientId:
        return "missing_client_id";
    case ConfigError::InvalidClientId:
        return "invalid_client_id";
    case ConfigError::InvalidHost:
        return "invalid_host";
    case ConfigError::InvalidPort:
        return "invalid_port";
    case ConfigError::MissingTrustAnchor:
        return "missing_trust_anchor";
    case ConfigError::ConflictingTrustAnchors:
        return "conflicting_trust_anchors";
    case ConfigError::InvalidTrustAnchor:
        return "invalid_trust_anchor";
    case ConfigError::IncompleteClientCertificate:
        return "incomplete_client_certificate";
    case ConfigError::InvalidCredentials:
        return "invalid_credentials";
    case ConfigError::InvalidHomeId:
        return "invalid_home_id";
    case ConfigError::InvalidGatewayId:
        return "invalid_gateway_id";
    case ConfigError::InvalidDeviceId:
        return "invalid_device_id";
    }
    return "unknown";
}

} // namespace publisher
} // namespace kumi
