// Reference implementation, not for use on air. See software/README.md.
//
// SDI pictures and sound -> H.264 and AAC in MPEG-TS, using FFmpeg.
//
// Settings that matter to an ATEM Streaming Bridge (see BLACKMAGIC_CAMERA_APP.md):
//   - Main profile, no B-frames
//   - an audio track, or the bridge shows nothing
//   - the random access marker on keyframes only, which FFmpeg's muxer does
#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}
#include "../common/sdi_port.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <stdexcept>
#include <thread>

class Encoder {
public:
    using Send = std::function<void(const uint8_t *, size_t)>;

    Encoder(const SdiFormat &f, const std::string &codec, int kbps, Send send) : format_(f), send_(std::move(send)) {
        openVideo(codec, kbps);
        openAudio();
        avformat_alloc_output_context2(&mux_, nullptr, "mpegts", nullptr);
        audioStream_ = addStream(audio_);                   // PID 0x100, as Blackmagic encoders use
        videoStream_ = addStream(video_);                   // PID 0x101
        mux_->pb = avio_alloc_context((uint8_t *)av_malloc(1316), 1316, 1, this, nullptr, write, nullptr);
        mux_->pb->max_packet_size = 1316;                   // seven TS packets per SRT packet
        mux_->flags |= AVFMT_FLAG_FLUSH_PACKETS;
        check(avformat_write_header(mux_, nullptr), "mux");
        thread_ = std::thread([this] { run(); });
    }
    ~Encoder() {
        {
            std::lock_guard<std::mutex> l(lock_);
            stop_ = true;
        }
        ready_.notify_all();
        thread_.join();
        av_write_trailer(mux_);
        av_freep(&mux_->pb->buffer);
        avio_context_free(&mux_->pb);
        avformat_free_context(mux_);
        avcodec_free_context(&video_);
        avcodec_free_context(&audio_);
        sws_freeContext(sws_);
    }

    // Called for every SDI frame. Copies it and returns at once.
    void add(const SdiFrame &f) {
        int64_t pts = frame_++;                             // counts dropped frames too, to stay in time
        Item i;
        i.pts = pts;
        i.audio.reserve(f.audio.size() / SdiFrame::Channels * 2);
        for (size_t s = 0; s < f.audio.size(); s += SdiFrame::Channels) i.audio.insert(i.audio.end(), {f.audio[s], f.audio[s + 1]});
        std::lock_guard<std::mutex> l(lock_);
        if (queue_.size() < 8) {
            AVFrame *v = av_frame_alloc();
            v->format = AV_PIX_FMT_YUV420P;
            v->width = format_.width;
            v->height = format_.height;
            av_frame_get_buffer(v, 0);
            const uint8_t *src[] = {f.video};
            sws_ = sws_getCachedContext(sws_, v->width, v->height, AV_PIX_FMT_UYVY422,
                                        v->width, v->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
            sws_scale(sws_, src, &f.stride, 0, v->height, v->data, v->linesize);
            v->pts = pts;
            i.video = v;
        } else dropped_++;                                  // the encoder cannot keep up
        queue_.push_back(std::move(i));
        ready_.notify_one();
    }
    int64_t frames() const { return frame_; }
    int dropped() const { return dropped_; }

private:
    struct Item { int64_t pts = 0; AVFrame *video = nullptr; std::vector<int16_t> audio; };

    static void check(int r, const char *what) {
        if (r < 0) {
            char t[128];
            av_strerror(r, t, sizeof t);
            throw std::runtime_error(std::string("FFmpeg ") + what + ": " + t);
        }
    }
    static int write(void *self, const uint8_t *d, int n) {
        static_cast<Encoder *>(self)->send_(d, n);
        return n;
    }

    void openVideo(const std::string &name, int kbps) {
        const AVCodec *c = avcodec_find_encoder_by_name(name.c_str());
        if (!c) throw std::runtime_error("no encoder called " + name);
        video_ = avcodec_alloc_context3(c);
        video_->width = format_.width;
        video_->height = format_.height;
        video_->pix_fmt = AV_PIX_FMT_YUV420P;
        video_->time_base = {format_.scale, format_.rate};
        video_->framerate = {format_.rate, format_.scale};
        video_->gop_size = 2 * format_.rate / format_.scale;
        video_->max_b_frames = 0;
        video_->refs = 1;
        video_->bit_rate = video_->rc_max_rate = kbps * 1000LL;
        video_->rc_buffer_size = kbps * 500;
        video_->color_range = AVCOL_RANGE_MPEG;
        video_->colorspace = AVCOL_SPC_BT709;
        video_->color_primaries = AVCOL_PRI_BT709;
        video_->color_trc = AVCOL_TRC_BT709;
        av_opt_set(video_->priv_data, "profile", "main", 0);
        if (name == "libx264") {
            av_opt_set(video_->priv_data, "preset", "veryfast", 0);
            av_opt_set(video_->priv_data, "tune", "zerolatency", 0);
            av_opt_set(video_->priv_data, "x264-params", "sliced-threads=0:slices=1:scenecut=0", 0);
        } else {                                            // NVENC
            av_opt_set(video_->priv_data, "preset", "p4", 0);
            av_opt_set(video_->priv_data, "tune", "ull", 0);
        }
        check(avcodec_open2(video_, c, nullptr), name.c_str());
    }
    void openAudio() {
        const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_AAC);
        audio_ = avcodec_alloc_context3(c);
        audio_->sample_rate = 48000;
        audio_->sample_fmt = AV_SAMPLE_FMT_FLTP;
        audio_->ch_layout = AV_CHANNEL_LAYOUT_STEREO;
        audio_->bit_rate = 128000;
        audio_->time_base = {1, 48000};
        check(avcodec_open2(audio_, c, nullptr), "aac");
    }
    AVStream *addStream(AVCodecContext *c) {
        AVStream *s = avformat_new_stream(mux_, nullptr);
        avcodec_parameters_from_context(s->codecpar, c);
        s->time_base = c->time_base;
        return s;
    }

    void run() {
        for (;;) {
            Item i;
            {
                std::unique_lock<std::mutex> l(lock_);
                ready_.wait(l, [&] { return stop_ || !queue_.empty(); });
                if (stop_) {
                    for (auto &q : queue_) av_frame_free(&q.video);
                    return;
                }
                i = std::move(queue_.front());
                queue_.pop_front();
            }
            encodeAudio(i.audio);
            if (i.video) encode(video_, videoStream_, i.video);
            av_frame_free(&i.video);
        }
    }
    void encodeAudio(const std::vector<int16_t> &pcm) {
        pending_.insert(pending_.end(), pcm.begin(), pcm.end());
        const size_t n = audio_->frame_size;
        while (pending_.size() >= n * 2) {
            AVFrame *f = av_frame_alloc();
            f->format = AV_SAMPLE_FMT_FLTP;
            f->ch_layout = audio_->ch_layout;
            f->sample_rate = 48000;
            f->nb_samples = int(n);
            av_frame_get_buffer(f, 0);
            for (size_t s = 0; s < n * 2; s++) ((float *)f->data[s & 1])[s / 2] = pending_[s] / 32768.0f;
            pending_.erase(pending_.begin(), pending_.begin() + n * 2);
            f->pts = sample_;
            sample_ += n;
            encode(audio_, audioStream_, f);
            av_frame_free(&f);
        }
    }
    void encode(AVCodecContext *c, AVStream *s, AVFrame *f) {
        avcodec_send_frame(c, f);
        AVPacket *p = av_packet_alloc();
        while (avcodec_receive_packet(c, p) >= 0) {
            av_packet_rescale_ts(p, c->time_base, s->time_base);
            p->stream_index = s->index;
            av_write_frame(mux_, p);
        }
        av_packet_free(&p);
    }

    SdiFormat format_;
    Send send_;
    AVCodecContext *video_ = nullptr, *audio_ = nullptr;
    AVFormatContext *mux_ = nullptr;
    AVStream *videoStream_ = nullptr, *audioStream_ = nullptr;
    SwsContext *sws_ = nullptr;
    std::thread thread_;
    std::mutex lock_;
    std::condition_variable ready_;
    std::deque<Item> queue_;
    std::vector<int16_t> pending_;
    bool stop_ = false;
    std::atomic<int64_t> frame_{0};
    std::atomic<int> dropped_{0};
    int64_t sample_ = 0;
};
