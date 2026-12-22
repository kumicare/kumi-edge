#pragma once
#include "connectivity.hpp"
#include "device.hpp"
#include "door_decoder.hpp"
#include "guarded_storage.hpp"
#include "observation.hpp"
#include "outbox.hpp"
#include "publisher.hpp"
#include "settings.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>

namespace kumi {
namespace pipeline {

using Millis = std::uint64_t;

// A 31-byte legacy advertisement without AD length, AD type and UUID.
constexpr std::size_t kMaxFrameLen = 27;
constexpr std::size_t kStatusTextMax = 768;

// One frame from the radio. It has no source field on purpose: everything that
// comes out of Radio is recorded as XIAOMI_BLE.
struct Sample {
    std::uint8_t data[kMaxFrameLen]{}; // MiBeacon bytes after the 0xFE95 UUID
    std::uint8_t len = 0;
    std::int8_t rssi_dbm = 0;
    Millis monotonic_ms = 0;            // at reception
    observation::ClockSnapshot clock{}; // as it stood at reception
};

struct RadioStatus {
    std::uint32_t beats = 0; // changes while the BLE host task is alive, not per advertisement
    bool scanning = false;
    std::uint32_t dropped = 0; // samples lost to a full queue since boot
};

// The BLE receiver. No method may wait.
class Radio {
  public:
    virtual ~Radio() = default;
    // Called once per boot. After true the controller runs, so random numbers are good.
    virtual bool start() = 0;
    virtual bool pop(Sample *out) = 0;
    // To be copied into every later sample.
    virtual void set_clock(const observation::ClockSnapshot &clock) = 0;
    virtual RadioStatus status() const = 0;
};

// Start-up calls that only exist on the board.
class Board {
  public:
    virtual ~Board() = default;
    virtual settings::StoreStatus open_store() = 0; // EspNvsStore::begin()
    // EspNetwork::begin() and EspMqttTransport::begin(). Only called in lab_network
    // mode, and again later if it returned false.
    virtual bool start_network() = 0;
};

// Everything is borrowed and must outlive the Pipeline.
struct Parts {
    Board &board;
    settings::Store &store;
    Storage &flash; // the kumi_outbox partition
    Radio &radio;
    AesCcm &crypto;
    observation::Sha256 &sha256;
    observation::RandomSource &random;
    connectivity::ClockAdapter &clock;
    connectivity::WifiAdapter &wifi;
    publisher::MqttTransport &mqtt;
    device::Watchdog &watchdog;
};

struct Policy {
    Millis retry_ms = 2000; // between attempts to open storage or start the network
    // How long one SNTP answer dates receptions. Longer than the hourly resync of
    // Connectivity, so that a resync or a short outage does not cost the time.
    Millis clock_valid_ms = 2 * 3600 * 1000;
    // An exact repeat is the same event only for a while: a sensor that lost its
    // battery can produce the same bytes again.
    Millis repeat_window_ms = 60000;
    device::HealthPolicy health{};
    connectivity::Config connectivity{};
    publisher::Policy publisher{};
};

enum class Capture : std::uint8_t {
    Off,           // before start()
    NoSettings,    // see settings()
    NoBootCounter, // see Status::boot_counter
    RadioFailed,   // the watchdog will restart the board
    RandomFailed,
    NoOutbox, // see Status::outbox, retried
    RouteHeld,
    Running,
    Stopped, // stop_capture()
};

// The gateway, home, device and broker that the pending records belong to.
enum class Route : std::uint8_t {
    Unchecked,
    Ok,
    Changed,     // settings now name another route. Held until the old settings return.
    Unknown,     // records are pending but their route was not saved. Held.
    StoreFailed, // retried
};

// Safe to log: no identity, SSID, host, key, address or payload.
struct Status {
    settings::Mode mode = settings::Mode::Unset;
    Capture capture = Capture::Off;
    Route route = Route::Unchecked;
    settings::StoreStatus store = settings::StoreStatus::NotReady;
    settings::ProfileStatus settings = settings::ProfileStatus::Absent;
    settings::BootCounterStatus boot_counter = settings::BootCounterStatus::ReadFailed;
    OutboxStatus outbox = OutboxStatus::Empty; // Ok while open, otherwise the last error
    std::size_t pending = 0;
    std::size_t capacity = 0;
    std::uint32_t outbox_damaged = 0; // unreadable slots, kept by the outbox across boots
    std::uint32_t outbox_dropped = 0; // records the outbox could not salvage
    bool waiting = false;             // one record is in RAM only, until storage works again

    // Since boot.
    std::uint32_t stored = 0;
    std::uint32_t repeats = 0;       // exact copies of a stored frame
    std::uint32_t ignored = 0;       // not an authentic door frame
    std::uint32_t auth_failed = 0;   // part of `ignored`: wrong key or damaged
    std::uint32_t lost_full = 0;     // door frames refused by a full outbox and not stored since
    std::uint32_t record_errors = 0; // no record could be made; a repeat tries again
    std::uint32_t radio_dropped = 0;
    std::uint32_t storage_faults = 0;

    bool network_started = false;
    bool wifi_ready = false;
    bool clock_ready = false; // synchronized at least once since boot
    connectivity::LinkFault link_fault = connectivity::LinkFault::none;
    publisher::Health publisher{};
};

// The one owner of the integrated firmware. Allocate statically and call every
// method from one task. No heap and no logging. Only flash access can block.
class Pipeline {
  public:
    static constexpr int kSamplesPerTick = 4;

    explicit Pipeline(const Parts &parts, const Policy &policy = {});
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;

    // Once per boot: counts the boot, then loads the settings. Wipes `scratch`.
    void start(settings::ImageBuffer &scratch, settings::BoardTarget target);

    // Call every 20 ms or so. Returns true when a health report is due.
    bool tick();

    // Records test data as SYNTHETIC_OBSERVATION. There is no way to choose another
    // source here. Returns false if capture is not running or a record is waiting.
    bool inject_synthetic(const std::uint8_t *frame, std::size_t len, int rssi_dbm);

    // Before saving new settings: nothing new may be recorded for the old route.
    // Only a restart starts capture again.
    void stop_capture() { capture_stopped_ = true; }

    Status status() const;
    const settings::ProfileReport &settings() const { return report_; }
    device::DeviceHealth &health() { return health_; }
    const Outbox &outbox() const { return outbox_; }

  private:
    using Source = observation::Source;

    struct Clocks final : device::Clock, publisher::MonotonicClock {
        explicit Clocks(const connectivity::ClockAdapter &source) : source(source) {}
        Millis monotonic_ms() const override { return source.monotonic_ms(); }
        const connectivity::ClockAdapter &source;
    };

    // A door frame that was stored, or refused by a full outbox.
    struct Heard {
        std::uint8_t data[kMaxFrameLen]{};
        std::uint8_t len = 0;
        Source source = Source::Unspecified;
        bool stored = false;
        Millis last_ms = 0;
    };
    static constexpr std::size_t kHeard = 8;

    bool network_mode() const { return profile_.mode() == settings::Mode::LabNetwork; }
    bool outbox_ready() const { return outbox_status_ == OutboxStatus::Ok && !storage_.faulted(); }
    bool can_record() const {
        return recording_ready_ && !capture_stopped_ && outbox_ready() && route_ == Route::Ok;
    }
    Capture capture_state() const;

    void bring_up(Millis now);
    Route check_route();
    bool fingerprint(std::uint64_t *out);
    void create_network_parts();
    void update_clock();
    void drain_radio(Millis now);
    // Returns true if it wrote to flash.
    bool record(const Sample &sample, Source source, Millis now);
    void store_waiting(Millis now);
    Heard *find_heard(const Sample &sample, Source source, Millis now);
    void remember(bool stored, Millis now);
    void update_health();

    Parts parts_;
    Policy policy_;
    Clocks clocks_;
    GuardedStorage storage_;
    Outbox::Config outbox_config_{};
    Outbox outbox_;
    settings::Profile profile_;
    settings::ProfileReport report_;
    settings::BootCounter boot_{};
    device::DeviceHealth health_;
    DoorDecoder decoder_;
    observation::ObservationWriter writer_;
    std::optional<connectivity::Connectivity> connectivity_; // lab_network only
    std::optional<publisher::Publisher> publisher_;          // lab_network only

    settings::StoreStatus store_status_ = settings::StoreStatus::NotReady;
    OutboxStatus outbox_status_ = OutboxStatus::Empty;
    Route route_ = Route::Unchecked;
    bool started_ = false;
    bool radio_tried_ = false;
    bool radio_ok_ = false;
    bool recording_ready_ = false; // the writer has a bootId
    bool capture_stopped_ = false;
    bool network_started_ = false;
    bool clock_was_ready_ = false; // at the last tick
    bool clock_set_ = false;       // at least once since boot
    Millis next_try_ms_ = 0;
    std::uint32_t last_beats_ = 0;

    observation::ClockSnapshot clock_snapshot_{};
    observation::Record record_{};
    Sample waiting_{}; // the frame behind record_
    Source waiting_source_ = Source::Unspecified;
    bool has_waiting_ = false;
    Heard heard_[kHeard]{};
    Status counters_{};
};

// One line of key=value pairs. Returns false and writes "" if it does not fit.
bool format_status(const Status &status, char *out, std::size_t capacity);

const char *to_string(Capture value);
const char *to_string(Route value);

} // namespace pipeline
} // namespace kumi
