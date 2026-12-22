#include "esp_sntp_clock.hpp"
#include "worker_wait.hpp"

#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"

#include <atomic>
#include <sys/time.h>

namespace kumi {
namespace network {

using connectivity::Attempt;
using connectivity::ClockObservation;
using connectivity::Millis;
using connectivity::SyncStatus;

namespace {

constexpr std::uint32_t kStopMs = 1000;

// The lwIP callback has no user argument.
std::atomic<EspSntpClock *> callback_target{nullptr};

} // namespace

Millis EspSntpClock::monotonic_ms() const {
    return static_cast<Millis>(esp_timer_get_time() / 1000);
}

ClockObservation EspSntpClock::sync_status() const {
    portENTER_CRITICAL(&lock_);
    ClockObservation observation{wanted_, sync_, 0, completed_at_};
    portEXIT_CRITICAL(&lock_);
    if (observation.status == SyncStatus::ready) {
        timeval now{};
        gettimeofday(&now, nullptr);
        observation.unix_seconds = now.tv_sec;
    }
    return observation;
}

void EspSntpClock::cancel_sync() { want(0); }

void EspSntpClock::start_sync(Attempt attempt) { want(attempt); }

// From here on a reply to the old attempt is ignored, because live_ no longer matches.
void EspSntpClock::want(Attempt attempt) {
    portENTER_CRITICAL(&lock_);
    wanted_ = attempt;
    sync_ = SyncStatus::pending;
    completed_at_ = 0;
    portEXIT_CRITICAL(&lock_);
    if (worker_)
        xTaskNotifyGive(worker_);
}

void EspSntpClock::fail(Attempt attempt) {
    portENTER_CRITICAL(&lock_);
    if (attempt != 0 && wanted_ == attempt && sync_ == SyncStatus::pending)
        sync_ = SyncStatus::failed;
    portEXIT_CRITICAL(&lock_);
}

void EspSntpClock::work() {
    portENTER_CRITICAL(&lock_);
    const Attempt wanted = wanted_;
    if (wanted != handled_)
        live_ = 0;
    portEXIT_CRITICAL(&lock_);
    if (wanted == handled_)
        return;
    handled_ = wanted;
    if (!stop_client()) {
        fail(wanted);
        return;
    }
    if (wanted == 0)
        return;

    // stop_client() can wait, so look again.
    portENTER_CRITICAL(&lock_);
    const bool current = wanted_ == wanted;
    if (current)
        live_ = wanted;
    portEXIT_CRITICAL(&lock_);
    if (current && !start_client())
        fail(wanted);
}

bool EspSntpClock::start_client() {
    if (!server_ || !*server_)
        return false;
    callback_target.store(this);
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server_);
    config.wait_for_sync = false;
    config.smooth_sync = false; // the clock is already right when the callback runs
    config.sync_cb = on_sync;
    // Returns after the TCP/IP task has started the client.
    client_running_ = esp_netif_sntp_init(&config) == ESP_OK;
    return client_running_;
}

// Returns true only when no callback of an earlier client can run any more.
bool EspSntpClock::stop_client() {
    if (!client_running_)
        return true;
    // Callbacks run in the TCP/IP task, and so does the stop. When the client
    // reads as disabled, none is in progress. esp_netif_sntp_deinit() alone frees
    // state that a running callback still reads.
    esp_sntp_stop();
    if (!wait_until([] { return !esp_sntp_enabled(); }, kStopMs))
        return false;
    esp_netif_sntp_deinit();
    client_running_ = false;
    return true;
}

// Runs in the TCP/IP task, after the system clock has been set. Must not block.
void EspSntpClock::on_sync(timeval *) {
    const Millis now = static_cast<Millis>(esp_timer_get_time() / 1000);
    if (EspSntpClock *clock = callback_target.load())
        clock->completed(now);
}

void EspSntpClock::completed(Millis at) {
    portENTER_CRITICAL(&lock_);
    // lwIP keeps polling. Only the first reply counts; a resync needs a new attempt.
    if (live_ != 0 && live_ == wanted_ && sync_ == SyncStatus::pending) {
        sync_ = SyncStatus::ready;
        completed_at_ = at;
    }
    portEXIT_CRITICAL(&lock_);
}

} // namespace network
} // namespace kumi
