#include "avb_gstreamer_loader.hpp"

#include <dlfcn.h>
#include <cstdio>

static void *g_handle_gst     = nullptr;
static void *g_handle_gstapp  = nullptr;
static void *g_handle_pbutils = nullptr;
static void *g_handle_gstvideo = nullptr;
static void *g_handle_gstallocators = nullptr;
static void *g_handle_gobject = nullptr;
static void *g_handle_glib    = nullptr;

static void *try_open(const char **names, int count) {
    for (int i = 0; i < count; i++) {
        void *h = dlopen(names[i], RTLD_LAZY | RTLD_GLOBAL);
        if (h) return h;
    }
    return nullptr;
}

#define LOAD_SYM(handle, funcs, name) \
    do { \
        (funcs).name = (decltype((funcs).name))dlsym(handle, #name); \
        if (!(funcs).name) { \
            snprintf(err_buf, err_buf_size, "Failed to load symbol: %s", #name); \
            return false; \
        } \
    } while (0)

bool avb_gst_load(AvbGstFuncs &out_funcs, char *err_buf, int err_buf_size) {
    const char *gst_names[]     = { "libgstreamer-1.0.so.0", "libgstreamer-1.0.so" };
    const char *gstapp_names[]  = { "libgstapp-1.0.so.0",    "libgstapp-1.0.so" };
    const char *pbutils_names[] = { "libgstpbutils-1.0.so.0","libgstpbutils-1.0.so" };
    const char *gstvideo_names[] = { "libgstvideo-1.0.so.0", "libgstvideo-1.0.so" };
    const char *gstallocators_names[] = { "libgstallocators-1.0.so.0", "libgstallocators-1.0.so" };
    const char *gobject_names[] = { "libgobject-2.0.so.0",   "libgobject-2.0.so" };
    const char *glib_names[]    = { "libglib-2.0.so.0",      "libglib-2.0.so" };

    g_handle_gst     = try_open(gst_names,     2);
    g_handle_gstapp  = try_open(gstapp_names,  2);
    g_handle_pbutils = try_open(pbutils_names, 2);
    g_handle_gstvideo = try_open(gstvideo_names, 2);
    g_handle_gstallocators = try_open(gstallocators_names, 2);
    g_handle_gobject = try_open(gobject_names, 2);
    g_handle_glib    = try_open(glib_names,    2);

    if (!g_handle_gst || !g_handle_gstapp || !g_handle_pbutils ||
        !g_handle_gstvideo || !g_handle_gstallocators ||
        !g_handle_gobject || !g_handle_glib) {
        snprintf(err_buf, err_buf_size,
            "GStreamer backend unavailable: libgstreamer-1.0/libgstapp-1.0/"
            "libgstpbutils-1.0/libgstvideo-1.0/libgstallocators-1.0/"
            "libgobject-2.0/libglib-2.0 could not be loaded. "
            "Install GStreamer runtime libraries and try again.");
        avb_gst_unload();
        return false;
    }

    LOAD_SYM(g_handle_gst, out_funcs, gst_init);
    LOAD_SYM(g_handle_gst, out_funcs, gst_util_double_to_fraction);
    LOAD_SYM(g_handle_gst, out_funcs, gst_util_uint64_scale_round);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_factory_make);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_factory_find);
    LOAD_SYM(g_handle_gst, out_funcs, gst_plugin_feature_get_rank);
    LOAD_SYM(g_handle_gst, out_funcs, gst_parse_bin_from_description);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_set_state);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_get_state);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_query_duration);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_seek_simple);
    LOAD_SYM(g_handle_gst, out_funcs, gst_bin_get_by_name);
    LOAD_SYM(g_handle_gst, out_funcs, gst_caps_get_structure);
    LOAD_SYM(g_handle_gst, out_funcs, gst_structure_get_name);
    LOAD_SYM(g_handle_gst, out_funcs, gst_structure_get_string);
    LOAD_SYM(g_handle_gst, out_funcs, gst_structure_get_int);
    LOAD_SYM(g_handle_gst, out_funcs, gst_structure_get_fraction);
    LOAD_SYM(g_handle_gst, out_funcs, gst_sample_get_buffer);
    LOAD_SYM(g_handle_gst, out_funcs, gst_sample_get_caps);
    LOAD_SYM(g_handle_gst, out_funcs, gst_sample_get_segment);
    LOAD_SYM(g_handle_gst, out_funcs, gst_segment_to_stream_time);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_map);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_unmap);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_get_size);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_n_memory);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_peek_memory);
    LOAD_SYM(g_handle_gst, out_funcs, gst_mini_object_ref);
    LOAD_SYM(g_handle_gst, out_funcs, gst_mini_object_copy);
    LOAD_SYM(g_handle_gst, out_funcs, gst_mini_object_unref);
    LOAD_SYM(g_handle_gst, out_funcs, gst_object_unref);
    LOAD_SYM(g_handle_gst, out_funcs, gst_filename_to_uri);
    LOAD_SYM(g_handle_gst, out_funcs, gst_parse_launch);
    LOAD_SYM(g_handle_gst, out_funcs, gst_caps_from_string);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_new_allocate);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_new);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_append_memory);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_fill);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_get_bus);
    LOAD_SYM(g_handle_gst, out_funcs, gst_bus_timed_pop_filtered);
    LOAD_SYM(g_handle_gst, out_funcs, gst_message_parse_error);
    LOAD_SYM(g_handle_gst, out_funcs, gst_query_add_allocation_meta);
    LOAD_SYM(g_handle_gst, out_funcs, gst_bin_iterate_recurse);
    LOAD_SYM(g_handle_gst, out_funcs, gst_iterator_next);
    LOAD_SYM(g_handle_gst, out_funcs, gst_iterator_resync);
    LOAD_SYM(g_handle_gst, out_funcs, gst_iterator_free);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_get_factory);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_factory_get_metadata);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_get_static_pad);
    LOAD_SYM(g_handle_gst, out_funcs, gst_pad_get_current_caps);
    LOAD_SYM(g_handle_gst, out_funcs, gst_pad_get_stream_id);
    LOAD_SYM(g_handle_gst, out_funcs, gst_pad_add_probe);
    LOAD_SYM(g_handle_gst, out_funcs, gst_event_parse_caps);
    LOAD_SYM(g_handle_gst, out_funcs, gst_event_new_caps);
    LOAD_SYM(g_handle_gst, out_funcs, gst_caps_set_simple);
    LOAD_SYM(g_handle_gst, out_funcs, gst_structure_get_value);
    LOAD_SYM(g_handle_gst, out_funcs, gst_buffer_get_type);
    LOAD_SYM(g_handle_gst, out_funcs, gst_pad_send_event);
    LOAD_SYM(g_handle_gst, out_funcs, gst_element_send_event);

    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_pull_sample);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_try_pull_sample);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_is_eos);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_try_pull_preroll);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_set_max_buffers);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_set_drop);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_sink_set_callbacks);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_src_push_buffer);
    LOAD_SYM(g_handle_gstapp, out_funcs, gst_app_src_end_of_stream);

    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_new);
    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_discover_uri);
    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_info_get_audio_streams);
    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_info_get_video_streams);
    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_stream_info_get_caps);
    LOAD_SYM(g_handle_pbutils, out_funcs, gst_discoverer_stream_info_list_free);

    LOAD_SYM(g_handle_gstvideo, out_funcs, gst_buffer_get_video_meta);
    LOAD_SYM(g_handle_gstvideo, out_funcs, gst_buffer_add_video_meta_full);
    LOAD_SYM(g_handle_gstvideo, out_funcs, gst_video_meta_api_get_type);
    LOAD_SYM(g_handle_gstvideo, out_funcs, gst_video_event_new_downstream_force_key_unit);

    LOAD_SYM(g_handle_gstallocators, out_funcs, gst_dmabuf_allocator_new);
    LOAD_SYM(g_handle_gstallocators, out_funcs, gst_dmabuf_allocator_alloc);
    LOAD_SYM(g_handle_gstallocators, out_funcs, gst_is_dmabuf_memory);
    LOAD_SYM(g_handle_gstallocators, out_funcs, gst_dmabuf_memory_get_fd);

    LOAD_SYM(g_handle_gobject, out_funcs, g_object_set);
    LOAD_SYM(g_handle_gobject, out_funcs, g_object_get);
    LOAD_SYM(g_handle_gobject, out_funcs, g_object_unref);
    LOAD_SYM(g_handle_gobject, out_funcs, g_signal_connect_data);
    LOAD_SYM(g_handle_gobject, out_funcs, g_value_get_object);
    LOAD_SYM(g_handle_gobject, out_funcs, g_value_get_boxed);
    LOAD_SYM(g_handle_gobject, out_funcs, g_value_unset);

    LOAD_SYM(g_handle_glib, out_funcs, g_free);
    LOAD_SYM(g_handle_glib, out_funcs, g_clear_error);
    LOAD_SYM(g_handle_glib, out_funcs, g_error_free);

    return true;
}

void avb_gst_unload() {
    // Note: gst_init is not paired with gst_deinit here; the process may keep
    // GStreamer initialised for its lifetime, which is the common pattern.
    if (g_handle_gstallocators) { dlclose(g_handle_gstallocators); g_handle_gstallocators = nullptr; }
    if (g_handle_gstvideo) { dlclose(g_handle_gstvideo); g_handle_gstvideo = nullptr; }
    if (g_handle_pbutils) { dlclose(g_handle_pbutils); g_handle_pbutils = nullptr; }
    if (g_handle_gstapp)  { dlclose(g_handle_gstapp);  g_handle_gstapp  = nullptr; }
    if (g_handle_gst)     { dlclose(g_handle_gst);     g_handle_gst     = nullptr; }
    if (g_handle_gobject) { dlclose(g_handle_gobject); g_handle_gobject = nullptr; }
    if (g_handle_glib)    { dlclose(g_handle_glib);    g_handle_glib    = nullptr; }
}
