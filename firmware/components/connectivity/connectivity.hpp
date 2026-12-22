#pragma once

#include <cstdint>
#include <string_view>

namespace kumi::connectivity {

using Millis = std::uint64_t;

// Borrowed configuration: the caller owns this storage for the controller's lifetime.
struct Credentials {
    std::string_view ssid;
    std::string_view password;
};

enum class LinkStatus { offline, connecting, online, bad_credentials };
enum class SyncStatus { pending, ready, failed };
enum class LinkFault { none, empty_ssid, bad_credentials, disconnected, timeout };

using Attempt = std::uint64_t;

struct LinkObservation {
    Attempt attempt{0};
    LinkStatus status{LinkStatus::offline};
};

struct ClockObservation {
    Attempt attempt{0};
    SyncStatus status{SyncStatus::pending};
    std::int64_t unix_seconds{0};
    Millis completed_at_ms{0};
};

// A generation belongs to the adapter, not the controller. Recreating a controller
// while reusing an adapter cannot reuse an old attempt ID.
class AttemptSequence {
  public:
    AttemptSequence() = default;
    AttemptSequence(const AttemptSequence &) = delete;
    AttemptSequence &operator=(const AttemptSequence &) = delete;

    Attempt next() {
        if (++last_ == 0) {
            ++last_;
        }
        return last_;
    }

  private:
    Attempt last_{0};
};

class WifiAdapter {
  public:
    virtual ~WifiAdapter() = default;
    Attempt begin(Credentials credentials) {
        const auto attempt = attempts_.next();
        start(attempt, credentials);
        return attempt;
    }

    virtual LinkObservation status() const = 0;
    virtual void cancel() = 0;

  protected:
    virtual void start(Attempt attempt, Credentials credentials) = 0;

  private:
    AttemptSequence attempts_;
};

class ClockAdapter {
  public:
    virtual ~ClockAdapter() = default;
    virtual Millis monotonic_ms() const = 0;

    Attempt begin_sync() {
        const auto attempt = attempts_.next();
        start_sync(attempt);
        return attempt;
    }

    virtual ClockObservation sync_status() const = 0;
    virtual void cancel_sync() = 0;

  protected:
    virtual void start_sync(Attempt attempt) = 0;

  private:
    AttemptSequence attempts_;
};

struct RetryPolicy {
    Millis initial_ms;
    Millis maximum_ms;
};

struct Config {
    RetryPolicy wifi_retry{1000, 60000};
    RetryPolicy clock_retry{1000, 60000};
    Millis connect_timeout_ms{15000};
    Millis sync_timeout_ms{10000};
    // 2025-01-01 UTC is a sanity floor, not proof of accurate time.
    std::int64_t minimum_unix_seconds{1735689600};
    Millis maximum_sync_age_ms{3600000};
};

// Drive from one cooperative loop, separately from BLE. Adapters must return promptly:
// issue asynchronous commands, expose their current status, and never wait in these methods.
// Call tick() before reading readiness. Readiness is not persisted across boots or link loss.
class Connectivity {
  public:
    Connectivity(WifiAdapter &wifi, ClockAdapter &clock, Credentials credentials,
                 Config config = {})
        : wifi_(wifi), clock_(clock), credentials_(credentials), config_(config),
          wifi_retry_(config.wifi_retry), clock_retry_(config.clock_retry) {}

    Connectivity(const Connectivity &) = delete;
    Connectivity &operator=(const Connectivity &) = delete;

    void tick() {
        const auto now = clock_.monotonic_ms();
        if (!started_) {
            clock_.cancel_sync();
            started_ = true;
        }
        poll_wifi(now);
        if (wifi_ready()) {
            poll_clock(now);
        }
    }

    bool wifi_ready() const { return wifi_phase_ == Phase::ready; }
    bool clock_ready() const { return wifi_ready() && clock_phase_ == Phase::ready; }
    LinkFault link_fault() const { return link_fault_; }

  private:
    enum class Phase { idle, active, backoff, ready };

    static Millis nonzero(Millis value) { return value == 0 ? 1 : value; }

    class Backoff {
      public:
        explicit Backoff(RetryPolicy policy)
            : initial_(nonzero(policy.initial_ms)),
              maximum_(policy.maximum_ms < initial_ ? initial_ : policy.maximum_ms),
              next_(initial_) {}

        void reset() { next_ = initial_; }

        Millis take() {
            const auto delay = next_;
            next_ = next_ > maximum_ / 2 ? maximum_ : next_ * 2;
            return delay;
        }

      private:
        Millis initial_;
        Millis maximum_;
        Millis next_;
    };

    void poll_wifi(Millis now) {
        switch (wifi_phase_) {
        case Phase::idle:
        case Phase::backoff:
            if (wifi_phase_ == Phase::idle || now - wifi_since_ >= wifi_wait_) {
                wifi_.cancel();
                if (credentials_.ssid.empty()) {
                    link_fault_ = LinkFault::empty_ssid;
                    wifi_phase_ = Phase::backoff;
                    wifi_since_ = now;
                    wifi_wait_ = wifi_retry_.take();
                    break;
                }
                wifi_attempt_ = wifi_.begin(credentials_);
                wifi_since_ = now;
                wifi_phase_ = Phase::active;
            }
            break;
        case Phase::active: {
            const auto link = wifi_.status();
            if (link.attempt == wifi_attempt_ && link.status == LinkStatus::online) {
                wifi_phase_ = Phase::ready;
                wifi_retry_.reset();
                link_fault_ = LinkFault::none;
            } else if (link.attempt == wifi_attempt_ &&
                       link.status == LinkStatus::bad_credentials) {
                retry_wifi(now, LinkFault::bad_credentials);
            } else if (link.attempt == wifi_attempt_ && link.status == LinkStatus::offline) {
                retry_wifi(now, LinkFault::disconnected);
            } else if (now - wifi_since_ >= nonzero(config_.connect_timeout_ms)) {
                retry_wifi(now, LinkFault::timeout);
            }
            break;
        }
        case Phase::ready: {
            const auto link = wifi_.status();
            if (link.attempt != wifi_attempt_ || link.status != LinkStatus::online) {
                retry_wifi(now, link.attempt == wifi_attempt_ &&
                                        link.status == LinkStatus::bad_credentials
                                    ? LinkFault::bad_credentials
                                    : LinkFault::disconnected);
            }
            break;
        }
        }
    }

    void retry_wifi(Millis now, LinkFault fault) {
        if (clock_phase_ == Phase::active || clock_phase_ == Phase::ready) {
            clock_.cancel_sync();
        }
        clock_phase_ = Phase::idle;
        clock_retry_.reset();
        wifi_.cancel();
        link_fault_ = fault;
        wifi_since_ = now;
        wifi_wait_ = wifi_retry_.take();
        wifi_phase_ = Phase::backoff;
    }

    bool fresh_clock(ClockObservation sample, Millis now) const {
        return sample.attempt == clock_attempt_ && sample.status == SyncStatus::ready &&
               sample.unix_seconds >= config_.minimum_unix_seconds &&
               now - sample.completed_at_ms <= now - clock_since_ &&
               now - sample.completed_at_ms < nonzero(config_.maximum_sync_age_ms);
    }

    void retry_clock(Millis now) {
        clock_.cancel_sync();
        clock_since_ = now;
        clock_wait_ = clock_retry_.take();
        clock_phase_ = Phase::backoff;
    }

    void poll_clock(Millis now) {
        switch (clock_phase_) {
        case Phase::idle:
        case Phase::backoff:
            if (clock_phase_ == Phase::idle || now - clock_since_ >= clock_wait_) {
                clock_.cancel_sync();
                clock_attempt_ = clock_.begin_sync();
                clock_since_ = now;
                clock_phase_ = Phase::active;
            }
            break;
        case Phase::active: {
            const auto sample = clock_.sync_status();
            if (fresh_clock(sample, now)) {
                clock_completed_ = sample.completed_at_ms;
                clock_phase_ = Phase::ready;
                clock_retry_.reset();
            } else if ((sample.attempt == clock_attempt_ && sample.status != SyncStatus::pending) ||
                       now - clock_since_ >= nonzero(config_.sync_timeout_ms)) {
                retry_clock(now);
            }
            break;
        }
        case Phase::ready: {
            const auto sample = clock_.sync_status();
            if (!fresh_clock(sample, now) || sample.completed_at_ms != clock_completed_) {
                retry_clock(now);
            }
            break;
        }
        }
    }

    WifiAdapter &wifi_;
    ClockAdapter &clock_;
    Credentials credentials_;
    Config config_;
    Backoff wifi_retry_;
    Backoff clock_retry_;
    Phase wifi_phase_{Phase::idle};
    Phase clock_phase_{Phase::idle};
    bool started_{false};
    LinkFault link_fault_{LinkFault::none};
    Attempt wifi_attempt_{0};
    Attempt clock_attempt_{0};
    Millis clock_completed_{0};
    Millis wifi_since_{0};
    Millis wifi_wait_{0};
    Millis clock_since_{0};
    Millis clock_wait_{0};
};

} // namespace kumi::connectivity
