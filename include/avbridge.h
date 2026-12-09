#pragma once

/*
 * libavbridge — a small, portable C API for decoding and encoding media across
 * platform media backends (Media Foundation, AVFoundation, GStreamer, FFmpeg).
 *
 * Conventions
 * -----------
 * - Functions returning avb_result use AVB_OK (0) for success and a negative
 *   avb_result on failure; avb_result_string() maps a code to a short name.
 * - const char* fields and getters (codec_name, backend_name, *_get_last_error)
 *   point to storage owned by the decoder/encoder and remain valid until that
 *   object is closed. Copy them if you need them to outlive it.
 * - A decoder or encoder object is NOT thread-safe: do not call into the same
 *   object from multiple threads concurrently. Distinct objects are independent.
 * - avb_decode_options_default()/avb_encode_options_default() return structs
 *   pre-filled with sensible defaults; prefer them over zero-initialisation,
 *   which (for decoding) would enable neither audio nor video.
 */

#include <stddef.h> /* size_t */
#include <stdint.h> /* int64_t, uint32_t */

#ifdef __cplusplus
extern "C" {
#endif

#define AVB_VERSION_MAJOR 0
#define AVB_VERSION_MINOR 7
#define AVB_VERSION_PATCH 0

#define AVB_MAX_NAME 64
#define AVB_MAX_ERROR 256
#define AVB_MAX_CODEC_CAPS 16
#define AVB_MAX_PIXEL_FORMAT_CAPS 16
#define AVB_MAX_VIDEO_MEMORY_CAPS 4
#define AVB_MAX_VIDEO_EXTERNAL_CAPS 8
#define AVB_MAX_HARDWARE_DEVICE_CAPS 8

#ifdef _WIN32
#  ifdef AVB_BUILDING_SHARED
#    define AVB_API __declspec(dllexport)
#  elif defined(AVB_USING_SHARED)
#    define AVB_API __declspec(dllimport)
#  else
#    define AVB_API
#  endif
#else
#  define AVB_API __attribute__((visibility("default")))
#endif

typedef enum avb_result {
    AVB_OK = 0,
    AVB_ERROR_UNKNOWN = -1,
    AVB_ERROR_INVALID_ARGUMENT = -2,
    AVB_ERROR_BACKEND_NOT_AVAILABLE = -3,
    AVB_ERROR_OPEN_FAILED = -4,
    AVB_ERROR_STREAM_NOT_FOUND = -5,
    AVB_ERROR_DECODE_FAILED = -6,
    AVB_ERROR_SEEK_FAILED = -7,
    AVB_ERROR_EOF = -8,
    AVB_ERROR_ENCODE_FAILED = -9,
    AVB_ERROR_AGAIN = -10,
} avb_result;

typedef enum avb_backend {
    AVB_BACKEND_AUTO = 0,
    AVB_BACKEND_GSTREAMER,
    AVB_BACKEND_FFMPEG,
    AVB_BACKEND_MEDIAFOUNDATION,
    AVB_BACKEND_AVFOUNDATION,
    AVB_BACKEND_COUNT,
} avb_backend;

/* Video codecs usable for encoding. AUTO selects the backend default (H.264).
 * Passing a codec that a backend/container cannot produce is an invalid
 * argument or open failure, depending on when the backend can detect it. */
typedef enum avb_video_codec {
    AVB_VIDEO_CODEC_AUTO = 0,
    AVB_VIDEO_CODEC_H264,
    AVB_VIDEO_CODEC_HEVC,
    AVB_VIDEO_CODEC_VP8,
    AVB_VIDEO_CODEC_VP9,
    AVB_VIDEO_CODEC_AV1,
    AVB_VIDEO_CODEC_HAP,
    AVB_VIDEO_CODEC_COUNT,
} avb_video_codec;

/* Audio codecs usable for encoding. AUTO selects the backend/container default
 * (AAC for MP4/MOV-style outputs). */
typedef enum avb_audio_codec {
    AVB_AUDIO_CODEC_AUTO = 0,
    AVB_AUDIO_CODEC_AAC,
    AVB_AUDIO_CODEC_OPUS,
    AVB_AUDIO_CODEC_MP3,
    AVB_AUDIO_CODEC_FLAC,
    AVB_AUDIO_CODEC_VORBIS,
    AVB_AUDIO_CODEC_PCM_S16,
    AVB_AUDIO_CODEC_PCM_F32,
    AVB_AUDIO_CODEC_COUNT,
} avb_audio_codec;

typedef enum avb_pixel_format {
    AVB_PIXEL_FORMAT_UNKNOWN = 0,
    AVB_PIXEL_FORMAT_RGBA8,    /* packed, 1 plane */
    AVB_PIXEL_FORMAT_BGRA8,    /* packed, 1 plane */
    AVB_PIXEL_FORMAT_NV12,     /* planar, 2 planes: Y, interleaved CbCr */
    AVB_PIXEL_FORMAT_I420,     /* planar, 3 planes: Y, Cb, Cr (half size) */
    AVB_PIXEL_FORMAT_BC1_RGBA, /* compressed, 4x4 blocks, 8 bytes/block */
    AVB_PIXEL_FORMAT_BC3_RGBA, /* compressed, 4x4 blocks, 16 bytes/block */
    AVB_PIXEL_FORMAT_BC4_R,    /* compressed, 4x4 blocks, 8 bytes/block */
    AVB_PIXEL_FORMAT_BC5_RG,   /* compressed, 4x4 blocks, 16 bytes/block */
    AVB_PIXEL_FORMAT_BC7_RGBA, /* compressed, 4x4 blocks, 16 bytes/block */
    /* BC3 blocks holding scaled YCoCg rather than RGBA (HAP Q). Byte-identical
     * to BC3_RGBA; what differs is the meaning of the channels, which only the
     * codec knows and only a shader (or a CPU pass) can undo. */
    AVB_PIXEL_FORMAT_BC3_YCOCG,
    /* Two compressed planes covering the same width and height (HAP Q Alpha):
     * plane 0 is BC3 scaled YCoCg, plane 1 is BC4 alpha on its own. The only
     * compressed format with plane_count 2 -- BC3's alpha channel is already
     * spent on luma, so the alpha cannot ride along in it. */
    AVB_PIXEL_FORMAT_BC3_YCOCG_BC4_A,
    /* NV12's layout in 16-bit little-endian samples with the ten significant
     * bits at the top (the low six are zero): 2 planes, Y, then interleaved
     * CbCr at half size each way. What 10-bit (HDR) video decodes to; see
     * avb_decode_options::accept_high_bit_depth_video. An elementary-stream
     * encoder takes it for HEVC Main 10 (AVB_VIDEO_PROFILE_HEVC_MAIN10). */
    AVB_PIXEL_FORMAT_P010,
} avb_pixel_format;

typedef enum avb_video_memory_type {
    /* CPU-readable planes. Decoders fill plane_data/data; encoders read them. */
    AVB_VIDEO_MEMORY_CPU = 0,
    /* Opaque object owned by a specific backend. FFmpeg uses AVFrame* and
     * GStreamer uses GstBuffer*. Consumers must know the producing backend. */
    AVB_VIDEO_MEMORY_BACKEND_NATIVE = 1,
    /* Public platform interop object or descriptor. external_type identifies
     * the exact contract carried by native_handle and/or the descriptor fields. */
    AVB_VIDEO_MEMORY_EXTERNAL = 2,
} avb_video_memory_type;

typedef enum avb_video_external_type {
    /* No external representation. Required for CPU and BACKEND_NATIVE memory. */
    AVB_VIDEO_EXTERNAL_NONE = 0,
    /* Linux DRM PRIME / DMABUF descriptors in drm_format, dmabuf_fd[],
     * plane_offset[], plane_stride[], and dmabuf_modifier[]. */
    AVB_VIDEO_EXTERNAL_DMABUF,
    /* Windows ID3D11Texture2D* in native_handle; native_handle_id is the
     * texture-array subresource index. */
    AVB_VIDEO_EXTERNAL_D3D11_TEXTURE,
    /* Apple CVPixelBufferRef in native_handle. */
    AVB_VIDEO_EXTERNAL_CVPIXEL_BUFFER,
} avb_video_external_type;

typedef enum avb_hardware_policy {
    /* Always use CPU/system-memory codec paths. AVFoundation cannot: there
     * the decoder is VideoToolbox's choice, and a frame's hardware_device says
     * what it was. */
    AVB_HARDWARE_DISABLED = 0,
    /* Prefer hardware acceleration, but keep the selected backend usable when a
     * CPU fallback exists. Requests for BACKEND_NATIVE/EXTERNAL memory may fail
     * when the selected backend cannot produce or consume that memory type.
     *
     * With CPU video memory this decodes on the GPU and reads the frames back;
     * a frame's hardware_device then names what decoded it, and stays AUTO for
     * a frame that fell back to software. */
    AVB_HARDWARE_PREFER = 1,
    /* Opening fails unless the selected backend can use hardware acceleration
     * for the requested codec, device, and memory type. */
    AVB_HARDWARE_REQUIRE = 2,
} avb_hardware_policy;

typedef enum avb_hardware_device {
    AVB_HW_DEVICE_AUTO = 0,
    AVB_HW_DEVICE_VAAPI,
    AVB_HW_DEVICE_CUDA,
    AVB_HW_DEVICE_QSV,
    AVB_HW_DEVICE_D3D11VA,
    AVB_HW_DEVICE_VIDEOTOOLBOX,
    AVB_HW_DEVICE_AMF,
    /* V4L2 stateful/stateless codecs (Raspberry Pi and other SBC SoCs). */
    AVB_HW_DEVICE_V4L2,
} avb_hardware_device;

typedef enum avb_color_range {
    AVB_COLOR_RANGE_UNKNOWN = 0,
    AVB_COLOR_RANGE_LIMITED,
    AVB_COLOR_RANGE_FULL,
} avb_color_range;

typedef enum avb_color_matrix {
    AVB_COLOR_MATRIX_UNKNOWN = 0,
    AVB_COLOR_MATRIX_BT601,
    AVB_COLOR_MATRIX_BT709,
    AVB_COLOR_MATRIX_BT2020_NCL,
} avb_color_matrix;

/* The RGB primaries a frame's colours are relative to. */
typedef enum avb_color_primaries {
    AVB_COLOR_PRIMARIES_UNKNOWN = 0,
    AVB_COLOR_PRIMARIES_BT709,
    AVB_COLOR_PRIMARIES_BT601,  /* SMPTE 170M / BT.470 BG (SD) */
    AVB_COLOR_PRIMARIES_BT2020,
} avb_color_primaries;

/* The transfer function from the signal to light. SDR covers the
 * conventional gamma curves (BT.709, BT.601, sRGB, BT.2020's); PQ is
 * SMPTE ST 2084 and HLG ARIB STD-B67, the two HDR ones. */
typedef enum avb_color_transfer {
    AVB_COLOR_TRANSFER_UNKNOWN = 0,
    AVB_COLOR_TRANSFER_SDR,
    AVB_COLOR_TRANSFER_PQ,
    AVB_COLOR_TRANSFER_HLG,
} avb_color_transfer;

/* ------------------------------------------------------------------------- *
 * Shared media types
 * ------------------------------------------------------------------------- */

#define AVB_MAX_PLANES 3

/* A video frame. Used both as decoder output and encoder input.
 *
 * Decoder output:
 * - The decoder owns all backing memory, native handles, and DMABUF fds until
 *   avb_decoder_release_video_frame().
 * - Applications may inspect or pass those handles to another avbridge encoder
 *   before release, but must not close/destroy them.
 *
 * Encoder input:
 * - For CPU memory, the caller fills width/height/format and plane_data/
 *   plane_stride for plane_count planes (data/stride alias plane 0).
 *   Strides must be positive and cover a complete row. RGBA8/BGRA8 input
 *   may instead set data/stride with plane_count == 0.
 * - For BACKEND_NATIVE/EXTERNAL input, the caller owns the handles/fds it supplies.
 *   Backends retain or duplicate what they need during avb_encoder_write_video();
 *   the caller must keep the frame valid until that call returns.
 * - pts_sec may carry a timestamp (see avb_encoder_write_video).
 *
 * For compressed block formats (BC1/BC3/BC4/BC5/BC7), plane_count is 1,
 * plane_data[0]/data points to the compressed block payload, data_size is the
 * payload byte size, and stride is the byte count for one row of 4x4 blocks. */
typedef struct avb_video_frame {
    int width;
    int height;
    avb_pixel_format format;
    double pts_sec;
    avb_video_memory_type memory_type;
    avb_video_external_type external_type;
    avb_hardware_device hardware_device;
    /* Source YUV encoding metadata. UNKNOWN means the backend/container did
     * not provide it. Consumers should choose a resolution-based fallback. */
    avb_color_range color_range;
    avb_color_matrix color_matrix;
    /* What the colours mean, for RGB and YUV frames alike. UNKNOWN as above;
     * consumers should then assume BT.709 SDR. These describe the source --
     * a backend that converts the pixels (to RGBA8, say) does not tone map
     * or change primaries, so they still apply. */
    avb_color_primaries color_primaries;
    avb_color_transfer color_transfer;

    /* Valid planes: 1 for packed (RGBA8/BGRA8), 2 for NV12/P010 (Y, CbCr),
     * 3 for I420 (Y, Cb, Cr). For CPU frames, plane_offset[p] is the byte
     * offset from data to plane_data[p]. */
    int plane_count;
    unsigned char *plane_data[AVB_MAX_PLANES];
    int plane_stride[AVB_MAX_PLANES];
    int plane_offset[AVB_MAX_PLANES];

    /* Aliases for plane 0 (packed-format convenience). data_size is the total
     * size in bytes of the backing buffer across all planes. */
    unsigned char *data;
    int stride;
    int data_size;

    /* Opaque backend-native or typed external handle. native_owner is an
     * opaque decoder-side frame lease used for lifetime tracking; applications
     * must preserve it until release and should leave it NULL for input. */
    void *native_handle;
    uint64_t native_handle_id;
    void *native_owner;
    /* AVB_VIDEO_EXTERNAL_DMABUF metadata. drm_format is a DRM fourcc for the
     * full image; modifier values are per plane/fd object. */
    uint32_t drm_format;
    int dmabuf_fd[AVB_MAX_PLANES];
    uint64_t dmabuf_modifier[AVB_MAX_PLANES];
} avb_video_frame;

typedef struct avb_audio_info {
    int available;
    int stream_index;
    int track_count; /* number of selectable audio tracks in the container
                      * (>=1 when audio is available); pick one with
                      * avb_decode_options::audio_stream_index */
    int sample_rate;
    int channels;
    double duration_sec;
    const char *codec_name; /* source codec, e.g. "aac" (valid until close) */
} avb_audio_info;

typedef struct avb_video_info {
    int available;
    int stream_index;
    int width;
    int height;
    double frame_rate;
    double duration_sec;
    const char *codec_name; /* source codec, e.g. "h264" (valid until close) */
} avb_video_info;

typedef struct avb_media_info {
    const char *backend_name;
    double duration_sec;
    avb_audio_info audio;
    avb_video_info video;
} avb_media_info;

typedef struct avb_probe_audio_info {
    int available;
    int stream_index;
    int track_count;
    int sample_rate;
    int channels;
    double duration_sec;
    char codec_name[AVB_MAX_NAME];
} avb_probe_audio_info;

typedef struct avb_probe_video_info {
    int available;
    int stream_index;
    int width;
    int height;
    double frame_rate;
    double duration_sec;
    char codec_name[AVB_MAX_NAME];
} avb_probe_video_info;

typedef struct avb_media_probe {
    avb_result result;
    char error[AVB_MAX_ERROR];
    char backend_name[AVB_MAX_NAME];
    double duration_sec;
    avb_probe_audio_info audio;
    avb_probe_video_info video;
} avb_media_probe;

/* ------------------------------------------------------------------------- *
 * Configuration
 * ------------------------------------------------------------------------- */

typedef struct avb_decode_options {
    avb_backend backend;
    /* Indices follow the backend's numbering: FFmpeg uses container stream
     * indices; GStreamer uses separate zero-based audio and video track lists. */
    int audio_stream_index; /* -1 = auto/default */
    int video_stream_index; /* -1 = auto/default */
    int enable_audio;
    int enable_video;
    /* Desired decoded video pixel format. AVB_PIXEL_FORMAT_UNKNOWN (0) selects
     * the backend default (BGRA8). */
    avb_pixel_format video_format;
    /* Desired decoded video memory.
     *
     * CPU: backend returns CPU-readable plane_data.
     * BACKEND_NATIVE: backend returns an opaque backend-specific object.
     * EXTERNAL: backend returns the representation selected by
     * video_external_type.
     *
     * Requesting BACKEND_NATIVE or EXTERNAL implies a hardware-capable path.
     * Use hardware_policy=REQUIRE when fallback would be a bug for the caller.
     * External representations are not synthesized from CPU frames. */
    avb_video_memory_type video_memory;
    avb_video_external_type video_external_type;
    avb_hardware_policy hardware_policy;
    avb_hardware_device hardware_device;
    /* Desired decoded audio output format. 0 = keep the source value.
     * avb_decoder_read_audio_f32 produces interleaved float at this
     * rate/channel count, and avb_audio_info reports the effective values. */
    int audio_sample_rate;
    int audio_channels;
    /* 1 = allow registered custom video decoders to handle matching video
     * streams before the backend's built-in video decoder is opened. */
    int enable_custom_video_decoders;
    /* 1 = the caller can accept decoded frames in a block-compressed format
     * (BC1/BC3/BC4/BC5/BC7), whatever video_format asked for. Custom decoders
     * for GPU-ready codecs such as HAP produce those blocks, so this is what
     * lets one be selected without the caller naming a specific compressed
     * video_format up front -- the codec is only known once the file is open.
     * Leaving it 0 keeps the guarantee that frames arrive in video_format. */
    int accept_compressed_video;
    /* 1 = with video_format NV12, a source of more than eight bits a sample
     * (10-bit HEVC, AV1, VP9 -- HDR video) arrives as P010 instead, keeping
     * its precision; an 8-bit one is still NV12. Backends that cannot produce
     * P010 keep delivering NV12, so check each frame's format. 0 keeps the
     * guarantee that frames arrive in video_format. */
    int accept_high_bit_depth_video;
    /* Optional device context for decoded hardware/external frames.
     * Media Foundation interprets this as ID3D11Device*. The caller retains
     * ownership; the decoder takes its own reference while open. */
    void *hardware_context;
} avb_decode_options;

typedef struct avb_decoder_validation {
    int ok;                         /* 1 when this option shape is supported. */
    avb_result result;              /* AVB_OK when ok, otherwise the suggested failure code. */
    avb_backend backend;            /* Resolved backend (AUTO expanded when possible). */
    const char *backend_name;       /* Static string; NULL only for invalid backend values. */
    avb_video_memory_type video_memory;
    avb_video_external_type video_external_type;
    avb_hardware_policy hardware_policy;
    avb_hardware_device hardware_device;
    const char *message;            /* Static human-readable validation result. */
} avb_decoder_validation;

typedef struct avb_decoder_capabilities {
    avb_result result;              /* AVB_OK when capabilities are usable. */
    avb_backend backend;            /* Resolved backend (AUTO expanded when possible). */
    const char *backend_name;       /* Static string; NULL only for invalid backend values. */
    const char *container_name;     /* Static string inferred from path, or "any". */
    int can_decode_video;
    int can_decode_audio;
    int video_codec_count;
    avb_video_codec video_codecs[AVB_MAX_CODEC_CAPS];
    int audio_codec_count;
    avb_audio_codec audio_codecs[AVB_MAX_CODEC_CAPS];
    int pixel_format_count;
    avb_pixel_format pixel_formats[AVB_MAX_PIXEL_FORMAT_CAPS];
    int video_memory_count;
    avb_video_memory_type video_memory[AVB_MAX_VIDEO_MEMORY_CAPS];
    int video_external_type_count;
    avb_video_external_type video_external_types[AVB_MAX_VIDEO_EXTERNAL_CAPS];
    int hardware_device_count;
    avb_hardware_device hardware_devices[AVB_MAX_HARDWARE_DEVICE_CAPS];
    const char *message;            /* Static human-readable capability summary. */
} avb_decoder_capabilities;

typedef struct avb_io_callbacks {
    /* Read up to `size` bytes into `buf`. Return the number of bytes read,
     * 0 at end of stream, or a negative value on error. Required. */
    int (*read)(void *user, unsigned char *buf, int size);
    /* Seek to `offset` relative to `whence` (SEEK_SET/SEEK_CUR/SEEK_END from
     * <stdio.h>). Return the new absolute offset, or a negative value on error.
     * May be NULL for a non-seekable source (seeking and duration are then
     * limited, and some backends fall back to buffering the whole stream). */
    long long (*seek)(void *user, long long offset, int whence);
    /* Total size in bytes, or a negative value if unknown. May be NULL. */
    long long (*size)(void *user);
} avb_io_callbacks;

typedef struct avb_video_encode_params {
    int enable;
    int width;
    int height;
    double frame_rate;             /* used to derive PTS when none is given */
    avb_video_codec codec;         /* AUTO -> H.264; or H264/HEVC/VP8/VP9/AV1/HAP */
    int bitrate;                   /* bits/sec, 0 = backend default */
    avb_pixel_format input_format; /* format of frames passed to write_video */
    /* Expected memory for frames passed to avb_encoder_write_video.
     *
     * CPU input can be encoded by software or uploaded to a hardware encoder
     * when hardware_policy requests one. BACKEND_NATIVE and EXTERNAL input
     * require a compatible hardware encoder path; backend/device mismatches
     * are reported as open/write failures rather than hidden CPU readbacks. */
    avb_video_memory_type input_memory;
    avb_video_external_type input_external_type;
    avb_hardware_policy hardware_policy;
    avb_hardware_device hardware_device;
    /* Optional device context used to establish hardware
     * interop before the first frame is submitted. For Media Foundation
     * D3D11 native MP4/MOV input this is an ID3D11Device*. The caller retains
     * ownership; the backend takes its own reference while the encoder is open. */
    void *hardware_context;
} avb_video_encode_params;

typedef struct avb_audio_encode_params {
    int enable;
    int sample_rate;
    int channels;
    avb_audio_codec codec;       /* AUTO -> AAC; or AAC/OPUS/MP3/FLAC/VORBIS/PCM */
    int bitrate;                 /* bits/sec, 0 = backend default */
} avb_audio_encode_params;

typedef struct avb_encode_options {
    avb_backend backend;
    avb_video_encode_params video;
    avb_audio_encode_params audio;
} avb_encode_options;

typedef struct avb_encoder_validation {
    int ok;                       /* 1 when this option shape is supported. */
    avb_result result;            /* AVB_OK when ok, otherwise the suggested failure code. */
    avb_backend backend;          /* Resolved backend (AUTO expanded when possible). */
    const char *backend_name;     /* Static string; NULL only for invalid backend values. */
    const char *container_name;   /* Static string inferred from path, e.g. "mp4". */
    avb_video_codec video_codec;  /* Resolved video codec (AUTO expanded when possible). */
    avb_audio_codec audio_codec;  /* Resolved audio codec (AUTO expanded when possible). */
    const char *video_codec_name; /* Static string for video_codec. */
    const char *audio_codec_name; /* Static string for audio_codec. */
    const char *message;          /* Static human-readable validation result. */
} avb_encoder_validation;

typedef struct avb_encoder_capabilities {
    avb_result result;            /* AVB_OK when capabilities are usable. */
    avb_backend backend;          /* Resolved backend (AUTO expanded when possible). */
    const char *backend_name;     /* Static string; NULL only for invalid backend values. */
    const char *container_name;   /* Static string inferred from path, or "any". */
    int can_encode_video;
    int can_encode_audio;
    int video_codec_count;
    avb_video_codec video_codecs[AVB_MAX_CODEC_CAPS];
    int audio_codec_count;
    avb_audio_codec audio_codecs[AVB_MAX_CODEC_CAPS];
    int video_memory_count;
    avb_video_memory_type video_memory[AVB_MAX_VIDEO_MEMORY_CAPS];
    int video_external_type_count;
    avb_video_external_type video_external_types[AVB_MAX_VIDEO_EXTERNAL_CAPS];
    int hardware_device_count;
    avb_hardware_device hardware_devices[AVB_MAX_HARDWARE_DEVICE_CAPS];
    const char *message;          /* Static human-readable capability summary. */
} avb_encoder_capabilities;

/* ------------------------------------------------------------------------- *
 * Custom video codec plugins
 * ------------------------------------------------------------------------- */

typedef struct avb_video_stream_info {
    int stream_index;
    int width;
    int height;
    double frame_rate;
    double duration_sec;
    const char *codec_name;
    uint32_t codec_tag; /* Container fourcc when available, e.g. 'Hap1'. */
    const unsigned char *extradata;
    int extradata_size;
    int time_base_num;
    int time_base_den;
} avb_video_stream_info;

/* FFmpeg/GStreamer custom encoder packet timing:
 * Nonnegative pts/dts/duration are ticks in the packet's positive time base;
 * if absent, the encoded stream's time base (or inverse frame rate) is used.
 * Set unused tick fields to -1. PTS then falls back to pts_sec, followed by
 * the input frame timestamp; DTS falls back to PTS. Duration falls back to
 * positive duration_sec, followed by one configured frame interval.
 * Flush packets without PTS use the next frame-count timestamp. */

typedef struct avb_encoded_packet {
    const unsigned char *data;
    int size;
    double pts_sec;
    double duration_sec;
    int keyframe;
    int stream_index;
    int64_t pts;
    int64_t dts;
    int64_t duration;
    int time_base_num;
    int time_base_den;
} avb_encoded_packet;

typedef struct avb_video_decoder_plugin {
    size_t struct_size; /* Set to sizeof(avb_video_decoder_plugin). */
    const char *name;
    int (*can_decode)(const avb_video_stream_info *stream,
                      const avb_decode_options *options);
    avb_result (*open)(void **out_ctx,
                       const avb_video_stream_info *stream,
                       const avb_decode_options *options);
    avb_result (*decode_packet)(void *ctx,
                                const avb_encoded_packet *packet,
                                avb_video_frame *out_frame);
    void (*release_frame)(void *ctx, avb_video_frame *frame);
    void (*flush)(void *ctx);
    void (*close)(void *ctx);
} avb_video_decoder_plugin;

typedef struct avb_video_encode_info {
    int width;
    int height;
    double frame_rate;
    avb_pixel_format input_format;
    avb_video_memory_type input_memory;
    avb_video_external_type input_external_type;
    avb_video_codec codec;
    int bitrate;
} avb_video_encode_info;

typedef struct avb_encoded_video_stream {
    avb_video_codec codec;
    uint32_t codec_tag; /* Container fourcc when available, e.g. 'Hap1'. */
    const char *codec_name;
    const char *gst_caps; /* Optional encoded caps for GStreamer appsrc. */
    const unsigned char *extradata;
    int extradata_size;
    int time_base_num;
    int time_base_den;
} avb_encoded_video_stream;

typedef struct avb_video_encoder_plugin {
    size_t struct_size; /* Set to sizeof(avb_video_encoder_plugin). */
    const char *name;
    int (*can_encode)(const avb_video_encode_info *info);
    avb_result (*open)(void **out_ctx,
                       const avb_video_encode_info *info,
                       avb_encoded_video_stream *out_stream);
    avb_result (*encode_frame)(void *ctx,
                               const avb_video_frame *frame,
                               double pts_sec,
                               avb_encoded_packet *out_packet);
    avb_result (*flush)(void *ctx, avb_encoded_packet *out_packet);
    void (*release_packet)(void *ctx, avb_encoded_packet *packet);
    void (*close)(void *ctx);
} avb_video_encoder_plugin;

/* Register a process-wide custom video decoder. The plugin struct and any
 * callback targets it references must remain valid until unregistered. The
 * first registered plugin whose can_decode() returns non-zero handles a stream.
 * Custom video decoders are used by backends that can expose compressed video
 * packets while still supplying demuxing and regular audio decoding. Do not
 * unregister a plugin while any decoder using it may still be open. */
AVB_API avb_result avb_register_video_decoder(
    const avb_video_decoder_plugin *plugin
);

AVB_API avb_result avb_unregister_video_decoder(
    const avb_video_decoder_plugin *plugin
);

/* Register a process-wide custom video encoder. When a video encode request is
 * matched by can_encode(), capable backends use the plugin for video
 * compression and still mux audio through their native encoders. Do not
 * unregister a plugin while any encoder using it may still be open. */
AVB_API avb_result avb_register_video_encoder(
    const avb_video_encoder_plugin *plugin
);

AVB_API avb_result avb_unregister_video_encoder(
    const avb_video_encoder_plugin *plugin
);

/* ------------------------------------------------------------------------- *
 * Library introspection
 * ------------------------------------------------------------------------- */

/* "MAJOR.MINOR.PATCH" of the library build. */
AVB_API const char *avb_version_string(void);

/* Short, stable name for a backend ("auto", "gstreamer", "ffmpeg",
 * "mediafoundation", "avfoundation"), or NULL for an out-of-range value. */
AVB_API const char *avb_backend_name(avb_backend backend);

/* Parse a backend name (case-sensitive, as returned by avb_backend_name) into
 * *out. Returns AVB_ERROR_INVALID_ARGUMENT for an unknown name. */
AVB_API avb_result avb_backend_from_name(const char *name, avb_backend *out);

/* 1 if `backend` is compiled into this build (so it can be selected), else 0.
 * This reflects build configuration, not whether the backend's runtime
 * libraries are installed — that is only known once you open a file. AUTO
 * reports whether this platform has any default backend. */
AVB_API int avb_backend_is_available(avb_backend backend);

/* Short name for a result code, e.g. "AVB_ERROR_EOF". Never NULL. */
AVB_API const char *avb_result_string(avb_result result);

/* Short codec names ("h264", "opus", "pcm_s16", ...), or NULL for an
 * out-of-range value. */
AVB_API const char *avb_video_codec_name(avb_video_codec codec);
AVB_API const char *avb_audio_codec_name(avb_audio_codec codec);

/* Parse short codec names returned by the *_codec_name functions. */
AVB_API avb_result avb_video_codec_from_name(const char *name, avb_video_codec *out);
AVB_API avb_result avb_audio_codec_from_name(const char *name, avb_audio_codec *out);

/* ------------------------------------------------------------------------- *
 * Decoding
 * ------------------------------------------------------------------------- */

typedef struct avb_decoder avb_decoder;

/* Sensible defaults: AUTO backend, both audio and video enabled, default
 * stream selection and formats. Prefer this over zero-initialisation. */
AVB_API avb_decode_options avb_decode_options_default(void);

/* Validate decode option shape without opening input media. This checks public
 * option invariants and known static backend constraints. It does not inspect
 * the file or prove that a stream index, codec, runtime library, or hardware
 * device exists.
 *
 * `options` may be NULL, in which case defaults are validated. Returns AVB_OK
 * when validation itself ran and fills `out`; inspect out->ok or out->result
 * for support. */
AVB_API avb_result avb_decoder_validate_options(
    const avb_decode_options *options,
    avb_decoder_validation *out
);

/* Query static decoder capabilities for a backend and optional input path.
 * When `path` is non-NULL/non-empty, codec lists are filtered by the inferred
 * container. When `path` is NULL/empty, the lists describe the backend's broad
 * static capability surface. This does not inspect media streams, prove runtime
 * libraries or hardware devices, or enumerate registered custom decoders.
 *
 * Returns AVB_OK when the query itself ran and fills `out`; inspect out->result
 * before using the lists. */
AVB_API avb_result avb_decoder_query_capabilities(
    avb_backend backend,
    const char *path,
    avb_decoder_capabilities *out
);

/* Query decoder capabilities backed by the current runtime environment.
 * This has the same shape as avb_decoder_query_capabilities(), but filters the
 * lists to codecs/devices that can be found in the loaded runtime backend
 * (FFmpeg libraries, GStreamer elements/plugins, or platform runtime such as
 * Media Foundation Transform registrations on Windows).
 *
 * It still does not inspect a concrete media stream; use avb_probe_media for
 * source-specific stream information. Returns AVB_OK when the probe itself ran
 * and fills `out`; inspect out->result before using the lists. */
AVB_API avb_result avb_decoder_probe_runtime_capabilities(
    avb_backend backend,
    const char *path,
    avb_decoder_capabilities *out
);

/* Open `path` for decoding. options may be NULL (uses the defaults above).
 * On failure a non-NULL *out_dec is still returned so the caller can read
 * avb_decoder_get_last_error(); it must still be released with
 * avb_decoder_close(). */
AVB_API avb_result avb_decoder_open(
    avb_decoder **out_dec,
    const char *path,
    const avb_decode_options *options
);

/* Open a custom I/O source for decoding. `cb` and `user` (and any data they
 * reference) must remain valid until avb_decoder_close. Backends that cannot
 * consume callbacks natively buffer the stream into a temporary file first; the
 * FFmpeg backend reads through the callbacks directly. */
AVB_API avb_result avb_decoder_open_io(
    avb_decoder **out_dec,
    const avb_io_callbacks *cb,
    void *user,
    const avb_decode_options *options
);

/* Open an in-memory media buffer for decoding. `data` is NOT copied: it must
 * remain valid until avb_decoder_close. Convenience wrapper over
 * avb_decoder_open_io. */
AVB_API avb_result avb_decoder_open_memory(
    avb_decoder **out_dec,
    const void *data,
    size_t size,
    const avb_decode_options *options
);

AVB_API avb_result avb_decoder_get_media_info(
    avb_decoder *dec,
    avb_media_info *out_info
);

/* Open enough of `path` to report container/stream metadata, then close it.
 * Unlike avb_media_info, all strings in avb_media_probe are owned by the output
 * struct and remain valid after this call returns. `options` may be NULL.
 *
 * On failure, out_probe is still filled with result/error when possible. */
AVB_API avb_result avb_probe_media(
    const char *path,
    const avb_decode_options *options,
    avb_media_probe *out_probe
);

/* Seek both the audio and video streams to ~`seconds`. The decoders are
 * flushed; the next video frame returned starts at or just after the target
 * (frames between the preceding keyframe and the target are dropped), and audio
 * resumes at approximately the target. Exact frame-accurate seeking is not
 * guaranteed.
 *
 * If `out_landed_sec` is non-NULL it receives the requested time clamped to
 * [0, duration]; the *exact* landing time is reported by the pts of the next
 * decoded video frame (or out_first_pts of the next audio read). */
AVB_API avb_result avb_decoder_seek(
    avb_decoder *dec,
    double seconds,
    double *out_landed_sec
);

/* Reading both streams: when a decoder has audio AND video enabled, read the two
 * streams roughly interleaved (as a player does). Draining one stream to EOF
 * while never reading the other is NOT supported — a backend may bound its
 * internal decoded-frame buffering and deadlock. For bulk per-stream decoding
 * (e.g. dump all audio, or all video), open a decoder with only that stream
 * enabled. */

/* Read up to `frames` interleaved float frames. Returns the number of frames
 * written, or 0 at end of stream / when no audio track is present (use
 * avb_decoder_audio_at_eof / avb_media_info.audio.available to distinguish).
 * A read failure also returns 0 (or a partial block already decoded); inspect
 * avb_decoder_get_last_error for details. FFmpeg, GStreamer, Media Foundation,
 * and AVFoundation do not set audio_at_eof for a read failure. A successful seek
 * clears their read error.
 *
 * If `out_first_pts` is non-NULL it receives the presentation time (seconds) of
 * the first sample in this block, or a negative value if unknown (some backends
 * do not report audio timestamps). */
AVB_API int avb_decoder_read_audio_f32(
    avb_decoder *dec,
    float *dst_interleaved,
    int frames,
    double *out_first_pts
);

/* 1 if an audio track exists and has been fully consumed (the last
 * read_audio_f32 returned 0 because of end of stream), else 0. Returns 0 when
 * there is no audio track at all (check avb_media_info.audio.available for
 * that). Reset by avb_decoder_seek. */
AVB_API int avb_decoder_audio_at_eof(
    avb_decoder *dec
);

/* Read the next video frame. Returns AVB_ERROR_EOF at end of stream. A returned
 * frame must be released with avb_decoder_release_video_frame. */
AVB_API avb_result avb_decoder_read_video_frame(
    avb_decoder *dec,
    avb_video_frame *out_frame
);

AVB_API void avb_decoder_release_video_frame(
    avb_decoder *dec,
    avb_video_frame *frame
);

AVB_API const char *avb_decoder_get_last_error(
    avb_decoder *dec
);

AVB_API void avb_decoder_close(
    avb_decoder *dec
);

/* ------------------------------------------------------------------------- *
 * Encoding
 * ------------------------------------------------------------------------- */

typedef struct avb_encoder avb_encoder;

/* Defaults: AUTO backend, both tracks disabled (enable + fill the ones you
 * want), codecs AUTO. */
AVB_API avb_encode_options avb_encode_options_default(void);

/* Validate the backend/container/codec shape of an encode request without
 * opening the output. This checks public option invariants and known static
 * backend/container compatibility. It does not prove runtime libraries,
 * installed GStreamer elements, FFmpeg encoder availability, or hardware
 * devices; avb_encoder_open can still fail for those dynamic conditions.
 *
 * Returns AVB_OK when validation itself ran and fills `out`. Inspect out->ok or
 * out->result for support. Returns AVB_ERROR_INVALID_ARGUMENT only when the
 * validation call is malformed (NULL path/options/out). */
AVB_API avb_result avb_encoder_validate_options(
    const char *path,
    const avb_encode_options *options,
    avb_encoder_validation *out
);

/* Query static encoder capabilities for a backend and optional output path.
 * When `path` is non-NULL/non-empty, codec lists are filtered by the inferred
 * container. When `path` is NULL/empty, the lists describe the backend's broad
 * static capability surface. This does not prove runtime libraries, installed
 * GStreamer elements, FFmpeg encoder availability, registered custom encoders,
 * or hardware device availability.
 *
 * Returns AVB_OK when the query itself ran and fills `out`; inspect out->result
 * before using the lists. */
AVB_API avb_result avb_encoder_query_capabilities(
    avb_backend backend,
    const char *path,
    avb_encoder_capabilities *out
);

/* Query encoder capabilities backed by the current runtime environment.
 * This has the same shape as avb_encoder_query_capabilities(), but filters the
 * lists to codecs/devices that can be found in the loaded runtime backend
 * (FFmpeg libraries, GStreamer elements/plugins, or platform runtime such as
 * Media Foundation Transform registrations on Windows).
 *
 * It does not prove that a specific resolution, bitrate, or device accepts a
 * full encode session; avb_encoder_open remains the final authority. Returns
 * AVB_OK when the probe itself ran and fills `out`; inspect out->result before
 * using the lists. */
AVB_API avb_result avb_encoder_probe_runtime_capabilities(
    avb_backend backend,
    const char *path,
    avb_encoder_capabilities *out
);

/* Open an encoder writing to `path`; the container is inferred from the file
 * extension (.mp4/.mov/.m4a, and .webm/.mkv where the backend supports it).
 * When both audio and video are enabled, feed the two tracks roughly
 * interleaved in increasing-PTS order (the standard muxer contract); writing
 * one track far ahead of the other may fail rather than buffer unboundedly.
 *
 * On failure a non-NULL *out_enc is still returned so the caller can read
 * avb_encoder_get_last_error(); it must still be released with
 * avb_encoder_close(). */
AVB_API avb_result avb_encoder_open(
    avb_encoder **out_enc,
    const char *path,
    const avb_encode_options *options
);

/* Encode one video frame. The presentation timestamp is resolved in this order:
 *   1. the `pts_sec` argument, if >= 0;
 *   2. otherwise frame->pts_sec, if >= 0 (so decoded frames pass through);
 *   3. otherwise it is derived from the configured frame_rate and frame count.
 * frame->format must match avb_video_encode_params::input_format. */
AVB_API avb_result avb_encoder_write_video(
    avb_encoder *enc,
    const avb_video_frame *frame,
    double pts_sec
);

/* Encode interleaved float audio at the configured sample_rate/channels.
 * Timestamps are derived from the running sample count. */
AVB_API avb_result avb_encoder_write_audio_f32(
    avb_encoder *enc,
    const float *src_interleaved,
    int frames
);

/* Flush encoders and finalize the container. After this call, including on
 * failure, only avb_encoder_get_last_error and avb_encoder_close are valid.
 * Further write/finish calls return AVB_ERROR_INVALID_ARGUMENT. */
AVB_API avb_result avb_encoder_finish(
    avb_encoder *enc
);

AVB_API const char *avb_encoder_get_last_error(
    avb_encoder *enc
);

AVB_API void avb_encoder_close(
    avb_encoder *enc
);

/* ------------------------------------------------------------------------- *
 * Elementary streams
 *
 * Encode frames into codec packets, or decode codec packets into frames,
 * without a container. This is what network transports (RTP/WebRTC, HLS
 * segmenters, RTSP, RTMP) need: they packetize or mux the packets themselves.
 *
 * Each object carries exactly one track (video or audio). The model is
 * send/receive: send input, then call receive until it returns
 * AVB_ERROR_AGAIN. Output can lag input (hardware encoders are asynchronous,
 * B-frames reorder), so a send does not imply a packet is ready.
 *
 * Video timestamps use a 1/90000 time base, audio a 1/sample_rate one, in
 * the packets' pts/dts/duration ticks; pts_sec/duration_sec carry the same
 * values in seconds. Encoded audio follows the input timeline, so where the
 * backend reports its priming (encoder_delay) the first packets start before
 * the first input sample, at negative or earlier timestamps.
 * ------------------------------------------------------------------------- */

/* How H.264/HEVC NAL units are framed inside a packet. VP8/VP9/AV1/AAC/Opus
 * packets are always passed as the codec's raw frame. */
typedef enum avb_bitstream_format {
    /* Encoder output: Annex-B. Decoder input: detected per packet (a leading
     * start code means Annex-B, anything else 4-byte length prefixes, or the
     * NAL length size declared by avcC/hvcC extradata). */
    AVB_BITSTREAM_AUTO = 0,
    AVB_BITSTREAM_ANNEXB,          /* 00 00 00 01 start codes */
    AVB_BITSTREAM_LENGTH_PREFIXED, /* 4-byte big-endian NAL lengths (avcC/hvcC style) */
} avb_bitstream_format;

typedef enum avb_rate_control {
    AVB_RATE_CONTROL_AUTO = 0,
    AVB_RATE_CONTROL_CBR,
    AVB_RATE_CONTROL_VBR, /* peak limited by max_bitrate when it is set */
} avb_rate_control;

typedef enum avb_video_profile {
    AVB_VIDEO_PROFILE_AUTO = 0,
    AVB_VIDEO_PROFILE_H264_CONSTRAINED_BASELINE, /* WebRTC's mandatory profile */
    AVB_VIDEO_PROFILE_H264_BASELINE,
    AVB_VIDEO_PROFILE_H264_MAIN,
    AVB_VIDEO_PROFILE_H264_HIGH,
    AVB_VIDEO_PROFILE_HEVC_MAIN,
    /* 10-bit 4:2:0, from P010 input: what HDR10 and HLG video are coded in.
     * Media Foundation and FFmpeg only. */
    AVB_VIDEO_PROFILE_HEVC_MAIN10,
} avb_video_profile;

/* An HDR stream's mastering display (SMPTE ST 2086) and content light
 * levels (CTA-861.3). HEVC carries them as SEI messages (mastering display
 * colour volume, content light level information) on every keyframe; a flag
 * of 0 leaves its message out. */
typedef struct avb_hdr_metadata {
    int has_mastering_display;
    /* CIE 1931 xy of the display's red, green and blue primaries and its
     * white point. */
    double red_x, red_y, green_x, green_y, blue_x, blue_y;
    double white_x, white_y;
    double max_luminance; /* cd/m2 */
    double min_luminance; /* cd/m2 */
    int has_content_light_level;
    int max_content_light_level;       /* MaxCLL, cd/m2 */
    int max_frame_average_light_level; /* MaxFALL, cd/m2 */
} avb_hdr_metadata;

typedef struct avb_video_stream_encode_params {
    avb_backend backend;
    /* Size, codec, input memory and hardware selection, as for file encoding.
     * `enable` is ignored. bitrate 0 selects 2 Mbps. */
    avb_video_encode_params video;
    avb_video_profile profile;
    int gop_size;              /* frames between IDR frames, 0 = backend default */
    int max_b_frames;          /* 0 = none, -1 = backend default */
    /* 1 = no lookahead and no reordering: each frame is emitted as soon as it
     * is encoded (implies max_b_frames = 0). */
    int low_latency;
    avb_rate_control rate_control;
    int max_bitrate;           /* bits/sec peak for VBR, 0 = unset */
    /* 1 = every IDR carries the parameter sets (VPS/SPS/PPS) in-band, added
     * by avbridge when the encoder leaves them out, so that a receiver that
     * joins mid-stream can start at any keyframe. */
    int repeat_parameter_sets;
    avb_bitstream_format bitstream;
    /* What the input's colours mean, written into the stream's video
     * signal description (H.264/HEVC VUI) so a player shows them as meant.
     * UNKNOWN leaves the backend's own choice: BT.709 for HD sizes and
     * BT.601 below, SDR, limited range -- what 8-bit RGB input is converted
     * with. YUV input (NV12, I420, P010) is taken as already in this matrix
     * and range; RGB input is converted with color_matrix where it is
     * BT.709 or BT.601. HDR is HEVC Main 10 from P010: BT.2020 primaries
     * and matrix with the PQ or HLG transfer. */
    avb_color_primaries color_primaries;
    avb_color_transfer color_transfer;
    avb_color_matrix color_matrix;
    avb_color_range color_range;
    /* HEVC only: sent as SEI on every keyframe. */
    avb_hdr_metadata hdr;
} avb_video_stream_encode_params;

typedef struct avb_audio_stream_encode_params {
    avb_backend backend;
    /* Rate, channels and codec (AUTO = AAC). `enable` is ignored. */
    avb_audio_encode_params audio;
} avb_audio_stream_encode_params;

/* What a stream encoder produces or a stream decoder currently outputs. */
typedef struct avb_stream_info {
    int is_video;
    avb_backend backend;
    const char *backend_name;     /* static string */
    const char *codec_name;       /* static string, e.g. "h264", "aac" */
    avb_video_codec video_codec;
    avb_audio_codec audio_codec;
    int width;                    /* decoder: size of the last frame, 0 before */
    int height;
    double frame_rate;
    int sample_rate;              /* decoder: of the decoded audio, 0 before */
    int channels;
    /* Audio samples the encoder adds before the first input sample (AAC
     * priming, Opus pre-skip), 0 when the backend does not report it. A muxer
     * writes it as an edit list or pre-skip. */
    int encoder_delay;
    avb_bitstream_format bitstream; /* resolved packet framing (video H.264/HEVC) */
    /* Codec configuration: avcC/hvcC for H.264/HEVC (available once the
     * first keyframe has been received), AudioSpecificConfig for AAC,
     * OpusHead for Opus. NULL/0 when not known yet. Valid until the next
     * call on the same object. */
    const unsigned char *extradata;
    int extradata_size;
    int time_base_num;
    int time_base_den;
    /* Hardware the codec runs on, AUTO for software or unknown. */
    avb_hardware_device hardware_device;
} avb_stream_info;

typedef struct avb_stream_encoder avb_stream_encoder;

AVB_API avb_video_stream_encode_params avb_video_stream_encode_params_default(void);
AVB_API avb_audio_stream_encode_params avb_audio_stream_encode_params_default(void);

/* On failure a non-NULL *out is still returned so the caller can read
 * avb_stream_encoder_get_last_error(); release it with avb_stream_encoder_close. */
AVB_API avb_result avb_stream_encoder_open_video(
    avb_stream_encoder **out,
    const avb_video_stream_encode_params *params
);

AVB_API avb_result avb_stream_encoder_open_audio(
    avb_stream_encoder **out,
    const avb_audio_stream_encode_params *params
);

AVB_API avb_result avb_stream_encoder_get_info(
    avb_stream_encoder *enc,
    avb_stream_info *out
);

/* Timestamp order as avb_encoder_write_video: the argument, then
 * frame->pts_sec, then the frame count over frame_rate. Timestamps must
 * increase. */
AVB_API avb_result avb_stream_encoder_send_video(
    avb_stream_encoder *enc,
    const avb_video_frame *frame,
    double pts_sec
);

/* Interleaved float samples. The first call's pts_sec (0 when negative) is
 * the stream's start; later timestamps follow from the running sample count
 * and their pts_sec is ignored. */
AVB_API avb_result avb_stream_encoder_send_audio_f32(
    avb_stream_encoder *enc,
    const float *src_interleaved,
    int frames,
    double pts_sec
);

/* AVB_OK fills *out; its data stays valid until the next receive, flush or
 * close. AVB_ERROR_AGAIN: nothing ready yet. AVB_ERROR_EOF: flushed and
 * fully drained. */
AVB_API avb_result avb_stream_encoder_receive_packet(
    avb_stream_encoder *enc,
    avb_encoded_packet *out
);

/* The next video frame sent is encoded as an IDR frame (e.g. on an RTCP PLI). */
AVB_API avb_result avb_stream_encoder_request_keyframe(
    avb_stream_encoder *enc
);

/* Change the target bitrate while encoding (congestion control). Fails when
 * the backend's encoder cannot be reconfigured live. */
AVB_API avb_result avb_stream_encoder_set_bitrate(
    avb_stream_encoder *enc,
    int bitrate
);

/* End of input: buffered frames are encoded. Keep receiving until
 * AVB_ERROR_EOF. Sends are rejected afterwards. */
AVB_API avb_result avb_stream_encoder_flush(
    avb_stream_encoder *enc
);

AVB_API const char *avb_stream_encoder_get_last_error(
    avb_stream_encoder *enc
);

AVB_API void avb_stream_encoder_close(
    avb_stream_encoder *enc
);

typedef struct avb_stream_decode_params {
    avb_backend backend;
    int is_video;
    avb_video_codec video_codec;  /* is_video: AUTO = H.264 */
    avb_audio_codec audio_codec;  /* audio: AUTO = AAC */
    /* Optional codec configuration, copied at open: avcC/hvcC or Annex-B
     * parameter sets (e.g. from SDP sprop-parameter-sets) for H.264/HEVC,
     * AudioSpecificConfig for AAC (required), OpusHead for Opus (optional).
     * In-band parameter sets are picked up as they arrive. */
    const unsigned char *extradata;
    int extradata_size;
    avb_bitstream_format bitstream;
    int sample_rate;              /* audio: required for Opus without OpusHead */
    int channels;
    /* 1 = output each frame as soon as it is decoded (no reorder buffering);
     * for streams without B-frames such as WebRTC's. */
    int low_latency;
    avb_pixel_format video_format;          /* UNKNOWN = BGRA8 */
    avb_video_memory_type video_memory;
    avb_video_external_type video_external_type;
    avb_hardware_policy hardware_policy;
    avb_hardware_device hardware_device;
    void *hardware_context;       /* as avb_decode_options::hardware_context */
} avb_stream_decode_params;

typedef struct avb_stream_decoder avb_stream_decoder;

AVB_API avb_stream_decode_params avb_stream_decode_params_default(void);

/* On failure a non-NULL *out is still returned for avb_stream_decoder_get_last_error(). */
AVB_API avb_result avb_stream_decoder_open(
    avb_stream_decoder **out,
    const avb_stream_decode_params *params
);

/* Feed one access unit (one video frame, or one audio frame). Timestamps
 * come from pts + time_base when both are set, else pts_sec. NULL flushes:
 * receive the remaining output until AVB_ERROR_EOF.
 *
 * H.264/HEVC packets are dropped (AVB_OK, nothing decoded) until a keyframe
 * with known parameter sets arrives, after open and after reset. */
AVB_API avb_result avb_stream_decoder_send_packet(
    avb_stream_decoder *dec,
    const avb_encoded_packet *packet
);

/* The frame size can change mid-stream (a new SPS): read width/height from
 * every frame. Release each frame with avb_stream_decoder_release_video_frame. */
AVB_API avb_result avb_stream_decoder_receive_video_frame(
    avb_stream_decoder *dec,
    avb_video_frame *out
);

AVB_API void avb_stream_decoder_release_video_frame(
    avb_stream_decoder *dec,
    avb_video_frame *frame
);

/* Up to max_frames interleaved float frames at the decoded rate/channels
 * (see avb_stream_decoder_get_info). AVB_OK with *out_frames > 0, or
 * AVB_ERROR_AGAIN / AVB_ERROR_EOF. */
AVB_API avb_result avb_stream_decoder_receive_audio_f32(
    avb_stream_decoder *dec,
    float *dst_interleaved,
    int max_frames,
    int *out_frames,
    double *out_pts_sec
);

AVB_API avb_result avb_stream_decoder_get_info(
    avb_stream_decoder *dec,
    avb_stream_info *out
);

/* Drop buffered input and output, e.g. after packet loss, and wait for the
 * next keyframe. Parameter sets already seen are kept. */
AVB_API avb_result avb_stream_decoder_reset(
    avb_stream_decoder *dec
);

AVB_API const char *avb_stream_decoder_get_last_error(
    avb_stream_decoder *dec
);

AVB_API void avb_stream_decoder_close(
    avb_stream_decoder *dec
);

#ifdef __cplusplus
}
#endif
