#include "pipeline.hpp"

#include <cstdio>
#include <cstring>
#include <string_view>

namespace kumi {
namespace pipeline {
namespace {

constexpr char kRouteKey[] = "route"; // next to the settings; at most 15 characters

const char *link_fault_name(connectivity::LinkFault fault) {
    switch (fault) {
    case connectivity::LinkFault::none:
        return "none";
    case connectivity::LinkFault::empty_ssid:
        return "empty_ssid";
    case connectivity::LinkFault::bad_credentials:
        return "bad_credentials";
    case connectivity::LinkFault::disconnected:
        return "disconnected";
    case connectivity::LinkFault::timeout:
        return "timeout";
    }
    return "unknown";
}

} // namespace

Pipeline::Pipeline(const Parts &parts, const Policy &policy)
    : parts_(parts), policy_(policy), clocks_(parts.clock), storage_(parts.flash),
      outbox_(storage_, outbox_config_),
      health_(profile_.device(), clocks_, parts.watchdog, policy.health), decoder_(parts.crypto),
      writer_(decoder_, parts.sha256, parts.random) {}

void Pipeline::start(settings::ImageBuffer &scratch, settings::BoardTarget target) {
    if (started_)
        return;
    started_ = true;
    store_status_ = parts_.board.open_store();
    if (store_status_ != settings::StoreStatus::Ok)
        return;
    // Before anything can be recorded: a counter that was not saved could come back
    // after the next power loss.
    boot_ = settings::next_boot_counter(parts_.store);
    report_ = profile_.load(parts_.store, scratch, target);
    if (report_.ok() && network_mode())
        create_network_parts();
}

void Pipeline::create_network_parts() {
    const device::DeviceConfig &device = profile_.device();
    const device::BytesView password = device.wifi_password();
    connectivity_.emplace(
        parts_.wifi, parts_.clock,
        connectivity::Credentials{device.wifi_ssid(),
                                  {reinterpret_cast<const char *>(password.data), password.size}},
        policy_.connectivity);

    publisher::BrokerConfig broker;
    broker.host = device.mqtt_host();
    broker.port = device.mqtt_port();
    broker.client_id = device.identity().mqtt_client_id;
    broker.username = device.mqtt_username();
    broker.password = reinterpret_cast<const char *>(device.mqtt_password().data);
    broker.ca_pem = device.tls_ca_pem_cstr();
    broker.use_certificate_bundle = device.use_certificate_bundle();
    broker.client_cert_pem = device.tls_client_cert_pem_cstr();
    broker.client_key_pem = device.tls_client_key_pem_cstr();
    publisher_.emplace(outbox_, parts_.mqtt, clocks_, broker,
                       publisher::TopicIdentity{profile_.home_id(), device.identity().gateway_id,
                                                profile_.device_id()},
                       policy_.publisher);
}

bool Pipeline::tick() {
    const Millis now = clocks_.monotonic_ms();
    if (outbox_status_ == OutboxStatus::Ok && storage_.faulted()) {
        ++counters_.storage_faults;
        outbox_status_ = OutboxStatus::StorageError;
    }
    if (started_)
        bring_up(now);
    if (network_started_) {
        connectivity_->tick();
        update_clock();
    }
    drain_radio(now);
    // The clock was set once since boot, so TLS can check certificate dates. Losing
    // the time server later is no reason to hold back door events.
    if (network_started_)
        publisher_->tick(connectivity_->wifi_ready() && clock_set_ && outbox_ready() &&
                         route_ == Route::Ok);
    update_health();
    const bool report_due = health_.heartbeat_due();
    health_.tick();
    return report_due;
}

// Runs every missing start-up step whose conditions are met, in this order.
void Pipeline::bring_up(Millis now) {
    const bool settled = route_ != Route::Unchecked && route_ != Route::StoreFailed;
    const bool complete = outbox_ready() && (!profile_.ready() || settled) &&
                          (!profile_.ready() || !boot_.ok() || radio_tried_) &&
                          (!radio_ok_ || recording_ready_) && (!network_mode() || network_started_);
    if (complete || now < next_try_ms_)
        return;
    next_try_ms_ = now + policy_.retry_ms;

    if (!outbox_ready()) {
        storage_.rearm();
        outbox_status_ = outbox_.open();
        // An unreadable header can make open() choose the older bank.
        if (outbox_status_ == OutboxStatus::Ok && storage_.faulted())
            outbox_status_ = OutboxStatus::StorageError;
        if (outbox_status_ != OutboxStatus::Ok)
            ++counters_.storage_faults;
    }
    if (!profile_.ready())
        return;
    if (!settled && outbox_ready())
        route_ = check_route();

    if (boot_.ok() && !radio_tried_) {
        radio_tried_ = true;
        radio_ok_ = parts_.radio.start();
        last_beats_ = parts_.radio.status().beats;
        // Also after a failure: the scanner then counts as stalled, and the watchdog
        // restarts the board. Nothing else can start the radio again.
        health_.start_scanner();
    }
    // Only now, because the random numbers need the running radio.
    if (radio_ok_ && !recording_ready_)
        recording_ready_ =
            writer_.begin({profile_.device_id(), profile_.device().identity().gateway_id,
                           boot_.value, 1}) == observation::Status::Ok;

    if (network_mode() && !network_started_)
        network_started_ = parts_.board.start_network();
}

// Records keep no route of their own, and all of them go to the current topic. The
// store therefore remembers which route the pending ones belong to.
Route Pipeline::check_route() {
    std::uint64_t wanted = 0;
    if (!fingerprint(&wanted))
        return Route::StoreFailed;
    std::uint64_t saved = 0;
    const settings::StoreStatus found = parts_.store.read_u64(kRouteKey, &saved);
    if (found != settings::StoreStatus::Ok && found != settings::StoreStatus::NotFound)
        return Route::StoreFailed;
    if (found == settings::StoreStatus::Ok && saved == wanted)
        return Route::Ok;
    if (outbox_.pending_count() != 0)
        return found == settings::StoreStatus::Ok ? Route::Changed : Route::Unknown;

    // Saved before the first record of this route can exist.
    if (parts_.store.write_u64(kRouteKey, wanted) != settings::StoreStatus::Ok ||
        parts_.store.commit() != settings::StoreStatus::Ok ||
        parts_.store.read_u64(kRouteKey, &saved) != settings::StoreStatus::Ok || saved != wanted)
        return Route::StoreFailed;
    return Route::Ok;
}

bool Pipeline::fingerprint(std::uint64_t *out) {
    const device::DeviceConfig &device = profile_.device();
    const char *const parts[] = {device.mqtt_host(), profile_.home_id(),
                                 device.identity().gateway_id, profile_.device_id()};
    // Every string with its NUL, so that no two routes give the same bytes.
    std::uint8_t text[2 + device::kHostMax + device::kBoardIdMax + 2 * settings::kTopicIdMax + 4];
    std::size_t used = 0;
    text[used++] = static_cast<std::uint8_t>(device.mqtt_port() >> 8);
    text[used++] = static_cast<std::uint8_t>(device.mqtt_port());
    for (const char *part : parts) {
        const std::size_t len = std::strlen(part) + 1;
        if (len > sizeof(text) - used)
            return false;
        std::memcpy(text + used, part, len);
        used += len;
    }
    std::uint8_t digest[observation::kDigestLen];
    if (!parts_.sha256.digest(text, used, digest))
        return false;
    *out = 0;
    for (int i = 0; i < 8; ++i)
        *out = *out << 8 | digest[i];
    return true;
}

void Pipeline::update_clock() {
    const bool ready = connectivity_->clock_ready();
    if (ready && !clock_was_ready_) {
        const Millis anchor = clocks_.monotonic_ms();
        const connectivity::ClockObservation sync = parts_.clock.sync_status();
        if (sync.status != connectivity::SyncStatus::ready)
            return; // the next tick() of Connectivity sees it too
        clock_snapshot_ = {true, sync.unix_seconds * 1000, anchor, anchor + policy_.clock_valid_ms};
        parts_.radio.set_clock(clock_snapshot_);
        clock_set_ = true;
    }
    clock_was_ready_ = ready;
}

void Pipeline::drain_radio(Millis now) {
    if (has_waiting_) {
        // Samples stay in the radio queue meanwhile, so the order is kept.
        if (outbox_ready())
            store_waiting(now);
        return;
    }
    if (!can_record())
        return;
    Sample sample;
    for (int i = 0; i < kSamplesPerTick && parts_.radio.pop(&sample); ++i) {
        if (record(sample, Source::XiaomiBle, now))
            return; // at most one new record per tick
    }
}

bool Pipeline::inject_synthetic(const std::uint8_t *frame, std::size_t len, int rssi_dbm) {
    if (!can_record() || has_waiting_ || !frame || len == 0 || len > kMaxFrameLen ||
        rssi_dbm < INT8_MIN || rssi_dbm > INT8_MAX)
        return false;
    Sample sample;
    std::memcpy(sample.data, frame, len);
    sample.len = static_cast<std::uint8_t>(len);
    sample.rssi_dbm = static_cast<std::int8_t>(rssi_dbm);
    sample.monotonic_ms = clocks_.monotonic_ms();
    sample.clock = clock_snapshot_;
    (void)record(sample, Source::Synthetic, sample.monotonic_ms);
    return true;
}

bool Pipeline::record(const Sample &sample, Source source, Millis now) {
    const bool real = source == Source::XiaomiBle;
    if (sample.len > kMaxFrameLen) {
        ++counters_.ignored;
        return false;
    }
    Heard *heard = find_heard(sample, source, now);
    if (heard && (heard->stored || outbox_.pending_count() >= outbox_config_.capacity)) {
        heard->last_ms = now;
        if (heard->stored)
            ++counters_.repeats;
        if (real)
            health_.note_valid_sensor();
        return false;
    }

    observation::Reception reception;
    reception.service_data = sample.data;
    reception.service_data_len = sample.len;
    reception.monotonic_ms = sample.monotonic_ms;
    reception.rssi_dbm = sample.rssi_dbm;
    reception.clock = sample.clock;
    reception.source = source;
    const device::BytesView key = profile_.device().sensor_bindkey();
    const observation::Result result = writer_.write(reception, key.data, key.size, &record_);
    if (result.status == observation::Status::FrameRejected) {
        ++counters_.ignored;
        if (result.decode == DecodeStatus::AuthFailed)
            ++counters_.auth_failed;
        // An authentic message of another kind still proves that the sensor is alive.
        if (real && result.decode == DecodeStatus::UnknownType)
            health_.note_valid_sensor();
        return false;
    }
    if (real)
        health_.note_valid_sensor();
    if (result.status != observation::Status::Ok) {
        ++counters_.record_errors;
        return false;
    }
    waiting_ = sample;
    waiting_source_ = source;
    has_waiting_ = true;
    store_waiting(now);
    return true;
}

// Always the same ID and bytes, so a write that did succeed is not stored twice.
void Pipeline::store_waiting(Millis now) {
    const OutboxStatus status =
        outbox_.enqueue(reinterpret_cast<const std::uint8_t *>(record_.observation_id),
                        observation::kUuidLen, record_.payload, record_.payload_len);
    switch (status) {
    case OutboxStatus::Ok:
        ++counters_.stored;
        remember(true, now);
        break;
    case OutboxStatus::Overflow:
        remember(false, now);
        break;
    case OutboxStatus::Conflict: // another record has this ID, and it stays
        ++counters_.record_errors;
        break;
    default:
        outbox_status_ = status; // bring_up() opens it again, then this runs again
        ++counters_.storage_faults;
        return;
    }
    has_waiting_ = false;
}

Pipeline::Heard *Pipeline::find_heard(const Sample &sample, Source source, Millis now) {
    for (Heard &heard : heard_) {
        if (heard.len != 0 && heard.len == sample.len && heard.source == source &&
            now - heard.last_ms < policy_.repeat_window_ms &&
            std::memcmp(heard.data, sample.data, sample.len) == 0)
            return &heard;
    }
    return nullptr;
}

void Pipeline::remember(bool stored, Millis now) {
    Heard *entry = find_heard(waiting_, waiting_source_, now);
    if (!entry) {
        entry = &heard_[0];
        for (Heard &heard : heard_) {
            if (heard.len == 0 || (entry->len != 0 && heard.last_ms < entry->last_ms))
                entry = &heard;
        }
        std::memcpy(entry->data, waiting_.data, waiting_.len);
        entry->len = waiting_.len;
        entry->source = waiting_source_;
        if (!stored)
            ++counters_.lost_full;
    } else if (stored && !entry->stored) {
        --counters_.lost_full; // a repeat rescued it
    }
    entry->stored = stored;
    entry->last_ms = now;
}

void Pipeline::update_health() {
    const RadioStatus radio = parts_.radio.status();
    if (radio_ok_ && radio.scanning && radio.beats != last_beats_)
        health_.note_scan_activity();
    last_beats_ = radio.beats;
    counters_.radio_dropped = radio.dropped;
    health_.set_drop_count(radio.dropped);
    health_.set_queue_depth(static_cast<std::uint16_t>(outbox_.pending_count()));

    device::ConnectivityState link = device::ConnectivityState::offline;
    if (network_started_ && connectivity_->wifi_ready()) {
        const publisher::State state = publisher_->state();
        link = state == publisher::State::Connected || state == publisher::State::AwaitingPuback
                   ? device::ConnectivityState::online
                   : device::ConnectivityState::connecting;
    }
    health_.set_connectivity(link);
}

Capture Pipeline::capture_state() const {
    if (!started_)
        return Capture::Off;
    if (capture_stopped_)
        return Capture::Stopped;
    if (!boot_.ok())
        return Capture::NoBootCounter;
    if (!profile_.ready())
        return Capture::NoSettings;
    if (radio_tried_ && !radio_ok_)
        return Capture::RadioFailed;
    if (!outbox_ready())
        return Capture::NoOutbox;
    if (route_ != Route::Ok)
        return Capture::RouteHeld;
    return recording_ready_ ? Capture::Running : Capture::RandomFailed;
}

Status Pipeline::status() const {
    Status out = counters_;
    out.mode = profile_.mode();
    out.capture = capture_state();
    out.route = route_;
    out.store = store_status_;
    out.settings = report_.status;
    out.boot_counter = boot_.status;
    out.outbox = outbox_status_ == OutboxStatus::Ok && storage_.faulted()
                     ? OutboxStatus::StorageError
                     : outbox_status_;
    out.pending = outbox_.pending_count();
    out.capacity = outbox_config_.capacity;
    out.outbox_damaged = outbox_.corrupt_count();
    out.outbox_dropped = outbox_.salvage_dropped_count();
    out.waiting = has_waiting_;
    out.network_started = network_started_;
    out.clock_ready = clock_set_;
    if (connectivity_) {
        out.wifi_ready = connectivity_->wifi_ready();
        out.link_fault = connectivity_->link_fault();
    }
    if (publisher_)
        out.publisher = publisher_->health();
    return out;
}

bool format_status(const Status &s, char *out, std::size_t capacity) {
    if (!out || capacity == 0)
        return false;
    const publisher::Health &p = s.publisher;
    const auto u = [](std::uint32_t value) { return static_cast<unsigned long>(value); };
    const int len = std::snprintf(
        out, capacity,
        "PIPELINE mode=%s capture=%s route=%s store=%s settings=%s boot_counter=%s outbox=%s "
        "pending=%lu/%lu outbox_damaged=%lu outbox_dropped=%lu waiting=%d stored=%lu repeats=%lu "
        "ignored=%lu auth_failed=%lu "
        "lost_full=%lu record_errors=%lu radio_dropped=%lu storage_faults=%lu network=%d wifi=%d "
        "clock=%d link_fault=%s mqtt=%s mqtt_fault=%s mqtt_reason=%u mqtt_config=%s "
        "record_stalled=%d record_sequence=%llu record_failures=%lu acked=%lu retries=%lu "
        "rejected=%lu",
        settings::to_string(s.mode), to_string(s.capture), to_string(s.route),
        settings::to_string(s.store), settings::to_string(s.settings),
        settings::to_string(s.boot_counter), outbox_status_name(s.outbox),
        static_cast<unsigned long>(s.pending), static_cast<unsigned long>(s.capacity),
        u(s.outbox_damaged), u(s.outbox_dropped), s.waiting, u(s.stored), u(s.repeats),
        u(s.ignored), u(s.auth_failed), u(s.lost_full), u(s.record_errors), u(s.radio_dropped),
        u(s.storage_faults), s.network_started, s.wifi_ready, s.clock_ready,
        link_fault_name(s.link_fault), publisher::to_string(p.state), publisher::to_string(p.fault),
        static_cast<unsigned>(p.reason_code), publisher::to_string(p.config_error),
        p.record_stalled, static_cast<unsigned long long>(p.record_sequence), u(p.record_failures),
        u(p.acked), u(p.retries), u(p.rejected));
    if (len > 0 && static_cast<std::size_t>(len) < capacity)
        return true;
    out[0] = '\0';
    return false;
}

const char *to_string(Capture value) {
    switch (value) {
    case Capture::Off:
        return "off";
    case Capture::NoSettings:
        return "no_settings";
    case Capture::NoBootCounter:
        return "no_boot_counter";
    case Capture::RadioFailed:
        return "radio_failed";
    case Capture::RandomFailed:
        return "random_failed";
    case Capture::NoOutbox:
        return "no_outbox";
    case Capture::RouteHeld:
        return "route_held";
    case Capture::Running:
        return "running";
    case Capture::Stopped:
        return "stopped";
    }
    return "unknown";
}

const char *to_string(Route value) {
    switch (value) {
    case Route::Unchecked:
        return "unchecked";
    case Route::Ok:
        return "ok";
    case Route::Changed:
        return "changed";
    case Route::Unknown:
        return "unknown";
    case Route::StoreFailed:
        return "store_failed";
    }
    return "unknown";
}

} // namespace pipeline
} // namespace kumi
