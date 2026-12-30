// Reference implementation, not for use on air. See software/README.md.
//
// Checks our packets against ones captured from a real ATEM Streaming Bridge.
#include "../common/return_stream.h"
#include <cmath>
#include <cstdio>

static int failures = 0;
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}
static std::vector<uint8_t> hex(const char *s) {
    std::vector<uint8_t> v;
    for (unsigned b; sscanf(s, "%2x", &b) == 1; s += 2) v.push_back(uint8_t(b));
    return v;
}

int main() {
    ReturnMuxer mux;
    std::vector<AncPacket> got;
    std::vector<std::vector<int16_t>> audio;
    ReturnDemuxer demux;
    demux.onAncillary = [&](const AncPacket &p) { got.push_back(p); };
    demux.onTalkback = [&](const std::vector<int16_t> &a) { audio.push_back(a); };

    AncPacket tally{0x51, 0x52, 15, hex("0002000000000000000000")};     // input 1 on preview
#include "real_packets.inc"
    auto ts = mux.ancillary(tally);
    expect(ts == hex(RealTally), "tally packet is byte for byte what a real bridge sends");
    demux.feed(ts.data(), ts.size());
    expect(got.size() == 1 && got[0].data == tally.data && got[0].line == 15 && got[0].isTally(), "tally survives a round trip");

    for (size_t n : {0, 1, 100, 160, 161, 162, 163, 170, 175, 200, 255}) {
        AncPacket p{0x51, 0x53, 16, std::vector<uint8_t>(n, uint8_t(n))};
        got.clear();
        ts = mux.ancillary(p);
        demux.feed(ts.data(), ts.size());
        if (ts.size() % 188 || got.size() != 1 || got[0].data != p.data) expect(false, ("length " + std::to_string(n)).c_str());
    }
    expect(true, "camera control of 0 to 255 bytes tried");

    got.clear();
    auto real = hex(RealControl);
    demux.feed(real.data(), real.size());
    expect(got.size() == 1 && got[0].isCameraControl() && got[0].line == 16, "real camera control decodes");
    if (!got.empty()) printf("     %s\n", describeCameraControl(got[0]).substr(0, 100).c_str());

    int16_t tone[160];
    for (int i = 0; i < 160; i++) tone[i] = int16_t(8000 * std::sin(i * 2 * M_PI * 440 / 8000));
    bool sizes = true;
    for (int i = 0; i < 6; i++) {
        ts = mux.talkback(tone);
        sizes &= ts.size() == 188;
        demux.feed(ts.data(), ts.size());
    }
    int worst = 0;
    for (auto &a : audio) for (size_t i = 0; i < a.size(); i++) worst = std::max(worst, std::abs(a[i] - tone[i]));
    expect(sizes && audio.size() == 6 && worst < 300, "talkback fits one packet and survives a round trip");
    ts = ReturnMuxer().talkback(tone);
    auto head = hex(RealTalkbackHead);
    expect(std::equal(head.begin(), head.end(), ts.begin()), "talkback header matches a real one");
    printf(failures ? "%d FAILED\n" : "All passed\n", failures);
    return failures != 0;
}
