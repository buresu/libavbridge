#include "avb_decoder_impl.hpp"

#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>

struct avb_decoder {
    std::unique_ptr<AvbDecoderImpl> impl;
    std::string last_error;
    double duration_sec = 0.0;
    bool audio_available = false;
    bool audio_eof = false;
    void *mem_io = nullptr;

    void set_error(const char *message) {
        last_error = message ? message : "";
    }
};

namespace {

// Backing context for avb_decoder_open_memory: a borrowed byte buffer plus a
// read cursor. The buffer is NOT owned (caller keeps it alive until close).
struct MemIo {
    const unsigned char *data;
    long long size;
    long long pos;
};

int mem_read(void *user, unsigned char *buf, int size) {
    auto *m = static_cast<MemIo *>(user);
    long long remaining = m->size - m->pos;
    if (remaining <= 0) return 0;
    int n = (size < remaining) ? size : (int)remaining;
    std::memcpy(buf, m->data + m->pos, (size_t)n);
    m->pos += n;
    return n;
}

long long mem_seek(void *user, long long offset, int whence) {
    auto *m = static_cast<MemIo *>(user);
    long long base = (whence == SEEK_CUR) ? m->pos
                   : (whence == SEEK_END) ? m->size
                                          : 0; // SEEK_SET
    long long np = base + offset;
    if (np < 0 || np > m->size) return -1;
    m->pos = np;
    return np;
}

long long mem_size(void *user) {
    return static_cast<MemIo *>(user)->size;
}

// Copy the implementation's last error onto the C handle so it survives even if
// the impl is later reset (e.g. on close).
void capture_error(avb_decoder *dec) {
    const char *err = dec->impl->get_last_error();
    if (err) dec->set_error(err);
}

// After a successful open, cache the bits the C layer needs for seek-clamp and
// audio-EOF distinction.
void cache_media(avb_decoder *dec) {
    avb_media_info info{};
    if (dec->impl->get_media_info(info) == AVB_OK) {
        dec->duration_sec    = info.duration_sec;
        dec->audio_available = info.audio.available != 0;
    }
}

} // namespace

extern "C" {

avb_decode_options avb_decode_options_default(void) {
    avb_decode_options o{};
    o.backend            = AVB_BACKEND_AUTO;
    o.audio_stream_index = -1;
    o.video_stream_index = -1;
    o.enable_audio       = 1;
    o.enable_video       = 1;
    o.video_format       = AVB_PIXEL_FORMAT_UNKNOWN;
    o.video_memory       = AVB_VIDEO_MEMORY_CPU;
    o.video_external_type = AVB_VIDEO_EXTERNAL_NONE;
    o.hardware_policy    = AVB_HARDWARE_DISABLED;
    o.hardware_device    = AVB_HW_DEVICE_AUTO;
    o.audio_sample_rate  = 0;
    o.audio_channels     = 0;
    o.enable_custom_video_decoders = 1;
    o.accept_compressed_video = 0;
    o.accept_high_bit_depth_video = 0;
    return o;
}

// Validate options, allocate the decoder with its selected backend, then run
// `open` (a backend open call bound to its arguments). On every outcome *out_dec
// receives a decoder; on failure it carries the error message, on success the
// cached media info.
static avb_result open_decoder(avb_decoder **out_dec, const avb_decode_options &options,
                               const std::function<avb_result(AvbDecoderImpl &)> &open) {
    avb_decoder_validation validation{};
    avb_result vres = avb_decoder_validate_options(&options, &validation);
    if (vres != AVB_OK) return vres;
    if (!validation.ok) {
        auto *dec = new avb_decoder();
        dec->set_error(validation.message);
        *out_dec = dec;
        return validation.result;
    }

    auto *dec = new avb_decoder();
    *out_dec = dec;
    auto impl = avb_create_decoder_backend(options.backend);
    if (!impl) {
        dec->set_error("Requested backend is not available on this platform.");
        return AVB_ERROR_BACKEND_NOT_AVAILABLE;
    }

    avb_result res = open(*impl);

#if defined(_WIN32) && defined(AVB_ENABLE_FFMPEG)
    // Media Foundation's MOV source omits video tracks whose sample entry it
    // does not understand. That includes HAP, so a registered custom decoder
    // never gets a packet (and a video-only open reports no streams). When the
    // AUTO must still find those streams even when the caller wants ordinary
    // pixels: FFmpeg can either invoke a matching custom decoder or use its own
    // decoder and convert the result. Keep a successful Media Foundation
    // result when FFmpeg is absent or also finds no video.
    if (options.backend == AVB_BACKEND_AUTO && options.enable_video) {
        bool missing_video = res != AVB_OK;
        if (res == AVB_OK) {
            avb_media_info info{};
            missing_video = impl->get_media_info(info) != AVB_OK ||
                            info.video.available == 0;
        }

        if (missing_video) {
            auto fallback =
                avb_create_decoder_backend(AVB_BACKEND_FFMPEG);
            if (fallback) {
                const avb_result fallback_res = open(*fallback);
                avb_media_info fallback_info{};
                if (fallback_res == AVB_OK &&
                    fallback->get_media_info(fallback_info) == AVB_OK &&
                    fallback_info.video.available != 0) {
                    impl = std::move(fallback);
                    res = AVB_OK;
                }
            }
        }
    }
#endif

    dec->impl = std::move(impl);
    if (res != AVB_OK) capture_error(dec);
    else               cache_media(dec);
    return res;
}

avb_result avb_decoder_open(avb_decoder **out_dec, const char *path,
                            const avb_decode_options *options) {
    if (!out_dec || !path) return AVB_ERROR_INVALID_ARGUMENT;
    avb_decode_options opts = options ? *options : avb_decode_options_default();
    return open_decoder(out_dec, opts,
        [&](AvbDecoderImpl &impl) { return impl.open_file(path, opts); });
}

avb_result avb_decoder_open_io(avb_decoder **out_dec, const avb_io_callbacks *cb,
                               void *user, const avb_decode_options *options) {
    if (!out_dec || !cb || !cb->read) return AVB_ERROR_INVALID_ARGUMENT;
    avb_decode_options opts = options ? *options : avb_decode_options_default();
    return open_decoder(out_dec, opts,
        [&](AvbDecoderImpl &impl) { return impl.open_io(*cb, user, opts); });
}

avb_result avb_decoder_open_memory(avb_decoder **out_dec, const void *data,
                                   size_t size, const avb_decode_options *options) {
    if (!out_dec || !data) return AVB_ERROR_INVALID_ARGUMENT;

    auto *m = new MemIo{ static_cast<const unsigned char *>(data), (long long)size, 0 };
    avb_io_callbacks cb{};
    cb.read = mem_read;
    cb.seek = mem_seek;
    cb.size = mem_size;

    avb_result res = avb_decoder_open_io(out_dec, &cb, m, options);
    // *out_dec is always set by open_io; attach the MemIo so it is freed on close.
    if (*out_dec) (*out_dec)->mem_io = m;
    else          delete m;
    return res;
}

avb_result avb_decoder_get_media_info(avb_decoder *dec, avb_media_info *out_info) {
    if (!dec || !out_info || !dec->impl) return AVB_ERROR_INVALID_ARGUMENT;
    avb_result res = dec->impl->get_media_info(*out_info);
    if (res != AVB_OK) capture_error(dec);
    return res;
}

avb_result avb_decoder_seek(avb_decoder *dec, double seconds, double *out_landed_sec) {
    if (!dec || !dec->impl) return AVB_ERROR_INVALID_ARGUMENT;

    // Clamp to [0, duration] before seeking: a past-the-end request can leave
    // some backends' pipelines wedged at EOS.
    double target = seconds < 0.0 ? 0.0 : seconds;
    if (dec->duration_sec > 0.0 && target > dec->duration_sec)
        target = dec->duration_sec;

    avb_result res = dec->impl->seek(target);
    if (res != AVB_OK) {
        capture_error(dec);
        return res;
    }
    dec->audio_eof = false;
    dec->last_error.clear();
    if (out_landed_sec) *out_landed_sec = target;
    return AVB_OK;
}

int avb_decoder_read_audio_f32(avb_decoder *dec, float *dst_interleaved, int frames,
                               double *out_first_pts) {
    if (!dec || !dst_interleaved || frames <= 0 || !dec->impl) {
        if (out_first_pts) *out_first_pts = -1.0;
        return 0;
    }
    if (out_first_pts) *out_first_pts = dec->impl->audio_next_pts();
    int got = dec->impl->read_audio_f32(dst_interleaved, frames);
    if (dec->impl->audio_read_failed()) {
        dec->audio_eof = false;
        capture_error(dec);
    } else if (got == 0 && dec->audio_available) {
        dec->audio_eof = true;
    }
    return got;
}

int avb_decoder_audio_at_eof(avb_decoder *dec) {
    if (!dec) return 0;
    return (dec->audio_available && dec->audio_eof) ? 1 : 0;
}

avb_result avb_decoder_read_video_frame(avb_decoder *dec, avb_video_frame *out_frame) {
    if (!dec || !out_frame || !dec->impl) return AVB_ERROR_INVALID_ARGUMENT;
    avb_result res = dec->impl->read_video_frame(*out_frame);
    if (res != AVB_OK) capture_error(dec);
    return res;
}

void avb_decoder_release_video_frame(avb_decoder *dec, avb_video_frame *frame) {
    if (!dec || !frame || !dec->impl) return;
    dec->impl->release_video_frame(*frame);
    std::memset(frame, 0, sizeof(*frame));
}

const char *avb_decoder_get_last_error(avb_decoder *dec) {
    if (!dec) return nullptr;
    if (!dec->impl) return dec->last_error.empty() ? nullptr : dec->last_error.c_str();
    const char *impl_err = dec->impl->get_last_error();
    if (impl_err && impl_err[0] != '\0') return impl_err;
    return dec->last_error.empty() ? nullptr : dec->last_error.c_str();
}

void avb_decoder_close(avb_decoder *dec) {
    if (!dec) return;
    dec->impl.reset(); // close implementation (and remove any temp spill) first
    delete static_cast<MemIo *>(dec->mem_io);
    delete dec;
}

} // extern "C"
