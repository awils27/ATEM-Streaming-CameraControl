// Reference implementation, not for use on air. See software/README.md.
//
// SDI through the DeckLink SDK. The parts that matter here are reading and
// writing VANC packets, which carry tally (line 15) and camera control (line 16).
#include <winsock2.h>
#include <windows.h>
#include "DeckLinkAPI.h"
#include "sdi_port.h"
#include <atomic>
#include <mutex>
#include <stdexcept>

namespace {
void check(HRESULT h, const char *what) {
    if (h == S_OK) return;
    char t[120];
    snprintf(t, sizeof t, "DeckLink: %s failed (%08lx)", what, (unsigned long)h);
    throw std::runtime_error(t);
}

template <class T> struct Com {                             // releases on scope exit
    T *p = nullptr;
    Com() = default;
    Com(const Com &) = delete;
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
    void **out() { return reinterpret_cast<void **>(&p); }
};

template <class Base> struct Object : Base {                // the IUnknown part of our own objects
    std::atomic<ULONG> refs{1};
    virtual ~Object() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **p) override { *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
};

// A VANC packet for output. The card calls these to read its contents.
struct OutputPacket : Object<IDeckLinkAncillaryPacket> {
    AncPacket a;
    explicit OutputPacket(AncPacket p) : a(std::move(p)) {}
    HRESULT STDMETHODCALLTYPE GetBytes(BMDAncillaryPacketFormat f, const void **data, unsigned int *size) override {
        if (f != bmdAncillaryPacketFormatUInt8) return E_NOTIMPL;
        if (data) *data = a.data.data();
        if (size) *size = unsigned(a.data.size());
        return S_OK;
    }
    unsigned char STDMETHODCALLTYPE GetDID() override { return a.did; }
    unsigned char STDMETHODCALLTYPE GetSDID() override { return a.sdid; }
    unsigned int STDMETHODCALLTYPE GetLineNumber() override { return a.line; }
    unsigned char STDMETHODCALLTYPE GetDataStreamIndex() override { return 0; }
    BMDAncillaryDataSpace STDMETHODCALLTYPE GetDataSpace() override { return bmdAncillaryDataSpaceVANC; }
};

template <class Frame, class Use> void withPixels(Frame *f, BMDBufferAccessFlags access, Use use) {
    Com<IDeckLinkVideoBuffer> b;
    void *p = nullptr;
    check(f->QueryInterface(IID_IDeckLinkVideoBuffer, b.out()), "video buffer");
    check(b->StartAccess(access), "buffer access");
    b->GetBytes(&p);
    use(static_cast<uint8_t *>(p));
    b->EndAccess(access);
}

class DeckLinkPort : public SdiPort {
public:
    DeckLinkPort(int device, SdiFormat f) : SdiPort(std::move(f)) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Com<IDeckLinkIterator> it;
        check(CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator, it.out()),
              "driver (is Desktop Video installed?)");
        for (int i = 0; i <= device; i++) {
            if (card_.p) card_.p->Release(), card_.p = nullptr;
            if (it->Next(&card_.p) != S_OK) throw std::runtime_error("DeckLink: device " + std::to_string(device) + " not found");
        }
        check(card_->QueryInterface(IID_IDeckLinkInput, in_.out()), "input interface");
        check(card_->QueryInterface(IID_IDeckLinkOutput, out_.out()), "output interface");
        Com<IDeckLinkDisplayModeIterator> modes;
        check(out_->GetDisplayModeIterator(&modes.p), "display modes");
        for (IDeckLinkDisplayMode *m; modes->Next(&m) == S_OK; m->Release()) {
            BMDTimeValue scale;
            BMDTimeScale rate;
            m->GetFrameRate(&scale, &rate);
            if (m->GetWidth() == format_.width && m->GetHeight() == format_.height && m->GetFieldDominance() == bmdProgressiveFrame &&
                rate * format_.scale == scale * format_.rate) mode_ = m->GetDisplayMode();
        }
        if (!mode_) throw std::runtime_error("DeckLink: this card has no " + format_.name);
    }
    ~DeckLinkPort() override { stop(); }

    void start() override {
        run_ = true;
        if (onInput) {
            inCallback_ = new InputCallback(*this);
            check(in_->EnableVideoInput(mode_, bmdFormat8BitYUV, bmdVideoInputFlagDefault), "video input");
            check(in_->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, SdiFrame::Channels), "audio input");
            in_->SetCallback(inCallback_);
            check(in_->StartStreams(), "capture");
        }
        if (onOutput) {
            outCallback_ = new OutputCallback(*this);
            check(out_->EnableVideoOutput(mode_, bmdVideoOutputVANC), "video output with VANC");
            check(out_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, SdiFrame::Channels,
                                          bmdAudioOutputStreamTimestamped), "audio output");
            out_->SetScheduledFrameCompletionCallback(outCallback_);
            for (int i = 0; i < 4; i++) schedule();         // frames in hand before we start
            check(out_->StartScheduledPlayback(0, format_.rate, 1.0), "playback");
        }
    }
    void stop() override {
        if (!run_.exchange(false)) return;
        if (inCallback_) {
            in_->StopStreams();
            in_->SetCallback(nullptr);
            in_->DisableAudioInput();
            in_->DisableVideoInput();
            inCallback_->Release();
            inCallback_ = nullptr;
        }
        if (outCallback_) {
            out_->StopScheduledPlayback(0, nullptr, format_.rate);
            out_->SetScheduledFrameCompletionCallback(nullptr);
            out_->DisableAudioOutput();
            out_->DisableVideoOutput();
            outCallback_->Release();
            outCallback_ = nullptr;
        }
    }

private:
    struct InputCallback : Object<IDeckLinkInputCallback> {
        DeckLinkPort &port;
        explicit InputCallback(DeckLinkPort &p) : port(p) {}
        HRESULT STDMETHODCALLTYPE VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode *,
                                                          BMDDetectedVideoInputFormatFlags) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE VideoInputFrameArrived(IDeckLinkVideoInputFrame *v, IDeckLinkAudioInputPacket *a) override {
            if (v) port.captured(v, a);
            return S_OK;
        }
    };
    struct OutputCallback : Object<IDeckLinkVideoOutputCallback> {
        DeckLinkPort &port;
        explicit OutputCallback(DeckLinkPort &p) : port(p) {}
        HRESULT STDMETHODCALLTYPE ScheduledFrameCompleted(IDeckLinkVideoFrame *, BMDOutputFrameCompletionResult) override {
            if (port.run_) port.schedule();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE ScheduledPlaybackHasStopped() override { return S_OK; }
    };

    void captured(IDeckLinkVideoInputFrame *v, IDeckLinkAudioInputPacket *a) {
        SdiFrame f;
        f.signal = !(v->GetFlags() & bmdFrameHasNoInputSource);
        f.stride = int(v->GetRowBytes());
        void *pcm = nullptr;
        if (a && a->GetBytes(&pcm) == S_OK)
            f.audio.assign((int16_t *)pcm, (int16_t *)pcm + a->GetSampleFrameCount() * SdiFrame::Channels);
        readVanc(v, f.anc);
        withPixels(v, bmdBufferAccessRead, [&](uint8_t *p) {
            f.video = p;
            onInput(f);
        });
    }

    static void readVanc(IDeckLinkVideoInputFrame *v, std::vector<AncPacket> &out) {
        Com<IDeckLinkVideoFrameAncillaryPackets> packets;
        Com<IDeckLinkAncillaryPacketIterator> it;
        if (v->QueryInterface(IID_IDeckLinkVideoFrameAncillaryPackets, packets.out()) != S_OK) return;
        if (packets->GetPacketIterator(&it.p) != S_OK) return;
        for (IDeckLinkAncillaryPacket *p; it->Next(&p) == S_OK; p->Release()) {
            const uint8_t *d;
            unsigned int n;
            if (p->GetBytes(bmdAncillaryPacketFormatUInt8, (const void **)&d, &n) == S_OK)
                out.push_back({p->GetDID(), p->GetSDID(), uint16_t(p->GetLineNumber()), {d, d + n}});
        }
    }

    void schedule() {
        Com<IDeckLinkMutableVideoFrame> v;
        if (out_->CreateVideoFrame(format_.width, format_.height, format_.width * 2, bmdFormat8BitYUV, bmdFrameFlagDefault, &v.p) != S_OK) return;
        SdiFrame f;
        f.stride = format_.width * 2;
        f.audio.resize(samplesInFrame(frame_) * SdiFrame::Channels);
        withPixels(v.p, bmdBufferAccessWrite, [&](uint8_t *p) {
            f.video = p;
            onOutput(f);
        });
        Com<IDeckLinkVideoFrameAncillaryPackets> packets;
        if (!f.anc.empty() && v->QueryInterface(IID_IDeckLinkVideoFrameAncillaryPackets, packets.out()) == S_OK)
            for (auto &a : f.anc) {
                auto *p = new OutputPacket(a);
                packets->AttachPacket(p);
                p->Release();
            }
        out_->ScheduleVideoFrame(v.p, frame_ * format_.scale, format_.scale, format_.rate);
        unsigned int written, samples = unsigned(f.audio.size() / SdiFrame::Channels);
        out_->ScheduleAudioSamples(f.audio.data(), samples, sample_, 48000, &written);
        sample_ += samples;
        frame_++;
    }

    Com<IDeckLink> card_;
    Com<IDeckLinkInput> in_;
    Com<IDeckLinkOutput> out_;
    InputCallback *inCallback_ = nullptr;
    OutputCallback *outCallback_ = nullptr;
    BMDDisplayMode mode_ = BMDDisplayMode(0);
    std::atomic<bool> run_{false};
    int64_t frame_ = 0, sample_ = 0;
};
}

std::unique_ptr<SdiPort> openDeckLink(int device, const std::string &mode) {
    return std::make_unique<DeckLinkPort>(device, findFormat(mode));
}
