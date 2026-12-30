// REFERENCE IMPLEMENTATION: a software Blackmagic Web Presenter HD.
// Written to show how the protocol works, not for use on air.
//
//   SDI in (camera) --> encode --SRT--> bridge
//   SDI out (to the camera's return input) <-- tally, camera control, talkback <--SRT-- bridge
#include "../common/options.h"
#include "../common/return_stream.h"
#include "../common/sdi_port.h"
#include "../common/srt_link.h"
#include "encoder.h"

static const char *Help = R"(Software Web Presenter
Reference implementation: shows how the protocol works, not for use on air.

  web_presenter --bridge 192.168.0.32

  --bridge IP       ATEM Streaming Bridge, or the software one (127.0.0.1)
  --port N          UDP port (1935)
  --mode MODE       SDI format, in and out (1080p59.94)
  --device N        DeckLink card, counting from 0 (0)
  --simulate        no card: colour bars and tone, and SDI out is discarded
  --encoder NAME    libx264 or h264_nvenc (libx264)
  --bitrate KBPS    video bit rate (6000)
  --latency MS      SRT latency (200)
  --name NAME       shown to the bridge (Software Web Presenter)
  --seconds N       stop after this long
  --loop-test       report tally and control seen on SDI in, for a cable from out to in)";

int main(int argc, char **argv) try {
    Options opt(argc, argv, Help);
    stopOnCtrlC();
    av_log_set_level(AV_LOG_ERROR);
    std::string mode = opt.text("--mode", "1080p59.94");
    std::string codec = opt.text("--encoder", "libx264");
    if (!avcodec_find_encoder_by_name(codec.c_str())) throw std::runtime_error("this FFmpeg build has no encoder called " + codec);
    const SdiFormat format = findFormat(mode);
    const size_t rowBytes = size_t(format.width) * 2;
    bool loopTest = opt.flag("--loop-test");

    std::mutex lock;                        // guards everything below
    std::unique_ptr<Encoder> encoder;
    std::vector<uint8_t> picture;           // last input picture, repeated on SDI out
    AncPacket tally;                        // repeated on every output frame
    std::deque<AncPacket> controls;         // each sent once
    std::deque<int16_t> talkback;           // 8 kHz
    int16_t talkbackSample = 0;
    int talkbackRepeats = 0;
    int tallies = 0, controlCount = 0, talkbackCount = 0;
    bool signal = true;
    std::vector<uint8_t> looped;
    ReturnDemuxer demux;

    // Declared last so that they stop first: their threads use everything above.
    SrtLink link;
    auto sdi = opt.flag("--simulate") ? openSimulated(mode) : openDeckLink(opt.number("--device", 0), mode);

    // ---- SRT: what the bridge sends back
    demux.onAncillary = [&](const AncPacket &p) {
        std::lock_guard<std::mutex> l(lock);
        if (p.isTally()) {
            tallies++;
            if (p.data != tally.data) printf("Tally:%s\n", describeTally(p).c_str());
            tally = p;
        } else if (p.isCameraControl()) {
            controlCount++;
            controls.push_back(p);
            std::string s = describeCameraControl(p);
            if (s.find("iris") != s.npos || s.find("gain") != s.npos) printf("Control:%s\n", s.substr(0, 150).c_str());
        }
    };
    demux.onTalkback = [&](const std::vector<int16_t> &pcm) {
        std::lock_guard<std::mutex> l(lock);
        talkbackCount++;
        talkback.insert(talkback.end(), pcm.begin(), pcm.end());
        if (talkback.size() > 1600) talkback.erase(talkback.begin(), talkback.end() - 800);     // keep it under 200 ms
    };
    link.onData = [&](const uint8_t *d, size_t n) { demux.feed(d, n); };
    link.onConnect = [&](const Features &f) {
        printf("Connected. Bridge feature list: %s %04x %04x\n", f.present ? "yes" : "none", f.first, f.second);
        demux.reset();
        auto e = std::make_unique<Encoder>(format, codec, opt.number("--bitrate", 6000),
                                           [&](const uint8_t *d, size_t n) { link.send(d, n); });
        std::lock_guard<std::mutex> l(lock);
        std::swap(encoder, e);
    };
    link.onDisconnect = [&] {
        printf("Disconnected\n");
        std::unique_ptr<Encoder> old;
        std::lock_guard<std::mutex> l(lock);
        std::swap(encoder, old);
        tally = {};                         // never leave a camera's light on
        controls.clear();
        talkback.clear();
    };

    // ---- SDI in: camera
    sdi->onInput = [&](SdiFrame &f) {
        if (f.signal != signal) printf("SDI in: %s\n", f.signal ? "signal" : "no signal (is --mode right?)"), signal = f.signal;
        for (auto &a : f.anc) {
            if (loopTest && a.isTally() && a.data != looped) printf("SDI loop tally, line %d:%s\n", a.line, describeTally(a).c_str()), looped = a.data;
            if (loopTest && a.isCameraControl()) printf("SDI loop control, line %d:%s\n", a.line, describeCameraControl(a).substr(0, 150).c_str());
        }
        std::lock_guard<std::mutex> l(lock);
        if (encoder) encoder->add(f);
        picture.resize(rowBytes * format.height);
        for (int y = 0; y < format.height; y++) std::copy_n(f.video + size_t(y) * f.stride, rowBytes, &picture[y * rowBytes]);
    };

    // ---- SDI out: the camera's picture with tally, control and talkback embedded
    sdi->onOutput = [&](SdiFrame &f) {
        std::lock_guard<std::mutex> l(lock);
        for (int y = 0; y < format.height; y++) {
            uint8_t *row = f.video + size_t(y) * f.stride;
            if (!picture.empty()) std::copy_n(&picture[y * rowBytes], rowBytes, row);
            else for (size_t x = 0; x < rowBytes; x += 2) row[x] = 128, row[x + 1] = 16;     // black
        }
        if (!tally.data.empty()) f.anc.push_back(tally);
        if (!controls.empty()) f.anc.push_back(controls.front()), controls.pop_front();
        // 8 kHz to 48 kHz by repeating samples, onto channels 15 and 16
        for (size_t i = 0; i + SdiFrame::Channels <= f.audio.size(); i += SdiFrame::Channels) {
            if (talkbackRepeats == 0) {
                talkbackSample = talkback.empty() ? 0 : talkback.front();
                if (!talkback.empty()) talkback.pop_front();
            }
            talkbackRepeats = (talkbackRepeats + 1) % 6;
            f.audio[i + 14] = f.audio[i + 15] = talkbackSample;
        }
    };

    Features ask{true, 0x18fa, 0x280d};     // the same list a real Web Presenter HD sends
    std::string bridge = opt.text("--bridge", "127.0.0.1");
    int port = opt.number("--port", 1935), seconds = opt.number("--seconds", 0);
    link.connect(bridge, uint16_t(port), opt.number("--latency", 200), opt.text("--name", "Software Web Presenter"), ask);
    sdi->start();
    printf("Web Presenter streaming to srt://%s:%d, SDI %s\n", bridge.c_str(), port, mode.c_str());
    for (int s = 1; running && (!seconds || s <= seconds); s++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (s % 5) continue;
        auto st = link.stats();
        std::lock_guard<std::mutex> l(lock);
        if (encoder) printf("Encoded %lld frames, dropped %d, resent %llu. Received tally %d, control %d, talkback %d, lost %llu\n",
                            (long long)encoder->frames(), encoder->dropped(), (unsigned long long)st.resent, tallies, controlCount, talkbackCount,
                            (unsigned long long)st.lost);
    }
    sdi->stop();
    link.stop();
    printf("Stopped\n");
} catch (const std::exception &e) {
    fprintf(stderr, "%s\n", e.what());
    return 1;
}
