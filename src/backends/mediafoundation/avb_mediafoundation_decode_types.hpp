#pragma once

#include "avbridge.h"

#ifdef _WIN32

#include <mfidl.h>
#include <mfreadwrite.h>
#include <string>

void mf_decode_find_stream_indices(
    IMFSourceReader *reader,
    int *audio_idx,
    int *video_idx,
    int *audio_count);

std::string mf_decode_native_codec_name(
    IMFSourceReader *reader,
    unsigned long stream);

struct MfDecodeAudioFormat {
    int sample_rate;
    int channels;
};

HRESULT mf_decode_configure_audio(
    IMFSourceReader *reader,
    unsigned long stream,
    const avb_decode_options &options,
    MfDecodeAudioFormat *format);

struct MfDecodeVideoFormat {
    avb_pixel_format pixel_format;
    // The picture: the display aperture when the type has one, which is what
    // a decoder that pads its surfaces (1080 coded as 1088) reports it as.
    int width;
    int height;
    int stride;
    bool bottom_up;
    double frame_rate;
    // Rows in the buffer before the chroma plane starts: the padded height.
    // Equal to height when the type has no smaller aperture.
    int buffer_height;
    // The YUV encoding the stream declares; UNKNOWN when it declares nothing.
    avb_color_matrix color_matrix;
    avb_color_range color_range;
    // And what its colours mean (HDR or not, which gamut).
    avb_color_primaries color_primaries;
    avb_color_transfer color_transfer;
};

// `accept_high_bit_depth` (with NV12 requested, CPU output): a stream the
// container says is deeper than eight bits is decoded to P010 instead, when
// the decoder offers it.
HRESULT mf_decode_configure_video(
    IMFSourceReader *reader,
    unsigned long stream,
    avb_pixel_format requested_format,
    bool native_output,
    bool accept_high_bit_depth,
    MfDecodeVideoFormat *format);

HRESULT mf_decode_refresh_video_format(
    IMFSourceReader *reader,
    unsigned long stream,
    bool native_output,
    MfDecodeVideoFormat *format);

avb_result mf_decode_open_custom_video(
    IMFSourceReader *reader,
    unsigned long stream_idx,
    const avb_decode_options &options,
    const avb_video_decoder_plugin **out_plugin,
    void **out_ctx,
    std::string &out_codec_name,
    int *out_width,
    int *out_height,
    double *out_frame_rate);

#endif
