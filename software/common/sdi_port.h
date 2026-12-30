// Reference implementation, not for use on air. See software/README.md.
//
// SDI input and output with ancillary data, on a DeckLink card or simulated.
#pragma once
#include "return_stream.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct SdiFormat {
    std::string name;
    int width, height, rate, scale;         // frame rate is rate / scale
    double seconds() const { return double(scale) / rate; }
};

struct SdiFrame {
    static constexpr int Channels = 16;
    uint8_t *video = nullptr;               // 8-bit UYVY
    int stride = 0;
    bool signal = true;                     // false when nothing is connected
    std::vector<int16_t> audio;             // 48 kHz, 16 channels interleaved
    std::vector<AncPacket> anc;             // vertical ancillary data (VANC)
};

class SdiPort {
public:
    virtual ~SdiPort() = default;
    std::function<void(SdiFrame &)> onInput;
    std::function<void(SdiFrame &)> onOutput;   // fill in the next frame; audio is sized for you
    virtual void start() = 0;
    virtual void stop() = 0;
    const SdiFormat &format() const { return format_; }

protected:
    explicit SdiPort(SdiFormat f) : format_(std::move(f)) {}
    size_t samplesInFrame(int64_t frame) const {            // 800.8 on average at 59.94
        auto upTo = [&](int64_t n) { return n * 48000 * format_.scale / format_.rate; };
        return size_t(upTo(frame + 1) - upTo(frame));
    }
    SdiFormat format_;
};

// mode is "1080p59.94", "1080p29.97" and so on.
std::unique_ptr<SdiPort> openDeckLink(int device, const std::string &mode);
std::unique_ptr<SdiPort> openSimulated(const std::string &mode);
SdiFormat findFormat(const std::string &mode);
