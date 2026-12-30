// Reference implementation, not for use on air. See software/README.md.
//
// Packing and unpacking the return stream. See return_stream.h for the format.
#include "return_stream.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
constexpr int AncPid = 0x100, TalkbackPid = 0x101, TsSize = 188;
using Bytes = std::vector<uint8_t>;

uint8_t toMulaw(int v) {
    int sign = v < 0 ? 0x80 : 0, e = 7;
    v = std::min(std::abs(v), 32635) + 132;
    while (e && !(v & 0x80 << e)) e--;
    return ~(sign | e << 4 | (v >> (e + 3) & 15));
}
int16_t fromMulaw(uint8_t b) {
    b = ~b;
    int v = (((b & 15) << 3) + 132 << (b >> 4 & 7)) - 132;
    return b & 0x80 ? -v : v;
}

// PES header with a presentation time, in 90 kHz units.
Bytes pesPacket(uint8_t streamId, uint64_t pts, const Bytes &body) {
    size_t n = body.size() + 8;
    Bytes p{0, 0, 1, streamId, uint8_t(n >> 8), uint8_t(n), 0x80, 0x80, 5,
            uint8_t(0x21 | (pts >> 29 & 14)), uint8_t(pts >> 22), uint8_t(pts >> 14 | 1),
            uint8_t(pts >> 7), uint8_t(pts << 1 | 1)};
    p.insert(p.end(), body.begin(), body.end());
    return p;
}

// Split a PES packet into 188-byte TS packets, padding with adaptation fields.
Bytes tsPackets(int pid, uint8_t &count, const Bytes &pes, const uint64_t *pcr) {
    Bytes out;
    for (size_t o = 0; o < pes.size();) {
        Bytes field;                                        // adaptation field after its length byte
        if (o == 0 && pcr) {
            uint64_t c = *pcr;
            field = {0x10, uint8_t(c >> 25), uint8_t(c >> 17), uint8_t(c >> 9), uint8_t(c >> 1), uint8_t(c << 7 | 0x7e), 0};
        }
        size_t left = pes.size() - o, room = 184 - (field.empty() ? 0 : field.size() + 1);
        bool adapt = !field.empty() || left < room;
        if (left < room) {
            size_t length = 184 - left - 1;
            if (field.empty() && length) field.push_back(0);
            field.resize(length, 0xff);
            room = left;
        }
        out.insert(out.end(), {0x47, uint8_t((o ? 0 : 0x40) | pid >> 8), uint8_t(pid), uint8_t((adapt ? 0x30 : 0x10) | count)});
        count = (count + 1) & 15;
        if (adapt) {
            out.push_back(uint8_t(field.size()));
            out.insert(out.end(), field.begin(), field.end());
        }
        out.insert(out.end(), pes.begin() + o, pes.begin() + o + room);
        o += room;
    }
    return out;
}
}

Bytes ReturnMuxer::tables() {
    static const Bytes sections[] = {                       // as sent by a real bridge
        // PAT
        {0x47, 0x40, 0x00, 0x10, 0, 0x00, 0xb0, 0x0d, 0x00, 0x01, 0xc3, 0x00, 0x00, 0x00, 0x01, 0xf0, 0x00,
         0xb4, 0x1f, 0xd4, 0x90},
        // PMT: PID 0x100 only. Talkback is not listed.
        {0x47, 0x50, 0x00, 0x10, 0, 0x02, 0xb0, 0x12, 0x00, 0x01, 0xc1, 0x00, 0x00, 0xe1, 0x00, 0xf0, 0x00,
         0x80, 0xe1, 0x00, 0xf0, 0x00, 0x01, 0x05, 0xea, 0x77},
        // SDT
        {0x47, 0x40, 0x11, 0x10, 0, 0x42, 0xf0, 0x16, 0x00, 0x01, 0xc1, 0x00, 0x00, 0x00, 0x01, 0xff, 0x00,
         0x01, 0xfc, 0x80, 0x05, 0x48, 0x03, 0x01, 0x00, 0x00, 0x26, 0xa1, 0x45, 0xb0}};
    Bytes out;
    for (Bytes s : sections) {
        s[3] |= tableCount_;
        s.resize(TsSize, 0xff);
        out.insert(out.end(), s.begin(), s.end());
    }
    tableCount_ = (tableCount_ + 1) & 15;
    return out;
}

Bytes ReturnMuxer::ancillary(const AncPacket &p) {
    Bytes b{uint8_t(p.line), uint8_t(p.line >> 8), p.did, p.sdid};
    b.insert(b.end(), p.data.begin(), p.data.end());
    const uint64_t zero = 0;                                // a real bridge keeps these at 0 too
    return tsPackets(AncPid, ancCount_, pesPacket(0xfd, 0, b), &zero);
}

Bytes ReturnMuxer::talkback(const int16_t *samples) {
    Bytes b(TalkbackSamples);
    std::transform(samples, samples + TalkbackSamples, b.begin(), toMulaw);
    bool clock = audioPackets_++ % 3 == 0;                  // every third packet carries a clock
    Bytes out = tsPackets(TalkbackPid, audioCount_, pesPacket(0xc0, audioPts_, b), clock ? &audioPts_ : nullptr);
    audioPts_ = (audioPts_ + 1800) & 0x1ffffffff;
    return out;
}

void ReturnDemuxer::feed(const uint8_t *d, size_t size) {
    for (; size >= TsSize; d += TsSize, size -= TsSize) {
        int pid = (d[1] & 0x1f) << 8 | d[2];
        if (d[0] != 0x47 || (pid != AncPid && pid != TalkbackPid) || !(d[3] & 0x10)) continue;
        int start = d[3] & 0x20 ? 5 + d[4] : 4;
        if (start >= TsSize) continue;
        Bytes &pes = pes_[pid];
        if (d[1] & 0x40) pes.clear();
        else if (pes.empty()) continue;                     // we missed the beginning
        pes.insert(pes.end(), d + start, d + TsSize);
        if (pes.size() < 9) continue;
        size_t end = 6 + (pes[4] << 8 | pes[5]);
        if (pes.size() < end) continue;
        pes.resize(end);
        finish(pid, pes);
        pes.clear();
    }
}

void ReturnDemuxer::finish(int pid, const Bytes &pes) {
    size_t o = 9 + pes[8];
    if (pes[0] || pes[1] || pes[2] != 1 || o > pes.size()) return;
    if (pid == TalkbackPid) {
        std::vector<int16_t> pcm(pes.size() - o);
        std::transform(pes.begin() + o, pes.end(), pcm.begin(), fromMulaw);
        if (onTalkback) onTalkback(pcm);
    } else if (pes.size() - o >= 4 && onAncillary) {
        AncPacket p;
        p.line = pes[o] | pes[o + 1] << 8;
        p.did = pes[o + 2];
        p.sdid = pes[o + 3];
        p.data.assign(pes.begin() + o + 4, pes.end());
        onAncillary(p);
    }
}

std::string describeTally(const AncPacket &p) {
    static const char *names[] = {"off", "PROGRAM", "preview", "PROGRAM+preview"};
    std::string s;
    if (!p.data.empty() && p.data[0] & 3) s += std::string(" monitor ") + names[p.data[0] & 3];
    for (size_t i = 1; i < p.data.size(); i++)              // two inputs per byte
        for (int k = 0; k < 2; k++)
            if (int v = p.data[i] >> 4 * k & 3) s += " " + std::to_string(2 * i - 1 + k) + ":" + names[v];
    return s.empty() ? " all off" : s;
}

std::string describeCameraControl(const AncPacket &p) {
    std::string s;
    const auto &d = p.data;
    for (size_t o = 0; o + 8 <= d.size() && o + 4 + d[o + 1] <= d.size(); o += (4 + d[o + 1] + 3) & ~3) {
        if (d[o + 2] || d[o + 1] < 5) continue;             // only "change configuration"
        int category = d[o + 4], parameter = d[o + 5];
        char t[80];
        if (category == 0 && parameter == 2 && o + 10 <= d.size())
            snprintf(t, sizeof t, " cam %d iris f/%.1f", d[o], std::pow(2, int16_t(d[o + 8] | d[o + 9] << 8) / 2048.0 / 2));
        else if (category == 1 && parameter == 13)
            snprintf(t, sizeof t, " cam %d gain %d dB", d[o], int8_t(d[o + 8]));
        else
            snprintf(t, sizeof t, " cam %d setting %d.%d", d[o], category, parameter);
        s += t;
    }
    return s;
}
