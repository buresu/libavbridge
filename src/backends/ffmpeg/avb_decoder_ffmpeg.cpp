#include "avb_decoder_ffmpeg.hpp"
#include "avb_drm_fourcc.hpp"
#include "avb_plane_layout.hpp"
#include "avb_video_plugins.hpp"

#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>

static uint32_t avb_infer_drm_frame_format(const AVDRMFrameDescriptor *drm) {
    if (!drm || drm->nb_layers <= 0) return 0;
    if (drm->nb_layers >= 2 &&
        drm->layers[0].format == avb_drm_fourcc('R', '8', ' ', ' ') &&
        drm->layers[1].format == avb_drm_fourcc('G', 'R', '8', '8')) {
        return avb_drm_fourcc('N', 'V', '1', '2');
    }
    return drm->layers[0].format;
}

static avb_color_range avb_color_range_from_ffmpeg(AVColorRange range) {
    switch (range) {
        case AVCOL_RANGE_MPEG: return AVB_COLOR_RANGE_LIMITED;
        case AVCOL_RANGE_JPEG: return AVB_COLOR_RANGE_FULL;
        default:               return AVB_COLOR_RANGE_UNKNOWN;
    }
}

static avb_color_matrix avb_color_matrix_from_ffmpeg(AVColorSpace space) {
    switch (space) {
        case AVCOL_SPC_BT709:
            return AVB_COLOR_MATRIX_BT709;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_FCC:
        case AVCOL_SPC_SMPTE240M:
            return AVB_COLOR_MATRIX_BT601;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            return AVB_COLOR_MATRIX_BT2020_NCL;
        default:
            return AVB_COLOR_MATRIX_UNKNOWN;
    }
}

static avb_color_primaries avb_color_primaries_from_ffmpeg(AVColorPrimaries primaries) {
    switch (primaries) {
        case AVCOL_PRI_BT709:     return AVB_COLOR_PRIMARIES_BT709;
        case AVCOL_PRI_BT470BG:
        case AVCOL_PRI_SMPTE170M:
        case AVCOL_PRI_SMPTE240M: return AVB_COLOR_PRIMARIES_BT601;
        case AVCOL_PRI_BT2020:    return AVB_COLOR_PRIMARIES_BT2020;
        default:                  return AVB_COLOR_PRIMARIES_UNKNOWN;
    }
}

static avb_color_transfer avb_color_transfer_from_ffmpeg(AVColorTransferCharacteristic trc) {
    switch (trc) {
        case AVCOL_TRC_SMPTE2084:    return AVB_COLOR_TRANSFER_PQ;
        case AVCOL_TRC_ARIB_STD_B67: return AVB_COLOR_TRANSFER_HLG;
        case AVCOL_TRC_BT709:
        case AVCOL_TRC_GAMMA22:
        case AVCOL_TRC_GAMMA28:
        case AVCOL_TRC_SMPTE170M:
        case AVCOL_TRC_SMPTE240M:
        case AVCOL_TRC_IEC61966_2_1:
        case AVCOL_TRC_BT2020_10:
        case AVCOL_TRC_BT2020_12:    return AVB_COLOR_TRANSFER_SDR;
        default:                     return AVB_COLOR_TRANSFER_UNKNOWN;
    }
}

static void avb_fill_ffmpeg_color(const AVFrame *frame, avb_video_frame &out) {
    out.color_range = avb_color_range_from_ffmpeg(frame->color_range);
    out.color_matrix = avb_color_matrix_from_ffmpeg(frame->colorspace);
    out.color_primaries = avb_color_primaries_from_ffmpeg(frame->color_primaries);
    out.color_transfer = avb_color_transfer_from_ffmpeg(frame->color_trc);
}

AvbDecoderFFmpeg::AvbDecoderFFmpeg() {
    char err_buf[512];
    m_libs_loaded = avb_ffmpeg_load(m_ff, err_buf, sizeof(err_buf));
    if (!m_libs_loaded) {
        m_last_error = err_buf;
    }
}

AvbDecoderFFmpeg::~AvbDecoderFFmpeg() {
    close_internal();
}

const char *AvbDecoderFFmpeg::get_backend_name() const { return "ffmpeg"; }
const char *AvbDecoderFFmpeg::get_last_error() const {
    return m_last_error.empty() ? nullptr : m_last_error.c_str();
}

void AvbDecoderFFmpeg::set_error(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    m_last_error = buf;
}

void AvbDecoderFFmpeg::set_ff_error(const char *prefix, int errnum) {
    char errbuf[256];
    m_ff.av_strerror(errnum, errbuf, sizeof(errbuf));
    set_error("%s: %s", prefix, errbuf);
}

// How far the reader runs ahead of the decoder. Enough for a few frames of a
// 4K intra-only stream (Hap Q is ~8 MB a frame) -- one is what overlaps the
// read with the decode, the rest absorb a slow read -- while the count keeps a
// stream of tiny packets from queueing seconds of input.
static constexpr size_t kReadAheadBytes = 32u * 1024u * 1024u;
static constexpr size_t kReadAheadPackets = 128;

void AvbDecoderFFmpeg::clear_packet_queues() {
    for (AVPacket *p : m_audio_pkts) m_ff.av_packet_free(&p);
    for (AVPacket *p : m_video_pkts) m_ff.av_packet_free(&p);
    m_audio_pkts.clear();
    m_video_pkts.clear();
    m_queued_bytes = 0;
    m_queued_count = 0;
}

AVPacket *AvbDecoderFFmpeg::route_packet(int want_idx) {
    const int sidx = m_packet->stream_index;
    std::deque<AVPacket *> *queue = nullptr;
    if (sidx == m_audio_stream_idx && m_audio_codec_ctx)
        queue = &m_audio_pkts;
    else if (sidx == m_video_stream_idx &&
             (m_video_codec_ctx || m_custom_video_decoder))
        queue = &m_video_pkts;
    if (!queue) {
        // Not a stream anyone decodes.
        m_ff.av_packet_unref(m_packet);
        return nullptr;
    }

    AVPacket *p = m_ff.av_packet_alloc();
    m_ff.av_packet_move_ref(p, m_packet);
    if (sidx == want_idx) return p;
    queue->push_back(p);
    m_queued_bytes += (size_t)p->size;
    ++m_queued_count;
    return nullptr;
}

int AvbDecoderFFmpeg::read_packet() {
    int result = m_ff.av_read_frame(m_fmt_ctx, m_packet);
    // Some demuxers return EOF after an AVIO failure. Preserve the underlying
    // I/O error rather than turning a failed callback into a clean stream end.
    if (result == AVERROR_EOF && m_fmt_ctx->pb &&
        m_fmt_ctx->pb->error < 0 && m_fmt_ctx->pb->error != AVERROR_EOF)
        result = m_fmt_ctx->pb->error;
    return result;
}

AVPacket *AvbDecoderFFmpeg::demux_next(int stream_idx, avb_result &result) {
    result = AVB_OK;
    auto terminal = [&]() -> AVPacket * {
        result = m_demux_result == AVERROR_EOF ? AVB_ERROR_EOF : AVB_ERROR_DECODE_FAILED;
        if (result != AVB_ERROR_EOF) set_ff_error("av_read_frame", m_demux_result);
        return nullptr;
    };
    std::deque<AVPacket *> &want_q =
        (stream_idx == m_audio_stream_idx) ? m_audio_pkts : m_video_pkts;

    auto pop = [&]() {
        AVPacket *p = want_q.front();
        want_q.pop_front();
        m_queued_bytes -= (size_t)p->size;
        --m_queued_count;
        return p;
    };

    if (m_read_ahead) {
        std::unique_lock<std::mutex> lock(m_pkt_mutex);
        if (want_q.empty() && !m_reader_eof) {
            ++m_reader_waiters;
            m_room_cv.notify_one();
            m_pkt_cv.wait(lock, [&] { return !want_q.empty() || m_reader_eof; });
            --m_reader_waiters;
        }
        if (want_q.empty()) return terminal();
        AVPacket *p = pop();
        m_room_cv.notify_one();
        return p;
    }

    if (!want_q.empty()) return pop();
    if (m_demux_result < 0) return terminal();

    while (true) {
        int ret = read_packet();
        if (ret < 0) {
            m_demux_result = ret;
            return terminal();
        }
        // Packets for the other enabled stream are queued, not discarded.
        if (AVPacket *p = route_packet(stream_idx)) return p;
    }
}

void AvbDecoderFFmpeg::start_reader() {
    if (!m_read_ahead || m_reader.joinable()) return;
    m_reader_stop = false;
    m_reader_eof = false;
    m_demux_result = 0;
    m_reader = std::thread([this] { reader_loop(); });
}

void AvbDecoderFFmpeg::stop_reader() {
    if (!m_reader.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(m_pkt_mutex);
        m_reader_stop = true;
    }
    m_room_cv.notify_all();
    m_reader.join();
}

void AvbDecoderFFmpeg::reader_loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(m_pkt_mutex);
            m_room_cv.wait(lock, [&] {
                return m_reader_stop || m_reader_waiters > 0 ||
                       (m_queued_bytes < kReadAheadBytes &&
                        m_queued_count < kReadAheadPackets);
            });
            if (m_reader_stop) return;
        }

        // The read itself runs unlocked: it is the slow part, and the decoder
        // keeps taking queued packets meanwhile.
        const int ret = read_packet();

        std::lock_guard<std::mutex> lock(m_pkt_mutex);
        if (ret < 0) {
            // Publish only the code here; the caller formats the diagnostic
            // after consuming its queued packets, avoiding a string data race.
            m_demux_result = ret;
            m_reader_eof = true;
            m_pkt_cv.notify_all();
            return;
        }
        route_packet(-1);
        m_pkt_cv.notify_all();
    }
}

void AvbDecoderFFmpeg::close_internal() {
    // First: the reader uses m_fmt_ctx and m_packet, which go below.
    stop_reader();
    m_read_ahead = false;
    if (m_sws) {
        m_ff.sws_freeContext(m_sws);
        m_sws = nullptr;
    }
    if (m_swr) {
        m_ff.swr_free(&m_swr);
        m_swr = nullptr;
    }
    if (m_audio_frame) {
        m_ff.av_frame_free(&m_audio_frame);
        m_audio_frame = nullptr;
    }
    if (m_video_frame) {
        m_ff.av_frame_free(&m_video_frame);
        m_video_frame = nullptr;
    }
    if (m_hw_transfer_frame) {
        m_ff.av_frame_free(&m_hw_transfer_frame);
        m_hw_transfer_frame = nullptr;
    }
    if (m_native_video_frame) {
        m_ff.av_frame_free(&m_native_video_frame);
        m_native_video_frame = nullptr;
    }
    if (m_drm_video_frame) {
        m_ff.av_frame_free(&m_drm_video_frame);
        m_drm_video_frame = nullptr;
    }
    clear_packet_queues();
    if (m_packet) {
        m_ff.av_packet_free(&m_packet);
        m_packet = nullptr;
    }
    if (m_audio_codec_ctx) {
        m_ff.avcodec_free_context(&m_audio_codec_ctx);
        m_audio_codec_ctx = nullptr;
    }
    if (m_video_codec_ctx) {
        m_ff.avcodec_free_context(&m_video_codec_ctx);
        m_video_codec_ctx = nullptr;
    }
    if (m_hw_device_ctx) {
        m_ff.av_buffer_unref(&m_hw_device_ctx);
        m_hw_device_ctx = nullptr;
    }
    if (m_custom_video_decoder) {
        if (m_custom_video_decoder->close && m_custom_video_ctx)
            m_custom_video_decoder->close(m_custom_video_ctx);
        m_custom_video_decoder = nullptr;
        m_custom_video_ctx = nullptr;
    }
    if (m_fmt_ctx) {
        m_ff.avformat_close_input(&m_fmt_ctx);
        m_fmt_ctx = nullptr;
    }
    if (m_avio) {
        // Free the (possibly reallocated) internal buffer, then the context.
        if (m_avio->buffer) m_ff.av_free(m_avio->buffer);
        m_ff.avio_context_free(&m_avio);
        m_avio = nullptr;
    }
    m_io_cb   = avb_io_callbacks{};
    m_io_user = nullptr;
    m_audio.clear();
    m_video_out_buf.clear();
    m_sws_src_w   = 0;
    m_sws_src_h   = 0;
    m_sws_src_fmt = AV_PIX_FMT_NONE;
    m_sws_src_space = AVCOL_SPC_UNSPECIFIED;
    m_sws_src_range = AVCOL_RANGE_UNSPECIFIED;
    m_hw_pix_fmt = AV_PIX_FMT_NONE;
    m_video_memory = AVB_VIDEO_MEMORY_CPU;
    m_video_external_type = AVB_VIDEO_EXTERNAL_NONE;
    m_hw_device = AVB_HW_DEVICE_AUTO;
    m_eof = false;
    m_audio_failed = false;
    m_demux_result = 0;
    m_seek_target = -1.0;
    m_audio_seek_target = -1.0;
    m_audio_stream_idx = -1;
    m_video_stream_idx = -1;
    m_custom_video_codec_name.clear();
}

int AvbDecoderFFmpeg::ffio_read(void *opaque, uint8_t *buf, int size) {
    auto *self = static_cast<AvbDecoderFFmpeg *>(opaque);
    int n = self->m_io_cb.read(self->m_io_user, buf, size);
    if (n > 0)  return n;
    if (n == 0) return AVERROR_EOF;
    return AVERROR(EIO);
}

int64_t AvbDecoderFFmpeg::ffio_seek(void *opaque, int64_t offset, int whence) {
    auto *self = static_cast<AvbDecoderFFmpeg *>(opaque);
    if (whence == AVSEEK_SIZE)
        return self->m_io_cb.size ? self->m_io_cb.size(self->m_io_user) : -1;
    whence &= ~AVSEEK_FORCE;
    if (!self->m_io_cb.seek) return -1;
    return self->m_io_cb.seek(self->m_io_user, offset, whence);
}

avb_result AvbDecoderFFmpeg::open_file(const char *path, const avb_decode_options &options) {
    if (!m_libs_loaded) return AVB_ERROR_BACKEND_NOT_AVAILABLE;

    close_internal();

    int ret = m_ff.avformat_open_input(&m_fmt_ctx, path, nullptr, nullptr);
    if (ret < 0) {
        set_ff_error("avformat_open_input failed", ret);
        return AVB_ERROR_OPEN_FAILED;
    }
    avb_result res = setup_after_open(options);
    if (res == AVB_OK) {
        m_read_ahead = true;
        start_reader();
    }
    return res;
}

avb_result AvbDecoderFFmpeg::open_io(const avb_io_callbacks &cb, void *user,
                                     const avb_decode_options &options) {
    if (!m_libs_loaded) return AVB_ERROR_BACKEND_NOT_AVAILABLE;
    if (!cb.read) return AVB_ERROR_INVALID_ARGUMENT;

    close_internal();
    m_io_cb   = cb;
    m_io_user = user;

    const int buf_size = 64 * 1024;
    unsigned char *buffer = (unsigned char *)m_ff.av_malloc(buf_size);
    if (!buffer) { set_error("av_malloc failed for AVIO buffer."); return AVB_ERROR_OPEN_FAILED; }

    m_avio = m_ff.avio_alloc_context(buffer, buf_size, 0, this,
                                     &ffio_read, nullptr,
                                     cb.seek ? &ffio_seek : nullptr);
    if (!m_avio) {
        m_ff.av_free(buffer);
        set_error("avio_alloc_context failed.");
        return AVB_ERROR_OPEN_FAILED;
    }

    m_fmt_ctx = m_ff.avformat_alloc_context();
    if (!m_fmt_ctx) { set_error("avformat_alloc_context failed."); return AVB_ERROR_OPEN_FAILED; }
    m_fmt_ctx->pb = m_avio;

    int ret = m_ff.avformat_open_input(&m_fmt_ctx, nullptr, nullptr, nullptr);
    if (ret < 0) {
        set_ff_error("avformat_open_input (custom I/O) failed", ret);
        return AVB_ERROR_OPEN_FAILED;
    }
    return setup_after_open(options);
}

static double avb_ff_seconds(int64_t value, AVRational time_base) {
    if (value == AV_NOPTS_VALUE || time_base.den == 0) return -1.0;
    return (double)value * time_base.num / time_base.den;
}

static std::string avb_ff_codec_tag_name(uint32_t tag) {
    if (tag == 0) return "";
    char s[5];
    s[0] = (char)(tag & 0xff);
    s[1] = (char)((tag >> 8) & 0xff);
    s[2] = (char)((tag >> 16) & 0xff);
    s[3] = (char)((tag >> 24) & 0xff);
    s[4] = '\0';
    for (int i = 0; i < 4; ++i) {
        if ((unsigned char)s[i] < 32 || (unsigned char)s[i] > 126) return "";
    }
    return s;
}

static std::string avb_ff_codec_name(AVCodecID id, const AVCodec *codec, uint32_t tag) {
    switch (id) {
        case AV_CODEC_ID_H264: return "h264";
        case AV_CODEC_ID_HEVC: return "hevc";
        case AV_CODEC_ID_VP8:  return "vp8";
        case AV_CODEC_ID_VP9:  return "vp9";
        case AV_CODEC_ID_AV1:  return "av1";
        case AV_CODEC_ID_HAP:  return "hap";
        case AV_CODEC_ID_AAC:  return "aac";
        case AV_CODEC_ID_OPUS: return "opus";
        default: break;
    }
    if (codec && codec->name) return codec->name;
    return avb_ff_codec_tag_name(tag);
}

static AVHWDeviceType avb_ff_hw_type(avb_hardware_device device) {
    switch (device) {
        case AVB_HW_DEVICE_VAAPI:        return AV_HWDEVICE_TYPE_VAAPI;
        case AVB_HW_DEVICE_CUDA:         return AV_HWDEVICE_TYPE_CUDA;
        case AVB_HW_DEVICE_QSV:          return AV_HWDEVICE_TYPE_QSV;
        case AVB_HW_DEVICE_D3D11VA:      return AV_HWDEVICE_TYPE_D3D11VA;
        case AVB_HW_DEVICE_VIDEOTOOLBOX: return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
        default:                         return AV_HWDEVICE_TYPE_NONE;
    }
}

static avb_hardware_device avb_ff_hw_device(AVHWDeviceType type) {
    switch (type) {
        case AV_HWDEVICE_TYPE_VAAPI:        return AVB_HW_DEVICE_VAAPI;
        case AV_HWDEVICE_TYPE_CUDA:         return AVB_HW_DEVICE_CUDA;
        case AV_HWDEVICE_TYPE_QSV:          return AVB_HW_DEVICE_QSV;
        case AV_HWDEVICE_TYPE_D3D11VA:      return AVB_HW_DEVICE_D3D11VA;
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX: return AVB_HW_DEVICE_VIDEOTOOLBOX;
        default:                            return AVB_HW_DEVICE_AUTO;
    }
}

static const AVHWDeviceType *avb_ff_auto_hw_types() {
    static const AVHWDeviceType types[] = {
#if defined(__linux__)
        AV_HWDEVICE_TYPE_VAAPI,
        AV_HWDEVICE_TYPE_CUDA,
        AV_HWDEVICE_TYPE_QSV,
#elif defined(_WIN32)
        AV_HWDEVICE_TYPE_D3D11VA,
        AV_HWDEVICE_TYPE_CUDA,
        AV_HWDEVICE_TYPE_QSV,
#elif defined(__APPLE__)
        AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
#endif
        AV_HWDEVICE_TYPE_NONE
    };
    return types;
}

AVPixelFormat AvbDecoderFFmpeg::get_hw_format(AVCodecContext *ctx,
                                              const AVPixelFormat *pix_fmts) {
    auto *self = static_cast<AvbDecoderFFmpeg *>(ctx->opaque);
    if (!self) return pix_fmts[0];
    for (const AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == self->m_hw_pix_fmt) return *p;
    }
    return pix_fmts[0];
}

avb_result AvbDecoderFFmpeg::setup_hardware_decoder(
    const AVCodec *codec,
    const avb_decode_options &options
) {
    if (options.hardware_policy == AVB_HARDWARE_DISABLED &&
        options.video_memory == AVB_VIDEO_MEMORY_CPU) {
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    AVHWDeviceType requested = avb_ff_hw_type(options.hardware_device);
    const AVHWDeviceType *auto_types = avb_ff_auto_hw_types();

    for (int i = 0;; ++i) {
        const AVCodecHWConfig *cfg = m_ff.avcodec_get_hw_config(codec, i);
        if (!cfg) break;
        if (!(cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) continue;

        bool type_ok = false;
        if (requested != AV_HWDEVICE_TYPE_NONE) {
            type_ok = cfg->device_type == requested;
        } else {
            for (const AVHWDeviceType *t = auto_types; *t != AV_HWDEVICE_TYPE_NONE; ++t) {
                if (cfg->device_type == *t) { type_ok = true; break; }
            }
        }
        if (!type_ok) continue;

        AVBufferRef *device = nullptr;
        int ret = m_ff.av_hwdevice_ctx_create(&device, cfg->device_type, nullptr, nullptr, 0);
        if (ret < 0) continue;

        m_hw_pix_fmt = cfg->pix_fmt;
        m_hw_device = avb_ff_hw_device(cfg->device_type);
        m_hw_device_ctx = device;
        m_video_codec_ctx->hw_device_ctx = m_ff.av_buffer_ref(m_hw_device_ctx);
        m_video_codec_ctx->get_format = &AvbDecoderFFmpeg::get_hw_format;
        m_video_codec_ctx->opaque = this;
        return AVB_OK;
    }

    return AVB_ERROR_STREAM_NOT_FOUND;
}

avb_result AvbDecoderFFmpeg::open_custom_video_decoder(
    AVStream *st,
    const avb_decode_options &options
) {
    avb_video_stream_info stream{};
    stream.stream_index = m_video_stream_idx;
    stream.width = st->codecpar->width;
    stream.height = st->codecpar->height;
    stream.codec_tag = (uint32_t)st->codecpar->codec_tag;
    stream.extradata = st->codecpar->extradata;
    stream.extradata_size = st->codecpar->extradata_size;
    stream.time_base_num = st->time_base.num;
    stream.time_base_den = st->time_base.den;
    if (st->avg_frame_rate.den != 0)
        stream.frame_rate = (double)st->avg_frame_rate.num / st->avg_frame_rate.den;
    stream.duration_sec = avb_ff_seconds(st->duration, st->time_base);

    const AVCodec *codec = m_ff.avcodec_find_decoder(st->codecpar->codec_id);
    m_custom_video_codec_name = avb_ff_codec_name(
        st->codecpar->codec_id, codec, stream.codec_tag);
    stream.codec_name = m_custom_video_codec_name.empty()
        ? nullptr : m_custom_video_codec_name.c_str();

    const avb_video_decoder_plugin *plugin =
        avb_find_video_decoder_plugin(stream, options);
    if (!plugin) return AVB_ERROR_STREAM_NOT_FOUND;

    void *ctx = nullptr;
    avb_result res = plugin->open(&ctx, &stream, &options);
    if (res != AVB_OK) {
        set_error("Custom video decoder '%s' failed to open.",
                  plugin->name ? plugin->name : "(unnamed)");
        return res;
    }
    m_custom_video_decoder = plugin;
    m_custom_video_ctx = ctx;
    return AVB_OK;
}

avb_result AvbDecoderFFmpeg::setup_after_open(const avb_decode_options &options) {
    int ret = m_ff.avformat_find_stream_info(m_fmt_ctx, nullptr);
    if (ret < 0) {
        set_ff_error("avformat_find_stream_info failed", ret);
        return AVB_ERROR_OPEN_FAILED;
    }

    if (options.enable_audio) {
        m_audio_stream_idx = (options.audio_stream_index >= 0)
            ? options.audio_stream_index
            : m_ff.av_find_best_stream(m_fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    }

    if (options.enable_video) {
        m_video_stream_idx = (options.video_stream_index >= 0)
            ? options.video_stream_index
            : m_ff.av_find_best_stream(m_fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    }

    // Explicit indices address the container stream table, and must name a
    // stream of the requested media type before any codecpar access.
    if (m_audio_stream_idx >= 0 &&
        ((unsigned)m_audio_stream_idx >= m_fmt_ctx->nb_streams ||
         m_fmt_ctx->streams[m_audio_stream_idx]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)) {
        set_error("Audio stream index %d does not identify an audio stream.", m_audio_stream_idx);
        return AVB_ERROR_STREAM_NOT_FOUND;
    }
    if (m_video_stream_idx >= 0 &&
        ((unsigned)m_video_stream_idx >= m_fmt_ctx->nb_streams ||
         m_fmt_ctx->streams[m_video_stream_idx]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)) {
        set_error("Video stream index %d does not identify a video stream.", m_video_stream_idx);
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    if (m_audio_stream_idx < 0 && m_video_stream_idx < 0) {
        set_error("No audio or video stream found.");
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    // Open audio decoder
    if (m_audio_stream_idx >= 0) {
        AVStream *st = m_fmt_ctx->streams[m_audio_stream_idx];
        const AVCodec *codec = m_ff.avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) {
            set_error("No audio decoder found for codec id %d.", st->codecpar->codec_id);
            return AVB_ERROR_STREAM_NOT_FOUND;
        }
        m_audio_codec_name = avb_ff_codec_name(
            st->codecpar->codec_id, codec, (uint32_t)st->codecpar->codec_tag);

        m_audio_codec_ctx = m_ff.avcodec_alloc_context3(codec);
        if (!m_audio_codec_ctx) { set_error("avcodec_alloc_context3 failed."); return AVB_ERROR_OPEN_FAILED; }

        ret = m_ff.avcodec_parameters_to_context(m_audio_codec_ctx, st->codecpar);
        if (ret < 0) { set_ff_error("avcodec_parameters_to_context (audio)", ret); return AVB_ERROR_OPEN_FAILED; }

        ret = m_ff.avcodec_open2(m_audio_codec_ctx, codec, nullptr);
        if (ret < 0) { set_ff_error("avcodec_open2 (audio)", ret); return AVB_ERROR_OPEN_FAILED; }

        m_swr = m_ff.swr_alloc();
        if (!m_swr) { set_error("swr_alloc failed."); return AVB_ERROR_OPEN_FAILED; }

        // Effective output format: requested override (options), else source.
        m_out_sample_rate = options.audio_sample_rate > 0
            ? options.audio_sample_rate : m_audio_codec_ctx->sample_rate;

        AVChannelLayout out_layout;
        if (options.audio_channels > 0) {
            m_ff.av_channel_layout_default(&out_layout, options.audio_channels);
        } else {
            m_ff.av_channel_layout_copy(&out_layout, &m_audio_codec_ctx->ch_layout);
        }
        m_out_channels = out_layout.nb_channels;

        ret = m_ff.swr_alloc_set_opts2(
            &m_swr,
            &out_layout, AV_SAMPLE_FMT_FLT, m_out_sample_rate,
            &m_audio_codec_ctx->ch_layout, m_audio_codec_ctx->sample_fmt, m_audio_codec_ctx->sample_rate,
            0, nullptr);
        m_ff.av_channel_layout_uninit(&out_layout);
        if (ret < 0) { set_ff_error("swr_alloc_set_opts2", ret); return AVB_ERROR_OPEN_FAILED; }

        ret = m_ff.swr_init(m_swr);
        if (ret < 0) { set_ff_error("swr_init", ret); return AVB_ERROR_OPEN_FAILED; }
    }

    // Open video decoder
    if (m_video_stream_idx >= 0) {
        AVStream *st = m_fmt_ctx->streams[m_video_stream_idx];
        avb_result custom_res = options.enable_custom_video_decoders
            ? open_custom_video_decoder(st, options)
            : AVB_ERROR_STREAM_NOT_FOUND;
        if (custom_res == AVB_OK) {
            m_video_codec_name = m_custom_video_codec_name;
        } else {
            if (custom_res != AVB_ERROR_STREAM_NOT_FOUND) return custom_res;
            const AVCodec *codec = m_ff.avcodec_find_decoder(st->codecpar->codec_id);
            if (!codec) {
                set_error("No video decoder found for codec id %d.", st->codecpar->codec_id);
                return AVB_ERROR_STREAM_NOT_FOUND;
            }
            m_video_codec_name = avb_ff_codec_name(
                st->codecpar->codec_id, codec, (uint32_t)st->codecpar->codec_tag);

            m_video_codec_ctx = m_ff.avcodec_alloc_context3(codec);
            if (!m_video_codec_ctx) {
                set_error("avcodec_alloc_context3 (video) failed.");
                return AVB_ERROR_OPEN_FAILED;
            }

            ret = m_ff.avcodec_parameters_to_context(m_video_codec_ctx, st->codecpar);
            if (ret < 0) {
                set_ff_error("avcodec_parameters_to_context (video)", ret);
                return AVB_ERROR_OPEN_FAILED;
            }

            m_video_memory = options.video_memory;
            m_video_external_type = options.video_external_type;
            avb_result hw_res = setup_hardware_decoder(codec, options);
            if (hw_res != AVB_OK &&
                (options.hardware_policy == AVB_HARDWARE_REQUIRE ||
                 options.video_memory == AVB_VIDEO_MEMORY_EXTERNAL)) {
                set_error("Required FFmpeg hardware decoder is not available for this stream.");
                return AVB_ERROR_OPEN_FAILED;
            }

            ret = m_ff.avcodec_open2(m_video_codec_ctx, codec, nullptr);
            if (ret < 0) {
                set_ff_error("avcodec_open2 (video)", ret);
                return AVB_ERROR_OPEN_FAILED;
            }

            // Resolve the requested output pixel format (UNKNOWN -> BGRA8 default).
            switch (options.video_format) {
                case AVB_PIXEL_FORMAT_RGBA8:
                    m_video_format = AVB_PIXEL_FORMAT_RGBA8; m_dst_av_fmt = AV_PIX_FMT_RGBA; break;
                case AVB_PIXEL_FORMAT_NV12:
                    m_video_format = AVB_PIXEL_FORMAT_NV12;  m_dst_av_fmt = AV_PIX_FMT_NV12; break;
                case AVB_PIXEL_FORMAT_I420:
                    m_video_format = AVB_PIXEL_FORMAT_I420;  m_dst_av_fmt = AV_PIX_FMT_YUV420P; break;
                case AVB_PIXEL_FORMAT_BGRA8:
                case AVB_PIXEL_FORMAT_UNKNOWN:
                    m_video_format = AVB_PIXEL_FORMAT_BGRA8; m_dst_av_fmt = AV_PIX_FMT_BGRA; break;
                default:
                    set_error("Requested video pixel format is not supported by FFmpeg conversion.");
                    return AVB_ERROR_INVALID_ARGUMENT;
            }
            m_accept_high_bit_depth = options.accept_high_bit_depth_video != 0 &&
                                      m_video_format == AVB_PIXEL_FORMAT_NV12;
        }
    }

    m_packet      = m_ff.av_packet_alloc();
    m_audio_frame = m_ff.av_frame_alloc();
    m_video_frame = m_ff.av_frame_alloc();
    m_hw_transfer_frame = m_ff.av_frame_alloc();
    m_native_video_frame = m_ff.av_frame_alloc();
    m_drm_video_frame = m_ff.av_frame_alloc();
    if (!m_packet || !m_audio_frame || !m_video_frame ||
        !m_hw_transfer_frame || !m_native_video_frame || !m_drm_video_frame) {
        set_error("Memory allocation failed.");
        return AVB_ERROR_OPEN_FAILED;
    }

    // Build cached media info
    m_media_info = {};
    m_media_info.backend_name = "ffmpeg";
    if (m_fmt_ctx->duration != AV_NOPTS_VALUE)
        m_media_info.duration_sec = (double)m_fmt_ctx->duration / AV_TIME_BASE;

    if (m_audio_stream_idx >= 0) {
        AVStream *st = m_fmt_ctx->streams[m_audio_stream_idx];
        unsigned audio_streams = 0;
        for (unsigned i = 0; i < m_fmt_ctx->nb_streams; ++i)
            if (m_fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
                ++audio_streams;
        m_media_info.audio.available    = 1;
        m_media_info.audio.stream_index = m_audio_stream_idx;
        m_media_info.audio.track_count  = (int)audio_streams;
        m_media_info.audio.sample_rate  = m_out_sample_rate;
        m_media_info.audio.channels     = m_out_channels;
        m_media_info.audio.codec_name   = m_audio_codec_name.c_str();
        m_media_info.audio.duration_sec =
            (st->duration != AV_NOPTS_VALUE && st->time_base.den != 0)
            ? (double)st->duration * st->time_base.num / st->time_base.den
            : m_media_info.duration_sec;
    }

    if (m_video_stream_idx >= 0) {
        AVStream *st = m_fmt_ctx->streams[m_video_stream_idx];
        m_media_info.video.available    = 1;
        m_media_info.video.stream_index = m_video_stream_idx;
        // Use codecpar for dimensions — avcodec_ctx may not be populated until first decoded frame
        m_media_info.video.width        = st->codecpar->width;
        m_media_info.video.height       = st->codecpar->height;
        m_media_info.video.codec_name   = m_video_codec_name.c_str();
        if (st->avg_frame_rate.den != 0)
            m_media_info.video.frame_rate =
                (double)st->avg_frame_rate.num / st->avg_frame_rate.den;
        m_media_info.video.duration_sec =
            (st->duration != AV_NOPTS_VALUE && st->time_base.den != 0)
            ? (double)st->duration * st->time_base.num / st->time_base.den
            : m_media_info.duration_sec;
    }

    return AVB_OK;
}

avb_result AvbDecoderFFmpeg::get_media_info(avb_media_info &out_info) {
    if (!m_fmt_ctx) return AVB_ERROR_INVALID_ARGUMENT;
    out_info = m_media_info;
    return AVB_OK;
}

avb_result AvbDecoderFFmpeg::seek(double seconds) {
    if (!m_fmt_ctx) return AVB_ERROR_INVALID_ARGUMENT;

    // The reader is mid-file; it has to stand still while the position moves,
    // and whatever it queued belongs to the old position.
    stop_reader();
    int64_t ts = (int64_t)(seconds * AV_TIME_BASE);
    int ret = m_ff.av_seek_frame(m_fmt_ctx, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (ret < 0) {
        set_ff_error("av_seek_frame failed", ret);
        start_reader();
        return AVB_ERROR_SEEK_FAILED;
    }

    if (m_audio_codec_ctx) m_ff.avcodec_flush_buffers(m_audio_codec_ctx);
    if (m_video_codec_ctx) m_ff.avcodec_flush_buffers(m_video_codec_ctx);
    if (m_custom_video_decoder && m_custom_video_decoder->flush)
        m_custom_video_decoder->flush(m_custom_video_ctx);

    clear_packet_queues();
    m_audio.clear();
    m_eof = false;
    m_audio_failed = false;
    m_demux_result = 0;
    m_seek_target = seconds;
    m_audio_seek_target = seconds;
    if (m_fmt_ctx->pb) m_fmt_ctx->pb->error = 0;
    // Codec flushing does not discard the resampler's filter history or its
    // delayed samples, which belong to the old playback position.
    if (m_swr) ret = m_ff.swr_init(m_swr);
    start_reader();
    if (ret < 0) {
        set_ff_error("swr_init after seek", ret);
        return AVB_ERROR_SEEK_FAILED;
    }
    m_last_error.clear();
    return AVB_OK;
}

bool AvbDecoderFFmpeg::fill_audio_buffer() {
    if (!m_audio_codec_ctx || m_eof || m_audio_failed) return false;

    while (true) {
        int ret = m_ff.avcodec_receive_frame(m_audio_codec_ctx, m_audio_frame);
        if (ret == 0) {
            int nb_channels = m_out_channels;
            int in_samples  = m_audio_frame->nb_samples;
            int in_rate     = m_audio_codec_ctx->sample_rate;

            // Frame presentation time (seconds), or -1 if unknown.
            AVStream *ast = m_fmt_ctx->streams[m_audio_stream_idx];
            double frame_pts = -1.0;
            if (m_audio_frame->pts != AV_NOPTS_VALUE && ast->time_base.den != 0)
                frame_pts = (double)m_audio_frame->pts * ast->time_base.num / ast->time_base.den;

            // After a seek, drop whole frames that end before the target so audio
            // resumes at ~target (matching the trimmed video path).
            if (m_audio_seek_target >= 0.0 && frame_pts >= 0.0 && in_rate > 0) {
                double frame_end = frame_pts + (double)in_samples / in_rate;
                if (frame_end <= m_audio_seek_target) {
                    m_ff.av_frame_unref(m_audio_frame);
                    continue;
                }
            }
            m_audio_seek_target = -1.0;

            // Output sample count after resampling can differ from the input;
            // size for buffered delay + this frame, rounded up.
            int64_t delay = m_ff.swr_get_delay(m_swr, in_rate);
            int out_capacity =
                (int)(((int64_t)in_samples + delay) * m_out_sample_rate / in_rate) + 1;

            int buf_start = (int)m_audio.data.size();

            // When this frame becomes the head of an empty buffer, record its
            // presentation time so audio_next_pts() can report it.
            if (buf_start == 0)
                m_audio.pts = frame_pts >= 0.0
                    ? frame_pts - (double)delay / in_rate : -1.0;

            m_audio.data.resize(buf_start + out_capacity * nb_channels);
            float *dst = m_audio.data.data() + buf_start;

            uint8_t *dst_ptr = (uint8_t *)dst;
            int converted = m_ff.swr_convert(m_swr, &dst_ptr, out_capacity,
                (const uint8_t **)m_audio_frame->extended_data, in_samples);
            if (converted < 0) {
                m_audio.data.resize(buf_start);
                m_ff.av_frame_unref(m_audio_frame);
                set_error("swr_convert failed.");
                m_audio_failed = true;
                return false;
            }
            // Shrink to the actual number of converted samples.
            m_audio.data.resize(buf_start + converted * nb_channels);

            m_ff.av_frame_unref(m_audio_frame);
            if (converted > 0) return true;
            continue;
        }

        if (ret != AVERROR(EAGAIN)) {
            if (ret == AVERROR_EOF) {
                // The codec is drained, but rate conversion can still hold
                // output. Keep its PTS at the end of the last consumed block.
                int capacity = (int)m_ff.swr_get_delay(m_swr, m_out_sample_rate) + 1;
                m_audio.data.resize((size_t)capacity * m_out_channels);
                uint8_t *dst = (uint8_t *)m_audio.data.data();
                int converted = m_ff.swr_convert(m_swr, &dst, capacity, nullptr, 0);
                if (converted < 0) {
                    m_audio.data.clear();
                    set_ff_error("swr_convert (drain)", converted);
                    m_audio_failed = true;
                    return false;
                }
                m_audio.data.resize((size_t)converted * m_out_channels);
                if (converted > 0) return true;
                m_eof = true;
            } else {
                set_ff_error("avcodec_receive_frame (audio)", ret);
                m_audio_failed = true;
            }
            return false;
        }

        avb_result demux_result;
        AVPacket *pkt = demux_next(m_audio_stream_idx, demux_result);
        if (!pkt) {
            if (demux_result != AVB_ERROR_EOF) {
                m_audio_failed = true;
                return false;
            }
            // End of demuxed input: flush the decoder so the loop can drain any
            // remaining buffered frames (then receive_frame returns EOF above).
            int flush = m_ff.avcodec_send_packet(m_audio_codec_ctx, nullptr);
            if (flush < 0 && flush != AVERROR_EOF) {
                set_ff_error("avcodec_send_packet (audio drain)", flush);
                m_audio_failed = true;
                return false;
            }
            continue;
        }
        int send_ret = m_ff.avcodec_send_packet(m_audio_codec_ctx, pkt);
        m_ff.av_packet_free(&pkt);
        if (send_ret < 0 && send_ret != AVERROR(EAGAIN)) {
            set_ff_error("avcodec_send_packet (audio)", send_ret);
            m_audio_failed = true;
            return false;
        }
    }
}

int AvbDecoderFFmpeg::read_audio_f32(float *dst_interleaved, int frames) {
    if (!m_audio_codec_ctx || m_eof) return 0;
    return m_audio.read(dst_interleaved, frames, m_out_channels, m_out_sample_rate,
                        [this] { return fill_audio_buffer(); });
}

double AvbDecoderFFmpeg::audio_next_pts() {
    if (!m_audio_codec_ctx) return -1.0;
    return m_audio.next_pts([this] { return fill_audio_buffer(); });
}

avb_result AvbDecoderFFmpeg::read_custom_video_frame(avb_video_frame &out_frame) {
    if (!m_custom_video_decoder || !m_custom_video_ctx)
        return AVB_ERROR_STREAM_NOT_FOUND;

    while (true) {
        avb_result demux_result;
        AVPacket *pkt = demux_next(m_video_stream_idx, demux_result);
        if (!pkt) return demux_result;

        AVStream *vst = m_fmt_ctx->streams[m_video_stream_idx];
        double packet_pts = avb_ff_seconds(pkt->pts, vst->time_base);
        if (packet_pts < 0.0)
            packet_pts = avb_ff_seconds(pkt->dts, vst->time_base);

        // Drop pre-roll packets after seeking. HAP-like intra-frame codecs can
        // resume directly from the first packet at/after the target.
        if (m_seek_target >= 0.0 && packet_pts >= 0.0 &&
            packet_pts < m_seek_target - 1e-3) {
            m_ff.av_packet_free(&pkt);
            continue;
        }
        m_seek_target = -1.0;

        avb_encoded_packet packet{};
        packet.data = pkt->data;
        packet.size = pkt->size;
        packet.pts_sec = packet_pts;
        packet.duration_sec = avb_ff_seconds(pkt->duration, vst->time_base);
        packet.keyframe = (pkt->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
        packet.stream_index = pkt->stream_index;
        packet.pts = pkt->pts;
        packet.dts = pkt->dts;
        packet.duration = pkt->duration;
        packet.time_base_num = vst->time_base.num;
        packet.time_base_den = vst->time_base.den;

        avb_result res = m_custom_video_decoder->decode_packet(
            m_custom_video_ctx, &packet, &out_frame);
        m_ff.av_packet_free(&pkt);
        if (res == AVB_OK) {
            if (out_frame.pts_sec < 0.0) out_frame.pts_sec = packet_pts;
            return AVB_OK;
        }
        if (res == AVB_ERROR_AGAIN) continue;
        return res;
    }
}

avb_result AvbDecoderFFmpeg::fill_native_video_frame(
    AVFrame *frame,
    double pts_sec,
    avb_video_frame &out_frame
) {
    m_ff.av_frame_unref(m_native_video_frame);
    int ret = m_ff.av_frame_ref(m_native_video_frame, frame);
    if (ret < 0) {
        set_ff_error("av_frame_ref (hardware video)", ret);
        return AVB_ERROR_DECODE_FAILED;
    }

    out_frame = {};
    out_frame.width = frame->width;
    out_frame.height = frame->height;
    out_frame.format = m_video_format;
    out_frame.pts_sec = pts_sec;
    avb_fill_ffmpeg_color(frame, out_frame);
    out_frame.memory_type = AVB_VIDEO_MEMORY_BACKEND_NATIVE;
    out_frame.hardware_device = m_hw_device;
    out_frame.plane_count = 0;
    out_frame.native_handle = m_native_video_frame;
    out_frame.native_owner = this;
    if ((AVPixelFormat)frame->format == AV_PIX_FMT_VAAPI) {
        out_frame.native_handle_id = (uint64_t)(uintptr_t)frame->data[3];
    }
    for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;
    return AVB_OK;
}

avb_result AvbDecoderFFmpeg::fill_dmabuf_video_frame(
    AVFrame *frame,
    double pts_sec,
    avb_video_frame &out_frame
) {
    m_ff.av_frame_unref(m_drm_video_frame);
    m_drm_video_frame->format = AV_PIX_FMT_DRM_PRIME;
    int ret = m_ff.av_hwframe_map(m_drm_video_frame, frame, AV_HWFRAME_MAP_READ);
    if (ret < 0) {
        set_ff_error("av_hwframe_map (DRM PRIME video)", ret);
        return AVB_ERROR_DECODE_FAILED;
    }
    if ((AVPixelFormat)m_drm_video_frame->format != AV_PIX_FMT_DRM_PRIME ||
        !m_drm_video_frame->data[0]) {
        set_error("FFmpeg hardware frame did not map to DRM PRIME.");
        m_ff.av_frame_unref(m_drm_video_frame);
        return AVB_ERROR_DECODE_FAILED;
    }

    const AVDRMFrameDescriptor *drm =
        (const AVDRMFrameDescriptor *)m_drm_video_frame->data[0];
    if (drm->nb_layers <= 0 || drm->layers[0].nb_planes <= 0) {
        set_error("FFmpeg DRM PRIME frame has no planes.");
        m_ff.av_frame_unref(m_drm_video_frame);
        return AVB_ERROR_DECODE_FAILED;
    }

    out_frame = {};
    out_frame.width = frame->width;
    out_frame.height = frame->height;
    out_frame.format = AVB_PIXEL_FORMAT_UNKNOWN;
    out_frame.pts_sec = pts_sec;
    avb_fill_ffmpeg_color(frame, out_frame);
    out_frame.memory_type = AVB_VIDEO_MEMORY_EXTERNAL;
    out_frame.external_type = AVB_VIDEO_EXTERNAL_DMABUF;
    out_frame.hardware_device = m_hw_device;
    out_frame.native_handle = m_drm_video_frame;
    out_frame.native_owner = this;
    out_frame.drm_format = avb_infer_drm_frame_format(drm);
    out_frame.native_handle_id = out_frame.drm_format;
    for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;

    int plane_count = 0;
    for (int layer = 0; layer < drm->nb_layers && plane_count < AVB_MAX_PLANES; ++layer) {
        const AVDRMLayerDescriptor &dl = drm->layers[layer];
        for (int p = 0; p < dl.nb_planes && plane_count < AVB_MAX_PLANES; ++p) {
            const AVDRMPlaneDescriptor &dp = dl.planes[p];
            if (dp.object_index < 0 || dp.object_index >= drm->nb_objects) continue;
            const AVDRMObjectDescriptor &obj = drm->objects[dp.object_index];
            out_frame.dmabuf_fd[plane_count] = obj.fd;
            out_frame.plane_offset[plane_count] = (int)dp.offset;
            out_frame.plane_stride[plane_count] = (int)dp.pitch;
            out_frame.dmabuf_modifier[plane_count] = obj.format_modifier;
            ++plane_count;
        }
    }
    out_frame.plane_count = plane_count;
    out_frame.stride = plane_count > 0 ? out_frame.plane_stride[0] : 0;
    return plane_count > 0 ? AVB_OK : AVB_ERROR_DECODE_FAILED;
}

avb_result AvbDecoderFFmpeg::fill_cpu_video_frame(
    AVFrame *frame,
    double pts_sec,
    avb_video_frame &out_frame
) {
    int w = frame->width;
    int h = frame->height;
    AVPixelFormat src_fmt = (AVPixelFormat)frame->format;

    // A source deeper than eight bits keeps them as P010 where the caller
    // takes it; NV12 would cut a 10-bit (HDR) picture to eight and band it.
    avb_pixel_format out_format = m_video_format;
    AVPixelFormat dst_fmt = m_dst_av_fmt;
    if (m_accept_high_bit_depth) {
        const AVPixFmtDescriptor *desc = m_ff.av_pix_fmt_desc_get(src_fmt);
        if (desc && desc->nb_components > 0 && desc->comp[0].depth > 8 &&
            !(desc->flags & AV_PIX_FMT_FLAG_RGB)) {
            out_format = AVB_PIXEL_FORMAT_P010;
            dst_fmt = AV_PIX_FMT_P010LE;
        }
    }

    // Rebuild swscale context if source properties changed
    const AVColorSpace src_space = frame->colorspace;
    const AVColorRange src_range = frame->color_range;
    if (!m_sws || m_sws_src_w != w || m_sws_src_h != h || m_sws_src_fmt != src_fmt ||
        m_sws_src_space != src_space || m_sws_src_range != src_range ||
        m_sws_dst_fmt != dst_fmt) {
        if (m_sws) m_ff.sws_freeContext(m_sws);
        m_sws = m_ff.sws_getContext(
            w, h, src_fmt,
            w, h, dst_fmt,
            SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_sws) {
            set_error("sws_getContext failed (unsupported pixel format?).");
            return AVB_ERROR_DECODE_FAILED;
        }
        // swscale converts YUV with BT.601 limited-range coefficients unless
        // told otherwise, which shifts every HD/UHD (BT.709) source's colours.
        // Use what the stream declares, and the usual guess by size when it
        // declares nothing. sws_getCoefficients takes AVColorSpace values.
        int space = src_space;
        if (space == AVCOL_SPC_UNSPECIFIED || space == AVCOL_SPC_RESERVED ||
            space == AVCOL_SPC_RGB)
            space = (w > 1024 || h >= 600) ? AVCOL_SPC_BT709
                                           : AVCOL_SPC_SMPTE170M;
        const int *coefficients = m_ff.sws_getCoefficients(space);
        const int full_range = src_range == AVCOL_RANGE_JPEG ? 1 : 0;
        // RGB output is always full range. YUV output keeps the source's
        // range, which is what the frame reports below.
        const bool rgb_out = dst_fmt == AV_PIX_FMT_RGBA ||
                             dst_fmt == AV_PIX_FMT_BGRA;
        // Fails only for RGB sources, which have no matrix to apply.
        m_ff.sws_setColorspaceDetails(m_sws, coefficients, full_range,
                                      coefficients,
                                      rgb_out ? 1 : full_range,
                                      0, 1 << 16, 1 << 16);
        m_sws_src_w   = w;
        m_sws_src_h   = h;
        m_sws_src_fmt = src_fmt;
        m_sws_src_space = src_space;
        m_sws_src_range = src_range;
        m_sws_dst_fmt = dst_fmt;
    }

    // Lay out the destination buffer per output format. FFmpeg writes its own
    // buffer, so plane strides are the exact width (no alignment).
    AvbPlaneLayout layout = avb_plane_layout(out_format, w, h, 1);
    int    plane_count = layout.plane_count;
    int   *dst_stride  = layout.stride;
    size_t *plane_off  = layout.offset;
    m_video_out_buf.resize(layout.total);

    uint8_t *dst_data[AVB_MAX_PLANES] = {nullptr, nullptr, nullptr};
    for (int p = 0; p < plane_count; ++p)
        dst_data[p] = m_video_out_buf.data() + plane_off[p];
    m_ff.sws_scale(m_sws,
        (const uint8_t *const *)frame->data, frame->linesize,
        0, h, dst_data, dst_stride);

    out_frame = {};
    out_frame.width       = w;
    out_frame.height      = h;
    out_frame.format      = out_format;
    out_frame.pts_sec     = pts_sec;
    avb_fill_ffmpeg_color(frame, out_frame);
    out_frame.memory_type = AVB_VIDEO_MEMORY_CPU;
    out_frame.hardware_device = AVB_HW_DEVICE_AUTO;
    out_frame.plane_count = plane_count;
    for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;
    for (int p = 0; p < plane_count; ++p) {
        out_frame.plane_data[p]   = dst_data[p];
        out_frame.plane_stride[p] = dst_stride[p];
        out_frame.plane_offset[p] = (int)plane_off[p];
    }
    out_frame.data      = out_frame.plane_data[0];
    out_frame.stride    = out_frame.plane_stride[0];
    out_frame.data_size = (int)m_video_out_buf.size();
    return AVB_OK;
}

avb_result AvbDecoderFFmpeg::read_video_frame(avb_video_frame &out_frame) {
    if (m_custom_video_decoder) return read_custom_video_frame(out_frame);
    if (!m_video_codec_ctx) return AVB_ERROR_STREAM_NOT_FOUND;

    while (true) {
        int ret = m_ff.avcodec_receive_frame(m_video_codec_ctx, m_video_frame);
        if (ret == 0) {
            // Compute PTS first so pre-roll frames can be skipped cheaply
            // (before any pixel conversion) after a seek.
            AVStream *vst = m_fmt_ctx->streams[m_video_stream_idx];
            double frame_pts = 0.0;
            if (m_video_frame->pts != AV_NOPTS_VALUE && vst->time_base.den != 0)
                frame_pts = (double)m_video_frame->pts * vst->time_base.num / vst->time_base.den;

            // Drop frames decoded between the seek keyframe and the requested
            // target time. A small epsilon avoids dropping the frame that sits
            // essentially on the target due to time-base rounding.
            if (m_seek_target >= 0.0 && frame_pts < m_seek_target - 1e-3) {
                m_ff.av_frame_unref(m_video_frame);
                continue;
            }
            m_seek_target = -1.0;

            AVFrame *output_frame = m_video_frame;
            bool is_hw_frame = m_hw_pix_fmt != AV_PIX_FMT_NONE &&
                (AVPixelFormat)m_video_frame->format == m_hw_pix_fmt;

            avb_result frame_res = AVB_OK;
            if (is_hw_frame && m_video_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE) {
                frame_res = fill_native_video_frame(m_video_frame, frame_pts, out_frame);
            } else if (is_hw_frame &&
                       m_video_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
                       m_video_external_type == AVB_VIDEO_EXTERNAL_DMABUF) {
                frame_res = fill_dmabuf_video_frame(m_video_frame, frame_pts, out_frame);
            } else {
                if (is_hw_frame) {
                    m_ff.av_frame_unref(m_hw_transfer_frame);
                    int transfer_res = m_ff.av_hwframe_transfer_data(
                        m_hw_transfer_frame, m_video_frame, 0);
                    if (transfer_res < 0) {
                        m_ff.av_frame_unref(m_video_frame);
                        set_ff_error("av_hwframe_transfer_data (video)", transfer_res);
                        return AVB_ERROR_DECODE_FAILED;
                    }
                    // The transfer moves pixels, not properties: what the
                    // stream declared is on the hardware frame.
                    m_hw_transfer_frame->pts = m_video_frame->pts;
                    m_hw_transfer_frame->color_range = m_video_frame->color_range;
                    m_hw_transfer_frame->colorspace = m_video_frame->colorspace;
                    m_hw_transfer_frame->color_primaries = m_video_frame->color_primaries;
                    m_hw_transfer_frame->color_trc = m_video_frame->color_trc;
                    output_frame = m_hw_transfer_frame;
                }
                frame_res = fill_cpu_video_frame(output_frame, frame_pts, out_frame);
                // A frame read back from the GPU still says what decoded it.
                if (frame_res == AVB_OK && is_hw_frame)
                    out_frame.hardware_device = m_hw_device;
            }

            m_ff.av_frame_unref(m_video_frame);
            if (output_frame == m_hw_transfer_frame) m_ff.av_frame_unref(m_hw_transfer_frame);
            return frame_res;
        }

        if (ret != AVERROR(EAGAIN)) {
            if (ret == AVERROR_EOF) return AVB_ERROR_EOF;
            set_ff_error("avcodec_receive_frame (video)", ret);
            return AVB_ERROR_DECODE_FAILED;
        }

        // Feed more packets. demux_next() preserves audio packets seen along the
        // way so a later read_audio_f32() can still consume them.
        avb_result demux_result;
        AVPacket *pkt = demux_next(m_video_stream_idx, demux_result);
        if (!pkt) {
            if (demux_result != AVB_ERROR_EOF) return demux_result;
            // End of demuxed input: flush, then loop to drain buffered frames
            // (receive_frame above eventually returns AVERROR_EOF).
            int flush = m_ff.avcodec_send_packet(m_video_codec_ctx, nullptr);
            if (flush < 0 && flush != AVERROR_EOF) {
                set_ff_error("avcodec_send_packet (video drain)", flush);
                return AVB_ERROR_DECODE_FAILED;
            }
            continue;
        }
        int send_ret = m_ff.avcodec_send_packet(m_video_codec_ctx, pkt);
        m_ff.av_packet_free(&pkt);
        if (send_ret < 0 && send_ret != AVERROR(EAGAIN)) {
            set_ff_error("avcodec_send_packet (video)", send_ret);
            return AVB_ERROR_DECODE_FAILED;
        }
    }
}

void AvbDecoderFFmpeg::release_video_frame(avb_video_frame &frame) {
    if (m_custom_video_decoder) {
        if (m_custom_video_decoder->release_frame)
            m_custom_video_decoder->release_frame(m_custom_video_ctx, &frame);
        return;
    }
    if (frame.memory_type == AVB_VIDEO_MEMORY_BACKEND_NATIVE &&
        frame.native_owner == this && m_native_video_frame) {
        m_ff.av_frame_unref(m_native_video_frame);
    }
    if (frame.memory_type == AVB_VIDEO_MEMORY_EXTERNAL &&
        frame.external_type == AVB_VIDEO_EXTERNAL_DMABUF &&
        frame.native_owner == this && m_drm_video_frame) {
        m_ff.av_frame_unref(m_drm_video_frame);
    }
}
