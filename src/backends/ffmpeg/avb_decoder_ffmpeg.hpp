#pragma once

#include "avb_audio_buffer.hpp"
#include "avb_decoder_impl.hpp"
#include "avb_ffmpeg_loader.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class AvbDecoderFFmpeg : public AvbDecoderImpl {
public:
    AvbDecoderFFmpeg();
    ~AvbDecoderFFmpeg() override;

    avb_result open_file(const char *path, const avb_decode_options &options) override;
    avb_result open_io(const avb_io_callbacks &cb, void *user,
                       const avb_decode_options &options) override;
    avb_result get_media_info(avb_media_info &out_info) override;
    avb_result seek(double seconds) override;
    int read_audio_f32(float *dst_interleaved, int frames) override;
    double audio_next_pts() override;
    bool audio_read_failed() const override { return m_audio_failed; }
    avb_result read_video_frame(avb_video_frame &out_frame) override;
    void release_video_frame(avb_video_frame &frame) override;
    const char *get_last_error() const override;
    const char *get_backend_name() const override;

private:
    void close_internal();
    bool fill_audio_buffer();
    // Stream discovery + decoder setup shared by open_file and open_io (after
    // the AVFormatContext has been opened).
    avb_result setup_after_open(const avb_decode_options &options);

    // AVIO read/seek trampolines bridging to m_io_cb (opaque == this).
    static int     ffio_read(void *opaque, uint8_t *buf, int size);
    static int64_t ffio_seek(void *opaque, int64_t offset, int whence);

    // Demux until a packet for `stream_idx` is available. Packets belonging to
    // the *other* enabled stream are queued (not discarded) so that reading one
    // stream to EOF does not consume the other stream's packets — both share a
    // single AVFormatContext. Returns an owned packet (free with av_packet_free)
    // or nullptr with result distinguishing end of file from a read failure.
    AVPacket *demux_next(int stream_idx, avb_result &result);
    int read_packet();
    void clear_packet_queues();
    // Queue a packet just read for whichever enabled stream it belongs to, or
    // drop it. Returns the packet when it is for `want_idx` instead of queueing
    // it (pass -1 to queue everything). Callers serialize access to the queues.
    AVPacket *route_packet(int want_idx);

    // Read-ahead: a thread that keeps demuxing while the caller decodes, so
    // reading a packet (megabytes per frame for intra-only codecs such as HAP)
    // overlaps decoding the previous one instead of adding to it. Only for
    // files opened by path -- custom I/O callbacks stay on the caller's thread.
    // The thread owns m_fmt_ctx reads and m_packet while it runs; seek and
    // close stop it first.
    void start_reader();
    void stop_reader();
    void reader_loop();
    avb_result open_custom_video_decoder(AVStream *st,
                                         const avb_decode_options &options);
    avb_result read_custom_video_frame(avb_video_frame &out_frame);
    avb_result setup_hardware_decoder(const AVCodec *codec,
                                      const avb_decode_options &options);
    avb_result fill_cpu_video_frame(AVFrame *frame, double pts_sec,
                                    avb_video_frame &out_frame);
    avb_result fill_native_video_frame(AVFrame *frame, double pts_sec,
                                       avb_video_frame &out_frame);
    avb_result fill_dmabuf_video_frame(AVFrame *frame, double pts_sec,
                                       avb_video_frame &out_frame);
    static AVPixelFormat get_hw_format(AVCodecContext *ctx,
                                       const AVPixelFormat *pix_fmts);

    AvbFFmpegFuncs m_ff{};
    bool m_libs_loaded = false;

    AVFormatContext *m_fmt_ctx         = nullptr;
    AVCodecContext  *m_audio_codec_ctx = nullptr;
    AVCodecContext  *m_video_codec_ctx = nullptr;
    const avb_video_decoder_plugin *m_custom_video_decoder = nullptr;
    void            *m_custom_video_ctx = nullptr;
    AVPacket        *m_packet          = nullptr;
    AVFrame         *m_audio_frame     = nullptr;
    AVFrame         *m_video_frame     = nullptr; // raw decoded video frame
    AVFrame         *m_hw_transfer_frame = nullptr;
    AVFrame         *m_native_video_frame = nullptr;
    AVFrame         *m_drm_video_frame = nullptr;
    AVBufferRef     *m_hw_device_ctx   = nullptr;
    SwrContext      *m_swr             = nullptr;
    SwsContext      *m_sws             = nullptr; // pixel format conversion

    int m_audio_stream_idx = -1;
    int m_video_stream_idx = -1;

    // Effective audio output format (after optional resample/remix).
    int m_out_sample_rate = 0;
    int m_out_channels    = 0;

    // Cached swscale input dimensions/format to detect changes
    int              m_sws_src_w      = 0;
    int              m_sws_src_h      = 0;
    AVPixelFormat    m_sws_src_fmt    = AV_PIX_FMT_NONE;
    AVColorSpace     m_sws_src_space  = AVCOL_SPC_UNSPECIFIED;
    AVColorRange     m_sws_src_range  = AVCOL_RANGE_UNSPECIFIED;
    AVPixelFormat    m_sws_dst_fmt    = AV_PIX_FMT_NONE;

    // Requested output pixel format and its libav equivalent.
    avb_pixel_format m_video_format   = AVB_PIXEL_FORMAT_BGRA8;
    AVPixelFormat    m_dst_av_fmt     = AV_PIX_FMT_BGRA;
    // NV12 requested, P010 taken for a source deeper than eight bits.
    bool             m_accept_high_bit_depth = false;
    avb_video_memory_type m_video_memory = AVB_VIDEO_MEMORY_CPU;
    avb_video_external_type m_video_external_type =
        AVB_VIDEO_EXTERNAL_NONE;
    avb_hardware_device m_hw_device = AVB_HW_DEVICE_AUTO;
    AVPixelFormat    m_hw_pix_fmt      = AV_PIX_FMT_NONE;

    // Demuxed-but-not-yet-decoded packets, separated per stream. Filled lazily
    // by demux_next() when a packet for the other stream is encountered.
    std::deque<AVPacket *>     m_audio_pkts;
    std::deque<AVPacket *>     m_video_pkts;

    // Read-ahead state, guarded by m_pkt_mutex along with the queues above.
    bool                       m_read_ahead = false;  // enabled for this open
    std::thread                m_reader;
    std::mutex                 m_pkt_mutex;
    std::condition_variable    m_pkt_cv;    // a packet arrived, or input ended
    std::condition_variable    m_room_cv;   // room freed, a caller waits, or stop
    bool                       m_reader_stop = false;
    bool                       m_reader_eof  = false;
    int                        m_demux_result = 0; // terminal libavformat result
    // A caller is blocked on an empty queue: read on past the limits until its
    // packet turns up, exactly as the synchronous path would.
    int                        m_reader_waiters = 0;
    size_t                     m_queued_bytes   = 0;
    size_t                     m_queued_count   = 0;

    // Custom-I/O state (avb_decoder_open_io / open_memory). m_avio is non-null
    // only when decoding through callbacks rather than a file path.
    avb_io_callbacks m_io_cb{};
    void            *m_io_user = nullptr;
    AVIOContext     *m_avio    = nullptr;

    // Decoded interleaved-float audio waiting to be consumed (drain loop and
    // head-PTS bookkeeping live in AvbAudioBuffer).
    AvbAudioBuffer             m_audio;

    // BGRA output buffer for video frames (owned by backend)
    std::vector<unsigned char> m_video_out_buf;

    bool m_eof = false;
    bool m_audio_failed = false;

    // Target time of the last seek (seconds), or < 0 when no seek is pending.
    // av_seek_frame lands on the keyframe at or before the request; decoded
    // video frames with pts before this target are dropped so the first frame
    // returned after a seek starts at ~target, matching the AVFoundation
    // backend's timeRange-trimmed behaviour.
    double m_seek_target = -1.0;
    // Same idea for audio: drop decoded audio frames before the seek target so
    // audio also resumes at ~target (av_seek_frame snaps to a video keyframe
    // that may be well before it). Tracked separately because video and audio
    // are read independently and each clears its own target.
    double m_audio_seek_target = -1.0;

    std::string m_last_error;
    std::string m_audio_codec_name;
    std::string m_video_codec_name;
    std::string m_custom_video_codec_name;

    avb_media_info m_media_info{};

    void set_error(const char *fmt, ...);
    void set_ff_error(const char *prefix, int errnum);
};
