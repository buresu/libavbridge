#include "avb_ffmpeg_loader.hpp"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

// Cross-platform dynamic loading: LoadLibrary/GetProcAddress on Windows,
// dlopen/dlsym elsewhere. FFmpeg is loaded at runtime on every platform and
// never linked at build time.
#ifdef _WIN32
#  include <windows.h>

static HMODULE lib_open_from_ffmpeg_dir(const char *name) {
    const DWORD required = GetEnvironmentVariableW(L"FFMPEG_DIR", nullptr, 0);
    if (required == 0) return nullptr;

    std::wstring root(required, L'\0');
    const DWORD copied =
        GetEnvironmentVariableW(L"FFMPEG_DIR", root.data(), required);
    if (copied == 0 || copied >= required) return nullptr;
    root.resize(copied);

    // LOAD_WITH_ALTERED_SEARCH_PATH requires an absolute path.
    const DWORD absolute_size = GetFullPathNameW(root.c_str(), 0, nullptr, nullptr);
    if (!absolute_size) return nullptr;
    std::wstring absolute(absolute_size, L'\0');
    const DWORD absolute_length = GetFullPathNameW(
        root.c_str(), absolute_size, absolute.data(), nullptr);
    if (!absolute_length || absolute_length >= absolute_size) return nullptr;
    absolute.resize(absolute_length);
    root = std::move(absolute);

    const int name_length = MultiByteToWideChar(CP_ACP, 0, name, -1,
                                                 nullptr, 0);
    if (name_length <= 1) return nullptr;
    std::wstring wide_name(static_cast<size_t>(name_length), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide_name.data(),
                            name_length) == 0) {
        return nullptr;
    }
    wide_name.resize(static_cast<size_t>(name_length - 1));

    const auto join = [](const std::wstring &directory,
                         const std::wstring &file) {
        std::wstring path = directory;
        if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
            path.push_back(L'\\');
        }
        path += file;
        return path;
    };

    // Scoop's ffmpeg-shared manifest sets FFMPEG_DIR to the package root.
    // LOAD_WITH_ALTERED_SEARCH_PATH also lets dependencies of the first FFmpeg
    // DLL resolve beside that DLL without modifying the process-wide PATH.
    const std::wstring bin_path = join(join(root, L"bin"), wide_name);
    if (HMODULE handle = LoadLibraryExW(
            bin_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
        return handle;
    }

    // Also accept FFMPEG_DIR pointing directly at the DLL directory.
    const std::wstring root_path = join(root, wide_name);
    return LoadLibraryExW(root_path.c_str(), nullptr,
                          LOAD_WITH_ALTERED_SEARCH_PATH);
}

static void *lib_open(const char *name) {
    if (HMODULE handle = LoadLibraryA(name)) return (void *)handle;
    return (void *)lib_open_from_ffmpeg_dir(name);
}
static void *lib_sym(void *h, const char *s) { return (void *)GetProcAddress((HMODULE)h, s); }
static void  lib_close(void *h) { FreeLibrary((HMODULE)h); }
#else
#  include <dlfcn.h>
static void *lib_open(const char *name) { return dlopen(name, RTLD_LAZY | RTLD_GLOBAL); }
static void *lib_sym(void *h, const char *s) { return dlsym(h, s); }
static void  lib_close(void *h) { dlclose(h); }
#endif

static void *g_handle_avformat   = nullptr;
static void *g_handle_avcodec    = nullptr;
static void *g_handle_avutil     = nullptr;
static void *g_handle_swresample = nullptr;
static void *g_handle_swscale    = nullptr;

static void *try_open(const char **names, int count) {
    for (int i = 0; i < count; i++) {
        void *h = lib_open(names[i]);
        if (h) return h;
    }
    return nullptr;
}

#define LOAD_SYM(handle, funcs, name) \
    do { \
        (funcs).name = (decltype((funcs).name))lib_sym(handle, #name); \
        if (!(funcs).name) { \
            snprintf(err_buf, err_buf_size, "Failed to load symbol: %s", #name); \
            return false; \
        } \
    } while(0)

static bool load_functions(AvbFFmpegFuncs &out_funcs, char *err_buf, int err_buf_size) {
    // Windows requires DLLs matching the build-time major versions, since
    // FFmpeg's public struct layouts are not compatible across major releases.
    // Other platforms retain their existing library search order.
#if defined(_WIN32)
    const char *avformat_names[] = {
        "avformat-" AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dll"
    };
    const char *avcodec_names[] = {
        "avcodec-" AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dll"
    };
    const char *avutil_names[] = {
        "avutil-" AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dll"
    };
    const char *swresample_names[] = {
        "swresample-" AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR) ".dll"
    };
    const char *swscale_names[] = {
        "swscale-" AV_STRINGIFY(LIBSWSCALE_VERSION_MAJOR) ".dll"
    };
#elif defined(__APPLE__)
    // Homebrew installs to /opt/homebrew/lib on Apple Silicon and /usr/local/lib
    // on Intel; neither is in dyld's default search path, so try the SONAME-matched
    // major under both prefixes first, then fall back to bare names (found when the
    // caller sets DYLD_FALLBACK_LIBRARY_PATH or the lib is alongside the binary).
    const char *avformat_names[] = {
        "/opt/homebrew/lib/libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "libavformat.62.dylib", "libavformat.61.dylib", "libavformat.60.dylib",
        "libavformat.59.dylib", "libavformat.dylib"
    };
    const char *avcodec_names[] = {
        "/opt/homebrew/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "libavcodec.62.dylib", "libavcodec.61.dylib", "libavcodec.60.dylib",
        "libavcodec.59.dylib", "libavcodec.dylib"
    };
    const char *avutil_names[] = {
        "/opt/homebrew/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "libavutil.60.dylib", "libavutil.59.dylib", "libavutil.58.dylib",
        "libavutil.57.dylib", "libavutil.dylib"
    };
    const char *swresample_names[] = {
        "/opt/homebrew/lib/libswresample." AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libswresample." AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR) ".dylib",
        "libswresample." AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR) ".dylib",
        "libswresample.6.dylib", "libswresample.5.dylib", "libswresample.4.dylib",
        "libswresample.3.dylib", "libswresample.dylib"
    };
    const char *swscale_names[] = {
        "/opt/homebrew/lib/libswscale." AV_STRINGIFY(LIBSWSCALE_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libswscale." AV_STRINGIFY(LIBSWSCALE_VERSION_MAJOR) ".dylib",
        "libswscale." AV_STRINGIFY(LIBSWSCALE_VERSION_MAJOR) ".dylib",
        "libswscale.9.dylib", "libswscale.8.dylib", "libswscale.7.dylib",
        "libswscale.6.dylib", "libswscale.dylib"
    };
#else
    const char *avformat_names[] = {
        "libavformat.so." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR),
        "libavformat.so.62", "libavformat.so.61", "libavformat.so.60",
        "libavformat.so.59", "libavformat.so"
    };
    const char *avcodec_names[] = {
        "libavcodec.so." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR),
        "libavcodec.so.62", "libavcodec.so.61", "libavcodec.so.60",
        "libavcodec.so.59", "libavcodec.so"
    };
    const char *avutil_names[] = {
        "libavutil.so." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR),
        "libavutil.so.60", "libavutil.so.59", "libavutil.so.58",
        "libavutil.so.57", "libavutil.so"
    };
    const char *swresample_names[] = {
        "libswresample.so." AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR),
        "libswresample.so.6", "libswresample.so.5", "libswresample.so.4",
        "libswresample.so.3", "libswresample.so"
    };
    const char *swscale_names[] = {
        "libswscale.so." AV_STRINGIFY(LIBSWSCALE_VERSION_MAJOR),
        "libswscale.so.9", "libswscale.so.8", "libswscale.so.7",
        "libswscale.so.6", "libswscale.so"
    };
#endif

    g_handle_avformat   = try_open(avformat_names,
                                   (int)(sizeof(avformat_names)   / sizeof(avformat_names[0])));
    g_handle_avcodec    = try_open(avcodec_names,
                                   (int)(sizeof(avcodec_names)    / sizeof(avcodec_names[0])));
    g_handle_avutil     = try_open(avutil_names,
                                   (int)(sizeof(avutil_names)     / sizeof(avutil_names[0])));
    g_handle_swresample = try_open(swresample_names,
                                   (int)(sizeof(swresample_names) / sizeof(swresample_names[0])));
    g_handle_swscale    = try_open(swscale_names,
                                   (int)(sizeof(swscale_names)    / sizeof(swscale_names[0])));

    if (!g_handle_avformat || !g_handle_avcodec || !g_handle_avutil ||
        !g_handle_swresample || !g_handle_swscale) {
        snprintf(err_buf, err_buf_size,
            "FFmpeg backend unavailable: libavformat/libavcodec/libavutil/libswresample/libswscale "
            "could not be loaded. Install FFmpeg runtime libraries and try again.");
        return false;
    }

#if defined(_WIN32)
    // AVFrame and AVCodecContext layouts must match the build-time headers,
    // even if a DLL was renamed to the expected filename.
    const struct { void *handle; const char *symbol; unsigned major; } versions[] = {
        {g_handle_avformat, "avformat_version", LIBAVFORMAT_VERSION_MAJOR},
        {g_handle_avcodec, "avcodec_version", LIBAVCODEC_VERSION_MAJOR},
        {g_handle_avutil, "avutil_version", LIBAVUTIL_VERSION_MAJOR},
        {g_handle_swresample, "swresample_version", LIBSWRESAMPLE_VERSION_MAJOR},
        {g_handle_swscale, "swscale_version", LIBSWSCALE_VERSION_MAJOR}
    };
    for (const auto &library : versions) {
        const auto version = reinterpret_cast<unsigned (*)()>(
            lib_sym(library.handle, library.symbol));
        if (!version || (version() >> 16) != library.major) {
            snprintf(err_buf, err_buf_size,
                     "FFmpeg ABI mismatch: %s requires major %u.",
                     library.symbol, library.major);
            return false;
        }
    }
#endif

    LOAD_SYM(g_handle_avformat, out_funcs, avformat_open_input);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_alloc_context);
    LOAD_SYM(g_handle_avformat, out_funcs, avio_alloc_context);
    LOAD_SYM(g_handle_avformat, out_funcs, avio_context_free);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_find_stream_info);
    LOAD_SYM(g_handle_avformat, out_funcs, av_find_best_stream);
    LOAD_SYM(g_handle_avformat, out_funcs, av_read_frame);
    LOAD_SYM(g_handle_avformat, out_funcs, av_seek_frame);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_close_input);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_free_context);

    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_find_decoder);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_get_hw_config);
#if LIBAVCODEC_VERSION_MAJOR >= 61
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_get_supported_config);
#endif
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_alloc_context3);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_parameters_to_context);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_open2);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_send_packet);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_receive_frame);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_flush_buffers);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_free_context);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_packet_alloc);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_new_packet);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_packet_free);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_packet_unref);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_packet_move_ref);

    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_alloc);
    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_free);
    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_unref);
    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_ref);
    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_get_buffer);
    LOAD_SYM(g_handle_avutil, out_funcs, av_samples_get_buffer_size);
    LOAD_SYM(g_handle_avutil, out_funcs, av_malloc);
    LOAD_SYM(g_handle_avutil, out_funcs, av_free);
    LOAD_SYM(g_handle_avutil, out_funcs, av_strdup);
    LOAD_SYM(g_handle_avutil, out_funcs, av_strerror);
    LOAD_SYM(g_handle_avutil, out_funcs, av_channel_layout_uninit);
    LOAD_SYM(g_handle_avutil, out_funcs, av_channel_layout_copy);
    LOAD_SYM(g_handle_avutil, out_funcs, av_channel_layout_default);
    LOAD_SYM(g_handle_avutil, out_funcs, av_pix_fmt_desc_get);

    LOAD_SYM(g_handle_swresample, out_funcs, swr_alloc);
    LOAD_SYM(g_handle_swresample, out_funcs, swr_alloc_set_opts2);
    LOAD_SYM(g_handle_swresample, out_funcs, swr_init);
    LOAD_SYM(g_handle_swresample, out_funcs, swr_convert);
    LOAD_SYM(g_handle_swresample, out_funcs, swr_free);
    LOAD_SYM(g_handle_swresample, out_funcs, swr_get_delay);

    LOAD_SYM(g_handle_swscale, out_funcs, sws_getContext);
    LOAD_SYM(g_handle_swscale, out_funcs, sws_scale);
    LOAD_SYM(g_handle_swscale, out_funcs, sws_freeContext);
    LOAD_SYM(g_handle_swscale, out_funcs, sws_setColorspaceDetails);
    LOAD_SYM(g_handle_swscale, out_funcs, sws_getCoefficients);

    // Encoding / muxing
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_alloc_output_context2);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_new_stream);
    LOAD_SYM(g_handle_avformat, out_funcs, avformat_write_header);
    LOAD_SYM(g_handle_avformat, out_funcs, av_interleaved_write_frame);
    LOAD_SYM(g_handle_avformat, out_funcs, av_write_trailer);
    LOAD_SYM(g_handle_avformat, out_funcs, avio_open);
    LOAD_SYM(g_handle_avformat, out_funcs, avio_closep);

    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_find_encoder);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_find_encoder_by_name);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_send_frame);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_receive_packet);
    LOAD_SYM(g_handle_avcodec, out_funcs, avcodec_parameters_from_context);
    LOAD_SYM(g_handle_avcodec, out_funcs, av_packet_rescale_ts);

    LOAD_SYM(g_handle_avutil, out_funcs, av_frame_make_writable);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwdevice_ctx_create);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwframe_ctx_alloc);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwframe_ctx_init);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwframe_get_buffer);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwframe_map);
    LOAD_SYM(g_handle_avutil, out_funcs, av_hwframe_transfer_data);
    LOAD_SYM(g_handle_avutil, out_funcs, av_buffer_create);
    LOAD_SYM(g_handle_avutil, out_funcs, av_buffer_ref);
    LOAD_SYM(g_handle_avutil, out_funcs, av_buffer_unref);
    LOAD_SYM(g_handle_avutil, out_funcs, av_dict_set);
    LOAD_SYM(g_handle_avutil, out_funcs, av_dict_free);
    LOAD_SYM(g_handle_avutil, out_funcs, av_d2q);

    return true;
}

static void close_libraries() {
    if (g_handle_swscale)    { lib_close(g_handle_swscale);    g_handle_swscale    = nullptr; }
    if (g_handle_swresample) { lib_close(g_handle_swresample); g_handle_swresample = nullptr; }
    if (g_handle_avcodec)    { lib_close(g_handle_avcodec);    g_handle_avcodec    = nullptr; }
    if (g_handle_avformat)   { lib_close(g_handle_avformat);   g_handle_avformat   = nullptr; }
    if (g_handle_avutil)     { lib_close(g_handle_avutil);     g_handle_avutil     = nullptr; }
}

static std::mutex g_load_mutex;
static AvbFFmpegFuncs g_functions{};
static bool g_loaded = false;

bool avb_ffmpeg_load(AvbFFmpegFuncs &out_funcs, char *err_buf, int err_buf_size) {
    std::lock_guard<std::mutex> lock(g_load_mutex);
    out_funcs = {};
    if (err_buf && err_buf_size > 0) err_buf[0] = '\0';
    if (!g_loaded) {
        AvbFFmpegFuncs functions{};
        if (!load_functions(functions, err_buf, err_buf_size)) {
            close_libraries();
            return false;
        }
        g_functions = functions;
        g_loaded = true;
    }
    // Encoder/decoder instances share one process-lifetime set of libraries.
    out_funcs = g_functions;
    return true;
}

// Only call when no encoder, decoder, or copied function table is in use.
void avb_ffmpeg_unload() {
    std::lock_guard<std::mutex> lock(g_load_mutex);
    close_libraries();
    g_functions = {};
    g_loaded = false;
}
