// Reference implementation, not for use on air. See software/README.md.
//
// Minimal SRT (live mode, handshake v5, no encryption) with the Blackmagic
// 0xBD01 feature list, which libsrt has no way to send or read.
//
// One link carries data both ways: video from the encoder to the bridge, and
// tally, camera control and talkback from the bridge to the encoder.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Feature flags from the 0xBD01 "BMOS" extension. The names are our own,
// worked out by testing a real bridge: see FINDINGS.md.
struct Features {
    static constexpr uint32_t ReturnData = 0x02 | 0x20 | 0x40;  // all three are needed
    static constexpr uint32_t Talkback = 0x80;
    bool present = false;
    uint32_t first = 0, second = 0;
    bool wantsReturnData() const { return present && (first & ReturnData) == ReturnData; }
    bool wantsTalkback() const { return wantsReturnData() && (first & Talkback); }
};

class SrtLink {
public:
    std::function<void(const Features &peer)> onConnect;
    std::function<void()> onDisconnect;
    std::function<void(const uint8_t *data, size_t size)> onData;   // in order

    ~SrtLink() { stop(); }
    void listen(const std::string &ip, uint16_t port, int latencyMs);           // bridge side
    void connect(const std::string &ip, uint16_t port, int latencyMs,           // encoder side
                 const std::string &name, Features ask);
    void stop();
    bool send(const uint8_t *data, size_t size);    // at most 1316 bytes
    bool connected() const { return up_; }

    struct Stats { uint64_t received = 0, bytes = 0, lost = 0, resent = 0; };
    Stats stats();

private:
    using Clock = std::chrono::steady_clock;
    using Bytes = std::vector<uint8_t>;
    void open(const std::string &localIp, uint16_t port);
    void run();
    void tick();
    void handlePacket(const uint8_t *p, size_t n, const sockaddr_in &from);
    void handleHandshake(const uint8_t *p, size_t n, const sockaddr_in &from);
    void handleData(const uint8_t *p, size_t n);
    void handleNak(const uint8_t *p, size_t n);
    void deliver();
    void begin(const sockaddr_in &peer, uint32_t peerId, uint32_t sendSeq, uint32_t recvSeq, Features f);
    void drop(bool tellPeer);
    void sendHello(int type, uint16_t ext, uint32_t cookie, const Bytes &tail);
    void control(uint16_t type, uint32_t info, const Bytes &body);
    void raw(const Bytes &p, const sockaddr_in &to);
    Bytes handshake(uint32_t dest, uint32_t version, uint16_t ext, uint32_t isn, int32_t type,
                    uint32_t id, uint32_t cookie, const Bytes &tail) const;
    uint32_t now() const;

    SOCKET sock_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> run_{false}, up_{false};
    bool caller_ = false;
    int latency_ = 200;
    std::string name_;
    Features ask_;
    sockaddr_in peer_{};
    uint32_t localIp_ = 0, id_ = 0, peerId_ = 0, isn_ = 0, cookie_ = 0;
    Bytes lastReply_;
    Clock::time_point t0_ = Clock::now(), heard_, nextAck_, nextNak_, nextHello_, nextKeepalive_;

    std::mutex sendLock_;                   // guards what we send
    uint32_t sendSeq_ = 0, message_ = 1;
    std::map<uint32_t, Bytes> sent_;        // kept for resends
    std::map<uint32_t, Bytes> early_;       // received after a gap
    Clock::time_point gapSince_;
    uint32_t next_ = 0, ackNo_ = 0;
    std::mutex statLock_;
    Stats stats_;
};
