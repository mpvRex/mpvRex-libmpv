#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <unistd.h>

#include <jni.h>

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libavutil/channel_layout.h>
    #include <libavutil/dict.h>
    #include <libavutil/error.h>
    #include <libavutil/frame.h>
    #include <libavutil/samplefmt.h>
}

#include "jni_utils.h"
#include "log.h"

namespace {

constexpr uint8_t FLAG_EOF = 0x01;
constexpr uint8_t FLAG_CANCELLED = 0x02;
constexpr uint8_t SUB_RECT_TEXT = 0;
constexpr uint8_t SUB_RECT_ASS = 1;
constexpr size_t MAX_BINS_PER_CALL = 500000;
constexpr size_t MAX_SUB_CUES_PER_CALL = 100000;
constexpr size_t MAX_SUB_TEXT_BYTES = 65536;
constexpr size_t MAX_PRE_CANCELLED = 256;
constexpr int CANCEL_CHECK_INTERVAL = 32;

inline void append_be64(std::vector<uint8_t> &buf, int64_t v) {
    uint64_t u = static_cast<uint64_t>(v);
    for (int i = 7; i >= 0; --i) {
        buf.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    }
}

inline void append_be32(std::vector<uint8_t> &buf, uint32_t u) {
    for (int i = 3; i >= 0; --i) {
        buf.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    }
}

bool is_bitmap_subtitle_codec(AVCodecID codec_id) {
    switch (codec_id) {
        case AV_CODEC_ID_DVD_SUBTITLE:
        case AV_CODEC_ID_DVB_SUBTITLE:
        case AV_CODEC_ID_XSUB:
        case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        case AV_CODEC_ID_DVB_TELETEXT:
            return true;
        default: {
            const AVCodecDescriptor *desc = avcodec_descriptor_get(codec_id);
            return desc && (desc->props & AV_CODEC_PROP_BITMAP_SUB) != 0;
        }
    }
}

bool is_native_ass_codec(AVCodecID codec_id) {
    return codec_id == AV_CODEC_ID_ASS || codec_id == AV_CODEC_ID_SSA;
}

jbyteArray make_cancelled_sub_result(JNIEnv *env) {
    jbyteArray arr = env->NewByteArray(2);
    if (!arr) return nullptr;
    jbyte header[2] = { static_cast<jbyte>(FLAG_CANCELLED), 0 };
    env->SetByteArrayRegion(arr, 0, 2, header);
    return arr;
}

std::mutex g_cancel_mutex;
std::unordered_map<int64_t, std::shared_ptr<std::atomic<bool>>> g_active_scans;
std::unordered_set<int64_t> g_pre_cancelled;

struct ScanCancelGuard {
    int64_t scan_id;
    std::shared_ptr<std::atomic<bool>> cancelled;

    explicit ScanCancelGuard(int64_t id)
        : scan_id(id), cancelled(std::make_shared<std::atomic<bool>>(false)) {
        if (scan_id == 0) return;
        std::lock_guard<std::mutex> lock(g_cancel_mutex);
        auto pre_it = g_pre_cancelled.find(scan_id);
        if (pre_it != g_pre_cancelled.end()) {
            cancelled->store(true, std::memory_order_relaxed);
            g_pre_cancelled.erase(pre_it);
        }
        g_active_scans[scan_id] = cancelled;
    }

    ~ScanCancelGuard() {
        if (scan_id == 0) return;
        std::lock_guard<std::mutex> lock(g_cancel_mutex);
        auto it = g_active_scans.find(scan_id);
        if (it != g_active_scans.end() && it->second == cancelled) {
            g_active_scans.erase(it);
        }
    }

    bool is_cancelled() const {
        return cancelled->load(std::memory_order_relaxed);
    }
};

int av_interrupt_callback(void *opaque) {
    auto *flag = static_cast<std::atomic<bool> *>(opaque);
    return (flag && flag->load(std::memory_order_relaxed)) ? 1 : 0;
}

struct HighPassState {
    int sample_rate = 0;
    int channels = 0;
    double alpha = 0.0;
    std::vector<double> prev_x;
    std::vector<double> prev_y;

    void configure(int sr, int ch) {
        if (sr == sample_rate && ch == channels && !prev_x.empty()) return;
        sample_rate = sr;
        channels = ch;
        // 1st-order high-pass filter at ~100 Hz to suppress DC offset, AC hum, and rumble.
        constexpr double kCutoffHz = 100.0;
        constexpr double kTwoPi = 6.28318530717958647692;
        const double rc = 1.0 / (kTwoPi * kCutoffHz);
        const double dt = (sr > 0) ? (1.0 / static_cast<double>(sr)) : (1.0 / 48000.0);
        alpha = rc / (rc + dt);
        prev_x.assign(static_cast<size_t>(std::max(1, ch)), 0.0);
        prev_y.assign(static_cast<size_t>(std::max(1, ch)), 0.0);
    }

    inline double process(int ch, double x) {
        if (!std::isfinite(x)) x = 0.0;
        const double y = alpha * (prev_y[ch] + x - prev_x[ch]);
        prev_x[ch] = x;
        prev_y[ch] = y;
        return y;
    }
};

inline double read_sample_norm(const AVFrame *frame, uint8_t *const *planes, int channels, int ch, int s) {
    switch (frame->format) {
        case AV_SAMPLE_FMT_FLTP: {
            const auto *data = reinterpret_cast<const float *>(planes[ch]);
            return data ? static_cast<double>(data[s]) : 0.0;
        }
        case AV_SAMPLE_FMT_FLT: {
            const auto *data = reinterpret_cast<const float *>(planes[0]);
            return data ? static_cast<double>(data[s * channels + ch]) : 0.0;
        }
        case AV_SAMPLE_FMT_S16P: {
            const auto *data = reinterpret_cast<const int16_t *>(planes[ch]);
            return data ? (static_cast<double>(data[s]) / 32768.0) : 0.0;
        }
        case AV_SAMPLE_FMT_S16: {
            const auto *data = reinterpret_cast<const int16_t *>(planes[0]);
            return data ? (static_cast<double>(data[s * channels + ch]) / 32768.0) : 0.0;
        }
        case AV_SAMPLE_FMT_S32P: {
            const auto *data = reinterpret_cast<const int32_t *>(planes[ch]);
            return data ? (static_cast<double>(data[s]) / 2147483648.0) : 0.0;
        }
        case AV_SAMPLE_FMT_S32: {
            const auto *data = reinterpret_cast<const int32_t *>(planes[0]);
            return data ? (static_cast<double>(data[s * channels + ch]) / 2147483648.0) : 0.0;
        }
        case AV_SAMPLE_FMT_DBLP: {
            const auto *data = reinterpret_cast<const double *>(planes[ch]);
            return data ? data[s] : 0.0;
        }
        case AV_SAMPLE_FMT_DBL: {
            const auto *data = reinterpret_cast<const double *>(planes[0]);
            return data ? data[s * channels + ch] : 0.0;
        }
        case AV_SAMPLE_FMT_U8P: {
            const uint8_t *data = planes[ch];
            return data ? (static_cast<double>(static_cast<int>(data[s]) - 128) / 128.0) : 0.0;
        }
        case AV_SAMPLE_FMT_U8: {
            const uint8_t *data = planes[0];
            return data ? (static_cast<double>(static_cast<int>(data[s * channels + ch]) - 128) / 128.0) : 0.0;
        }
        default:
            return 0.0;
    }
}

// Accumulates max-channel high-passed squared energy for samples [s_begin, s_end).
// Using max(|hp_ch[s]|) across channels preserves full speech RMS on multi-channel
// tracks (e.g. 5.1 center-only dialogue) without -7.8 dB channel-averaging attenuation.
double accumulate_frame_slice_energy(
    const AVFrame *frame,
    int sample_rate,
    int channels,
    int s_begin,
    int s_end,
    HighPassState &hp
) {
    if (!frame || channels <= 0 || s_begin >= s_end) return 0.0;
    uint8_t *const *planes = frame->extended_data ? frame->extended_data : frame->data;
    if (!planes) return 0.0;

    hp.configure(sample_rate, channels);

    double sum_sq = 0.0;
    for (int s = s_begin; s < s_end; ++s) {
        double max_abs = 0.0;
        for (int ch = 0; ch < channels; ++ch) {
            const double x = read_sample_norm(frame, planes, channels, ch, s);
            const double y = std::fabs(hp.process(ch, x));
            if (std::isfinite(y) && y > max_abs) {
                max_abs = y;
            }
        }
        sum_sq += max_abs * max_abs;
    }
    return sum_sq;
}

int8_t linear_rms_to_db_i8(double rms) {
    if (!std::isfinite(rms) || rms <= 1e-6) {
        return static_cast<int8_t>(-127);
    }
    double db = 20.0 * std::log10(rms);
    if (db <= -127.0) return static_cast<int8_t>(-127);
    if (db >= 0.0) return static_cast<int8_t>(0);
    int rounded = static_cast<int>(std::lround(db));
    if (rounded < -127) rounded = -127;
    if (rounded > 0) rounded = 0;
    return static_cast<int8_t>(rounded);
}

jbyteArray make_cancelled_result(JNIEnv *env) {
    jbyteArray arr = env->NewByteArray(1);
    if (!arr) return nullptr;
    jbyte flag = static_cast<jbyte>(FLAG_CANCELLED);
    env->SetByteArrayRegion(arr, 0, 1, &flag);
    return arr;
}

}  // namespace

extern "C" {
    jni_func(jbyteArray, scanAudioEnvelope, jstring jpath, jint audio_stream_index, jdouble start_sec, jdouble max_duration_sec, jint bin_duration_ms, jlong scan_id);
    jni_func(void, cancelAudioEnvelopeScan, jlong scan_id);
    jni_func(jbyteArray, scanSubtitleCues, jstring jpath, jint subtitle_stream_index, jlong scan_id);
    jni_func(void, cancelSubtitleCueScan, jlong scan_id);
}

jni_func(void, cancelSubtitleCueScan, jlong scan_id) {
    (void)env;
    (void)obj;
    if (scan_id == 0) return;

    std::lock_guard<std::mutex> lock(g_cancel_mutex);
    auto it = g_active_scans.find(static_cast<int64_t>(scan_id));
    if (it != g_active_scans.end()) {
        it->second->store(true, std::memory_order_relaxed);
    } else {
        if (g_pre_cancelled.size() >= MAX_PRE_CANCELLED) {
            g_pre_cancelled.clear();
        }
        g_pre_cancelled.insert(static_cast<int64_t>(scan_id));
    }
}

jni_func(void, cancelAudioEnvelopeScan, jlong scan_id) {
    (void)env;
    (void)obj;
    if (scan_id == 0) return;

    std::lock_guard<std::mutex> lock(g_cancel_mutex);
    auto it = g_active_scans.find(static_cast<int64_t>(scan_id));
    if (it != g_active_scans.end()) {
        it->second->store(true, std::memory_order_relaxed);
    } else {
        if (g_pre_cancelled.size() >= MAX_PRE_CANCELLED) {
            g_pre_cancelled.clear();
        }
        g_pre_cancelled.insert(static_cast<int64_t>(scan_id));
    }
}

jni_func(jbyteArray, scanAudioEnvelope, jstring jpath, jint audio_stream_index, jdouble start_sec, jdouble max_duration_sec, jint bin_duration_ms, jlong scan_id) {
    (void)obj;
    if (!jpath) return nullptr;

    const char *cpath = env->GetStringUTFChars(jpath, nullptr);
    if (!cpath) return nullptr;
    std::string input_path(cpath);
    env->ReleaseStringUTFChars(jpath, cpath);

    if (input_path.empty()) return nullptr;

    ScanCancelGuard cancel_guard(static_cast<int64_t>(scan_id));
    if (cancel_guard.is_cancelled()) {
        return make_cancelled_result(env);
    }

    if (start_sec < 0.0) start_sec = 0.0;
    if (bin_duration_ms < 10) bin_duration_ms = 50;
    if (bin_duration_ms > 1000) bin_duration_ms = 1000;

    const double bin_sec = static_cast<double>(bin_duration_ms) / 1000.0;
    const bool has_limit = max_duration_sec > 0.0;
    const double end_sec = has_limit ? (start_sec + max_duration_sec) : 0.0;
    const size_t expected_bins = has_limit
        ? std::min(MAX_BINS_PER_CALL, static_cast<size_t>(std::ceil(max_duration_sec / bin_sec)))
        : 0;

    AVFormatContext *fmt_ctx = avformat_alloc_context();
    if (!fmt_ctx) return nullptr;

    fmt_ctx->interrupt_callback.callback = av_interrupt_callback;
    fmt_ctx->interrupt_callback.opaque = cancel_guard.cancelled.get();

    AVCodecContext *codec_ctx = nullptr;
    AVPacket *pkt = nullptr;
    AVFrame *frame = nullptr;
    AVDictionary *open_opts = nullptr;
    const char *open_url = input_path.c_str();

    if (input_path.rfind("fd://", 0) == 0) {
        const char *num_str = input_path.c_str() + 5;
        char *end_ptr = nullptr;
        long fd_num = std::strtol(num_str, &end_ptr, 10);
        if (!end_ptr || *end_ptr != '\0' || fd_num < 0) {
            ALOGW("silence_scanner: invalid fd URI: %s", input_path.c_str());
            avformat_free_context(fmt_ctx);
            return nullptr;
        }
        (void)lseek(static_cast<int>(fd_num), 0, SEEK_SET);
        open_url = "fd:";
        av_dict_set_int(&open_opts, "fd", fd_num, 0);
    }

    int ret = avformat_open_input(&fmt_ctx, open_url, nullptr, &open_opts);
    av_dict_free(&open_opts);
    if (ret < 0) {
        if (cancel_guard.is_cancelled()) {
            return make_cancelled_result(env);
        }
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        ALOGW("silence_scanner: avformat_open_input failed (%s): %s", open_url, errbuf);
        return nullptr;
    }

    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
        avformat_close_input(&fmt_ctx);
        if (cancel_guard.is_cancelled()) {
            return make_cancelled_result(env);
        }
        ALOGW("silence_scanner: avformat_find_stream_info failed");
        return nullptr;
    }

    int selected_stream = -1;
    if (audio_stream_index >= 0 &&
        static_cast<unsigned int>(audio_stream_index) < fmt_ctx->nb_streams &&
        fmt_ctx->streams[audio_stream_index]->codecpar &&
        fmt_ctx->streams[audio_stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        selected_stream = audio_stream_index;
    } else {
        selected_stream = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    }

    if (selected_stream < 0) {
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: no audio stream found");
        return nullptr;
    }

    for (unsigned int i = 0; i < fmt_ctx->nb_streams; ++i) {
        if (static_cast<int>(i) != selected_stream) {
            fmt_ctx->streams[i]->discard = AVDISCARD_ALL;
        }
    }

    AVStream *stream = fmt_ctx->streams[selected_stream];
    const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) {
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: decoder not found for codec_id=%d", stream->codecpar->codec_id);
        return nullptr;
    }

    codec_ctx = avcodec_alloc_context3(decoder);
    if (!codec_ctx) {
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    if (avcodec_parameters_to_context(codec_ctx, stream->codecpar) < 0) {
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }
    codec_ctx->thread_count = 1;

    if (avcodec_open2(codec_ctx, decoder, nullptr) < 0) {
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: avcodec_open2 failed");
        return nullptr;
    }

    const double tb = av_q2d(stream->time_base);
    // Normalize timestamps against container start_time to match mpv's rebase-start-time=yes
    // (e.g. MPEG-TS and trimmed MKV/MP4 files with non-zero start PTS).
    const double container_start_sec = (fmt_ctx->start_time != AV_NOPTS_VALUE)
        ? (static_cast<double>(fmt_ctx->start_time) / static_cast<double>(AV_TIME_BASE))
        : 0.0;

    if (start_sec > 0.0 && tb > 0.0) {
        const double seek_target_sec = std::max(0.0, start_sec - 0.5) + container_start_sec;
        const int64_t seek_ts = static_cast<int64_t>(seek_target_sec / tb);
        if (av_seek_frame(fmt_ctx, selected_stream, seek_ts, AVSEEK_FLAG_BACKWARD) >= 0) {
            avcodec_flush_buffers(codec_ctx);
        }
    }

    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!pkt || !frame) {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    std::vector<double> bin_sum_sq;
    std::vector<uint64_t> bin_counts;
    if (expected_bins > 0) {
        bin_sum_sq.reserve(expected_bins);
        bin_counts.reserve(expected_bins);
    }

    HighPassState hp_state;
    bool reached_eof = false;
    bool reached_limit = false;
    bool has_last_frame_end = false;
    double last_frame_end_sec = start_sec;

    auto process_frame = [&](const AVFrame *f) {
        if (!f || f->nb_samples <= 0) return;
        const int sample_rate = f->sample_rate > 0 ? f->sample_rate : codec_ctx->sample_rate;
        const int channels = f->ch_layout.nb_channels > 0
            ? f->ch_layout.nb_channels
            : codec_ctx->ch_layout.nb_channels;
        if (sample_rate <= 0 || channels <= 0) return;

        double frame_start_sec = 0.0;
        if (f->best_effort_timestamp != AV_NOPTS_VALUE && tb > 0.0) {
            frame_start_sec = static_cast<double>(f->best_effort_timestamp) * tb - container_start_sec;
        } else if (has_last_frame_end) {
            frame_start_sec = last_frame_end_sec;
        }

        const double frame_dur_sec = static_cast<double>(f->nb_samples) / static_cast<double>(sample_rate);
        const double frame_end_sec = frame_start_sec + frame_dur_sec;
        last_frame_end_sec = frame_end_sec;
        has_last_frame_end = true;

        if (frame_end_sec <= start_sec) {
            // Warm up high-pass filter state on pre-roll frames right before start_sec.
            if (frame_end_sec >= start_sec - 0.1) {
                (void)accumulate_frame_slice_energy(f, sample_rate, channels, 0, f->nb_samples, hp_state);
            }
            return;
        }
        if (has_limit && frame_start_sec >= end_sec) {
            reached_limit = true;
            return;
        }

        int s_begin = 0;
        if (frame_start_sec < start_sec) {
            s_begin = static_cast<int>(std::floor((start_sec - frame_start_sec) * sample_rate));
            if (s_begin < 0) s_begin = 0;
            if (s_begin > 0 && s_begin <= f->nb_samples) {
                (void)accumulate_frame_slice_energy(f, sample_rate, channels, 0, s_begin, hp_state);
            }
        }
        int s_end = f->nb_samples;
        if (has_limit && frame_end_sec > end_sec) {
            int lim = static_cast<int>(std::ceil((end_sec - frame_start_sec) * sample_rate));
            if (lim < s_end) s_end = std::max(0, lim);
        }
        if (s_begin >= s_end) return;

        int s = s_begin;
        while (s < s_end) {
            const double sample_time = frame_start_sec + static_cast<double>(s) / static_cast<double>(sample_rate);
            const double rel_time = sample_time - start_sec;
            if (rel_time < 0.0) {
                ++s;
                continue;
            }
            const size_t bin_idx = static_cast<size_t>(std::floor(rel_time / bin_sec));
            if (has_limit && bin_idx >= expected_bins) {
                reached_limit = true;
                break;
            }
            if (bin_idx >= MAX_BINS_PER_CALL) {
                reached_limit = true;
                break;
            }

            const double bin_end_time = start_sec + static_cast<double>(bin_idx + 1) * bin_sec;
            int bin_s_end = static_cast<int>(std::ceil((bin_end_time - frame_start_sec) * sample_rate));
            if (bin_s_end <= s) bin_s_end = s + 1;
            if (bin_s_end > s_end) bin_s_end = s_end;

            if (bin_idx >= bin_sum_sq.size()) {
                bin_sum_sq.resize(bin_idx + 1, 0.0);
                bin_counts.resize(bin_idx + 1, 0);
            }

            const double slice_sq = accumulate_frame_slice_energy(
                f, sample_rate, channels, s, bin_s_end, hp_state
            );
            bin_sum_sq[bin_idx] += slice_sq;
            bin_counts[bin_idx] += static_cast<uint64_t>(bin_s_end - s);
            s = bin_s_end;
        }

        if (has_limit && frame_end_sec >= end_sec) {
            reached_limit = true;
        }
    };

    int packet_count = 0;
    while (!reached_limit && !cancel_guard.is_cancelled()) {
        int read_ret = av_read_frame(fmt_ctx, pkt);
        if (read_ret < 0) {
            if (read_ret == AVERROR_EOF) {
                reached_eof = true;
            }
            break;
        }

        if (pkt->stream_index != selected_stream) {
            av_packet_unref(pkt);
            if ((++packet_count % CANCEL_CHECK_INTERVAL) == 0 && cancel_guard.is_cancelled()) {
                break;
            }
            continue;
        }

        if (avcodec_send_packet(codec_ctx, pkt) >= 0) {
            while (!reached_limit) {
                int recv_ret = avcodec_receive_frame(codec_ctx, frame);
                if (recv_ret == AVERROR(EAGAIN) || recv_ret == AVERROR_EOF) {
                    break;
                }
                if (recv_ret < 0) {
                    break;
                }
                process_frame(frame);
                av_frame_unref(frame);
            }
        }
        av_packet_unref(pkt);

        if ((++packet_count % CANCEL_CHECK_INTERVAL) == 0 && cancel_guard.is_cancelled()) {
            break;
        }
    }

    if (reached_eof && !reached_limit && !cancel_guard.is_cancelled()) {
        if (avcodec_send_packet(codec_ctx, nullptr) >= 0) {
            while (!reached_limit) {
                int recv_ret = avcodec_receive_frame(codec_ctx, frame);
                if (recv_ret < 0) break;
                process_frame(frame);
                av_frame_unref(frame);
            }
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&codec_ctx);
    avformat_close_input(&fmt_ctx);

    if (cancel_guard.is_cancelled()) {
        return make_cancelled_result(env);
    }

    if (reached_limit && !reached_eof && expected_bins > 0 && bin_sum_sq.size() < expected_bins) {
        bin_sum_sq.resize(expected_bins, 0.0);
        bin_counts.resize(expected_bins, 0);
    }

    const size_t total_size = 1 + bin_sum_sq.size();
    std::vector<jbyte> out_buf(total_size);
    uint8_t flags = 0;
    if (reached_eof && !reached_limit) {
        flags |= FLAG_EOF;
    }
    out_buf[0] = static_cast<jbyte>(flags);
    for (size_t i = 0; i < bin_sum_sq.size(); ++i) {
        const double rms = (bin_counts[i] > 0)
            ? std::sqrt(bin_sum_sq[i] / static_cast<double>(bin_counts[i]))
            : 0.0;
        out_buf[1 + i] = static_cast<jbyte>(linear_rms_to_db_i8(rms));
    }

    jbyteArray result = env->NewByteArray(static_cast<jsize>(total_size));
    if (!result) return nullptr;
    env->SetByteArrayRegion(result, 0, static_cast<jsize>(total_size), out_buf.data());
    return result;
}

jni_func(jbyteArray, scanSubtitleCues, jstring jpath, jint subtitle_stream_index, jlong scan_id) {
    (void)obj;
    if (!jpath) return nullptr;

    const char *cpath = env->GetStringUTFChars(jpath, nullptr);
    if (!cpath) return nullptr;
    std::string input_path(cpath);
    env->ReleaseStringUTFChars(jpath, cpath);

    if (input_path.empty()) return nullptr;

    ScanCancelGuard cancel_guard(static_cast<int64_t>(scan_id));
    if (cancel_guard.is_cancelled()) {
        return make_cancelled_sub_result(env);
    }

    AVFormatContext *fmt_ctx = avformat_alloc_context();
    if (!fmt_ctx) return nullptr;

    fmt_ctx->interrupt_callback.callback = av_interrupt_callback;
    fmt_ctx->interrupt_callback.opaque = cancel_guard.cancelled.get();

    AVDictionary *open_opts = nullptr;
    const char *open_url = input_path.c_str();

    if (input_path.rfind("fd://", 0) == 0) {
        const char *num_str = input_path.c_str() + 5;
        char *end_ptr = nullptr;
        long fd_num = std::strtol(num_str, &end_ptr, 10);
        if (!end_ptr || *end_ptr != '\0' || fd_num < 0) {
            ALOGW("silence_scanner: invalid subtitle fd URI: %s", input_path.c_str());
            avformat_free_context(fmt_ctx);
            return nullptr;
        }
        (void)lseek(static_cast<int>(fd_num), 0, SEEK_SET);
        open_url = "fd:";
        av_dict_set_int(&open_opts, "fd", fd_num, 0);
    }

    int ret = avformat_open_input(&fmt_ctx, open_url, nullptr, &open_opts);
    av_dict_free(&open_opts);
    if (ret < 0) {
        if (cancel_guard.is_cancelled()) {
            return make_cancelled_sub_result(env);
        }
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, errbuf, sizeof(errbuf));
        ALOGW("silence_scanner: subtitle avformat_open_input failed (%s): %s", open_url, errbuf);
        return nullptr;
    }

    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
        avformat_close_input(&fmt_ctx);
        if (cancel_guard.is_cancelled()) {
            return make_cancelled_sub_result(env);
        }
        ALOGW("silence_scanner: subtitle avformat_find_stream_info failed");
        return nullptr;
    }

    int selected_stream = -1;
    if (subtitle_stream_index >= 0 &&
        static_cast<unsigned int>(subtitle_stream_index) < fmt_ctx->nb_streams &&
        fmt_ctx->streams[subtitle_stream_index]->codecpar &&
        fmt_ctx->streams[subtitle_stream_index]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        selected_stream = subtitle_stream_index;
    } else {
        selected_stream = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_SUBTITLE, -1, -1, nullptr, 0);
    }

    if (selected_stream < 0) {
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: no subtitle stream found");
        return nullptr;
    }

    AVStream *stream = fmt_ctx->streams[selected_stream];
    const AVCodecID codec_id = stream->codecpar->codec_id;
    if (is_bitmap_subtitle_codec(codec_id)) {
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    for (unsigned int i = 0; i < fmt_ctx->nb_streams; ++i) {
        if (static_cast<int>(i) != selected_stream) {
            fmt_ctx->streams[i]->discard = AVDISCARD_ALL;
        }
    }

    const AVCodec *decoder = avcodec_find_decoder(codec_id);
    if (!decoder) {
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: subtitle decoder not found for codec_id=%d", codec_id);
        return nullptr;
    }

    AVCodecContext *codec_ctx = avcodec_alloc_context3(decoder);
    if (!codec_ctx) {
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    if (avcodec_parameters_to_context(codec_ctx, stream->codecpar) < 0) {
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    if (avcodec_open2(codec_ctx, decoder, nullptr) < 0) {
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        ALOGW("silence_scanner: subtitle avcodec_open2 failed");
        return nullptr;
    }

    AVPacket *pkt = av_packet_alloc();
    if (!pkt) {
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        return nullptr;
    }

    const double tb = av_q2d(stream->time_base);
    const double container_start_sec = (fmt_ctx->start_time != AV_NOPTS_VALUE)
        ? (static_cast<double>(fmt_ctx->start_time) / static_cast<double>(AV_TIME_BASE))
        : 0.0;
    const bool native_ass = is_native_ass_codec(codec_id);

    // Wire format: [flags:1][isNativeAss:1] followed by repeated records:
    //   [startMs:8 BE][endMs:8 BE][rectType:1][textLen:4 BE][utf8Bytes:textLen]
    std::vector<uint8_t> out_buf;
    out_buf.reserve(4096);
    out_buf.push_back(0);  // flags placeholder
    out_buf.push_back(native_ass ? 1 : 0);

    bool reached_eof = false;
    size_t cue_count = 0;
    int packet_count = 0;

    while (cue_count < MAX_SUB_CUES_PER_CALL && !cancel_guard.is_cancelled()) {
        int read_ret = av_read_frame(fmt_ctx, pkt);
        if (read_ret < 0) {
            if (read_ret == AVERROR_EOF) {
                reached_eof = true;
            }
            break;
        }

        if (pkt->stream_index != selected_stream) {
            av_packet_unref(pkt);
            if ((++packet_count % CANCEL_CHECK_INTERVAL) == 0 && cancel_guard.is_cancelled()) {
                break;
            }
            continue;
        }

        double pkt_start_sec = 0.0;
        if (tb > 0.0) {
            if (pkt->pts != AV_NOPTS_VALUE) {
                pkt_start_sec = static_cast<double>(pkt->pts) * tb;
            } else if (pkt->dts != AV_NOPTS_VALUE) {
                pkt_start_sec = static_cast<double>(pkt->dts) * tb;
            }
        }
        const double pkt_dur_sec = (pkt->duration > 0 && tb > 0.0)
            ? static_cast<double>(pkt->duration) * tb
            : 0.0;

        AVSubtitle sub;
        std::memset(&sub, 0, sizeof(sub));
        int got_sub = 0;
        int dec_ret = avcodec_decode_subtitle2(codec_ctx, &sub, &got_sub, pkt);
        av_packet_unref(pkt);

        if (dec_ret >= 0 && got_sub) {
            double sub_pts_sec = (sub.pts != AV_NOPTS_VALUE)
                ? (static_cast<double>(sub.pts) / static_cast<double>(AV_TIME_BASE))
                : pkt_start_sec;
            sub_pts_sec -= container_start_sec;
            double start_sec = sub_pts_sec + (static_cast<double>(sub.start_display_time) / 1000.0);
            double end_sec = 0.0;
            if (sub.end_display_time != UINT32_MAX && sub.end_display_time > sub.start_display_time) {
                end_sec = sub_pts_sec + (static_cast<double>(sub.end_display_time) / 1000.0);
            } else if (pkt_dur_sec > 0.0) {
                end_sec = start_sec + pkt_dur_sec;
            }

            if (end_sec > start_sec && std::isfinite(start_sec) && std::isfinite(end_sec)) {
                const int64_t start_ms = std::max<int64_t>(0, static_cast<int64_t>(std::llround(start_sec * 1000.0)));
                const int64_t end_ms = std::max<int64_t>(start_ms + 1, static_cast<int64_t>(std::llround(end_sec * 1000.0)));

                for (unsigned int r = 0; r < sub.num_rects && cue_count < MAX_SUB_CUES_PER_CALL; ++r) {
                    const AVSubtitleRect *rect = sub.rects[r];
                    if (!rect) continue;
                    const char *text = nullptr;
                    uint8_t rect_type = SUB_RECT_TEXT;
                    if (rect->type == SUBTITLE_ASS && rect->ass && rect->ass[0] != '\0') {
                        text = rect->ass;
                        rect_type = SUB_RECT_ASS;
                    } else if (rect->type == SUBTITLE_TEXT && rect->text && rect->text[0] != '\0') {
                        text = rect->text;
                        rect_type = SUB_RECT_TEXT;
                    }
                    if (!text) continue;

                    size_t text_len = std::strlen(text);
                    if (text_len == 0) continue;
                    if (text_len > MAX_SUB_TEXT_BYTES) {
                        text_len = MAX_SUB_TEXT_BYTES;
                    }

                    append_be64(out_buf, start_ms);
                    append_be64(out_buf, end_ms);
                    out_buf.push_back(rect_type);
                    append_be32(out_buf, static_cast<uint32_t>(text_len));
                    out_buf.insert(
                        out_buf.end(),
                        reinterpret_cast<const uint8_t *>(text),
                        reinterpret_cast<const uint8_t *>(text) + text_len
                    );
                    ++cue_count;
                }
            }
            avsubtitle_free(&sub);
        }

        if ((++packet_count % CANCEL_CHECK_INTERVAL) == 0 && cancel_guard.is_cancelled()) {
            break;
        }
    }

    av_packet_free(&pkt);
    avcodec_free_context(&codec_ctx);
    avformat_close_input(&fmt_ctx);

    if (cancel_guard.is_cancelled()) {
        return make_cancelled_sub_result(env);
    }

    if (reached_eof) {
        out_buf[0] |= FLAG_EOF;
    }

    jbyteArray result = env->NewByteArray(static_cast<jsize>(out_buf.size()));
    if (!result) return nullptr;
    env->SetByteArrayRegion(
        result,
        0,
        static_cast<jsize>(out_buf.size()),
        reinterpret_cast<const jbyte *>(out_buf.data())
    );
    return result;
}
