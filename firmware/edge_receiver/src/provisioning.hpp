#pragma once
#include "pipeline.hpp"
#include "settings.hpp"

#include <cstddef>
#include <cstdint>

namespace kumi {
namespace edge {

using Millis = std::uint64_t;

// The UART that the settings installer is connected to. No method may wait for input.
class SerialPort {
  public:
    virtual ~SerialPort() = default;
    virtual std::size_t read(std::uint8_t *out, std::size_t capacity) = 0;
    // Writes the text in one piece, so that no other output can land inside it.
    virtual void write(const char *text, std::size_t len) = 0;
};

// Accepts new settings over the serial port at any time, while capture goes on.
// Protocol: tools/provision/README.md. Call from the task that owns the pipeline.
class Provisioning {
  public:
    static constexpr Millis kAnnounceMs = 1000;
    // Between a complete request and the decision. The pipeline stores one record per
    // tick, so this is enough for a full radio queue of 32 frames at 20 ms.
    static constexpr Millis kSettleMs = 1000;

    // Everything is borrowed. `image` belongs to this object after Pipeline::start().
    Provisioning(SerialPort &port, pipeline::Pipeline &owner, settings::Store &store,
                 observation::Sha256 &sha256, settings::ImageBuffer &image,
                 settings::BoardTarget target)
        : port_(port), owner_(owner), store_(store), sha256_(sha256), image_(image), parser_(image),
          target_(target) {}

    // Call after every Pipeline::tick(). After true the caller must send out the
    // answer and restart, without another Pipeline::tick().
    bool tick(Millis now);

  private:
    void receive(Millis now);
    void on_event(settings::RequestEvent event, Millis now);
    bool answer_request();
    const char *refusal(std::size_t len);
    bool route_of(std::size_t len, std::uint64_t *out);
    void line(const char *format, ...) __attribute__((format(printf, 2, 3)));

    SerialPort &port_;
    pipeline::Pipeline &owner_;
    settings::Store &store_;
    observation::Sha256 &sha256_;
    settings::ImageBuffer &image_;
    settings::RequestParser parser_;
    settings::BoardTarget target_;

    bool started_ = false;
    bool deciding_ = false;
    Millis request_ms_ = 0;
    Millis last_input_ms_ = 0;
    Millis last_ready_ms_ = 0;
};

} // namespace edge
} // namespace kumi
