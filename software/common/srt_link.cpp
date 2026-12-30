// Reference implementation, not for use on air. See software/README.md.
//
// Minimal SRT. See srt_link.h.
#include "srt_link.h"
#include <cstring>
#include <random>

using namespace std::chrono_literals;

namespace {
constexpr uint32_t SeqMask = 0x7fffffff;
enum : uint16_t { Handshake, Keepalive, Ack, Nak, Congestion, Shutdown, AckAck };
constexpr int32_t Induction = 1, Conclusion = -1;
constexpr uint16_t ExtRequest = 1, ExtResponse = 2, ExtStreamId = 5, ExtBlackmagic = 0xbd01;

using Bytes = std::vector<uint8_t>;
void put16(Bytes &b, uint32_t v) { b.push_back(v >> 8); b.push_back(v); }
void put32(Bytes &b, uint32_t v) { put16(b, v >> 16); put16(b, v & 0xffff); }
void put32le(Bytes &b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(v >> 8 * i); }
void put16le(Bytes &b, uint32_t v) { b.push_back(v); b.push_back(v >> 8); }
uint32_t get16(const uint8_t *p) { return p[0] << 8 | p[1]; }
uint32_t get32(const uint8_t *p) { return get16(p) << 16 | get16(p + 2); }
uint32_t get32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint32_t random32() { static std::random_device r; return r(); }

// Blackmagic's feature list. Its values are little-endian, unlike the rest of SRT.
void putRequest(Bytes &b, const Features &f) {
    put16(b, ExtBlackmagic); put16(b, 6);
    b.insert(b.end(), {'B', 'M', 'O', 'S'});
    put16le(b, 1); put16le(b, 1);
    put32le(b, f.first); put32le(b, f.second);
    put16le(b, 2); put16le(b, 1);
    put32le(b, 1360);
}
void putReply(Bytes &b, const Features &f) {        // the two groups swap places
    put16(b, ExtBlackmagic); put16(b, 4);
    b.insert(b.end(), {'B', 'M', 'O', 'S'});
    put16le(b, 1); put16le(b, 1);
    put32le(b, f.second & 0x0d); put32le(b, f.first & 0xe2);
}
// The stream ID is sent with each 4-byte word reversed.
void putStreamId(Bytes &b, std::string s) {
    s.resize((s.size() + 3) & ~size_t(3));
    put16(b, ExtStreamId); put16(b, s.size() / 4);
    for (size_t i = 0; i < s.size(); i += 4)
        for (int k = 3; k >= 0; k--) b.push_back(s[i + k]);
}
}

uint32_t SrtLink::now() const {
    return uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0_).count());
}

void SrtLink::open(const std::string &ip, uint16_t port) {
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    sock_ = socket(AF_INET, SOCK_DGRAM, 0);
    int size = 8 << 20;
    setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, (char *)&size, sizeof size);
    // Without this, Windows fails recvfrom after the peer's port closes.
    BOOL off = FALSE;
    DWORD got;
    WSAIoctl(sock_, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = inet_addr(ip.c_str());
    if (bind(sock_, (sockaddr *)&a, sizeof a))
        throw std::runtime_error("cannot listen on " + ip + ":" + std::to_string(port) + " (in use, or not this PC's address)");
    localIp_ = a.sin_addr.s_addr;
    run_ = true;
    thread_ = std::thread([this] { run(); });
}

void SrtLink::listen(const std::string &ip, uint16_t port, int latencyMs) {
    latency_ = latencyMs;
    open(ip, port);
}

void SrtLink::connect(const std::string &ip, uint16_t port, int latencyMs, const std::string &name, Features ask) {
    caller_ = true;
    latency_ = latencyMs;
    name_ = name;
    ask_ = ask;
    peer_.sin_family = AF_INET;
    peer_.sin_port = htons(port);
    peer_.sin_addr.s_addr = inet_addr(ip.c_str());
    open("0.0.0.0", 0);
}

void SrtLink::stop() {
    if (!run_.exchange(false)) return;
    thread_.join();
    drop(true);
    closesocket(sock_);
}

void SrtLink::run() {
    uint8_t p[2048];
    while (run_) {
        fd_set f;
        FD_ZERO(&f);
        FD_SET(sock_, &f);
        timeval wait{0, 2000};
        if (select(0, &f, nullptr, nullptr, &wait) > 0) {
            sockaddr_in from{};
            int len = sizeof from;
            int n = recvfrom(sock_, (char *)p, sizeof p, 0, (sockaddr *)&from, &len);
            if (n >= 16) handlePacket(p, n, from);
        }
        tick();
    }
}

// Everything that happens on a timer.
void SrtLink::tick() {
    auto t = Clock::now();
    if (!up_) {
        if (caller_ && t >= nextHello_) {
            nextHello_ = t + 500ms;
            id_ = random32() & 0x3fffffff | 1;
            isn_ = random32() & 0x3fffffff;
            sendHello(Induction, 2, 0, {});
        }
        return;
    }
    if (t - heard_ > 5s) return drop(true);
    if (t >= nextAck_) {
        nextAck_ = t + 10ms;
        Bytes b;
        for (uint32_t v : {next_, 1000u, 500u, 8192u, 2000u, 10000u, 3000000u}) put32(b, v);
        control(Ack, ++ackNo_, b);
    }
    if (!early_.empty()) {
        if (t - gapSince_ > std::chrono::milliseconds(latency_)) {      // too late to wait longer
            std::lock_guard<std::mutex> l(statLock_);
            stats_.lost += (early_.begin()->first - next_) & SeqMask;
            next_ = early_.begin()->first;
            gapSince_ = t;
        } else if (t >= nextNak_) {
            nextNak_ = t + 20ms;
            Bytes b;
            uint32_t last = (early_.begin()->first - 1) & SeqMask;
            if (last != next_) put32(b, next_ | 1u << 31);
            put32(b, last);
            control(Nak, 0, b);
        }
        deliver();
    }
    if (t >= nextKeepalive_) {
        nextKeepalive_ = t + 1s;
        control(Keepalive, 0, Bytes(4));
    }
}

void SrtLink::handlePacket(const uint8_t *p, size_t n, const sockaddr_in &from) {
    bool isControl = p[0] & 0x80;
    uint16_t type = get16(p) & 0x7fff;
    if (isControl && type == Handshake) return handleHandshake(p, n, from);
    if (!up_ || get32(p + 12) != id_ || from.sin_addr.s_addr != peer_.sin_addr.s_addr || from.sin_port != peer_.sin_port) return;
    heard_ = Clock::now();
    if (!isControl) return handleData(p, n);
    if (type == Ack) control(AckAck, get32(p + 4), Bytes(4));
    if (type == Nak) handleNak(p, n);
    if (type == Shutdown) drop(false);
}

void SrtLink::handleData(const uint8_t *p, size_t n) {
    uint32_t seq = get32(p), ahead = (seq - next_) & SeqMask;
    {
        std::lock_guard<std::mutex> l(statLock_);
        stats_.received++;
        stats_.bytes += n - 16;
    }
    if (ahead >= 1u << 30) return;          // duplicate, or arrived too late
    if (ahead && early_.empty()) gapSince_ = Clock::now(), nextNak_ = gapSince_;
    early_.emplace(seq, Bytes(p + 16, p + n));
    deliver();
}

void SrtLink::deliver() {
    for (auto i = early_.find(next_); i != early_.end(); i = early_.find(next_)) {
        if (onData) onData(i->second.data(), i->second.size());
        early_.erase(i);
        next_ = (next_ + 1) & SeqMask;
        gapSince_ = Clock::now();
    }
}

void SrtLink::handleNak(const uint8_t *p, size_t n) {
    std::lock_guard<std::mutex> l(sendLock_);
    for (size_t o = 16; o + 4 <= n; o += 4) {
        uint32_t lo = get32(p + o), hi = lo;
        if (lo >> 31 && o + 8 <= n) lo &= SeqMask, hi = get32(p + (o += 4));
        for (uint32_t k = 0; k <= std::min((hi - lo) & SeqMask, 4096u); k++) {
            auto i = sent_.find((lo + k) & SeqMask);
            if (i == sent_.end()) continue;
            i->second[4] |= 4;              // marks a resend
            raw(i->second, peer_);
            std::lock_guard<std::mutex> s(statLock_);
            stats_.resent++;
        }
    }
}

bool SrtLink::send(const uint8_t *data, size_t size) {
    std::lock_guard<std::mutex> l(sendLock_);
    if (!up_) return false;
    Bytes b;
    put32(b, sendSeq_);
    put32(b, 0xe0000000 | message_);        // a whole message, in order
    put32(b, now());
    put32(b, peerId_);
    b.insert(b.end(), data, data + size);
    raw(b, peer_);
    sent_[sendSeq_] = std::move(b);
    if (sent_.size() > 4096) sent_.erase((sendSeq_ - 4096) & SeqMask);
    sendSeq_ = (sendSeq_ + 1) & SeqMask;
    message_ = message_ % 0x3ffffff + 1;
    return true;
}

Bytes SrtLink::handshake(uint32_t dest, uint32_t version, uint16_t ext, uint32_t isn, int32_t type,
                         uint32_t id, uint32_t cookie, const Bytes &tail) const {
    Bytes b;
    put32(b, 0x80000000); put32(b, 0); put32(b, now()); put32(b, dest);
    put32(b, version); put16(b, 0); put16(b, ext);
    for (uint32_t v : {isn, 1500u, 8192u, uint32_t(type), id, cookie}) put32(b, v);
    put32(b, ntohl(localIp_) ? get32le((const uint8_t *)&localIp_) : 0);
    b.resize(64);
    b.insert(b.end(), tail.begin(), tail.end());
    return b;
}

void SrtLink::sendHello(int type, uint16_t ext, uint32_t cookie, const Bytes &tail) {
    raw(handshake(0, type == Induction ? 4 : 5, ext, isn_, type, id_, cookie, tail), peer_);
}

void SrtLink::handleHandshake(const uint8_t *p, size_t n, const sockaddr_in &from) {
    if (n < 64) return;
    uint32_t version = get32(p + 16), isn = get32(p + 24), id = get32(p + 40), cookie = get32(p + 44);
    int32_t type = int32_t(get32(p + 36));

    uint32_t flags = 0xbf;
    uint16_t theirReceive = 0, theirSend = 0;
    Features f;
    for (size_t o = 64; type == Conclusion && o + 4 <= n;) {
        uint32_t ext = get16(p + o), size = get16(p + o + 2) * 4;
        const uint8_t *e = p + o + 4;
        if (o + 4 + size > n) break;
        if ((ext == ExtRequest || ext == ExtResponse) && size >= 12)
            flags = get32(e + 4), theirReceive = get16(e + 8), theirSend = get16(e + 10);
        if (ext == ExtBlackmagic && size >= 16 && !memcmp(e, "BMOS", 4))
            f = {true, get32le(e + 8), get32le(e + 12)};
        o += 4 + size;
    }

    if (caller_) {
        if (up_ || get32(p + 12) != id_) return;
        if (type == Induction) {
            Bytes t;
            put16(t, ExtRequest); put16(t, 3);
            put32(t, 0x00010500); put32(t, 0xbf); put16(t, latency_); put16(t, latency_);
            putStreamId(t, "#!::bmd_uuid=00000000-0000-4000-8000-000000000002,bmd_name=" + name_);
            putRequest(t, ask_);
            sendHello(Conclusion, 5, cookie, t);
        } else if (type == Conclusion) {
            begin(peer_, id, isn_, isn_, f);
        }
        return;
    }

    if (type == Induction) {
        if (!cookie_) cookie_ = random32() | 1;
        return raw(handshake(id, 5, 0x4a17, isn, Induction, id, cookie_, {}), from);
    }
    if (type != Conclusion || version != 5 || cookie != cookie_) return;
    if (up_ && from.sin_port == peer_.sin_port && id == peerId_) return raw(lastReply_, from);  // our reply was lost
    if (up_) drop(true);                    // the newest encoder wins
    id_ = random32() & 0x3fffffff | 1;
    Bytes t;
    put16(t, ExtResponse); put16(t, 3);
    put32(t, 0x00010500); put32(t, flags);
    put16(t, std::max<int>(theirSend, latency_)); put16(t, std::max<int>(theirReceive, latency_));
    if (f.present) putReply(t, f);
    lastReply_ = handshake(id, 5, 1, isn, Conclusion, id_, 0, t);
    raw(lastReply_, from);
    begin(from, id, isn, isn, f);
}

void SrtLink::begin(const sockaddr_in &peer, uint32_t peerId, uint32_t sendSeq, uint32_t recvSeq, Features f) {
    {
        std::lock_guard<std::mutex> l(sendLock_);
        peer_ = peer;
        peerId_ = peerId;
        sendSeq_ = sendSeq;
        message_ = 1;
        sent_.clear();
        next_ = recvSeq;
        early_.clear();
        heard_ = nextAck_ = Clock::now();
        nextKeepalive_ = heard_ + 1s;
        up_ = true;
    }
    if (onConnect) onConnect(f);
}

void SrtLink::drop(bool tellPeer) {
    if (!up_) return;
    if (tellPeer) control(Shutdown, 0, Bytes(4));
    {
        std::lock_guard<std::mutex> l(sendLock_);
        up_ = false;
    }
    nextHello_ = Clock::now() + 1s;
    if (onDisconnect) onDisconnect();
}

void SrtLink::control(uint16_t type, uint32_t info, const Bytes &body) {
    Bytes b;
    put32(b, 0x80000000 | type << 16); put32(b, info); put32(b, now()); put32(b, peerId_);
    b.insert(b.end(), body.begin(), body.end());
    raw(b, peer_);
}

void SrtLink::raw(const Bytes &p, const sockaddr_in &to) {
    sendto(sock_, (const char *)p.data(), int(p.size()), 0, (const sockaddr *)&to, sizeof to);
}

SrtLink::Stats SrtLink::stats() {
    std::lock_guard<std::mutex> l(statLock_);
    return stats_;
}
