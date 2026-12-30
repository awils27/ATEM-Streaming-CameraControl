// Reference implementation, not for use on air. See software/README.md.
//
// Stands in for a DeckLink card, so either program can run without one.
// Input: moving bars, a 1 kHz tone, tally that changes every 2 seconds and an
// iris message every 5 seconds. Output is discarded.
#include "sdi_port.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <thread>

SdiFormat findFormat(const std::string &mode) {
    static const SdiFormat formats[] = {
        {"1080p23.98", 1920, 1080, 24000, 1001}, {"1080p24", 1920, 1080, 24000, 1000},
        {"1080p25", 1920, 1080, 25000, 1000}, {"1080p29.97", 1920, 1080, 30000, 1001},
        {"1080p30", 1920, 1080, 30000, 1000}, {"1080p50", 1920, 1080, 50000, 1000},
        {"1080p59.94", 1920, 1080, 60000, 1001}, {"1080p60", 1920, 1080, 60000, 1000},
        {"720p50", 1280, 720, 50000, 1000}, {"720p59.94", 1280, 720, 60000, 1001}, {"720p60", 1280, 720, 60000, 1000}};
    std::string known;
    for (auto &f : formats) {
        if (f.name == mode) return f;
        known += " " + f.name;
    }
    throw std::runtime_error("unknown mode " + mode + ", use one of:" + known);
}

namespace {
class Simulated : public SdiPort {
public:
    explicit Simulated(SdiFormat f) : SdiPort(std::move(f)) {}
    ~Simulated() override { stop(); }
    void start() override {
        run_ = true;
        thread_ = std::thread([this] { loop(); });
    }
    void stop() override {
        if (run_.exchange(false)) thread_.join();
    }

private:
    void loop() {
        std::vector<uint8_t> in(size_t(format_.width) * 2 * format_.height), out(in.size());
        auto t0 = std::chrono::steady_clock::now();
        int64_t sample = 0;
        for (int64_t n = 0; run_; n++) {
            std::this_thread::sleep_until(t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                   std::chrono::duration<double>(n * format_.seconds())));
            SdiFrame f;
            f.stride = format_.width * 2;
            f.audio.resize(samplesInFrame(n) * SdiFrame::Channels);
            if (onInput) {
                draw(in, n);
                f.video = in.data();
                for (size_t i = 0; i < f.audio.size(); i += SdiFrame::Channels, sample++)
                    for (int c : {0, 1, 14, 15}) f.audio[i + c] = int16_t(6000 * std::sin(sample * 2 * M_PI * 1000 / 48000));
                double t = n * format_.seconds();
                AncPacket tally{0x51, 0x52, 15, std::vector<uint8_t>(11)};
                tally.data[1] = uint8_t(int(t / 2) % 3);    // input 1: off, program, preview
                f.anc.push_back(tally);
                if (n % int64_t(5 / format_.seconds()) == 0) f.anc.push_back({0x51, 0x53, 16, {1, 6, 0, 0, 0, 2, 0x80, 0, 0, 0x28, 0, 0}});
                onInput(f);
            }
            if (onOutput) {
                SdiFrame o;
                o.video = out.data();
                o.stride = f.stride;
                o.audio.resize(f.audio.size());
                onOutput(o);
            }
        }
    }
    void draw(std::vector<uint8_t> &v, int64_t n) {
        static const uint8_t bars[8][3] = {{180, 128, 128}, {168, 44, 136}, {145, 147, 44}, {133, 63, 52},
                                           {63, 193, 204}, {51, 109, 212}, {28, 212, 120}, {16, 128, 128}};   // Y Cb Cr
        int w = format_.width, stride = w * 2;
        for (int x = 0; x < w; x += 2) {
            auto &c = bars[(x + n * 4) % w * 8 / w];
            uint8_t *p = &v[x * 2];
            p[0] = c[1], p[1] = c[0], p[2] = c[2], p[3] = c[0];
        }
        for (int y = 1; y < format_.height; y++) std::copy(v.begin(), v.begin() + stride, v.begin() + size_t(y) * stride);
    }
    std::atomic<bool> run_{false};
    std::thread thread_;
};
}

std::unique_ptr<SdiPort> openSimulated(const std::string &mode) { return std::make_unique<Simulated>(findFormat(mode)); }
