#pragma once
#include "outbox.hpp"
#include "provisioning.hpp"

namespace kumi {
namespace edge {

// After a crash the radio start may be what crashes. This accepts settings for a while
// first, so that such a board can still be repaired over the serial port. It also makes
// the crashes rare: each start saves the boot counter once. This object itself writes
// nothing, unless new settings are accepted or the outbox has to repair itself.
// Destroy it before Pipeline::start(); both use the same flash and image.
class SafeStart final : private Recorder {
  public:
    static constexpr Millis kHoldMs = 30000; // the installer waits 20 s for the board
    static constexpr Millis kMaxMs = 60000;  // even if the input is never quiet
    static constexpr Millis kRetryMs = 2000;

    enum class Step : std::uint8_t { Wait, Start, Restart };

    // Everything is borrowed. The store must be open.
    SafeStart(SerialPort &port, Storage &flash, settings::Store &store, observation::Sha256 &sha256,
              settings::ImageBuffer &image, settings::BoardTarget target)
        : outbox_(flash, Outbox::Config{}),
          provisioning_(port, *this, store, sha256, image, target) {}

    // Call every 20 ms until the result is not Wait. After Restart the caller must send
    // out the answer and restart.
    Step tick(Millis now) {
        if (!started_) {
            started_ = true;
            begin_ms_ = now;
        }
        if (status_ != OutboxStatus::Ok && now >= next_open_ms_) {
            next_open_ms_ = now + kRetryMs;
            status_ = outbox_.open();
        }
        if (provisioning_.tick(now))
            return Step::Restart;
        const Millis held = now - begin_ms_;
        // Do not cut off a request that is arriving or waiting for its answer.
        const bool over = held >= kMaxMs || (held >= kHoldMs && provisioning_.quiet(now));
        return over ? Step::Start : Step::Wait;
    }

  private:
    Held held() const override { return {status_, false, outbox_.pending_count()}; }
    void stop() override {}

    Outbox outbox_;
    Provisioning provisioning_;
    OutboxStatus status_ = OutboxStatus::StorageError;
    bool started_ = false;
    Millis begin_ms_ = 0;
    Millis next_open_ms_ = 0;
};

} // namespace edge
} // namespace kumi
