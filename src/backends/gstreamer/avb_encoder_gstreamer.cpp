#include "avb_encoder_gstreamer.hpp"
#include "avb_dmabuf_util.hpp"
#include "avb_drm_fourcc.hpp"
#include "avb_plane_layout.hpp"
#include "avb_video_plugins.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <cstdint>
#include <string>
#include <thread>
#include <unistd.h>

static bool avb_is_compressed_format(avb_pixel_format fmt) {
    return fmt == AVB_PIXEL_FORMAT_BC1_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC3_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC4_R ||
           fmt == AVB_PIXEL_FORMAT_BC5_RG ||
           fmt == AVB_PIXEL_FORMAT_BC7_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC3_YCOCG ||
           fmt == AVB_PIXEL_FORMAT_BC3_YCOCG_BC4_A;
}

static const char *gst_hw_video_encoder(avb_video_codec codec, avb_hardware_device device) {
    avb_video_codec c = codec == AVB_VIDEO_CODEC_AUTO ? AVB_VIDEO_CODEC_H264 : codec;
    if (device != AVB_HW_DEVICE_AUTO && device != AVB_HW_DEVICE_VAAPI)
        return nullptr;
    switch (c) {
        case AVB_VIDEO_CODEC_H264: return "vah264enc";
        case AVB_VIDEO_CODEC_HEVC: return "vah265enc";
        case AVB_VIDEO_CODEC_VP9:  return "vavp9lpenc";
        default: return nullptr;
    }
}

static GstVideoFormat gst_video_format_from_drm_fourcc(uint32_t fourcc) {
    switch (fourcc) {
        case avb_drm_fourcc('N', 'V', '1', '2'): return GST_VIDEO_FORMAT_NV12;
        case avb_drm_fourcc('B', 'G', 'R', 'A'): return GST_VIDEO_FORMAT_BGRA;
        case avb_drm_fourcc('R', 'G', 'B', 'A'): return GST_VIDEO_FORMAT_RGBA;
        case avb_drm_fourcc('A', 'R', '2', '4'): return GST_VIDEO_FORMAT_ARGB;
        case avb_drm_fourcc('A', 'B', '2', '4'): return GST_VIDEO_FORMAT_ABGR;
        default: return GST_VIDEO_FORMAT_UNKNOWN;
    }
}

AvbEncoderGStreamer::AvbEncoderGStreamer() {
    char err_buf[512];
    m_libs_loaded = avb_gst_load(m_gst, err_buf, sizeof(err_buf));
    if (!m_libs_loaded) { m_last_error = err_buf; return; }
    m_gst.gst_init(nullptr, nullptr);
}

AvbEncoderGStreamer::~AvbEncoderGStreamer() { close_internal(); }

const char *AvbEncoderGStreamer::get_last_error() const {
    return m_last_error.empty() ? nullptr : m_last_error.c_str();
}

void AvbEncoderGStreamer::close_internal() {
    if (!m_libs_loaded) return;
    if (m_vsrc) { m_gst.gst_object_unref(m_vsrc); m_vsrc = nullptr; }
    if (m_asrc) { m_gst.gst_object_unref(m_asrc); m_asrc = nullptr; }
    if (m_custom_video_encoder) {
        if (m_custom_video_encoder->close && m_custom_video_ctx)
            m_custom_video_encoder->close(m_custom_video_ctx);
        m_custom_video_encoder = nullptr;
        m_custom_video_ctx = nullptr;
        m_custom_video_stream = {};
    }
    if (m_pipeline) {
        m_gst.gst_element_set_state(m_pipeline, GST_STATE_NULL);
        m_gst.gst_object_unref(m_pipeline);
    m_pipeline = nullptr;
    }
    m_custom_video = false;
    m_hw_video = false;
    m_input_memory = AVB_VIDEO_MEMORY_CPU;
    m_input_external_type = AVB_VIDEO_EXTERNAL_NONE;
    m_dmabuf_caps_format = 0;
    m_dmabuf_caps_modifier = UINT64_MAX;
}

// Poll the bus (non-blocking) for an ERROR posted by the pipeline and turn it
// into m_last_error. Returns ENCODE_FAILED if one was found, OK otherwise.
avb_result AvbEncoderGStreamer::check_bus_error() {
    GstBus *bus = m_gst.gst_element_get_bus(m_pipeline);
    if (!bus) return AVB_OK;
    GstMessage *msg = m_gst.gst_bus_timed_pop_filtered(bus, 0, GST_MESSAGE_ERROR);
    avb_result r = AVB_OK;
    if (msg) {
        GError *err = nullptr; gchar *dbg = nullptr;
        m_gst.gst_message_parse_error(msg, &err, &dbg);
        m_last_error = err && err->message ? err->message : "GStreamer encode error.";
        if (err) m_gst.g_error_free(err);
        if (dbg) m_gst.g_free(dbg);
        m_gst.gst_mini_object_unref((GstMiniObject *)msg);
        r = AVB_ERROR_ENCODE_FAILED;
    }
    m_gst.gst_object_unref(bus);
    return r;
}

// Hold the caller back until the encoder has taken most of the raw frames pushed
// so far. A raw frame is megabytes, so letting them pile up whenever encoding is
// slower than the caller exhausts memory. This polls rather than using appsrc's
// block=true, which would never return once a failed pipeline stops consuming.
avb_result AvbEncoderGStreamer::wait_for_video_queue(size_t frame_bytes) {
    constexpr guint64 max_queued_frames = 4;
    for (;;) {
        guint64 queued = 0;
        m_gst.g_object_get(m_vsrc, "current-level-bytes", &queued, nullptr);
        if (queued < max_queued_frames * frame_bytes) return AVB_OK;
        avb_result res = check_bus_error();
        if (res != AVB_OK) return res;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

avb_result AvbEncoderGStreamer::update_dmabuf_caps(const avb_video_frame &frame) {
    if (!m_vsrc || frame.drm_format == 0) {
        m_last_error = "DMABUF frame is missing drm_format.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    uint64_t modifier = frame.plane_count > 0 ? frame.dmabuf_modifier[0] : UINT64_MAX;
    if (m_dmabuf_caps_format == frame.drm_format &&
        m_dmabuf_caps_modifier == modifier) {
        return AVB_OK;
    }

    char fourcc[5];
    if (!avb_drm_fourcc_to_string(frame.drm_format, fourcc)) {
        m_last_error = "DMABUF frame has an unsupported drm_format.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    char caps_str[384];
    if (modifier == 0 || modifier == UINT64_MAX) {
        snprintf(caps_str, sizeof(caps_str),
                 "video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=(string)%s,"
                 "width=%d,height=%d,framerate=%d/%d",
                 fourcc, m_width, m_height, m_fps_n, m_fps_d);
    } else {
        snprintf(caps_str, sizeof(caps_str),
                 "video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=(string)%s:0x%016" PRIx64 ","
                 "width=%d,height=%d,framerate=%d/%d",
                 fourcc, modifier, m_width, m_height, m_fps_n, m_fps_d);
    }

    GstCaps *caps = m_gst.gst_caps_from_string(caps_str);
    if (!caps) {
        char err_msg[512];
        snprintf(err_msg, sizeof(err_msg),
                 "gst_caps_from_string (DMABUF video) failed: %s", caps_str);
        m_last_error = err_msg;
        return AVB_ERROR_ENCODE_FAILED;
    }
    m_gst.g_object_set(m_vsrc, "caps", caps, nullptr);
    m_gst.gst_mini_object_unref((GstMiniObject *)caps);
    m_dmabuf_caps_format = frame.drm_format;
    m_dmabuf_caps_modifier = modifier;
    return AVB_OK;
}

GstBuffer *AvbEncoderGStreamer::build_dmabuf_buffer(const avb_video_frame &frame) {
    GstBuffer *buf = m_gst.gst_buffer_new();
    if (!buf) {
        m_last_error = "gst_buffer_new (DMABUF video) failed.";
        return nullptr;
    }

    GstAllocator *allocator = m_gst.gst_dmabuf_allocator_new();
    if (!allocator) {
        m_gst.gst_mini_object_unref((GstMiniObject *)buf);
        m_last_error = "gst_dmabuf_allocator_new failed.";
        return nullptr;
    }

    for (int p = 0; p < frame.plane_count && p < AVB_MAX_PLANES; ++p) {
        if (frame.dmabuf_fd[p] < 0) {
            m_gst.gst_object_unref(allocator);
            m_gst.gst_mini_object_unref((GstMiniObject *)buf);
            m_last_error = "DMABUF frame has an invalid fd.";
            return nullptr;
        }
        bool already_appended = false;
        for (int prev = 0; prev < p; ++prev) {
            if (frame.dmabuf_fd[prev] == frame.dmabuf_fd[p]) {
                already_appended = true;
                break;
            }
        }
        if (already_appended) continue;

        int owned_fd = dup(frame.dmabuf_fd[p]);
        if (owned_fd < 0) {
            m_gst.gst_object_unref(allocator);
            m_gst.gst_mini_object_unref((GstMiniObject *)buf);
            m_last_error = "dup(DMABUF fd) failed.";
            return nullptr;
        }
        size_t size = avb_dmabuf_object_size(frame.dmabuf_fd[p],
                                             avb_dmabuf_plane_size(frame, p));
        GstMemory *mem = m_gst.gst_dmabuf_allocator_alloc(allocator, owned_fd, size);
        if (!mem) {
            close(owned_fd);
            m_gst.gst_object_unref(allocator);
            m_gst.gst_mini_object_unref((GstMiniObject *)buf);
            m_last_error = "gst_dmabuf_allocator_alloc failed.";
            return nullptr;
        }
        m_gst.gst_buffer_append_memory(buf, mem);
    }
    m_gst.gst_object_unref(allocator);

    GstVideoFormat video_format = gst_video_format_from_drm_fourcc(frame.drm_format);
    if (video_format != GST_VIDEO_FORMAT_UNKNOWN) {
        gsize offsets[GST_VIDEO_MAX_PLANES] = {};
        gint strides[GST_VIDEO_MAX_PLANES] = {};
        guint n_planes = (guint)std::min(frame.plane_count, AVB_MAX_PLANES);
        for (guint p = 0; p < n_planes; ++p) {
            offsets[p] = (gsize)frame.plane_offset[p];
            strides[p] = (gint)frame.plane_stride[p];
        }
        m_gst.gst_buffer_add_video_meta_full(
            buf, (GstVideoFrameFlags)0, video_format, frame.width, frame.height,
            n_planes, offsets, strides);
    }
    return buf;
}

avb_result AvbEncoderGStreamer::open(const char *path, const avb_encode_options &options) {
    if (!m_libs_loaded) return AVB_ERROR_BACKEND_NOT_AVAILABLE;
    close_internal();

    if (!options.video.enable && !options.audio.enable) {
        m_last_error = "Encoder requires at least one of video/audio enabled.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    // Pick the muxer from the file extension. The codec must be compatible with
    // the chosen container (e.g. VP9/Opus in .webm/.mkv); incompatible pairs are
    // surfaced as a pipeline error.
    std::string p(path);
    auto ends_with = [&](const char *s) {
        size_t n = strlen(s);
        return p.size() >= n &&
               std::equal(p.end() - n, p.end(), s,
                          [](char a, char b){ return ::tolower(a) == b; });
    };
    bool audio_mux_is_encoder = false;
    const char *mux = nullptr;
    if (ends_with(".webm")) {
        mux = "webmmux";
    } else if (ends_with(".mkv")) {
        mux = "matroskamux";
    } else if (ends_with(".ogg")) {
        mux = "oggmux";
    } else if (ends_with(".wav")) {
        mux = "wavenc";
        audio_mux_is_encoder = true;
    } else if (ends_with(".flac")) {
        mux = "flacenc";
        audio_mux_is_encoder = true;
    } else if (ends_with(".mp3")) {
        mux = "lamemp3enc";
        audio_mux_is_encoder = true;
    } else if (ends_with(".mov")) {
        mux = "qtmux";
    } else {
        mux = "mp4mux";
    }
    if (audio_mux_is_encoder && options.video.enable) {
        m_last_error = "The selected audio-only output container cannot mux video.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    // Video codec -> encoder element (with its bitrate property/units).
    char venc[128] = "x264enc speed-preset=veryfast";
    char vparse[128] = "h264parse config-interval=-1 !";
    const char *vfmt = "BGRA";
    std::string custom_vcaps;
    if (options.video.enable) {
        switch (options.video.input_format) {
            case AVB_PIXEL_FORMAT_RGBA8: m_input_format = AVB_PIXEL_FORMAT_RGBA8; vfmt = "RGBA"; break;
            case AVB_PIXEL_FORMAT_NV12:  m_input_format = AVB_PIXEL_FORMAT_NV12;  vfmt = "NV12"; break;
            case AVB_PIXEL_FORMAT_I420:  m_input_format = AVB_PIXEL_FORMAT_I420;  vfmt = "I420"; break;
            case AVB_PIXEL_FORMAT_BC1_RGBA:
            case AVB_PIXEL_FORMAT_BC3_RGBA:
            case AVB_PIXEL_FORMAT_BC4_R:
            case AVB_PIXEL_FORMAT_BC5_RG:
            case AVB_PIXEL_FORMAT_BC7_RGBA:
                m_input_format = options.video.input_format;
                break;
            case AVB_PIXEL_FORMAT_BGRA8:
            case AVB_PIXEL_FORMAT_UNKNOWN:
            default:                     m_input_format = AVB_PIXEL_FORMAT_BGRA8; vfmt = "BGRA"; break;
        }
        m_input_memory = options.video.input_memory;
        m_input_external_type = options.video.input_external_type;
        int kbps = options.video.bitrate / 1000;
        switch (options.video.codec) {
            case AVB_VIDEO_CODEC_AUTO:
            case AVB_VIDEO_CODEC_H264:
                if (kbps > 0) snprintf(venc, sizeof(venc), "x264enc speed-preset=veryfast bitrate=%d", kbps);
                else          snprintf(venc, sizeof(venc), "x264enc speed-preset=veryfast");
                snprintf(vparse, sizeof(vparse), "h264parse config-interval=-1 !");
                break;
            case AVB_VIDEO_CODEC_HEVC:
                if (kbps > 0) snprintf(venc, sizeof(venc), "x265enc speed-preset=veryfast bitrate=%d", kbps);
                else          snprintf(venc, sizeof(venc), "x265enc speed-preset=veryfast");
                snprintf(vparse, sizeof(vparse), "h265parse config-interval=-1 !");
                break;
            case AVB_VIDEO_CODEC_VP8:
                if (options.video.bitrate > 0) snprintf(venc, sizeof(venc), "vp8enc deadline=1 target-bitrate=%d", options.video.bitrate);
                else          snprintf(venc, sizeof(venc), "vp8enc deadline=1");
                vparse[0] = '\0';
                break;
            case AVB_VIDEO_CODEC_VP9:
                if (options.video.bitrate > 0) snprintf(venc, sizeof(venc), "vp9enc deadline=1 target-bitrate=%d", options.video.bitrate);
                else          snprintf(venc, sizeof(venc), "vp9enc deadline=1");
                vparse[0] = '\0';
                break;
            case AVB_VIDEO_CODEC_AV1:
                if (kbps > 0) snprintf(venc, sizeof(venc), "av1enc cpu-used=8 target-bitrate=%d", kbps);
                else          snprintf(venc, sizeof(venc), "av1enc cpu-used=8");
                snprintf(vparse, sizeof(vparse), "av1parse !");
                break;
            case AVB_VIDEO_CODEC_HAP:
                vparse[0] = '\0';
                break;
            default:
                m_last_error = "Invalid video codec (use AUTO/H264/HEVC/VP8/VP9/AV1/HAP).";
                return AVB_ERROR_INVALID_ARGUMENT;
        }
        if (options.video.hardware_policy != AVB_HARDWARE_DISABLED) {
            const char *hwenc = gst_hw_video_encoder(options.video.codec,
                                                     options.video.hardware_device);
            if (hwenc) {
                GstElement *probe = m_gst.gst_element_factory_make(hwenc, nullptr);
                if (probe) {
                    m_gst.gst_object_unref(probe);
                    if (kbps > 0) snprintf(venc, sizeof(venc), "%s bitrate=%d", hwenc, kbps);
                    else          snprintf(venc, sizeof(venc), "%s", hwenc);
                    m_hw_video = true;
                } else if (options.video.hardware_policy == AVB_HARDWARE_REQUIRE) {
                    m_last_error = "Required GStreamer hardware video encoder element is not available.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
            } else if (options.video.hardware_policy == AVB_HARDWARE_REQUIRE) {
                m_last_error = "Required GStreamer hardware video encoder is not available for this codec/device.";
                return AVB_ERROR_INVALID_ARGUMENT;
            }
        }
        if (options.video.width <= 0 || options.video.height <= 0) {
            m_last_error = "Video width/height must be positive.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
        m_width      = options.video.width;
        m_height     = options.video.height;
        m_frame_rate = options.video.frame_rate > 0 ? options.video.frame_rate : 30.0;
        m_gst.gst_util_double_to_fraction(m_frame_rate, &m_fps_n, &m_fps_d);
        if (m_fps_n <= 0 || m_fps_d <= 0) {
            m_last_error = "Video frame rate cannot be represented by GStreamer.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }

        avb_video_encode_info custom_info{};
        custom_info.width = m_width;
        custom_info.height = m_height;
        custom_info.frame_rate = m_frame_rate;
        custom_info.input_format = m_input_format;
        custom_info.input_memory = options.video.input_memory;
        custom_info.input_external_type = options.video.input_external_type;
        custom_info.codec = options.video.codec;
        custom_info.bitrate = options.video.bitrate;
        const avb_video_encoder_plugin *plugin =
            avb_find_video_encoder_plugin(custom_info);
        if (plugin) {
            void *ctx = nullptr;
            avb_encoded_video_stream stream{};
            avb_result cres = plugin->open(&ctx, &custom_info, &stream);
            if (cres != AVB_OK) {
                m_last_error = "Custom video encoder failed to open.";
                return cres;
            }
            m_custom_video_encoder = plugin;
            m_custom_video_ctx = ctx;
            m_custom_video_stream = stream;
            m_custom_video = true;
            if (stream.gst_caps && stream.gst_caps[0]) {
                custom_vcaps = stream.gst_caps;
            } else if (stream.codec == AVB_VIDEO_CODEC_HAP || options.video.codec == AVB_VIDEO_CODEC_HAP) {
                custom_vcaps = "video/x-hap,width=%d,height=%d,framerate=%d/%d";
            } else {
                m_last_error = "Custom GStreamer video encoder requires gst_caps.";
                return AVB_ERROR_INVALID_ARGUMENT;
            }
        }
        if (!m_custom_video && options.video.codec == AVB_VIDEO_CODEC_HAP) {
            m_last_error = "HAP encoding requires a registered custom video encoder.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
        if (!m_custom_video && avb_is_compressed_format(m_input_format)) {
            m_last_error = "Compressed video input requires a registered custom video encoder.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
    }

    // Audio codec -> encoder element.
    char aenc[128] = "avenc_aac";
    const char *audio_caps = "";
    bool audio_encoded_by_mux = false;
    if (options.audio.enable) {
        switch (options.audio.codec) {
            case AVB_AUDIO_CODEC_AUTO:
                audio_encoded_by_mux = audio_mux_is_encoder;
                if (!audio_encoded_by_mux) {
                    if (options.audio.bitrate > 0) snprintf(aenc, sizeof(aenc), "avenc_aac bitrate=%d", options.audio.bitrate);
                    else          snprintf(aenc, sizeof(aenc), "avenc_aac");
                } else if (ends_with(".wav")) {
                    audio_caps = "! audio/x-raw,format=S16LE";
                }
                break;
            case AVB_AUDIO_CODEC_AAC:
                if (audio_mux_is_encoder) {
                    m_last_error = "AAC requires a muxed container such as .mp4, .mov, or .mkv.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
                if (options.audio.bitrate > 0) snprintf(aenc, sizeof(aenc), "avenc_aac bitrate=%d", options.audio.bitrate);
                else          snprintf(aenc, sizeof(aenc), "avenc_aac");
                break;
            case AVB_AUDIO_CODEC_OPUS:
                if (audio_mux_is_encoder) {
                    m_last_error = "Opus requires a muxed container such as .ogg, .webm, or .mkv.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
                if (options.audio.bitrate > 0) snprintf(aenc, sizeof(aenc), "opusenc bitrate=%d", options.audio.bitrate);
                else          snprintf(aenc, sizeof(aenc), "opusenc");
                break;
            case AVB_AUDIO_CODEC_MP3:
                audio_encoded_by_mux = ends_with(".mp3");
                if (!audio_encoded_by_mux) {
                    if (options.audio.bitrate > 0) snprintf(aenc, sizeof(aenc), "lamemp3enc target=bitrate bitrate=%d", options.audio.bitrate / 1000);
                    else          snprintf(aenc, sizeof(aenc), "lamemp3enc");
                }
                break;
            case AVB_AUDIO_CODEC_FLAC:
                audio_encoded_by_mux = ends_with(".flac");
                if (!audio_encoded_by_mux) snprintf(aenc, sizeof(aenc), "flacenc");
                break;
            case AVB_AUDIO_CODEC_VORBIS:
                if (audio_mux_is_encoder) {
                    m_last_error = "Vorbis requires a muxed container such as .ogg, .webm, or .mkv.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
                if (options.audio.bitrate > 0) snprintf(aenc, sizeof(aenc), "vorbisenc bitrate=%d", options.audio.bitrate);
                else          snprintf(aenc, sizeof(aenc), "vorbisenc");
                break;
            case AVB_AUDIO_CODEC_PCM_S16:
                if (!ends_with(".wav")) {
                    m_last_error = "PCM_S16 encoding currently requires a .wav output with GStreamer.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
                audio_encoded_by_mux = true;
                audio_caps = "! audio/x-raw,format=S16LE";
                break;
            case AVB_AUDIO_CODEC_PCM_F32:
                if (!ends_with(".wav")) {
                    m_last_error = "PCM_F32 encoding currently requires a .wav output with GStreamer.";
                    return AVB_ERROR_INVALID_ARGUMENT;
                }
                audio_encoded_by_mux = true;
                audio_caps = "! audio/x-raw,format=F32LE";
                break;
            default:
                m_last_error = "Invalid audio codec (use AUTO/AAC/OPUS/MP3/FLAC/VORBIS/PCM_S16/PCM_F32).";
                return AVB_ERROR_INVALID_ARGUMENT;
        }
        if (options.audio.sample_rate <= 0 || options.audio.channels <= 0) {
            m_last_error = "Audio sample_rate/channels must be positive.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
        m_sample_rate = options.audio.sample_rate;
        m_channels    = options.audio.channels;
    }

    // Build the pipeline: muxer + filesink, plus an appsrc->encoder chain per
    // enabled track. max-bytes=0 makes each appsrc queue unbounded; raw CPU video
    // is held back by wait_for_video_queue() instead. The queue behind the video
    // encoder is unbounded too: it holds small encoded packets, and it lets one
    // track run far ahead of the other without blocking (or deadlocking) on the
    // muxer, mirroring the FFmpeg encoder's unbounded audio FIFO.
    // The video encoder + parser tail (venc/vparse) is identical across the
    // CPU/native/external/HW variants; only the appsrc and pre-encode elements
    // differ. Build the shared tail once and reuse it.
    std::string venc_tail = std::string(venc) + " ! " + vparse +
        " queue max-size-buffers=0 max-size-bytes=0 max-size-time=0 ! mux. ";

    std::string desc = std::string(mux) + " name=mux ! filesink name=sink ";
    if (options.video.enable) {
        if (m_custom_video) {
            desc += "appsrc name=vsrc is-live=false format=time max-bytes=0 ! queue ! mux. ";
        } else if (m_hw_video && m_input_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE) {
            desc += "appsrc name=vsrc is-live=false format=time max-bytes=0 block=true max-buffers=4 ! "
                    "queue max-size-buffers=4 max-size-bytes=0 max-size-time=0 ! " + venc_tail;
        } else if (m_hw_video && m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL) {
            desc += "appsrc name=vsrc is-live=false format=time max-bytes=0 block=true max-buffers=4 ! "
                    "queue max-size-buffers=4 max-size-bytes=0 max-size-time=0 ! vapostproc ! " + venc_tail;
        } else {
            // Left to negotiate, RGB input becomes 4:4:4 wherever the encoder
            // takes it, which few players decode. Odd sizes have no 4:2:0 form
            // in every encoder, so those keep whatever is negotiated.
            const char *chroma = m_width % 2 == 0 && m_height % 2 == 0
                ? "video/x-raw,format=(string){I420,NV12} ! " : "";
            desc += std::string("appsrc name=vsrc is-live=false format=time max-bytes=0 ! videoconvert ! ") +
                    chroma + (m_hw_video ? "vapostproc ! " : "") + venc_tail;
        }
    }
    if (options.audio.enable) {
        desc += "appsrc name=asrc is-live=false format=time max-bytes=0 ! audioconvert ! audioresample ";
        desc += audio_caps;
        if (audio_encoded_by_mux) {
            desc += " ! queue ! mux. ";
        } else {
            desc += std::string(" ! ") + aenc + " ! queue ! mux. ";
        }
    }

    GError *err = nullptr;
    m_pipeline = m_gst.gst_parse_launch(desc.c_str(), &err);
    if (err) {
        char err_msg[512];
        snprintf(err_msg, sizeof(err_msg), "gst_parse_launch failed: %s",
                 err->message ? err->message : "unknown");
        m_last_error = err_msg;
        m_gst.g_clear_error(&err);
        if (m_pipeline) {
            m_gst.gst_object_unref(m_pipeline);
            m_pipeline = nullptr;
        }
        return AVB_ERROR_OPEN_FAILED;
    }
    if (!m_pipeline) {
        m_last_error = "gst_parse_launch failed: unknown";
        return AVB_ERROR_OPEN_FAILED;
    }

    GstElement *sink = m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "sink");
    if (sink) {
        m_gst.g_object_set(sink, "location", path, nullptr);
        m_gst.gst_object_unref(sink);
    }

    if (options.video.enable) {
        m_vsrc = m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "vsrc");
        char caps_str[256];
        if (m_custom_video) {
            // Preserve legacy plugin templates while allowing fractional
            // rates in the caps generated from their placeholders.
            const std::string legacy_rate = "framerate=%d/1";
            const size_t rate_pos = custom_vcaps.find(legacy_rate);
            const size_t rate_end = rate_pos == std::string::npos
                ? std::string::npos : rate_pos + legacy_rate.size();
            if (rate_end != std::string::npos &&
                (rate_end == custom_vcaps.size() || custom_vcaps[rate_end] == ','))
                custom_vcaps.replace(rate_pos, legacy_rate.size(), "framerate=%d/%d");
            if (custom_vcaps.find("%d") != std::string::npos) {
                snprintf(caps_str, sizeof(caps_str), custom_vcaps.c_str(),
                         m_width, m_height, m_fps_n, m_fps_d);
            } else {
                snprintf(caps_str, sizeof(caps_str), "%s", custom_vcaps.c_str());
            }
        } else {
            if (m_input_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE) {
                snprintf(caps_str, sizeof(caps_str),
                         "video/x-raw(memory:VASurface),width=%d,height=%d,framerate=%d/%d",
                         m_width, m_height, m_fps_n, m_fps_d);
            } else if (m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL) {
                snprintf(caps_str, sizeof(caps_str),
                         "video/x-raw(memory:DMABuf),format=DMA_DRM,width=%d,height=%d,framerate=%d/%d",
                         m_width, m_height, m_fps_n, m_fps_d);
            } else {
                snprintf(caps_str, sizeof(caps_str),
                         "video/x-raw,format=%s,width=%d,height=%d,framerate=%d/%d",
                         vfmt, m_width, m_height, m_fps_n, m_fps_d);
            }
        }
        GstCaps *caps = m_gst.gst_caps_from_string(caps_str);
        m_gst.g_object_set(m_vsrc, "caps", caps, nullptr);
        m_gst.gst_mini_object_unref((GstMiniObject *)caps);
        m_has_video = true;
    }
    if (options.audio.enable) {
        m_asrc = m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "asrc");
        char caps_str[256];
        snprintf(caps_str, sizeof(caps_str),
                 "audio/x-raw,format=F32LE,layout=interleaved,channels=%d,rate=%d",
                 m_channels, m_sample_rate);
        GstCaps *caps = m_gst.gst_caps_from_string(caps_str);
        m_gst.g_object_set(m_asrc, "caps", caps, nullptr);
        m_gst.gst_mini_object_unref((GstMiniObject *)caps);
        m_has_audio = true;
    }

    if (m_gst.gst_element_set_state(m_pipeline, GST_STATE_PLAYING) ==
        GST_STATE_CHANGE_FAILURE) {
        check_bus_error();
        if (m_last_error.empty()) m_last_error = "Encoder pipeline failed to start.";
        return AVB_ERROR_OPEN_FAILED;
    }

    return AVB_OK;
}

avb_result AvbEncoderGStreamer::write_video(const avb_video_frame &frame, double pts_sec) {
    if (!m_has_video) return AVB_ERROR_INVALID_ARGUMENT;
    if (frame.memory_type != m_input_memory ||
        (m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
         frame.external_type != m_input_external_type)) {
        m_last_error =
            "Video frame memory representation does not match encoder options.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }
    if (m_custom_video) {
        avb_encoded_packet packet{};
        avb_result res = m_custom_video_encoder->encode_frame(
            m_custom_video_ctx, &frame, pts_sec, &packet);
        if (res != AVB_OK) return res;
        AvbVideoEncoderPacketScope packet_scope(
            m_custom_video_encoder, m_custom_video_ctx, packet);
        double fallback_pts = pts_sec >= 0.0 ? pts_sec
                           : frame.pts_sec >= 0.0 ? frame.pts_sec
                           : (double)m_video_index / m_frame_rate;
        res = write_custom_video_packet(packet, fallback_pts);
        if (res == AVB_OK) m_video_index++;
        return res;
    }
    double pts = pts_sec >= 0.0      ? pts_sec
               : frame.pts_sec >= 0.0 ? frame.pts_sec
               : (double)m_video_index / m_frame_rate;

    if (m_input_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE ||
        m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL) {
        if (m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
            (m_input_external_type != AVB_VIDEO_EXTERNAL_DMABUF ||
             frame.external_type != AVB_VIDEO_EXTERNAL_DMABUF)) {
            m_last_error = "GStreamer external input requires a DMABUF frame.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
        GstBuffer *buf = nullptr;
        if (frame.native_handle && frame.native_handle_id == 0) {
            buf = (GstBuffer *)m_gst.gst_mini_object_ref(
                (GstMiniObject *)frame.native_handle);
        } else if (m_input_memory == AVB_VIDEO_MEMORY_EXTERNAL) {
            avb_result caps_res = update_dmabuf_caps(frame);
            if (caps_res != AVB_OK) return caps_res;
            buf = build_dmabuf_buffer(frame);
            if (!buf) return AVB_ERROR_ENCODE_FAILED;
        } else {
            m_last_error = "Native video input requires a GstBuffer native_handle.";
            return AVB_ERROR_INVALID_ARGUMENT;
        }
        buf->pts = (GstClockTime)std::llround(pts * GST_SECOND);
        buf->duration = (GstClockTime)(GST_SECOND / m_frame_rate);
        GstFlowReturn fr = m_gst.gst_app_src_push_buffer((GstAppSrc *)m_vsrc, buf);
        m_video_index++;
        if (fr != GST_FLOW_OK) {
            if (check_bus_error() == AVB_OK) m_last_error = "appsrc push (native video) failed.";
            return AVB_ERROR_ENCODE_FAILED;
        }
        return AVB_OK;
    }

    if (frame.format != m_input_format) {
        m_last_error = "Frame pixel format does not match configured input_format.";
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    // Repack into the tightly-packed (GST_ROUND_UP_4 stride) layout appsrc wants.
    //   BGRA/RGBA: 1 plane; NV12: 2 (Y, CbCr); I420: 3 (Y, Cb, Cr).
    AvbPlaneLayout layout = avb_plane_layout(m_input_format, m_width, m_height, 4);
    const AvbPlaneLayout active = avb_plane_layout(m_input_format, m_width, m_height, 1);
    int     plane_count = layout.plane_count;
    int    *dst_stride  = layout.stride;
    size_t *plane_off   = layout.offset;
    size_t  total       = layout.total;

    avb_result wait_res = wait_for_video_queue(total);
    if (wait_res != AVB_OK) return wait_res;

    m_stage.resize(total);
    for (int pl = 0; pl < plane_count && pl < frame.plane_count; ++pl) {
        int copy = active.stride[pl];
        for (int y = 0; y < active.rows[pl]; ++y) {
            memcpy(m_stage.data() + plane_off[pl] + (size_t)y * dst_stride[pl],
                   frame.plane_data[pl] + (size_t)y * frame.plane_stride[pl],
                   copy);
        }
    }

    GstBuffer *buf = m_gst.gst_buffer_new_allocate(nullptr, total, nullptr);
    if (!buf) { m_last_error = "gst_buffer_new_allocate (video) failed."; return AVB_ERROR_ENCODE_FAILED; }
    m_gst.gst_buffer_fill(buf, 0, m_stage.data(), total);
    buf->pts      = (GstClockTime)std::llround(pts * GST_SECOND);
    buf->duration = (GstClockTime)(GST_SECOND / m_frame_rate);

    GstFlowReturn fr = m_gst.gst_app_src_push_buffer((GstAppSrc *)m_vsrc, buf);
    m_video_index++;
    if (fr != GST_FLOW_OK) {
        if (check_bus_error() == AVB_OK) m_last_error = "appsrc push (video) failed.";
        return AVB_ERROR_ENCODE_FAILED;
    }
    return AVB_OK;
}

avb_result AvbEncoderGStreamer::write_custom_video_packet(
    avb_encoded_packet &packet,
    double fallback_pts
) {
    if (!packet.data || packet.size <= 0) return AVB_ERROR_INVALID_ARGUMENT;

    GstBuffer *buf = m_gst.gst_buffer_new_allocate(nullptr, packet.size, nullptr);
    if (!buf) {
        m_last_error = "gst_buffer_new_allocate (custom video) failed.";
        return AVB_ERROR_ENCODE_FAILED;
    }
    m_gst.gst_buffer_fill(buf, 0, packet.data, packet.size);
    int tb_num = packet.time_base_num, tb_den = packet.time_base_den;
    if (tb_num <= 0 || tb_den <= 0) {
        tb_num = m_custom_video_stream.time_base_num;
        tb_den = m_custom_video_stream.time_base_den;
    }
    if (tb_num <= 0 || tb_den <= 0) {
        tb_num = m_fps_d;
        tb_den = m_fps_n;
    }
    auto to_clock_time = [&](int64_t value) {
        return m_gst.gst_util_uint64_scale_round(
            (guint64)value, (guint64)tb_num * GST_SECOND, (guint64)tb_den);
    };
    const double pts = packet.pts_sec >= 0.0 ? packet.pts_sec : fallback_pts;
    const double dur = packet.duration_sec > 0.0 ? packet.duration_sec : 1.0 / m_frame_rate;
    buf->pts = packet.pts >= 0 ? to_clock_time(packet.pts)
                              : (GstClockTime)std::llround(pts * GST_SECOND);
    buf->dts = packet.dts >= 0 ? to_clock_time(packet.dts) : buf->pts;
    buf->duration = packet.duration >= 0 ? to_clock_time(packet.duration)
                                        : (GstClockTime)std::llround(dur * GST_SECOND);
    if (!packet.keyframe)
        GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);

    GstFlowReturn fr = m_gst.gst_app_src_push_buffer((GstAppSrc *)m_vsrc, buf);
    if (fr != GST_FLOW_OK) {
        if (check_bus_error() == AVB_OK) m_last_error = "appsrc push (custom video) failed.";
        return AVB_ERROR_ENCODE_FAILED;
    }
    return AVB_OK;
}

avb_result AvbEncoderGStreamer::write_audio_f32(const float *src_interleaved, int frames) {
    if (!m_has_audio) return AVB_ERROR_INVALID_ARGUMENT;

    size_t bytes = (size_t)frames * m_channels * sizeof(float);
    GstBuffer *buf = m_gst.gst_buffer_new_allocate(nullptr, bytes, nullptr);
    if (!buf) { m_last_error = "gst_buffer_new_allocate (audio) failed."; return AVB_ERROR_ENCODE_FAILED; }
    m_gst.gst_buffer_fill(buf, 0, src_interleaved, bytes);
    buf->pts      = (GstClockTime)((double)m_audio_samples / m_sample_rate * GST_SECOND);
    buf->duration = (GstClockTime)((double)frames / m_sample_rate * GST_SECOND);
    m_audio_samples += frames;

    GstFlowReturn fr = m_gst.gst_app_src_push_buffer((GstAppSrc *)m_asrc, buf);
    if (fr != GST_FLOW_OK) {
        if (check_bus_error() == AVB_OK) m_last_error = "appsrc push (audio) failed.";
        return AVB_ERROR_ENCODE_FAILED;
    }
    return AVB_OK;
}

avb_result AvbEncoderGStreamer::finish() {
    if (!m_pipeline) return AVB_ERROR_INVALID_ARGUMENT;
    if (m_finished) return AVB_OK;

    if (m_has_video) {
        if (m_custom_video) {
            while (m_custom_video_encoder->flush) {
                avb_encoded_packet packet{};
                avb_result r = m_custom_video_encoder->flush(m_custom_video_ctx, &packet);
                if (r == AVB_ERROR_EOF || r == AVB_ERROR_AGAIN) break;
                if (r != AVB_OK) return r;
                AvbVideoEncoderPacketScope packet_scope(
                    m_custom_video_encoder, m_custom_video_ctx, packet);
                r = write_custom_video_packet(packet, (double)m_video_index / m_frame_rate);
                if (r != AVB_OK) return r;
                m_video_index++;
            }
        }
        m_gst.gst_app_src_end_of_stream((GstAppSrc *)m_vsrc);
    }
    if (m_has_audio) m_gst.gst_app_src_end_of_stream((GstAppSrc *)m_asrc);

    // Wait for the muxer/filesink to finalize the file (EOS) or report an error.
    GstBus *bus = m_gst.gst_element_get_bus(m_pipeline);
    GstMessage *msg = m_gst.gst_bus_timed_pop_filtered(
        bus, 30 * GST_SECOND,
        (GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));

    avb_result res = AVB_OK;
    if (!msg) {
        m_last_error = "Timed out waiting for encoder to finish.";
        res = AVB_ERROR_ENCODE_FAILED;
    } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *err = nullptr; gchar *dbg = nullptr;
        m_gst.gst_message_parse_error(msg, &err, &dbg);
        m_last_error = err && err->message ? err->message : "Encoder error at finish.";
        if (err) m_gst.g_error_free(err);
        if (dbg) m_gst.g_free(dbg);
        res = AVB_ERROR_ENCODE_FAILED;
    }
    if (msg) m_gst.gst_mini_object_unref((GstMiniObject *)msg);
    m_gst.gst_object_unref(bus);

    m_gst.gst_element_set_state(m_pipeline, GST_STATE_NULL);
    m_finished = true;
    return res;
}
