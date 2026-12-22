#ifdef ESP_PLATFORM
#include "connectivity.hpp"
#else
#include "../../firmware/components/connectivity/connectivity.hpp"
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <limits>

using namespace kumi::connectivity;

namespace {

struct FakeWifi final : WifiAdapter {
    LinkObservation observation{};
    Credentials received{};
    Attempt current{0};
    unsigned attempts{0};
    unsigned cancellations{0};
    bool sticky{false};

    void start(Attempt attempt, Credentials credentials) override {
        assert(cancellations > attempts);
        received = credentials;
        current = attempt;
        ++attempts;
        if (!sticky) {
            publish(LinkStatus::connecting);
        }
    }
    LinkObservation status() const override { return observation; }
    void publish(LinkStatus status) { observation = {current, status}; }
    void cancel() override {
        ++cancellations;
        if (!sticky) {
            observation = {};
        }
    }
};

struct FakeClock final : ClockAdapter {
    Millis now{0};
    ClockObservation observation{};
    Attempt current{0};
    unsigned attempts{0};
    unsigned cancellations{0};
    bool sticky{false};

    Millis monotonic_ms() const override { return now; }
    void start_sync(Attempt attempt) override {
        assert(cancellations > attempts);
        current = attempt;
        ++attempts;
        if (!sticky) {
            publish(SyncStatus::pending);
        }
    }
    ClockObservation sync_status() const override { return observation; }
    void publish(SyncStatus status, std::int64_t epoch = 1767225600) {
        observation = {current, status, epoch, now};
    }
    void cancel_sync() override {
        ++cancellations;
        if (!sticky) {
            observation = {};
        }
    }
};

constexpr Credentials kFakeCredentials{"test-network", "synthetic-test-value"};
constexpr Config kConfig{{10, 25}, {5, 12}, 8, 7, 1735689600, 100};

struct Fixture {
    FakeWifi wifi;
    FakeClock clock;
    Connectivity controller{wifi, clock, kFakeCredentials, kConfig};

    void at(Millis now) {
        clock.now = now;
        controller.tick();
    }

    void connect() {
        at(0);
        wifi.publish(LinkStatus::online);
        at(1);
    }

    void sync() {
        connect();
        clock.publish(SyncStatus::ready);
        at(2);
    }
};

void bad_credentials_and_capped_wifi_backoff() {
    Fixture f;
    f.at(0);
    assert(f.wifi.received.ssid == kFakeCredentials.ssid);
    assert(f.wifi.received.password == kFakeCredentials.password);

    const Millis failures[]{1, 12, 33, 59};
    const Millis delays[]{10, 20, 25, 25};
    for (unsigned i = 0; i < 4; ++i) {
        f.wifi.publish(LinkStatus::bad_credentials);
        f.at(failures[i]);
        assert(f.wifi.cancellations == 2 * (i + 1));
        assert(f.controller.link_fault() == LinkFault::bad_credentials);
        f.at(failures[i] + delays[i] - 1);
        assert(f.wifi.attempts == i + 1);
        assert(!f.controller.wifi_ready() && !f.controller.clock_ready());
        f.at(failures[i] + delays[i]);
        assert(f.wifi.attempts == i + 2);
    }
    assert(f.clock.attempts == 0);
}

void reconnect_recovers_and_resets_wifi_backoff() {
    Fixture f;
    f.at(0);
    f.wifi.publish(LinkStatus::bad_credentials);
    f.at(1);
    f.at(11);
    f.wifi.publish(LinkStatus::online);
    f.at(12);
    f.clock.publish(SyncStatus::ready);
    f.at(13);
    assert(f.controller.clock_ready());
    assert(f.controller.link_fault() == LinkFault::none);

    f.wifi.publish(LinkStatus::offline);
    f.at(14);
    assert(!f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.cancellations == 3);
    f.at(23);
    assert(f.wifi.attempts == 2);
    f.at(24);
    assert(f.wifi.attempts == 3);
    f.wifi.publish(LinkStatus::online);
    f.at(25);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.attempts == 2);
    f.clock.publish(SyncStatus::ready);
    f.at(26);
    assert(f.controller.clock_ready());
}

void connection_times_out_and_other_work_keeps_running() {
    Fixture f;
    unsigned unrelated_work_iterations{0};
    for (Millis now = 0; now < 19; ++now) {
        f.at(now);
        ++unrelated_work_iterations;
    }
    assert(unrelated_work_iterations == 19);
    assert(f.wifi.cancellations == 3 && f.wifi.attempts == 2);
    assert(f.controller.link_fault() == LinkFault::timeout);
    assert(f.clock.attempts == 0);
}

void lost_clock_recovers_without_cycling_wifi() {
    Fixture f;
    f.sync();
    f.clock.publish(SyncStatus::pending);
    f.at(3);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.cancellations == 3);
    f.at(7);
    assert(f.clock.attempts == 1);
    f.at(8);
    assert(f.clock.attempts == 2);
    f.clock.publish(SyncStatus::ready);
    f.at(9);
    assert(f.controller.clock_ready());
    assert(f.wifi.attempts == 1 && f.wifi.cancellations == 1);
}

void clock_timeout_and_failure_backoff_cap_and_reset() {
    Fixture f;
    f.connect();
    f.at(7);
    assert(f.clock.cancellations == 2);
    f.at(8); // timeout
    assert(f.clock.cancellations == 3);
    f.at(12);
    assert(f.clock.attempts == 1);
    f.at(13);

    f.clock.publish(SyncStatus::failed);
    f.at(14);
    f.at(23);
    assert(f.clock.attempts == 2);
    f.at(24);
    f.clock.publish(SyncStatus::failed);
    f.at(25);
    f.at(36);
    assert(f.clock.attempts == 3);
    f.at(37);
    assert(f.clock.attempts == 4);
    f.clock.publish(SyncStatus::ready);
    f.at(38);
    assert(f.controller.clock_ready());

    f.clock.publish(SyncStatus::failed);
    f.at(39);
    f.at(43);
    assert(f.clock.attempts == 4);
    f.at(44);
    assert(f.clock.attempts == 5);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.wifi.attempts == 1);
}

void restart_requires_fresh_sync_even_with_stale_adapter_readiness() {
    Fixture f;
    f.sync();
    const auto old_wifi = f.wifi.observation;
    const auto old_clock = f.clock.observation;
    f.wifi.sticky = true;
    f.clock.sticky = true;

    // The old controller is no longer driven, but its adapters retain prior status.
    Connectivity restarted{f.wifi, f.clock, kFakeCredentials, kConfig};
    auto tick = [&](Millis now) {
        f.clock.now = now;
        restarted.tick();
    };
    assert(!restarted.wifi_ready() && !restarted.clock_ready());
    tick(3);
    assert(f.wifi.cancellations == 2 && f.clock.cancellations == 3);
    tick(4);
    assert(!restarted.wifi_ready() && !restarted.clock_ready());
    assert(f.wifi.current != old_wifi.attempt);
    f.wifi.publish(LinkStatus::online);
    tick(5);
    assert(restarted.wifi_ready() && !restarted.clock_ready());
    assert(f.clock.current != old_clock.attempt);
    tick(6);
    assert(!restarted.clock_ready());

    f.clock.publish(SyncStatus::ready);
    tick(7);
    assert(restarted.clock_ready());

    // Drop the link, then publish old successes both in backoff and after new begin.
    const auto last_wifi = f.wifi.observation;
    const auto last_clock = f.clock.observation;
    f.wifi.publish(LinkStatus::offline);
    tick(8);
    assert(!restarted.wifi_ready() && !restarted.clock_ready());
    f.wifi.observation = last_wifi;
    f.clock.observation = last_clock;
    tick(9);
    tick(18);
    tick(19);
    assert(!restarted.wifi_ready());
    f.wifi.publish(LinkStatus::online);
    tick(20);
    tick(21);
    assert(restarted.wifi_ready() && !restarted.clock_ready());
    f.clock.publish(SyncStatus::ready);
    tick(22);
    assert(restarted.clock_ready());
}

void invalid_and_expired_wall_clock() {
    Fixture f;
    f.connect();
    f.clock.publish(SyncStatus::ready, 0);
    f.at(2);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    f.at(7);
    // Even current generation cannot authorize a completion predating its start.
    f.clock.publish(SyncStatus::ready);
    f.clock.observation.completed_at_ms = 6;
    f.at(8);
    assert(!f.controller.clock_ready());
    f.at(18);
    f.clock.publish(SyncStatus::ready);
    f.at(19);
    assert(f.controller.clock_ready());
    f.at(117);
    assert(f.controller.clock_ready());
    f.at(118);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    f.at(123);
    assert(f.clock.attempts == 4 && f.wifi.attempts == 1);
    f.clock.publish(SyncStatus::ready);
    f.at(124);
    assert(f.controller.clock_ready());
    f.clock.observation.unix_seconds = 0;
    f.at(125);
    assert(!f.controller.clock_ready());
}

void stale_sync_after_clock_only_timeout() {
    Fixture f;
    f.connect();
    f.clock.sticky = true;
    f.at(8);
    const auto expired_attempt = f.clock.current;
    f.clock.publish(SyncStatus::ready);
    f.at(9);
    assert(!f.controller.clock_ready());
    f.at(13);
    assert(f.clock.current != expired_attempt);
    f.at(14);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    f.clock.publish(SyncStatus::ready);
    f.at(15);
    assert(f.controller.clock_ready() && f.wifi.attempts == 1);
}

void empty_ssid_rejected_without_association() {
    FakeWifi wifi;
    FakeClock clock;
    Connectivity controller{wifi, clock, {"", ""}, kConfig};
    for (Millis now = 0; now < 50; ++now) {
        clock.now = now;
        controller.tick();
        assert(controller.link_fault() == LinkFault::empty_ssid);
        assert(!controller.wifi_ready() && !controller.clock_ready());
    }
    assert(wifi.attempts == 0 && clock.attempts == 0);
}

void clock_wrap_backoff_and_scan_progress() {
    Fixture f;
    const auto max = std::numeric_limits<Millis>::max();
    unsigned scan_calls{0};
    auto fake_scan = [&] { ++scan_calls; };
    for (Millis offset = 0; offset < 14; ++offset) {
        if (offset == 1) {
            f.wifi.publish(LinkStatus::online);
        }
        f.at(max - 4 + offset);
        fake_scan();
    }
    assert(scan_calls == 14 && f.wifi.attempts == 1);
    // Sync began at max-3, timed out at 3, and retried at 8 across wrap.
    assert(f.clock.attempts == 2 && f.controller.wifi_ready());
    assert(!f.controller.clock_ready());
    f.clock.publish(SyncStatus::ready);
    f.at(9);
    assert(f.controller.clock_ready());
}

void retry_across_monotonic_wrap() {
    Fixture f;
    const auto max = std::numeric_limits<Millis>::max();
    f.at(max - 2);
    f.wifi.publish(LinkStatus::bad_credentials);
    f.at(max - 1);
    f.at(7);
    assert(f.wifi.attempts == 1);
    f.at(8);
    assert(f.wifi.attempts == 2);
}

} // namespace

#ifdef ESP_PLATFORM
extern "C" void app_main() {
#else
int main() {
#endif
    bad_credentials_and_capped_wifi_backoff();
    reconnect_recovers_and_resets_wifi_backoff();
    connection_times_out_and_other_work_keeps_running();
    lost_clock_recovers_without_cycling_wifi();
    clock_timeout_and_failure_backoff_cap_and_reset();
    restart_requires_fresh_sync_even_with_stale_adapter_readiness();
    retry_across_monotonic_wrap();
    invalid_and_expired_wall_clock();
    empty_ssid_rejected_without_association();
    stale_sync_after_clock_only_timeout();
    clock_wrap_backoff_and_scan_progress();
}
