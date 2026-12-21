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

class WifiAdapter {
  public:
    virtual ~WifiAdapter() = default;
    virtual void begin(Credentials credentials) = 0;
    virtual LinkStatus status() const = 0;
    virtual void cancel() = 0;
};

class ClockAdapter {
  public:
    virtual ~ClockAdapter() = default;
    virtual Millis monotonic_ms() const = 0;
    // Start a fresh sync attempt. Old or cancelled attempts must not report ready.
    virtual void begin_sync() = 0;
    virtual SyncStatus sync_status() const = 0;
    virtual void cancel_sync() = 0;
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
        poll_wifi(now);
        if (wifi_ready()) {
            poll_clock(now);
        }
    }

    bool wifi_ready() const { return wifi_phase_ == Phase::ready; }
    bool clock_ready() const { return wifi_ready() && clock_phase_ == Phase::ready; }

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
                wifi_.begin(credentials_);
                wifi_since_ = now;
                wifi_phase_ = Phase::active;
            }
            break;
        case Phase::active: {
            const auto link = wifi_.status();
            if (link == LinkStatus::online) {
                wifi_phase_ = Phase::ready;
                wifi_retry_.reset();
            } else if (link != LinkStatus::connecting ||
                       now - wifi_since_ >= nonzero(config_.connect_timeout_ms)) {
                retry_wifi(now);
            }
            break;
        }
        case Phase::ready:
            if (wifi_.status() != LinkStatus::online) {
                retry_wifi(now);
            }
            break;
        }
    }

    void retry_wifi(Millis now) {
        if (clock_phase_ == Phase::active || clock_phase_ == Phase::ready) {
            clock_.cancel_sync();
        }
        clock_phase_ = Phase::idle;
        clock_retry_.reset();
        wifi_.cancel();
        wifi_since_ = now;
        wifi_wait_ = wifi_retry_.take();
        wifi_phase_ = Phase::backoff;
    }

    void poll_clock(Millis now) {
        switch (clock_phase_) {
        case Phase::idle:
        case Phase::backoff:
            if (clock_phase_ == Phase::idle || now - clock_since_ >= clock_wait_) {
                clock_.begin_sync();
                clock_since_ = now;
                clock_phase_ = Phase::active;
            }
            break;
        case Phase::active:
        case Phase::ready: {
            const auto sync = clock_.sync_status();
            if (sync == SyncStatus::ready) {
                clock_phase_ = Phase::ready;
                clock_retry_.reset();
            } else if (clock_phase_ == Phase::ready || sync == SyncStatus::failed ||
                       now - clock_since_ >= nonzero(config_.sync_timeout_ms)) {
                clock_.cancel_sync();
                clock_since_ = now;
                clock_wait_ = clock_retry_.take();
                clock_phase_ = Phase::backoff;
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
    Millis wifi_since_{0};
    Millis wifi_wait_{0};
    Millis clock_since_{0};
    Millis clock_wait_{0};
};

} // namespace kumi::connectivity
