// Reference implementation, not for use on air. See software/README.md.
//
// The MPEG-TS stream a bridge sends back to an encoder over the SRT link.
//
//   PID 0x100  SDI ancillary packets: tally (51/52) and camera control (51/53)
//   PID 0x101  talkback: G.711 mu-law, 8 kHz mono, 20 ms per packet
//
// See FINDINGS.md for how the format was worked out.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct AncPacket {
    uint8_t did = 0, sdid = 0;
    uint16_t line = 0;
    std::vector<uint8_t> data;
    bool isTally() const { return did == 0x51 && sdid == 0x52; }
    bool isCameraControl() const { return did == 0x51 && sdid == 0x53; }
};

std::string describeTally(const AncPacket &p);
std::string describeCameraControl(const AncPacket &p);      // iris and gain by name

// Bridge side: turn SDI data into transport stream packets.
class ReturnMuxer {
public:
    std::vector<uint8_t> tables();                          // send about once a second
    std::vector<uint8_t> ancillary(const AncPacket &p);
    std::vector<uint8_t> talkback(const int16_t *samples);  // 160 samples at 8 kHz
    static constexpr int TalkbackSamples = 160;

private:
    uint8_t tableCount_ = 0, ancCount_ = 0, audioCount_ = 0;
    uint64_t audioPts_ = 0;
    int audioPackets_ = 0;
};

// Encoder side: the reverse.
class ReturnDemuxer {
public:
    std::function<void(const AncPacket &)> onAncillary;
    std::function<void(const std::vector<int16_t> &)> onTalkback;
    void feed(const uint8_t *data, size_t size);
    void reset() { pes_.clear(); }

private:
    void finish(int pid, const std::vector<uint8_t> &pes);
    std::map<int, std::vector<uint8_t>> pes_;               // partly received, by PID
};
