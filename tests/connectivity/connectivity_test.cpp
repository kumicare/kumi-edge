#include "../../firmware/components/connectivity/connectivity.hpp"

#include <cassert>
#include <limits>

using namespace kumi::connectivity;

namespace {

struct FakeWifi final : WifiAdapter {
    LinkStatus link{LinkStatus::offline};
    Credentials received{};
    unsigned attempts{0};
    unsigned cancellations{0};

    void begin(Credentials credentials) override {
        received = credentials;
        ++attempts;
        link = LinkStatus::connecting;
    }
    LinkStatus status() const override { return link; }
    void cancel() override {
        ++cancellations;
        link = LinkStatus::offline;
    }
};

struct FakeClock final : ClockAdapter {
    Millis now{0};
    SyncStatus sync{SyncStatus::pending};
    unsigned attempts{0};
    unsigned cancellations{0};

    Millis monotonic_ms() const override { return now; }
    void begin_sync() override {
        ++attempts;
        sync = SyncStatus::pending;
    }
    SyncStatus sync_status() const override { return sync; }
    void cancel_sync() override {
        ++cancellations;
        sync = SyncStatus::pending;
    }
};

constexpr Credentials kFakeCredentials{"test-network", "synthetic-test-value"};
constexpr Config kConfig{{10, 25}, {5, 12}, 8, 7};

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
        wifi.link = LinkStatus::online;
        at(1);
    }

    void sync() {
        connect();
        clock.sync = SyncStatus::ready;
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
        f.wifi.link = LinkStatus::bad_credentials;
        f.at(failures[i]);
        assert(f.wifi.cancellations == i + 1);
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
    f.wifi.link = LinkStatus::bad_credentials;
    f.at(1);
    f.at(11);
    f.wifi.link = LinkStatus::online;
    f.at(12);
    f.clock.sync = SyncStatus::ready;
    f.at(13);
    assert(f.controller.clock_ready());

    f.wifi.link = LinkStatus::offline;
    f.at(14);
    assert(!f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.cancellations == 1);
    f.at(23);
    assert(f.wifi.attempts == 2);
    f.at(24);
    assert(f.wifi.attempts == 3);
    f.wifi.link = LinkStatus::online;
    f.at(25);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.attempts == 2);
    f.clock.sync = SyncStatus::ready;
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
    assert(f.wifi.cancellations == 1 && f.wifi.attempts == 2);
    assert(f.clock.attempts == 0);
}

void lost_clock_recovers_without_cycling_wifi() {
    Fixture f;
    f.sync();
    f.clock.sync = SyncStatus::pending;
    f.at(3);
    assert(f.controller.wifi_ready() && !f.controller.clock_ready());
    assert(f.clock.cancellations == 1);
    f.at(7);
    assert(f.clock.attempts == 1);
    f.at(8);
    assert(f.clock.attempts == 2);
    f.clock.sync = SyncStatus::ready;
    f.at(9);
    assert(f.controller.clock_ready());
    assert(f.wifi.attempts == 1 && f.wifi.cancellations == 0);
}

void clock_timeout_and_failure_backoff_cap_and_reset() {
    Fixture f;
    f.connect();
    f.at(7);
    assert(f.clock.cancellations == 0);
    f.at(8); // timeout
    assert(f.clock.cancellations == 1);
    f.at(12);
    assert(f.clock.attempts == 1);
    f.at(13);

    f.clock.sync = SyncStatus::failed;
    f.at(14);
    f.at(23);
    assert(f.clock.attempts == 2);
    f.at(24);
    f.clock.sync = SyncStatus::failed;
    f.at(25);
    f.at(36);
    assert(f.clock.attempts == 3);
    f.at(37);
    assert(f.clock.attempts == 4);
    f.clock.sync = SyncStatus::ready;
    f.at(38);
    assert(f.controller.clock_ready());

    f.clock.sync = SyncStatus::failed;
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
    f.connect(); // restart before the original attempt synchronizes
    Connectivity restarted{f.wifi, f.clock, kFakeCredentials, kConfig};
    assert(!restarted.wifi_ready() && !restarted.clock_ready());
    f.clock.now = 2;
    restarted.tick();
    f.wifi.link = LinkStatus::online;
    f.clock.sync = SyncStatus::ready; // late completion from the previous attempt
    f.clock.now = 3;
    restarted.tick();
    assert(restarted.wifi_ready() && !restarted.clock_ready());
    f.clock.now = 4;
    restarted.tick();
    assert(!restarted.clock_ready());
    f.clock.sync = SyncStatus::ready;
    f.clock.now = 5;
    restarted.tick();
    assert(restarted.clock_ready());
}

void retry_across_monotonic_wrap() {
    Fixture f;
    const auto max = std::numeric_limits<Millis>::max();
    f.at(max - 2);
    f.wifi.link = LinkStatus::bad_credentials;
    f.at(max - 1);
    f.at(7);
    assert(f.wifi.attempts == 1);
    f.at(8);
    assert(f.wifi.attempts == 2);
}

} // namespace

int main() {
    bad_credentials_and_capped_wifi_backoff();
    reconnect_recovers_and_resets_wifi_backoff();
    connection_times_out_and_other_work_keeps_running();
    lost_clock_recovers_without_cycling_wifi();
    clock_timeout_and_failure_backoff_cap_and_reset();
    restart_requires_fresh_sync_even_with_stale_adapter_readiness();
    retry_across_monotonic_wrap();
}
