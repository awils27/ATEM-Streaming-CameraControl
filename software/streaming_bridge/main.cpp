// REFERENCE IMPLEMENTATION: a software ATEM Streaming Bridge.
// Written to show how the protocol works, not for use on air.
//
//   encoder --SRT--> decode --> SDI out (to the switcher)
//   encoder <--SRT-- tally, camera control, talkback <-- SDI in (from the switcher)
#include "../common/options.h"
#include "../common/return_stream.h"
#include "../common/sdi_port.h"
#include "../common/srt_link.h"
#include "decoder.h"

static const char *Help = R"(Software ATEM Streaming Bridge
Reference implementation: shows how the protocol works, not for use on air.

  streaming_bridge --listen 192.168.0.18

  --listen IP       this PC's address on the encoder's network (default 0.0.0.0)
  --port N          UDP port (1935)
  --mode MODE       SDI format, in and out (1080p59.94)
  --device N        DeckLink card, counting from 0 (0)
  --simulate        no card: made-up tally, camera control and talkback
  --talkback MODE   off, 1-2, 13-14 or 15-16: SDI in channels to send (15-16)
  --buffer MS       video buffer (150)
  --latency MS      SRT latency (200)
  --seconds N       stop after this long
  --loop-test       put changing tally on SDI out, for a cable from out to in)";

// SDI in -> SRT. Mixes a channel pair to mono and drops 48 kHz to 8 kHz.
class TalkbackSender {
public:
    explicit TalkbackSender(const std::string &mode)
        : first_(mode == "1-2" ? 0 : mode == "13-14" ? 12 : mode == "15-16" ? 14 : -1) {
        if (first_ < 0 && mode != "off") throw std::runtime_error("--talkback must be off, 1-2, 13-14 or 15-16");
    }
    template <class Send> void feed(const std::vector<int16_t> &audio, Send send) {
        if (first_ < 0) return;
        for (size_t i = 0; i + SdiFrame::Channels <= audio.size(); i += SdiFrame::Channels) {
            sum_ += audio[i + first_] + audio[i + first_ + 1];
            if (++count_ < 6) continue;
            block_.push_back(int16_t(sum_ / 12));           // the average is a crude low-pass filter
            sum_ = count_ = 0;
            if (block_.size() < ReturnMuxer::TalkbackSamples) continue;
            send(block_.data());
            block_.clear();
        }
    }

private:
    int first_, sum_ = 0, count_ = 0;
    std::vector<int16_t> block_;
};

int main(int argc, char **argv) try {
    Options opt(argc, argv, Help);
    stopOnCtrlC();
    av_log_set_level(AV_LOG_FATAL);
    std::string mode = opt.text("--mode", "1080p59.94");
    const SdiFormat format = findFormat(mode);
    const int channels = SdiFrame::Channels;
    bool loopTest = opt.flag("--loop-test");

    std::mutex lock;                        // guards decoder, features and mux
    std::unique_ptr<Decoder> decoder;
    Features features;
    ReturnMuxer mux;
    TalkbackSender talkback(opt.text("--talkback", "15-16"));
    int64_t framesIn = 0, framesOut = 0;
    bool signal = true;
    std::vector<uint8_t> lastTally;
    std::string lastControl;

    // Declared last so that they stop first: their threads use everything above.
    SrtLink link;
    auto sdi = opt.flag("--simulate") ? openSimulated(mode) : openDeckLink(opt.number("--device", 0), mode);

    // ---- SRT: video arriving from the encoder
    link.onConnect = [&](const Features &f) {
        printf("Encoder connected. Feature list: ");
        if (f.present) printf("%04x %04x, wants return data: %s, talkback: %s\n", f.first, f.second,
                              f.wantsReturnData() ? "yes" : "no", f.wantsTalkback() ? "yes" : "no");
        else printf("none, so nothing will be sent back\n");
        auto d = std::make_unique<Decoder>(format.width, format.height, opt.number("--buffer", 150));
        std::lock_guard<std::mutex> l(lock);
        std::swap(decoder, d);
        features = f;
        mux = {};
    };
    link.onDisconnect = [&] {
        printf("Encoder disconnected\n");
        std::unique_ptr<Decoder> old;
        std::lock_guard<std::mutex> l(lock);
        std::swap(decoder, old);
        features = {};
    };
    link.onData = [&](const uint8_t *d, size_t n) {
        if (decoder) decoder->feed(d, n);   // only this thread changes decoder
    };

    // ---- SDI in: pass on whatever the switcher embedded
    sdi->onInput = [&](SdiFrame &f) {
        if (f.signal != signal) printf("SDI in: %s\n", f.signal ? "signal" : "no signal (is --mode right?)"), signal = f.signal;
        for (auto &a : f.anc) {
            if (a.isTally() && a.data != lastTally) printf("SDI in tally:%s\n", describeTally(a).c_str()), lastTally = a.data;
            if (a.isCameraControl()) {
                std::string s = describeCameraControl(a);
                if (s != lastControl) printf("SDI in control:%s\n", s.substr(0, 150).c_str()), lastControl = s;
            }
        }
        std::lock_guard<std::mutex> l(lock);
        if (!features.wantsReturnData()) return;
        auto send = [&](const std::vector<uint8_t> &ts) {
            for (size_t o = 0; o < ts.size(); o += 1316) link.send(&ts[o], std::min<size_t>(1316, ts.size() - o));
        };
        if (framesIn++ % int(1 / format.seconds() + 0.5) == 0) send(mux.tables());
        for (auto &a : f.anc)
            if (a.isTally() || a.isCameraControl()) send(mux.ancillary(a));
        if (features.wantsTalkback()) talkback.feed(f.audio, [&](const int16_t *s) { send(mux.talkback(s)); });
    };

    // ---- SDI out: decoded program
    sdi->onOutput = [&](SdiFrame &f) {
        {
            std::lock_guard<std::mutex> l(lock);
            if (decoder) decoder->play(f.video, f.stride, f.audio.data(), f.audio.size() / channels, channels, format.seconds());
            else for (int i = 0; i < f.stride * format.height; i += 2) f.video[i] = 128, f.video[i + 1] = 16;    // black
        }
        if (loopTest) {                     // input 1 steps through off, program, preview
            double t = framesOut * format.seconds();
            std::vector<uint8_t> tally(11);
            tally[1] = uint8_t(int(t / 2) % 3);
            f.anc.push_back({0x51, 0x52, 15, tally});
            uint8_t iris = framesOut / 300 % 2 ? 0x28 : 0x20;
            if (framesOut % 300 == 0) f.anc.push_back({0x51, 0x53, 16, {1, 6, 0, 0, 0, 2, 0x80, 0, 0, iris, 0, 0}});
        }
        framesOut++;
    };

    std::string ip = opt.text("--listen", "0.0.0.0");
    int port = opt.number("--port", 1935), seconds = opt.number("--seconds", 0);
    link.listen(ip, uint16_t(port), opt.number("--latency", 200));
    sdi->start();
    printf("Streaming bridge at srt://%s:%d, SDI %s\n", ip.c_str(), port, mode.c_str());
    for (int s = 1; running && (!seconds || s <= seconds); s++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (s % 5) continue;
        auto st = link.stats();
        std::lock_guard<std::mutex> l(lock);
        if (decoder) printf("%s, packets %llu, lost %llu\n", decoder->describe().c_str(),
                            (unsigned long long)st.received, (unsigned long long)st.lost);
    }
    sdi->stop();
    link.stop();
    printf("Stopped\n");
} catch (const std::exception &e) {
    fprintf(stderr, "%s\n", e.what());
    return 1;
}
