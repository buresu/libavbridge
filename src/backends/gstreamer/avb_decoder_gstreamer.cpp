#include "avb_decoder_gstreamer.hpp"
#include "avb_drm_fourcc.hpp"
#include "avb_h264_sps.hpp"
#include "avb_mov_byte_order.hpp"
#include "avb_plane_layout.hpp"
#include "avb_video_plugins.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

// playbin "flags" bits (from playbin's GstPlayFlags; values are stable ABI).
// Defined locally so we don't depend on the flags enum being in public headers.
enum {
    AVB_GST_PLAY_FLAG_VIDEO = (1 << 0),
    AVB_GST_PLAY_FLAG_AUDIO = (1 << 1),
    AVB_GST_PLAY_FLAG_FORCE_SW_DECODERS = (1 << 12), // GStreamer 1.18
};

// Tells upstream the sink reads GstVideoMeta. A decoder whose buffers are not
// laid out the default way (every hardware one: its surfaces have their own
// strides) otherwise copies each frame into one that is before pushing it --
// for a VA surface that is a second full-frame readback, and it costs more
// than the decode.
static gboolean avb_gst_propose_video_meta(
    GstAppSink *,
    GstQuery *query,
    gpointer user_data
) {
    auto *gst = static_cast<AvbGstFuncs *>(user_data);
    if (!gst || !gst->gst_query_add_allocation_meta ||
        !gst->gst_video_meta_api_get_type) {
        return FALSE;
    }
    gst->gst_query_add_allocation_meta(
        query, gst->gst_video_meta_api_get_type(), nullptr);
    return TRUE;
}

static bool avb_is_compressed_format(avb_pixel_format fmt) {
    return fmt == AVB_PIXEL_FORMAT_BC1_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC3_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC4_R ||
           fmt == AVB_PIXEL_FORMAT_BC5_RG ||
           fmt == AVB_PIXEL_FORMAT_BC7_RGBA ||
           fmt == AVB_PIXEL_FORMAT_BC3_YCOCG ||
           fmt == AVB_PIXEL_FORMAT_BC3_YCOCG_BC4_A;
}

// Whether it is worth building the packet-passthrough pipeline at all. The
// plugins do the real deciding in can_decode(), but that needs stream caps,
// which needs the pipeline -- so this asks the cheaper question first: has the
// caller said it can take what a custom decoder produces? A caller that named a
// compressed video_format plainly has; accept_compressed_video is how one that
// cannot know the codec yet says the same thing.
static bool avb_wants_custom_video(const avb_decode_options &options) {
    return options.enable_video && options.enable_custom_video_decoders &&
           (avb_is_compressed_format(options.video_format) ||
            options.accept_compressed_video);
}

// audioconvert cannot map an unpositioned multi-channel stream (a 5.1 track
// whose layout the container did not state) onto positioned stereo, and refuses
// with not-negotiated -- which fails the whole pipeline, video included. An
// empty mix-matrix tells it to derive one itself, which is what makes the
// downmix legal. Positioned sources are unaffected.
#define AVB_AUDIOCONVERT "audioconvert mix-matrix=\"<>\""

static std::string gst_launch_quote(const char *s) {
    std::string out = "\"";
    for (const char *p = s; p && *p; ++p) {
        if (*p == '\\' || *p == '"') out.push_back('\\');
        out.push_back(*p);
    }
    out.push_back('"');
    return out;
}

static bool parse_gst_drm_format(const char *text, uint32_t &fourcc, uint64_t &modifier) {
    if (!text || strlen(text) < 4) return false;
    fourcc = avb_drm_fourcc(text[0], text[1], text[2], text[3]);
    modifier = UINT64_MAX;
    const char *colon = strchr(text, ':');
    if (colon && colon[1]) {
        char *end = nullptr;
        modifier = (uint64_t)strtoull(colon + 1, &end, 0);
        if (end == colon + 1) modifier = UINT64_MAX;
    }
    return true;
}

static void fill_gst_color_metadata(
    const AvbGstFuncs &gst,
    const GstCaps *caps,
    avb_video_frame &frame
) {
    frame.color_range = AVB_COLOR_RANGE_UNKNOWN;
    frame.color_matrix = AVB_COLOR_MATRIX_UNKNOWN;
    if (!caps) return;

    const GstStructure *s = gst.gst_caps_get_structure(caps, 0);
    const char *colorimetry = s
        ? gst.gst_structure_get_string(s, "colorimetry")
        : nullptr;
    if (!colorimetry) return;

    if (strcmp(colorimetry, "bt709") == 0) {
        frame.color_range = AVB_COLOR_RANGE_LIMITED;
        frame.color_matrix = AVB_COLOR_MATRIX_BT709;
        return;
    }
    if (strcmp(colorimetry, "bt601") == 0 ||
        strcmp(colorimetry, "smpte240m") == 0) {
        frame.color_range = AVB_COLOR_RANGE_LIMITED;
        frame.color_matrix = AVB_COLOR_MATRIX_BT601;
        return;
    }
    if (strcmp(colorimetry, "bt2020") == 0) {
        frame.color_range = AVB_COLOR_RANGE_LIMITED;
        frame.color_matrix = AVB_COLOR_MATRIX_BT2020_NCL;
        return;
    }
    if (strcmp(colorimetry, "sRGB") == 0) {
        frame.color_range = AVB_COLOR_RANGE_FULL;
        frame.color_matrix = AVB_COLOR_MATRIX_BT709;
        return;
    }

    int range = 0;
    int matrix = 0;
    if (sscanf(colorimetry, "%d:%d:", &range, &matrix) == 2) {
        if (range == 1) frame.color_range = AVB_COLOR_RANGE_FULL;
        if (range == 2) frame.color_range = AVB_COLOR_RANGE_LIMITED;
        switch (matrix) {
            case 2:
            case 4:
            case 5:
                frame.color_matrix = AVB_COLOR_MATRIX_BT601;
                break;
            case 3:
                frame.color_matrix = AVB_COLOR_MATRIX_BT709;
                break;
            case 6:
                frame.color_matrix = AVB_COLOR_MATRIX_BT2020_NCL;
                break;
            default:
                break;
        }
    }
}

// Map a GStreamer source-stream caps name to the same short codec name the
// ffmpeg backend reports, so avb_*_info::codec_name is consistent across
// backends. Unknown types fall back to the caps media type minus prefix.
static std::string caps_to_codec_name(const AvbGstFuncs &gst, const GstCaps *caps) {
    if (!caps) return "";
    const GstStructure *s = gst.gst_caps_get_structure(caps, 0);
    if (!s) return "";
    const char *name = gst.gst_structure_get_name(s);
    if (!name) return "";

    auto get_int = [&](const char *field, int def) {
        int v = def;
        gst.gst_structure_get_int(s, field, &v);
        return v;
    };

    if (strcmp(name, "audio/mpeg") == 0) {
        int ver = get_int("mpegversion", 0);
        if (ver == 4 || ver == 2) return "aac";
        if (ver == 1) {
            switch (get_int("layer", 3)) {
                case 1:  return "mp1";
                case 2:  return "mp2";
                default: return "mp3";
            }
        }
        return "mpeg";
    }
    if (strcmp(name, "video/mpeg") == 0) {
        switch (get_int("mpegversion", 0)) {
            case 4:  return "mpeg4";
            case 2:  return "mpeg2video";
            case 1:  return "mpeg1video";
            default: return "mpeg";
        }
    }
    if (strcmp(name, "audio/x-raw") == 0)  return "pcm";
    if (strcmp(name, "audio/x-vorbis") == 0) return "vorbis";
    if (strcmp(name, "audio/x-opus") == 0) return "opus";
    if (strcmp(name, "audio/x-flac") == 0) return "flac";
    if (strcmp(name, "audio/x-ac3") == 0)  return "ac3";
    if (strcmp(name, "audio/x-eac3") == 0) return "eac3";
    if (strcmp(name, "audio/x-alac") == 0) return "alac";
    if (strcmp(name, "video/x-h264") == 0) return "h264";
    if (strcmp(name, "video/x-h265") == 0) return "hevc";
    if (strcmp(name, "video/x-vp8") == 0)  return "vp8";
    if (strcmp(name, "video/x-vp9") == 0)  return "vp9";
    if (strcmp(name, "video/x-av1") == 0)  return "av1";
    if (strcmp(name, "video/x-prores") == 0) return "prores";
    if (strcmp(name, "image/jpeg") == 0)   return "mjpeg";

    // Fallback: strip a "video/x-" / "audio/x-" prefix if present.
    const char *slash = strchr(name, '/');
    if (slash) {
        const char *rest = slash + 1;
        if (strncmp(rest, "x-", 2) == 0) rest += 2;
        return rest;
    }
    return name;
}

// The container fourcc, when the caps carry one. GStreamer does not expose the
// sample entry directly, but codecs whose variants are distinct fourccs (HAP:
// Hap1/Hap5/HapY/HapM) surface them as a four-character "variant" string, which
// is the same four bytes a plugin would read from codec_tag under FFmpeg.
static uint32_t caps_to_codec_tag(const AvbGstFuncs &gst, const GstCaps *caps) {
    if (!caps) return 0;
    const GstStructure *s = gst.gst_caps_get_structure(caps, 0);
    if (!s) return 0;
    const char *variant = gst.gst_structure_get_string(s, "variant");
    if (!variant || strlen(variant) != 4) return 0;
    return (uint32_t)(unsigned char)variant[0] |
           ((uint32_t)(unsigned char)variant[1] << 8) |
           ((uint32_t)(unsigned char)variant[2] << 16) |
           ((uint32_t)(unsigned char)variant[3] << 24);
}

// The device family behind a hardware decoder element, from its factory name.
// AUTO for one this API has no name for.
static avb_hardware_device hardware_family(const char *factory) {
    auto starts = [factory](const char *prefix) {
        return strncmp(factory, prefix, strlen(prefix)) == 0;
    };
    if (starts("va")) return AVB_HW_DEVICE_VAAPI; // va*, vaapi*
    if (starts("nv")) return AVB_HW_DEVICE_CUDA;  // nvcodec
    if (starts("qsv") || starts("msdk")) return AVB_HW_DEVICE_QSV;
    if (starts("v4l2")) return AVB_HW_DEVICE_V4L2;
    return AVB_HW_DEVICE_AUTO;
}

AvbDecoderGStreamer::AvbDecoderGStreamer() {
    char err_buf[512];
    m_libs_loaded = avb_gst_load(m_gst, err_buf, sizeof(err_buf));
    if (!m_libs_loaded) {
        m_last_error = err_buf;
        return;
    }
    m_gst.gst_init(nullptr, nullptr);
}

AvbDecoderGStreamer::~AvbDecoderGStreamer() {
    close_internal();
}

const char *AvbDecoderGStreamer::get_backend_name() const { return "gstreamer"; }
const char *AvbDecoderGStreamer::get_last_error() const {
    return m_last_error.empty() ? nullptr : m_last_error.c_str();
}

void AvbDecoderGStreamer::set_error(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    m_last_error = buf;
}

void AvbDecoderGStreamer::release_cpu_video_frame() {
    if (!m_cpu_video_sample) return;
    if (GstBuffer *buf = m_gst.gst_sample_get_buffer(m_cpu_video_sample))
        m_gst.gst_buffer_unmap(buf, &m_cpu_video_map);
    m_gst.gst_mini_object_unref((GstMiniObject *)m_cpu_video_sample);
    m_cpu_video_sample = nullptr;
}

bool AvbDecoderGStreamer::check_bus_error() {
    if (m_pipeline_failed) return true;
    GstBus *bus = m_gst.gst_element_get_bus(m_pipeline);
    if (!bus) return false;
    GstMessage *message = m_gst.gst_bus_timed_pop_filtered(bus, 0, GST_MESSAGE_ERROR);
    if (message) {
        GError *error = nullptr;
        gchar *debug = nullptr;
        m_gst.gst_message_parse_error(message, &error, &debug);
        set_error("GStreamer decode error: %s", error ? error->message : "unknown error");
        m_gst.g_clear_error(&error);
        if (debug) m_gst.g_free(debug);
        m_gst.gst_mini_object_unref((GstMiniObject *)message);
        m_pipeline_failed = true;
    }
    m_gst.gst_object_unref(bus);
    return m_pipeline_failed;
}

GstClockTime AvbDecoderGStreamer::sample_stream_time(GstSample *sample, GstBuffer *buf) const {
    if (!buf || !GST_BUFFER_PTS_IS_VALID(buf)) return GST_CLOCK_TIME_NONE;
    const GstSegment *segment = sample ? m_gst.gst_sample_get_segment(sample) : nullptr;
    if (!segment || segment->format != GST_FORMAT_TIME) return GST_BUFFER_PTS(buf);
    return m_gst.gst_segment_to_stream_time(segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buf));
}

avb_result AvbDecoderGStreamer::pull_sample(GstElement *sink, GstSample *&sample) {
    sample = nullptr;
    for (;;) {
        if (check_bus_error()) return AVB_ERROR_DECODE_FAILED;
        // An upstream error need not send EOS to appsink. A blocking pull
        // would then wait forever, so periodically inspect the pipeline bus.
        sample = m_gst.gst_app_sink_try_pull_sample((GstAppSink *)sink, 100 * GST_MSECOND);
        if (sample) return AVB_OK;
        if (check_bus_error()) return AVB_ERROR_DECODE_FAILED;
        if (m_gst.gst_app_sink_is_eos((GstAppSink *)sink)) return AVB_ERROR_EOF;
    }
}

// The colour range of the stream a decoder element was handed, from the
// codec_data in its sink caps. A hardware decoder takes its colorimetry from
// those caps, and h264parse writes the matrix there but not the range: a
// full-range H.264 track in an MP4 without a colr atom would otherwise be
// shown as limited. The software decoders read it from the bitstream, so only
// the hardware ones are asked.
avb_color_range AvbDecoderGStreamer::declared_color_range(GstElement *decoder) {
    GstPad *pad = m_gst.gst_element_get_static_pad(decoder, "sink");
    if (!pad) return AVB_COLOR_RANGE_UNKNOWN;
    GstCaps *caps = m_gst.gst_pad_get_current_caps(pad);
    m_gst.gst_object_unref(pad);
    if (!caps) return AVB_COLOR_RANGE_UNKNOWN;

    avb_color_range range = AVB_COLOR_RANGE_UNKNOWN;
    const GstStructure *s = m_gst.gst_caps_get_structure(caps, 0);
    const char *name = s ? m_gst.gst_structure_get_name(s) : nullptr;
    if (name && strcmp(name, "video/x-h264") == 0) {
        const GValue *value = m_gst.gst_structure_get_value(s, "codec_data");
        GstBuffer *record =
            value && G_VALUE_TYPE(value) == m_gst.gst_buffer_get_type()
                ? (GstBuffer *)m_gst.g_value_get_boxed(value)
                : nullptr;
        GstMapInfo map;
        memset(&map, 0, sizeof(map));
        if (record && m_gst.gst_buffer_map(record, &map, GST_MAP_READ)) {
            range = avb::detail::h264_avcc_color_range(map.data, map.size);
            m_gst.gst_buffer_unmap(record, &map);
        }
    }
    m_gst.gst_mini_object_unref((GstMiniObject *)caps);
    return range;
}

void AvbDecoderGStreamer::fill_color_metadata(
    const GstCaps *caps,
    avb_video_frame &frame
) {
    fill_gst_color_metadata(m_gst, caps, frame);
    if (frame.color_range == AVB_COLOR_RANGE_UNKNOWN)
        frame.color_range = m_stream_color_range;
}

// Whether the pipeline holds a hardware video decoder, going by the class its
// factory declares ("Codec/Decoder/Video/Hardware"). Which decoder playbin
// plugs is its own decision, so this is asked of the result.
bool AvbDecoderGStreamer::find_hardware_video_decoder(
    avb_hardware_device &out_device
) {
    out_device = AVB_HW_DEVICE_AUTO;
    m_stream_color_range = AVB_COLOR_RANGE_UNKNOWN;
    if (!m_pipeline) return false;
    GstIterator *it = m_gst.gst_bin_iterate_recurse((GstBin *)m_pipeline);
    if (!it) return false;

    bool found = false;
    GValue item = G_VALUE_INIT;
    for (bool done = false; !done;) {
        switch (m_gst.gst_iterator_next(it, &item)) {
            case GST_ITERATOR_OK: {
                auto *element = (GstElement *)m_gst.g_value_get_object(&item);
                GstElementFactory *factory =
                    element ? m_gst.gst_element_get_factory(element) : nullptr;
                const char *klass = factory
                    ? m_gst.gst_element_factory_get_metadata(
                          factory, GST_ELEMENT_METADATA_KLASS)
                    : nullptr;
                if (klass && strstr(klass, "Decoder") && strstr(klass, "Video") &&
                    strstr(klass, "Hardware")) {
                    found = true;
                    const char *name = GST_OBJECT_NAME(factory);
                    if (name && out_device == AVB_HW_DEVICE_AUTO)
                        out_device = hardware_family(name);
                    if (m_stream_color_range == AVB_COLOR_RANGE_UNKNOWN)
                        m_stream_color_range = declared_color_range(element);
                }
                m_gst.g_value_unset(&item);
                break;
            }
            case GST_ITERATOR_RESYNC:
                m_gst.gst_iterator_resync(it);
                found = false;
                out_device = AVB_HW_DEVICE_AUTO;
                m_stream_color_range = AVB_COLOR_RANGE_UNKNOWN;
                break;
            default:
                done = true;
                break;
        }
    }
    m_gst.g_value_unset(&item);
    m_gst.gst_iterator_free(it);
    return found;
}

void AvbDecoderGStreamer::close_internal() {
    if (!m_libs_loaded) return;

    release_cpu_video_frame();
    if (m_video_preroll_sample) {
        m_gst.gst_mini_object_unref((GstMiniObject *)m_video_preroll_sample);
        m_video_preroll_sample = nullptr;
    }
    if (m_native_video_sample) {
        m_gst.gst_mini_object_unref((GstMiniObject *)m_native_video_sample);
        m_native_video_sample = nullptr;
    }
    if (m_custom_video_decoder) {
        if (m_custom_video_decoder->close && m_custom_video_ctx)
            m_custom_video_decoder->close(m_custom_video_ctx);
        m_custom_video_decoder = nullptr;
        m_custom_video_ctx = nullptr;
    }
    if (m_audio_sink) { m_gst.gst_object_unref(m_audio_sink); m_audio_sink = nullptr; }
    if (m_video_sink) { m_gst.gst_object_unref(m_video_sink); m_video_sink = nullptr; }
    if (m_pipeline) {
        m_gst.gst_element_set_state(m_pipeline, GST_STATE_NULL);
        m_gst.gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
    }

    m_audio.clear();
    m_out_sample_rate = 0;
    m_out_channels    = 0;
    m_audio_track       = 0;
    m_audio_track_count = 0;
    m_video_track = 0;
    m_video_track_count = 0;
    m_width = m_height = 0;
    m_frame_rate = 0.0;
    m_duration   = 0.0;
    m_audio_eof  = false;
    m_audio_failed = false;
    m_pipeline_failed = false;
    m_seek_target = -1.0;
    m_custom_pipeline = false;
    m_audio_codec_name.clear();
    m_video_codec_name.clear();
    m_video_memory = AVB_VIDEO_MEMORY_CPU;
    m_video_external_type = AVB_VIDEO_EXTERNAL_NONE;
    m_hw_device = AVB_HW_DEVICE_AUTO;
    m_cpu_hw_device = AVB_HW_DEVICE_AUTO;
    m_stream_color_range = AVB_COLOR_RANGE_UNKNOWN;
}

void AvbDecoderGStreamer::discover_codec_names(const char *uri) {
    GError *err = nullptr;
    GstDiscoverer *disc = m_gst.gst_discoverer_new(5 * GST_SECOND, &err);
    if (!disc) { m_gst.g_clear_error(&err); return; }

    GstDiscovererInfo *info = m_gst.gst_discoverer_discover_uri(disc, uri, &err);
    if (info) {
        GList *al = m_gst.gst_discoverer_info_get_audio_streams(info);
        m_audio_track_count = 0;
        for (GList *node = al; node; node = node->next) ++m_audio_track_count;
        if (al) {
            // Report the *selected* track's codec (m_audio_track), not just the
            // first audio stream.
            GList *node = al;
            for (int i = 0; i < m_audio_track && node->next; ++i) node = node->next;
            GstCaps *caps = m_gst.gst_discoverer_stream_info_get_caps(
                (GstDiscovererStreamInfo *)node->data);
            m_audio_codec_name = caps_to_codec_name(m_gst, caps);
            if (caps) m_gst.gst_mini_object_unref((GstMiniObject *)caps);
            m_gst.gst_discoverer_stream_info_list_free(al);
        }
        GList *vl = m_gst.gst_discoverer_info_get_video_streams(info);
        m_video_track_count = 0;
        for (GList *node = vl; node; node = node->next) ++m_video_track_count;
        if (vl) {
            GList *node = vl;
            for (int i = 0; i < m_video_track && node->next; ++i) node = node->next;
            GstCaps *caps = m_gst.gst_discoverer_stream_info_get_caps(
                (GstDiscovererStreamInfo *)node->data);
            m_video_codec_name = caps_to_codec_name(m_gst, caps);
            if (caps) m_gst.gst_mini_object_unref((GstMiniObject *)caps);
            m_gst.gst_discoverer_stream_info_list_free(vl);
        }
        m_gst.g_object_unref(info);
    }
    m_gst.g_clear_error(&err);
    m_gst.g_object_unref(disc);
}

bool AvbDecoderGStreamer::validate_track_selection(const avb_decode_options &options) {
    if (options.enable_audio && options.audio_stream_index >= 0 &&
        options.audio_stream_index >= m_audio_track_count) {
        set_error("Audio track index %d is out of range (%d tracks).",
                  options.audio_stream_index, m_audio_track_count);
        return false;
    }
    if (options.enable_video && options.video_stream_index >= 0 &&
        options.video_stream_index >= m_video_track_count) {
        set_error("Video track index %d is out of range (%d tracks).",
                  options.video_stream_index, m_video_track_count);
        return false;
    }
    return true;
}

void AvbDecoderGStreamer::correct_byte_order(GstElement *demuxer) {
    m_gst.g_signal_connect_data(demuxer, "pad-added",
                                G_CALLBACK(on_demuxer_pad_added), this, nullptr,
                                (GConnectFlags)0);
}

void AvbDecoderGStreamer::on_deep_element_added(
    GstBin *, GstBin *, GstElement *element, gpointer self
) {
    auto *decoder = static_cast<AvbDecoderGStreamer *>(self);
    GstElementFactory *factory = decoder->m_gst.gst_element_get_factory(element);
    if (factory && strcmp(GST_OBJECT_NAME(factory), "qtdemux") == 0)
        decoder->correct_byte_order(element);
}

// Nothing has gone through the pad yet: a pad's caps are sent on with its first
// buffer.
void AvbDecoderGStreamer::on_demuxer_pad_added(
    GstElement *, GstPad *pad, gpointer self
) {
    auto *decoder = static_cast<AvbDecoderGStreamer *>(self);
    const AvbGstFuncs &gst = decoder->m_gst;
    // qtdemux ends a stream's ID with that of its track.
    gchar *id = gst.gst_pad_get_stream_id(pad);
    const char *track = id ? strrchr(id, '/') : nullptr;
    const uint32_t number = track ? (uint32_t)strtoul(track + 1, nullptr, 10) : 0;
    gst.g_free(id);
    const auto &tracks = decoder->m_little_endian_tracks;
    if (std::find(tracks.begin(), tracks.end(), number) != tracks.end())
        gst.gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                              on_caps_event, self, nullptr);
}

GstPadProbeReturn AvbDecoderGStreamer::on_caps_event(
    GstPad *, GstPadProbeInfo *info, gpointer self
) {
    const AvbGstFuncs &gst = static_cast<AvbDecoderGStreamer *>(self)->m_gst;
    auto *event = static_cast<GstEvent *>(info->data);
    if (!event || GST_EVENT_TYPE(event) != GST_EVENT_CAPS) return GST_PAD_PROBE_OK;
    GstCaps *caps = nullptr;
    gst.gst_event_parse_caps(event, &caps);
    const char *format = caps
        ? gst.gst_structure_get_string(gst.gst_caps_get_structure(caps, 0), "format")
        : nullptr;
    // A demuxer that heeds the file says so already.
    const char *right = !format                        ? nullptr
                        : strcmp(format, "F32BE") == 0 ? "F32LE"
                        : strcmp(format, "F64BE") == 0 ? "F64LE"
                                                       : nullptr;
    if (!right) return GST_PAD_PROBE_OK;
    auto *corrected = (GstCaps *)gst.gst_mini_object_copy((GstMiniObject *)caps);
    gst.gst_caps_set_simple(corrected, "format", G_TYPE_STRING, right, nullptr);
    info->data = gst.gst_event_new_caps(corrected);
    gst.gst_mini_object_unref((GstMiniObject *)corrected);
    gst.gst_mini_object_unref((GstMiniObject *)event);
    return GST_PAD_PROBE_OK;
}

avb_result AvbDecoderGStreamer::open_custom_file(
    const char *path,
    const avb_decode_options &options
) {
    if (!avb_wants_custom_video(options)) {
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    // What the file actually contains, before naming pads that must exist.
    // gst_parse_launch links demux.audio_0 statically, so asking for it on a
    // file with no audio track leaves the pipeline forever pre-rolling and the
    // first pull_sample() never returns.
    m_audio_track = options.audio_stream_index < 0 ? 0 : options.audio_stream_index;
    m_video_track = options.video_stream_index < 0 ? 0 : options.video_stream_index;
    gchar *probe_uri = m_gst.gst_filename_to_uri(path, nullptr);
    if (probe_uri) {
        discover_codec_names(probe_uri);
        m_gst.g_free(probe_uri);
    }
    if (!validate_track_selection(options)) return AVB_ERROR_STREAM_NOT_FOUND;
    const bool want_audio = options.enable_audio && m_audio_track_count > 0;

    std::string desc = "filesrc location=" + gst_launch_quote(path) +
        " ! qtdemux name=demux "
        "demux.video_" + std::to_string(m_video_track) +
        " ! queue ! appsink name=avb_vsink sync=false max-buffers=16";

    if (want_audio) {
        desc += " demux.audio_" + std::to_string(m_audio_track) + " ! queue ! decodebin ! "
                AVB_AUDIOCONVERT " ! audioresample ! "
                "appsink name=avb_asink sync=false max-buffers=0 "
                "caps=audio/x-raw,format=F32LE,layout=interleaved";
        if (options.audio_channels > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), ",channels=%d", options.audio_channels);
            desc += buf;
        }
        if (options.audio_sample_rate > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), ",rate=%d", options.audio_sample_rate);
            desc += buf;
        }
    }

    GError *err = nullptr;
    m_pipeline = m_gst.gst_parse_launch(desc.c_str(), &err);
    if (!m_pipeline || err) {
        set_error("Failed to build custom GStreamer pipeline: %s",
                  err && err->message ? err->message : "unknown");
        m_gst.g_clear_error(&err);
        return AVB_ERROR_OPEN_FAILED;
    }

    m_video_sink = m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "avb_vsink");
    if (m_video_sink) m_gst.gst_app_sink_set_drop((GstAppSink *)m_video_sink, FALSE);
    if (want_audio) {
        m_audio_sink = m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "avb_asink");
        if (m_audio_sink) m_gst.gst_app_sink_set_drop((GstAppSink *)m_audio_sink, FALSE);
        GstElement *demuxer = m_little_endian_tracks.empty()
            ? nullptr : m_gst.gst_bin_get_by_name((GstBin *)m_pipeline, "demux");
        if (demuxer) {
            correct_byte_order(demuxer);
            m_gst.gst_object_unref(demuxer);
        }
    }
    if (!m_video_sink) {
        set_error("Custom GStreamer pipeline did not create a video appsink.");
        return AVB_ERROR_OPEN_FAILED;
    }

    m_gst.gst_element_set_state(m_pipeline, GST_STATE_PAUSED);
    GstState st_cur, st_pend;
    GstStateChangeReturn sret =
        m_gst.gst_element_get_state(m_pipeline, &st_cur, &st_pend, 10 * GST_SECOND);
    if (sret == GST_STATE_CHANGE_FAILURE) {
        if (!check_bus_error()) set_error("Custom GStreamer pipeline failed to reach PAUSED.");
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    gint64 dur_ns = 0;
    if (m_gst.gst_element_query_duration(m_pipeline, GST_FORMAT_TIME, &dur_ns) && dur_ns > 0)
        m_duration = (double)dur_ns / GST_SECOND;

    m_video_preroll_sample = m_gst.gst_app_sink_try_pull_preroll(
        (GstAppSink *)m_video_sink, 3 * GST_SECOND);
    if (!m_video_preroll_sample) {
        set_error("Custom GStreamer pipeline did not preroll a video packet.");
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    GstCaps *vcaps = m_gst.gst_sample_get_caps(m_video_preroll_sample);
    avb_video_stream_info stream{};
    stream.stream_index = m_video_track;
    stream.duration_sec = m_duration;
    stream.time_base_num = 1;
    stream.time_base_den = (int)GST_SECOND;
    m_video_codec_name = caps_to_codec_name(m_gst, vcaps);
    stream.codec_name = m_video_codec_name.empty() ? nullptr : m_video_codec_name.c_str();
    if (vcaps) {
        GstStructure *str = m_gst.gst_caps_get_structure(vcaps, 0);
        if (str) {
            m_gst.gst_structure_get_int(str, "width", &m_width);
            m_gst.gst_structure_get_int(str, "height", &m_height);
            int fn = 0, fd = 0;
            if (m_gst.gst_structure_get_fraction(str, "framerate", &fn, &fd) && fd != 0)
                m_frame_rate = (double)fn / fd;
        }
    }
    stream.width = m_width;
    stream.height = m_height;
    stream.frame_rate = m_frame_rate;
    stream.codec_tag = caps_to_codec_tag(m_gst, vcaps);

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
    m_custom_pipeline = true;
    m_video_format = options.video_format;

    if (m_audio_sink) {
        GstSample *as = m_gst.gst_app_sink_try_pull_preroll(
            (GstAppSink *)m_audio_sink, 3 * GST_SECOND);
        if (as) {
            GstCaps *acaps = m_gst.gst_sample_get_caps(as);
            if (acaps) {
                GstStructure *str = m_gst.gst_caps_get_structure(acaps, 0);
                if (str) {
                    m_gst.gst_structure_get_int(str, "rate", &m_out_sample_rate);
                    m_gst.gst_structure_get_int(str, "channels", &m_out_channels);
                }
            }
            m_gst.gst_mini_object_unref((GstMiniObject *)as);
        } else {
            m_gst.gst_object_unref(m_audio_sink);
            m_audio_sink = nullptr;
        }
        m_req_sample_rate = options.audio_sample_rate;
        m_req_channels = options.audio_channels;
    }

    // Preroll was inspected for metadata only. appsink also returns this
    // packet as the first pull_sample(), so passing both to the plugin would
    // decode the first frame twice.
    m_gst.gst_mini_object_unref((GstMiniObject *)m_video_preroll_sample);
    m_video_preroll_sample = nullptr;
    m_gst.gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    return AVB_OK;
}

avb_result AvbDecoderGStreamer::open_file(const char *path, const avb_decode_options &options) {
    if (!m_libs_loaded) return AVB_ERROR_BACKEND_NOT_AVAILABLE;

    close_internal();

    if (!options.enable_audio && !options.enable_video) {
        set_error("Neither audio nor video requested.");
        return AVB_ERROR_INVALID_ARGUMENT;
    }

    m_little_endian_tracks.clear();
    if (options.enable_audio)
        m_little_endian_tracks = AvbMovByteOrder::little_endian_float_tracks(path);

    if (avb_wants_custom_video(options)) {
        avb_result custom_res = open_custom_file(path, options);
        if (custom_res == AVB_OK) return AVB_OK;
        if (custom_res != AVB_ERROR_STREAM_NOT_FOUND ||
            !validate_track_selection(options)) return custom_res;
        close_internal();
    }

    const bool cpu_video = options.enable_video &&
                           options.video_memory == AVB_VIDEO_MEMORY_CPU;
    const bool software_only =
        cpu_video && options.hardware_policy == AVB_HARDWARE_DISABLED;
    avb_result res = open_playbin(path, options, software_only);
    if (!cpu_video || options.hardware_policy != AVB_HARDWARE_PREFER)
        return res;

    // PREFER keeps the file playable. A hardware decoder that was plugged and
    // then produced no video -- the driver refused the stream once it saw it,
    // or had no decoder instance left -- is retried in software. Nothing else
    // is: a file software cannot play either should fail once, not twice.
    avb_hardware_device plugged = AVB_HW_DEVICE_AUTO;
    if ((res == AVB_OK && m_video_sink) || !find_hardware_video_decoder(plugged))
        return res;
    close_internal();
    res = open_playbin(path, options, true);
    if (res == AVB_OK) m_last_error.clear();
    return res;
}

avb_result AvbDecoderGStreamer::open_playbin(
    const char *path,
    const avb_decode_options &options,
    bool software_only
) {
    m_video_memory = options.video_memory;
    m_video_external_type = options.video_external_type;
    m_hw_device = options.hardware_device == AVB_HW_DEVICE_AUTO
        ? AVB_HW_DEVICE_VAAPI : options.hardware_device;
    if (m_video_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE &&
        options.hardware_policy == AVB_HARDWARE_DISABLED) {
        set_error("Native video output requires hardware_policy PREFER or REQUIRE.");
        return AVB_ERROR_INVALID_ARGUMENT;
    }
    if (m_video_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
        options.hardware_policy == AVB_HARDWARE_DISABLED) {
        m_hw_device = AVB_HW_DEVICE_VAAPI;
    }

    GError *err = nullptr;
    gchar *uri = m_gst.gst_filename_to_uri(path, &err);
    if (!uri) {
        set_error("Failed to build URI for '%s'.", path);
        m_gst.g_clear_error(&err);
        return AVB_ERROR_OPEN_FAILED;
    }

    m_pipeline = m_gst.gst_element_factory_make("playbin", nullptr);
    if (!m_pipeline) {
        set_error("Failed to create playbin (is the GStreamer base plugin set installed?).");
        m_gst.g_free(uri);
        return AVB_ERROR_OPEN_FAILED;
    }
    m_gst.g_object_set(m_pipeline, "uri", uri, nullptr);
    if (!m_little_endian_tracks.empty())
        m_gst.g_signal_connect_data(m_pipeline, "deep-element-added",
                                    G_CALLBACK(on_deep_element_added), this,
                                    nullptr, (GConnectFlags)0);

    // Resolve requested output video pixel format.
    const char *vfmt = "BGRA";
    switch (options.video_format) {
        case AVB_PIXEL_FORMAT_RGBA8: m_video_format = AVB_PIXEL_FORMAT_RGBA8; vfmt = "RGBA"; break;
        case AVB_PIXEL_FORMAT_NV12:  m_video_format = AVB_PIXEL_FORMAT_NV12;  vfmt = "NV12"; break;
        case AVB_PIXEL_FORMAT_I420:  m_video_format = AVB_PIXEL_FORMAT_I420;  vfmt = "I420"; break;
        case AVB_PIXEL_FORMAT_BGRA8:
        case AVB_PIXEL_FORMAT_UNKNOWN:
                                      m_video_format = AVB_PIXEL_FORMAT_BGRA8; vfmt = "BGRA"; break;
        default:
            set_error("Requested video pixel format is not supported by GStreamer conversion.");
            m_gst.g_free(uri);
            return AVB_ERROR_INVALID_ARGUMENT;
    }

    int flags = 0;

    // Build the audio sink bin: convert/resample to interleaved F32LE.
    if (options.enable_audio) {
        m_req_sample_rate = options.audio_sample_rate;
        m_req_channels    = options.audio_channels;

        char desc[512];
        int n = snprintf(desc, sizeof(desc),
            AVB_AUDIOCONVERT " ! audioresample ! appsink name=avb_asink "
            "sync=false max-buffers=0 "
            "caps=audio/x-raw,format=F32LE,layout=interleaved");
        if (m_req_channels > 0)
            n += snprintf(desc + n, sizeof(desc) - n, ",channels=%d", m_req_channels);
        if (m_req_sample_rate > 0)
            n += snprintf(desc + n, sizeof(desc) - n, ",rate=%d", m_req_sample_rate);

        GstElement *abin = m_gst.gst_parse_bin_from_description(desc, TRUE, &err);
        if (!abin) {
            set_error("Failed to build audio sink bin: %s",
                      err && err->message ? err->message : "unknown");
            m_gst.g_clear_error(&err);
            m_gst.g_free(uri);
            return AVB_ERROR_OPEN_FAILED;
        }
        m_gst.g_object_set(m_pipeline, "audio-sink", abin, nullptr);
        m_audio_sink = m_gst.gst_bin_get_by_name((GstBin *)abin, "avb_asink");
        if (m_audio_sink) m_gst.gst_app_sink_set_drop((GstAppSink *)m_audio_sink, FALSE);
        flags |= AVB_GST_PLAY_FLAG_AUDIO;
    }

    // Build the video sink bin: convert to the requested packed/planar format.
    if (options.enable_video) {
        // Bound the decoded-video buffering. appsink queues *decoded* frames, so
        // an unbounded sink lets memory pile up without limit when the consumer
        // pulls slower than the decoder — for 1080p RGBA that is ~8 MB/frame and
        // reaches gigabytes within seconds. max-buffers applies backpressure: the
        // video branch blocks its streaming thread once the sink is full, pausing
        // the decoder until the consumer pulls. A normal player pulls both
        // streams in step, so it never fills.
        //
        // Consequence (documented on avb_decoder_read_*): the two streams must be
        // read roughly interleaved. Draining one to EOF while never pulling the
        // other deadlocks — the full video sink blocks its streaming thread,
        // backs up the demuxer and starves audio. For bulk per-stream decoding,
        // open a decoder with only that stream enabled.
        char desc[256];
        if (m_video_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE) {
            snprintf(desc, sizeof(desc),
                "appsink name=avb_vsink sync=false max-buffers=16 "
                "caps=video/x-raw(memory:VASurface)");
        } else if (m_video_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
                   m_video_external_type == AVB_VIDEO_EXTERNAL_DMABUF) {
            snprintf(desc, sizeof(desc),
                "appsink name=avb_vsink sync=false max-buffers=16 "
                "caps=video/x-raw(memory:DMABuf)");
        } else {
            snprintf(desc, sizeof(desc),
                "videoconvert ! appsink name=avb_vsink sync=false max-buffers=16 "
                "caps=video/x-raw,format=%s", vfmt);
        }
        const bool reads_video_meta =
            m_video_memory == AVB_VIDEO_MEMORY_CPU ||
            (m_video_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
             m_video_external_type == AVB_VIDEO_EXTERNAL_DMABUF);

        GstElement *vbin = m_gst.gst_parse_bin_from_description(desc, TRUE, &err);
        if (!vbin) {
            set_error("Failed to build video sink bin: %s",
                      err && err->message ? err->message : "unknown");
            m_gst.g_clear_error(&err);
            m_gst.g_free(uri);
            return AVB_ERROR_OPEN_FAILED;
        }
        m_gst.g_object_set(m_pipeline, "video-sink", vbin, nullptr);
        m_video_sink = m_gst.gst_bin_get_by_name((GstBin *)vbin, "avb_vsink");
        if (m_video_sink) {
            m_gst.gst_app_sink_set_drop((GstAppSink *)m_video_sink, FALSE);
            if (reads_video_meta) {
                GstAppSinkCallbacks callbacks{};
                callbacks.propose_allocation = avb_gst_propose_video_meta;
                m_gst.gst_app_sink_set_callbacks(
                    (GstAppSink *)m_video_sink, &callbacks, &m_gst, nullptr);
            }
        }
        flags |= AVB_GST_PLAY_FLAG_VIDEO;
    }

    // A stream that is not read still needs a sink. Where playbin has none it
    // creates and starts the display and sound sinks of the system to find what
    // a decoder may output, whatever the flags say, and some of those crash on
    // a machine without a display (DirectFB).
    for (const auto &[enabled, property] :
         {std::pair{options.enable_audio, "audio-sink"},
          std::pair{options.enable_video, "video-sink"}}) {
        if (enabled) continue;
        if (GstElement *unused = m_gst.gst_element_factory_make("fakesink", nullptr))
            m_gst.g_object_set(m_pipeline, property, unused, nullptr);
    }

    m_gst.g_object_set(m_pipeline, "flags", flags, nullptr);
    // A second set: a playbin too old to know the flag rejects the whole value,
    // and must be left holding the one above.
    if (software_only && (flags & AVB_GST_PLAY_FLAG_VIDEO)) {
        m_gst.g_object_set(m_pipeline, "flags",
                           flags | AVB_GST_PLAY_FLAG_FORCE_SW_DECODERS, nullptr);
    }

    // Preroll: move to PAUSED and wait for the state change to settle so that
    // negotiated caps and duration are available.
    m_gst.gst_element_set_state(m_pipeline, GST_STATE_PAUSED);
    GstState st_cur, st_pend;
    GstStateChangeReturn sret =
        m_gst.gst_element_get_state(m_pipeline, &st_cur, &st_pend, 10 * GST_SECOND);
    if (sret == GST_STATE_CHANGE_FAILURE) {
        if (!check_bus_error()) set_error("Pipeline failed to reach PAUSED (unsupported/corrupt file?).");
        m_gst.g_free(uri);
        return AVB_ERROR_OPEN_FAILED;
    }

    m_gst.g_object_get(m_pipeline, "n-audio", &m_audio_track_count,
                      "n-video", &m_video_track_count, nullptr);
    if (!validate_track_selection(options)) {
        m_gst.g_free(uri);
        return AVB_ERROR_STREAM_NOT_FOUND;
    }
    if (m_audio_sink && m_audio_track_count == 0) {
        m_gst.gst_object_unref(m_audio_sink);
        m_audio_sink = nullptr;
    }
    if (m_video_sink && m_video_track_count == 0) {
        m_gst.gst_object_unref(m_video_sink);
        m_video_sink = nullptr;
    }
    if (!m_audio_sink && !m_video_sink) {
        set_error("No supported audio or video stream found.");
        m_gst.g_free(uri);
        return AVB_ERROR_STREAM_NOT_FOUND;
    }

    // playbin ignores current-* before it discovers its streams. Select
    // after preroll, before a PLAYING video queue can fill and block a switch.
    bool switched = false;
    auto select_track = [&](const char *property, int requested, int &selected) {
        gint current = -1;
        m_gst.g_object_get(m_pipeline, property, &current, nullptr);
        selected = requested < 0 ? (current < 0 ? 0 : current) : requested;
        if (selected != current) {
            m_gst.g_object_set(m_pipeline, property, selected, nullptr);
            switched = true;
        }
    };
    if (m_video_sink) select_track("current-video", options.video_stream_index, m_video_track);
    if (m_audio_sink) select_track("current-audio", options.audio_stream_index, m_audio_track);
    m_gst.gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (switched && !m_gst.gst_element_seek_simple(
            m_pipeline, GST_FORMAT_TIME,
            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE), 0)) {
        set_error("Failed to flush the previous stream selection.");
        m_gst.g_free(uri);
        return AVB_ERROR_OPEN_FAILED;
    }

    gint64 dur_ns = 0;
    if (m_gst.gst_element_query_duration(m_pipeline, GST_FORMAT_TIME, &dur_ns) && dur_ns > 0)
        m_duration = (double)dur_ns / GST_SECOND;
    if (m_video_sink) {
        // Keep the first selected sample for read_video_frame(), so priming
        // metadata does not discard or duplicate a frame.
        if (pull_sample(m_video_sink, m_video_preroll_sample) != AVB_OK) {
            if (!m_pipeline_failed) set_error("Selected video stream did not produce a sample.");
            m_gst.g_free(uri);
            return AVB_ERROR_OPEN_FAILED;
        }
        GstCaps *caps = m_gst.gst_sample_get_caps(m_video_preroll_sample);
        if (caps) {
            GstStructure *str = m_gst.gst_caps_get_structure(caps, 0);
            m_gst.gst_structure_get_int(str, "width", &m_width);
            m_gst.gst_structure_get_int(str, "height", &m_height);
            int fn = 0, fd = 0;
            if (m_gst.gst_structure_get_fraction(str, "framerate", &fn, &fd) && fd != 0)
                m_frame_rate = (double)fn / fd;
        }
        const bool hardware = find_hardware_video_decoder(m_cpu_hw_device);
        if (!hardware && m_video_memory == AVB_VIDEO_MEMORY_CPU &&
            options.hardware_policy == AVB_HARDWARE_REQUIRE) {
            set_error("GStreamer plugged no hardware video decoder for this stream.");
            m_gst.g_free(uri);
            return AVB_ERROR_OPEN_FAILED;
        }
    }
    if (m_audio_sink && !fill_audio_buffer() && m_audio_failed) {
        m_gst.g_free(uri);
        return AVB_ERROR_OPEN_FAILED;
    }

    // Codec names (uses m_audio_track, set above).
    discover_codec_names(uri);
    m_gst.g_free(uri);

    return AVB_OK;
}

avb_result AvbDecoderGStreamer::get_media_info(avb_media_info &out_info) {
    if (!m_pipeline) return AVB_ERROR_INVALID_ARGUMENT;

    out_info = {};
    out_info.backend_name = "gstreamer";
    out_info.duration_sec = m_duration;

    if (m_audio_sink) {
        out_info.audio.available    = 1;
        out_info.audio.stream_index = m_audio_track;
        out_info.audio.track_count  = m_audio_track_count > 0 ? m_audio_track_count : 1;
        out_info.audio.sample_rate  = m_out_sample_rate;
        out_info.audio.channels     = m_out_channels;
        out_info.audio.duration_sec = m_duration;
        out_info.audio.codec_name   = m_audio_codec_name.c_str();
    }
    if (m_video_sink) {
        out_info.video.available    = 1;
        out_info.video.stream_index = m_video_track;
        out_info.video.width        = m_width;
        out_info.video.height       = m_height;
        out_info.video.frame_rate   = m_frame_rate;
        out_info.video.duration_sec = m_duration;
        out_info.video.codec_name   = m_video_codec_name.c_str();
    }
    return AVB_OK;
}

avb_result AvbDecoderGStreamer::seek(double seconds) {
    if (!m_pipeline) return AVB_ERROR_INVALID_ARGUMENT;

    gint64 pos = (gint64)(seconds * GST_SECOND);
    gboolean ok = m_gst.gst_element_seek_simple(
        m_pipeline, GST_FORMAT_TIME,
        (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE), pos);
    if (!ok) {
        set_error("seek_simple failed.");
        return AVB_ERROR_SEEK_FAILED;
    }

    m_audio.clear();
    m_audio_eof = false;
    m_audio_failed = false;
    m_pipeline_failed = false;
    m_last_error.clear();
    m_seek_target = seconds;
    if (m_custom_video_decoder && m_custom_video_decoder->flush)
        m_custom_video_decoder->flush(m_custom_video_ctx);
    if (m_video_preroll_sample) {
        m_gst.gst_mini_object_unref((GstMiniObject *)m_video_preroll_sample);
        m_video_preroll_sample = nullptr;
    }
    return AVB_OK;
}

bool AvbDecoderGStreamer::fill_audio_buffer() {
    if (!m_audio_sink || m_audio_eof || m_audio_failed) return false;

    GstSample *sample = nullptr;
    avb_result result = pull_sample(m_audio_sink, sample);
    if (result != AVB_OK) {
        m_audio_eof = result == AVB_ERROR_EOF;
        m_audio_failed = result != AVB_ERROR_EOF;
        return false;
    }

    // Track the negotiated output format from the live sample, so it reflects
    // the actually-selected audio track (the preroll caps can be stale after a
    // track switch).
    GstCaps *scaps = m_gst.gst_sample_get_caps(sample);
    if (scaps) {
        GstStructure *str = m_gst.gst_caps_get_structure(scaps, 0);
        if (str) {
            m_gst.gst_structure_get_int(str, "rate", &m_out_sample_rate);
            m_gst.gst_structure_get_int(str, "channels", &m_out_channels);
        }
    }

    GstBuffer *buf = m_gst.gst_sample_get_buffer(sample);
    GstMapInfo map;
    memset(&map, 0, sizeof(map));
    if (buf && m_gst.gst_buffer_map(buf, &map, GST_MAP_READ)) {
        size_t n_floats = map.size / sizeof(float);
        const float *src = (const float *)map.data;
        // If this buffer becomes the head of an empty queue, record its PTS.
        if (m_audio.empty()) {
            m_audio.data.clear();
            m_audio.pos = 0;
            const GstClockTime t = sample_stream_time(sample, buf);
            m_audio.pts = GST_CLOCK_TIME_IS_VALID(t) ? (double)t / GST_SECOND : -1.0;
        }
        m_audio.data.insert(m_audio.data.end(), src, src + n_floats);
        m_gst.gst_buffer_unmap(buf, &map);
    } else {
        set_error("Failed to map decoded audio buffer.");
        m_audio_failed = true;
    }
    m_gst.gst_mini_object_unref((GstMiniObject *)sample);
    return !m_audio_failed;
}

int AvbDecoderGStreamer::read_audio_f32(float *dst_interleaved, int frames) {
    if (!m_audio_sink || m_out_channels <= 0) return 0;
    return m_audio.read(dst_interleaved, frames, m_out_channels, m_out_sample_rate,
                        [this] { return fill_audio_buffer(); });
}

double AvbDecoderGStreamer::audio_next_pts() {
    if (!m_audio_sink || m_out_channels <= 0) return -1.0;
    return m_audio.next_pts([this] { return fill_audio_buffer(); });
}

avb_result AvbDecoderGStreamer::read_custom_video_frame(avb_video_frame &out_frame) {
    if (!m_custom_video_decoder || !m_custom_video_ctx || !m_video_sink)
        return AVB_ERROR_STREAM_NOT_FOUND;

    while (true) {
        GstSample *sample = nullptr;
        avb_result result = pull_sample(m_video_sink, sample);
        if (result != AVB_OK) return result;

        GstBuffer *buf = m_gst.gst_sample_get_buffer(sample);
        if (!buf) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            return AVB_ERROR_DECODE_FAILED;
        }

        const GstClockTime stream_time = sample_stream_time(sample, buf);
        double pts_sec = GST_CLOCK_TIME_IS_VALID(stream_time)
            ? (double)stream_time / GST_SECOND : -1.0;
        if (m_seek_target >= 0.0 && pts_sec >= 0.0 &&
            pts_sec < m_seek_target - 1e-3) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            continue;
        }
        m_seek_target = -1.0;

        GstMapInfo map;
        memset(&map, 0, sizeof(map));
        if (!m_gst.gst_buffer_map(buf, &map, GST_MAP_READ)) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            return AVB_ERROR_DECODE_FAILED;
        }

        avb_encoded_packet packet{};
        packet.data = map.data;
        packet.size = (int)map.size;
        packet.pts_sec = pts_sec;
        packet.duration_sec = GST_BUFFER_DURATION_IS_VALID(buf)
            ? (double)GST_BUFFER_DURATION(buf) / GST_SECOND : -1.0;
        packet.keyframe = !GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
        packet.stream_index = m_video_track;
        packet.pts = GST_CLOCK_TIME_IS_VALID(stream_time) ? (int64_t)stream_time : -1;
        // The same shift as the PTS, so the two stay in one time.
        packet.dts = GST_BUFFER_DTS_IS_VALID(buf) && packet.pts >= 0
            ? (int64_t)GST_BUFFER_DTS(buf) - ((int64_t)GST_BUFFER_PTS(buf) - packet.pts)
            : -1;
        packet.duration = GST_BUFFER_DURATION_IS_VALID(buf) ? (int64_t)GST_BUFFER_DURATION(buf) : -1;
        packet.time_base_num = 1;
        packet.time_base_den = (int)GST_SECOND;

        avb_result res = m_custom_video_decoder->decode_packet(
            m_custom_video_ctx, &packet, &out_frame);
        m_gst.gst_buffer_unmap(buf, &map);
        m_gst.gst_mini_object_unref((GstMiniObject *)sample);

        if (res == AVB_OK) {
            if (out_frame.pts_sec < 0.0) out_frame.pts_sec = pts_sec;
            return AVB_OK;
        }
        if (res == AVB_ERROR_AGAIN) continue;
        return res;
    }
}

avb_result AvbDecoderGStreamer::fill_dmabuf_video_frame(
    GstSample *sample,
    GstBuffer *buf,
    GstCaps *caps,
    int w,
    int h,
    double pts_sec,
    avb_video_frame &out_frame
) {
    GstVideoMeta *meta = m_gst.gst_buffer_get_video_meta(buf);
    uint32_t drm_format = 0;
    uint64_t drm_modifier = UINT64_MAX;
    if (caps) {
        const GstStructure *s = m_gst.gst_caps_get_structure(caps, 0);
        if (s) {
            parse_gst_drm_format(
                m_gst.gst_structure_get_string(s, "drm-format"),
                drm_format, drm_modifier);
        }
    }
    guint memories = m_gst.gst_buffer_n_memory(buf);
    int want_planes = meta ? (int)meta->n_planes : (int)memories;
    if (want_planes <= 0) {
        set_error("GStreamer DMABUF frame has no planes.");
        return AVB_ERROR_DECODE_FAILED;
    }

    if (m_native_video_sample) {
        m_gst.gst_mini_object_unref((GstMiniObject *)m_native_video_sample);
        m_native_video_sample = nullptr;
    }

    out_frame = {};
    out_frame.width = w;
    out_frame.height = h;
    out_frame.format = AVB_PIXEL_FORMAT_UNKNOWN;
    out_frame.pts_sec = pts_sec;
    fill_color_metadata(caps, out_frame);
    out_frame.memory_type = AVB_VIDEO_MEMORY_EXTERNAL;
    out_frame.external_type = AVB_VIDEO_EXTERNAL_DMABUF;
    out_frame.hardware_device = m_hw_device;
    out_frame.native_handle = buf;
    out_frame.native_owner = this;
    out_frame.drm_format = drm_format;
    out_frame.native_handle_id = drm_format;
    for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;

    int planes = 0;
    for (int p = 0; p < want_planes && p < AVB_MAX_PLANES; ++p) {
        guint mem_index = memories == 1 ? 0 : (guint)p;
        GstMemory *mem = mem_index < memories
            ? m_gst.gst_buffer_peek_memory(buf, mem_index)
            : nullptr;
        if (!mem || !m_gst.gst_is_dmabuf_memory(mem)) {
            set_error("GStreamer video buffer memory is not DMABUF.");
            return AVB_ERROR_DECODE_FAILED;
        }
        out_frame.dmabuf_fd[p] = m_gst.gst_dmabuf_memory_get_fd(mem);
        if (meta) {
            out_frame.plane_offset[p] = (int)meta->offset[p];
            out_frame.plane_stride[p] = meta->stride[p];
        }
        out_frame.dmabuf_modifier[p] = drm_modifier;
        ++planes;
    }
    out_frame.plane_count = planes;
    out_frame.stride = planes > 0 ? out_frame.plane_stride[0] : 0;
    m_native_video_sample = sample;
    return AVB_OK;
}

avb_result AvbDecoderGStreamer::read_video_frame(avb_video_frame &out_frame) {
    if (m_custom_pipeline) return read_custom_video_frame(out_frame);
    if (!m_video_sink) return AVB_ERROR_STREAM_NOT_FOUND;

    while (true) {
        GstSample *sample = m_video_preroll_sample;
        m_video_preroll_sample = nullptr;
        if (!sample) {
            avb_result result = pull_sample(m_video_sink, sample);
            if (result != AVB_OK) return result;
        }

        GstBuffer *buf  = m_gst.gst_sample_get_buffer(sample);
        GstCaps   *caps = m_gst.gst_sample_get_caps(sample);
        if (!buf || !caps) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            return AVB_ERROR_DECODE_FAILED;
        }

        int w = m_width, h = m_height;
        GstStructure *str = m_gst.gst_caps_get_structure(caps, 0);
        m_gst.gst_structure_get_int(str, "width", &w);
        m_gst.gst_structure_get_int(str, "height", &h);

        // PTS (GstBuffer field is public). Drop pre-roll frames after a seek so
        // the first returned frame starts at ~seek target, matching the other
        // backends.
        double pts_sec = 0.0;
        if (const GstClockTime t = sample_stream_time(sample, buf); GST_CLOCK_TIME_IS_VALID(t))
            pts_sec = (double)t / GST_SECOND;
        if (m_seek_target >= 0.0 && pts_sec < m_seek_target - 1e-3) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            continue;
        }
        m_seek_target = -1.0;

        if (m_video_memory == AVB_VIDEO_MEMORY_BACKEND_NATIVE) {
            if (m_native_video_sample) {
                m_gst.gst_mini_object_unref((GstMiniObject *)m_native_video_sample);
                m_native_video_sample = nullptr;
            }
            m_native_video_sample = sample;
            out_frame = {};
            out_frame.width = w;
            out_frame.height = h;
            out_frame.format = m_video_format;
            out_frame.pts_sec = pts_sec;
            fill_color_metadata(caps, out_frame);
            out_frame.memory_type = AVB_VIDEO_MEMORY_BACKEND_NATIVE;
            out_frame.hardware_device = m_hw_device;
            out_frame.native_handle = buf;
            out_frame.native_owner = this;
            for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;
            return AVB_OK;
        }
        if (m_video_memory == AVB_VIDEO_MEMORY_EXTERNAL &&
            m_video_external_type == AVB_VIDEO_EXTERNAL_DMABUF) {
            avb_result res = fill_dmabuf_video_frame(
                sample, buf, caps, w, h, pts_sec, out_frame);
            if (res != AVB_OK)
                m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            return res;
        }

        // The frame is the decoder's buffer, mapped and lent until release:
        // for a hardware decoder the mapping is the readback itself, and a
        // copy made here would be one the caller repeats into its own storage.
        release_cpu_video_frame();
        GstMapInfo &map = m_cpu_video_map;
        memset(&map, 0, sizeof(map));
        if (!m_gst.gst_buffer_map(buf, &map, GST_MAP_READ)) {
            m_gst.gst_mini_object_unref((GstMiniObject *)sample);
            return AVB_ERROR_DECODE_FAILED;
        }
        m_cpu_video_sample = sample;

        // Plane layout. When the buffer carries a GstVideoMeta, honour its
        // per-plane stride/offset (decoders may use non-default strides).
        // Otherwise GStreamer raw video uses GST_ROUND_UP_4 plane strides laid
        // out tightly per output format:
        //   RGBA/BGRA: 1 plane; NV12: 2 (Y, CbCr); I420: 3 (Y, Cb, Cr).
        int    plane_count = 1;
        int    stride[AVB_MAX_PLANES] = {0, 0, 0};
        size_t off[AVB_MAX_PLANES]    = {0, 0, 0};
        size_t total = 0;

        GstVideoMeta *vmeta = m_gst.gst_buffer_get_video_meta(buf);
        if (vmeta && vmeta->n_planes > 0) {
            plane_count = (int)vmeta->n_planes;
            if (plane_count > AVB_MAX_PLANES) plane_count = AVB_MAX_PLANES;
            for (int p = 0; p < plane_count; ++p) {
                stride[p] = (int)vmeta->stride[p];
                off[p]    = (size_t)vmeta->offset[p];
            }
            total = map.size; // the offsets index into the whole buffer
        } else {
            AvbPlaneLayout layout = avb_plane_layout(m_video_format, w, h, 4);
            plane_count = layout.plane_count;
            for (int p = 0; p < plane_count; ++p) { stride[p] = layout.stride[p]; off[p] = layout.offset[p]; }
            total = layout.total;
        }
        // Plane 0 leads in every format this hands out, so it is where the
        // frame starts: a decoder that pads above it shifts everything.
        bool fits = total <= map.size;
        for (int p = 0; p < plane_count; ++p)
            fits = fits && off[p] >= off[0] && off[p] < total;
        if (!fits) {
            release_cpu_video_frame();
            set_error("GStreamer video buffer is smaller than its format.");
            return AVB_ERROR_DECODE_FAILED;
        }

        out_frame = {};
        out_frame.width       = w;
        out_frame.height      = h;
        out_frame.format      = m_video_format;
        out_frame.pts_sec     = pts_sec;
        fill_color_metadata(caps, out_frame);
        out_frame.memory_type = AVB_VIDEO_MEMORY_CPU;
        out_frame.hardware_device = m_cpu_hw_device;
        out_frame.native_owner = sample;
        out_frame.plane_count = plane_count;
        for (int p = 0; p < AVB_MAX_PLANES; ++p) out_frame.dmabuf_fd[p] = -1;
        for (int p = 0; p < plane_count; ++p) {
            out_frame.plane_data[p]   = map.data + off[p];
            out_frame.plane_stride[p] = stride[p];
            out_frame.plane_offset[p] = (int)(off[p] - off[0]);
        }
        out_frame.data      = out_frame.plane_data[0];
        out_frame.stride    = out_frame.plane_stride[0];
        out_frame.data_size = (int)(total - off[0]);
        return AVB_OK;
    }
}

void AvbDecoderGStreamer::release_video_frame(avb_video_frame &frame) {
    if (m_custom_pipeline) {
        if (m_custom_video_decoder && m_custom_video_decoder->release_frame)
            m_custom_video_decoder->release_frame(m_custom_video_ctx, &frame);
        return;
    }
    if (frame.memory_type == AVB_VIDEO_MEMORY_CPU) {
        if (frame.native_owner && frame.native_owner == m_cpu_video_sample)
            release_cpu_video_frame();
        return;
    }
    if ((frame.memory_type == AVB_VIDEO_MEMORY_BACKEND_NATIVE ||
         (frame.memory_type == AVB_VIDEO_MEMORY_EXTERNAL &&
          frame.external_type == AVB_VIDEO_EXTERNAL_DMABUF)) &&
        frame.native_owner == this && m_native_video_sample) {
        m_gst.gst_mini_object_unref((GstMiniObject *)m_native_video_sample);
        m_native_video_sample = nullptr;
    }
}
