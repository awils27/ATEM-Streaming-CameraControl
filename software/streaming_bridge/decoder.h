// Reference implementation, not for use on air. See software/README.md.
//
// MPEG-TS from the SRT link -> SDI-ready pictures and sound, using FFmpeg.
#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Decodes on its own thread and holds a short buffer that evens out network
// and encoder timing. play() takes from it once per SDI frame.
class Decoder {
public:
    Decoder(int width, int height, int bufferMs) : w_(width), h_(height), target_(bufferMs * 90) {
        thread_ = std::thread([this] { run(); });
    }
    ~Decoder() {
        {
            std::lock_guard<std::mutex> l(inLock_);
            stop_ = true;
        }
        inReady_.notify_all();
        thread_.join();
    }

    void feed(const uint8_t *d, size_t n) {
        {
            std::lock_guard<std::mutex> l(inLock_);
            input_.insert(input_.end(), d, d + n);
        }
        inReady_.notify_one();
    }

    // Fill one SDI frame. Repeats the last picture, or shows black, if there is no new one.
    void play(uint8_t *uyvy, int stride, int16_t *audio, size_t samples, int channels, double seconds) {
        std::lock_guard<std::mutex> l(outLock_);
        if (!video_.empty()) {
            int64_t held = video_.back().pts - clock_;
            if (!playing_) {
                clock_ = video_.front().pts;
                playing_ = video_.back().pts - clock_ >= target_;
            } else if (held < 0 || held > target_ + 18000) {        // ran dry, or 200 ms too far behind
                clock_ = std::max(video_.front().pts, video_.back().pts - target_);
            }
        }
        if (playing_) {
            while (!video_.empty() && video_.front().pts <= clock_) {
                shown_ = std::move(video_.front().pixels);
                video_.pop_front();
            }
            playAudio(audio, samples, channels);
            // 1501.5 ticks at 59.94: carry the fraction, or the buffer slowly drains
            part_ += seconds * 90000;
            clock_ += int64_t(part_);
            part_ -= int64_t(part_);
        }
        for (int y = 0; y < h_; y++) {
            if (shown_.empty()) for (int x = 0; x < w_ * 2; x += 2) uyvy[y * stride + x] = 128, uyvy[y * stride + x + 1] = 16;
            else memcpy(uyvy + y * stride, &shown_[size_t(y) * w_ * 2], w_ * 2);
        }
    }

    std::string describe() {
        std::lock_guard<std::mutex> l(outLock_);
        return info_ + ", " + std::to_string(pictures_) + " pictures, " + std::to_string(errors_) + " errors, buffer " +
               std::to_string(video_.empty() ? 0 : (video_.back().pts - clock_) / 90) + " ms";
    }

private:
    struct Picture { int64_t pts; std::vector<uint8_t> pixels; };

    static int read(void *self, uint8_t *buf, int size) {
        auto &d = *static_cast<Decoder *>(self);
        std::unique_lock<std::mutex> l(d.inLock_);
        d.inReady_.wait(l, [&] { return d.stop_ || !d.input_.empty(); });
        if (d.stop_) return AVERROR_EOF;
        int n = int(std::min<size_t>(size, d.input_.size()));
        std::copy_n(d.input_.begin(), n, buf);
        d.input_.erase(d.input_.begin(), d.input_.begin() + n);
        return n;
    }

    void run() {
        AVFormatContext *f = avformat_alloc_context();
        f->pb = avio_alloc_context((uint8_t *)av_malloc(8192), 8192, 0, this, read, nullptr, nullptr);
        f->flags |= AVFMT_FLAG_NOBUFFER;
        f->max_analyze_duration = AV_TIME_BASE;
        AVIOContext *io = f->pb;
        if (avformat_open_input(&f, nullptr, av_find_input_format("mpegts"), nullptr) >= 0) {
            avformat_find_stream_info(f, nullptr);
            int v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            int a = av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
            AVCodecContext *vc = openCodec(f, v), *ac = openCodec(f, a);
            if (vc) {
                std::lock_guard<std::mutex> l(outLock_);
                info_ = std::string(avcodec_get_name(vc->codec_id)) + " " + std::to_string(vc->width) + "x" + std::to_string(vc->height);
            }
            AVPacket *p = av_packet_alloc();
            AVFrame *frame = av_frame_alloc();
            while (av_read_frame(f, p) >= 0) {
                AVCodecContext *c = p->stream_index == v ? vc : p->stream_index == a ? ac : nullptr;
                if (c) {
                    if (avcodec_send_packet(c, p) < 0) errors_++;
                    while (avcodec_receive_frame(c, frame) >= 0) c == vc ? addPicture(frame) : addSound(frame);
                }
                av_packet_unref(p);
            }
            av_frame_free(&frame);
            av_packet_free(&p);
            avcodec_free_context(&vc);
            avcodec_free_context(&ac);
            avformat_close_input(&f);
        }
        av_freep(&io->buffer);
        avio_context_free(&io);
        sws_freeContext(sws_);
        swr_free(&swr_);
    }

    static AVCodecContext *openCodec(AVFormatContext *f, int stream) {
        if (stream < 0) return nullptr;
        const AVCodec *codec = avcodec_find_decoder(f->streams[stream]->codecpar->codec_id);
        if (!codec) return nullptr;
        AVCodecContext *c = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(c, f->streams[stream]->codecpar);
        c->pkt_timebase = f->streams[stream]->time_base;
        c->flags |= AV_CODEC_FLAG_LOW_DELAY;
        c->thread_type = FF_THREAD_SLICE;                   // frame threads would add delay
        if (avcodec_open2(c, codec, nullptr) < 0) avcodec_free_context(&c);
        return c;
    }

    void addPicture(AVFrame *s) {
        sws_ = sws_getCachedContext(sws_, s->width, s->height, (AVPixelFormat)s->format,
                                    w_, h_, AV_PIX_FMT_UYVY422, SWS_BILINEAR, nullptr, nullptr, nullptr);
        Picture p{s->best_effort_timestamp, std::vector<uint8_t>(size_t(w_) * 2 * h_)};
        uint8_t *dst[] = {p.pixels.data()};
        int stride[] = {w_ * 2};
        sws_scale(sws_, s->data, s->linesize, 0, s->height, dst, stride);
        std::lock_guard<std::mutex> l(outLock_);
        pictures_++;
        if (s->flags & AV_FRAME_FLAG_CORRUPT || s->decode_error_flags) errors_++;
        if (!video_.empty() && std::abs(p.pts - video_.back().pts) > 90000) restart();     // the timeline jumped
        video_.push_back(std::move(p));
        if (video_.size() > 90) video_.pop_front();
    }

    void addSound(AVFrame *s) {
        if (!swr_) {
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            swr_alloc_set_opts2(&swr_, &stereo, AV_SAMPLE_FMT_S16, 48000, &s->ch_layout, (AVSampleFormat)s->format, s->sample_rate, 0, nullptr);
            swr_init(swr_);
        }
        std::vector<int16_t> pcm(swr_get_out_samples(swr_, s->nb_samples) * 2);
        uint8_t *dst[] = {(uint8_t *)pcm.data()};
        int n = swr_convert(swr_, dst, int(pcm.size() / 2), (const uint8_t **)s->extended_data, s->nb_samples);
        std::lock_guard<std::mutex> l(outLock_);
        if (sound_.empty()) soundPts_ = s->best_effort_timestamp;
        sound_.insert(sound_.end(), pcm.begin(), pcm.begin() + std::max(n, 0) * 2);
        if (sound_.size() > 48000 * 2 * 3) restart();
    }

    void restart() {
        video_.clear();
        sound_.clear();
        playing_ = false;
    }

    // Stereo onto channels 1 and 2, kept within 40 ms of the picture.
    void playAudio(int16_t *out, size_t samples, int channels) {
        int64_t late = (clock_ - soundPts_) * 48 / 90;      // in samples
        if (late > 1920) {
            size_t skip = std::min<size_t>(late * 2, sound_.size());
            sound_.erase(sound_.begin(), sound_.begin() + skip);
            soundPts_ += skip / 2 * 90 / 48;
        } else if (late < -1920) return;                    // not due yet
        size_t n = std::min(samples, sound_.size() / 2);
        for (size_t i = 0; i < n; i++) out[i * channels] = sound_[i * 2], out[i * channels + 1] = sound_[i * 2 + 1];
        sound_.erase(sound_.begin(), sound_.begin() + n * 2);
        played_ += n;
        soundPts_ += int64_t(played_ * 90 / 48) - int64_t((played_ - n) * 90 / 48);
    }

    int w_, h_;
    int64_t target_;
    std::thread thread_;
    std::mutex inLock_, outLock_;
    std::condition_variable inReady_;
    std::deque<uint8_t> input_;
    bool stop_ = false, playing_ = false;
    std::deque<Picture> video_;
    std::vector<uint8_t> shown_;
    std::deque<int16_t> sound_;
    int64_t clock_ = 0, soundPts_ = 0;
    double part_ = 0;
    uint64_t played_ = 0;
    std::string info_ = "waiting for video";
    int pictures_ = 0;
    std::atomic<int> errors_{0};
    SwsContext *sws_ = nullptr;
    SwrContext *swr_ = nullptr;
};
