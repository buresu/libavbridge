// Fixture-free checks of the elementary-stream bitstream helpers: NAL
// framing, parameter-set tracking, avcC/hvcC records, AAC/Opus configuration.

#include "test.hpp"

#include "avb_bitstream.hpp"

#include <cstdint>
#include <vector>

using namespace avb::detail;

namespace {

class BitWriter {
public:
  void bit(int b) {
    if (m_bits % 8 == 0) m_bytes.push_back(0);
    if (b) m_bytes.back() |= (uint8_t)(0x80 >> (m_bits % 8));
    ++m_bits;
  }
  void bits(uint32_t value, int count) {
    for (int i = count - 1; i >= 0; --i) bit((value >> i) & 1);
  }
  void ue(uint32_t value) {
    const uint32_t v = value + 1;
    int len = 0;
    while ((v >> len) > 1) ++len;
    bits(0, len);
    bits(v, len + 1);
  }
  void se(int32_t value) { ue(value > 0 ? (uint32_t)(2 * value - 1) : (uint32_t)(-2 * value)); }
  std::vector<uint8_t> finish() {
    bit(1); // rbsp_stop_one_bit
    while (m_bits % 8) bit(0);
    return m_bytes;
  }

private:
  std::vector<uint8_t> m_bytes;
  int m_bits = 0;
};

// A Baseline SPS (NAL header included) for the given macroblock grid and
// bottom crop (in luma rows / 2).
std::vector<uint8_t> h264_sps(int width_mbs, int height_mbs, int crop_bottom) {
  BitWriter w;
  w.bits(0x67, 8); // NAL header: nal_ref_idc 3, type 7
  w.bits(66, 8);   // profile_idc baseline
  w.bits(0xc0, 8); // constraint_set0/1
  w.bits(30, 8);   // level_idc
  w.ue(0);         // seq_parameter_set_id
  w.ue(0);         // log2_max_frame_num_minus4
  w.ue(2);         // pic_order_cnt_type
  w.ue(1);         // max_num_ref_frames
  w.bit(0);        // gaps_in_frame_num_value_allowed_flag
  w.ue(width_mbs - 1);
  w.ue(height_mbs - 1);
  w.bit(1); // frame_mbs_only_flag
  w.bit(1); // direct_8x8_inference_flag
  if (crop_bottom > 0) {
    w.bit(1);
    w.ue(0);
    w.ue(0);
    w.ue(0);
    w.ue((uint32_t)crop_bottom);
  } else {
    w.bit(0);
  }
  w.bit(0); // vui_parameters_present_flag
  return w.finish();
}

// A 320x240 Main 10 SPS (NAL header included) that goes through every
// branch before the VUI: explicit and predicted scaling lists, a predicted
// short-term reference picture set, long-term pictures. With `vui`, a video
// signal description of BT.2020 / PQ / BT.2020 non-constant luminance.
std::vector<uint8_t> hevc_sps(bool vui) {
  BitWriter w;
  w.bits(0x4201, 16); // NAL header: type 33, layer 0, temporal id 0
  w.bits(0, 4);       // sps_video_parameter_set_id
  w.bits(0, 3);       // sps_max_sub_layers_minus1
  w.bit(1);           // sps_temporal_id_nesting_flag
  w.bits(0, 2);       // general_profile_space
  w.bit(0);           // general_tier_flag
  w.bits(2, 5);       // general_profile_idc: Main 10
  w.bits(0x20000000, 32);
  w.bits(0x9, 4);  // progressive, interlaced, non-packed, frame-only
  w.bits(0, 32);   // reserved constraint bits...
  w.bits(0, 12);   // ...44 in all
  w.bits(93, 8);   // general_level_idc
  w.ue(0);         // sps_seq_parameter_set_id
  w.ue(1);         // chroma_format_idc 4:2:0
  w.ue(320);
  w.ue(240);
  w.bit(0);        // conformance_window_flag
  w.ue(2);         // bit_depth_luma_minus8
  w.ue(2);         // bit_depth_chroma_minus8
  w.ue(4);         // log2_max_pic_order_cnt_lsb_minus4: 8 bits
  w.bit(1);        // sps_sub_layer_ordering_info_present_flag
  w.ue(4);
  w.ue(0);
  w.ue(0);
  for (uint32_t v : {0u, 3u, 0u, 3u, 0u, 0u}) w.ue(v); // block sizes, depths
  w.bit(1);        // scaling_list_enabled_flag
  w.bit(1);        // sps_scaling_list_data_present_flag
  for (int size_id = 0; size_id < 4; ++size_id) {
    for (int matrix_id = 0; matrix_id < 6; matrix_id += size_id == 3 ? 3 : 1) {
      const bool explicit_list = matrix_id == 0 && (size_id == 0 || size_id == 2);
      w.bit(explicit_list ? 1 : 0);
      if (!explicit_list) {
        w.ue(0); // scaling_list_pred_matrix_id_delta
        continue;
      }
      if (size_id > 1) w.se(-3); // scaling_list_dc_coef_minus8
      for (int i = 0; i < (size_id == 0 ? 16 : 64); ++i) w.se(i % 3 - 1);
    }
  }
  w.bit(1);        // amp_enabled_flag
  w.bit(1);        // sample_adaptive_offset_enabled_flag
  w.bit(0);        // pcm_enabled_flag
  w.ue(2);         // num_short_term_ref_pic_sets
  w.ue(1);         // set 0: one negative picture...
  w.ue(0);         // ...no positive ones
  w.ue(0);         // delta_poc_s0_minus1
  w.bit(1);        // used_by_curr_pic_s0_flag
  w.bit(1);        // set 1: inter_ref_pic_set_prediction_flag
  w.bit(0);        // delta_rps_sign
  w.ue(0);         // abs_delta_rps_minus1
  w.bit(1);        // j = 0: used_by_curr_pic_flag
  w.bit(0);        // j = 1: not used...
  w.bit(1);        // ...but use_delta_flag
  w.bit(1);        // long_term_ref_pics_present_flag
  w.ue(1);         // num_long_term_ref_pics_sps
  w.bits(5, 8);    // lt_ref_pic_poc_lsb_sps
  w.bit(1);        // used_by_curr_pic_lt_sps_flag
  w.bit(1);        // sps_temporal_mvp_enabled_flag
  w.bit(1);        // strong_intra_smoothing_enabled_flag
  w.bit(vui ? 1 : 0);
  if (vui) {
    w.bit(1);       // aspect_ratio_info_present_flag
    w.bits(255, 8); // Extended_SAR
    w.bits(1, 16);
    w.bits(1, 16);
    w.bit(0);       // overscan_info_present_flag
    w.bit(1);       // video_signal_type_present_flag
    w.bits(5, 3);   // video_format: unspecified
    w.bit(0);       // video_full_range_flag
    w.bit(1);       // colour_description_present_flag
    w.bits(9, 8);   // BT.2020
    w.bits(16, 8);  // PQ
    w.bits(9, 8);   // BT.2020 non-constant luminance
    w.bit(0);       // chroma_loc_info_present_flag
  }
  return w.finish();
}

std::vector<uint8_t> annexb(std::initializer_list<std::vector<uint8_t>> nals) {
  std::vector<uint8_t> out;
  for (const auto &nal : nals) append_annexb(out, nal.data(), nal.size());
  return out;
}

} // namespace

int main() {
  avb::test::Context test;

  test.section("framing");
  {
    const uint8_t packet[] = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 1, 0x68, 3, 0, 0, 0, 1, 0x65, 4, 5};
    std::vector<NalRef> nals;
    test.check(split_annexb(packet, sizeof(packet), nals), "Annex-B splits");
    test.equal(nals.size(), (size_t)3, "three NAL units across 3- and 4-byte start codes");
    test.check(nals.size() == 3 && nals[0].size == 3 && nals[1].size == 2 && nals[2].size == 3,
               "NAL sizes exclude start codes");
    std::vector<uint8_t> lp;
    for (const NalRef &nal : nals) append_length_prefixed(lp, nal.data, nal.size);
    std::vector<NalRef> again;
    test.check(split_length_prefixed(lp.data(), lp.size(), 4, again) && again.size() == 3,
               "length-prefixed round trip");
    test.check(!split_length_prefixed(lp.data(), lp.size() - 1, 4, again),
               "truncated length-prefixed packet is rejected");
    test.check(starts_with_start_code(packet, sizeof(packet)), "start code detected");
    test.check(!starts_with_start_code(lp.data(), lp.size()), "length prefix is not a start code");
  }

  test.section("H.264 parameter sets");
  {
    const auto sps = h264_sps(20, 15, 0);
    int w = 0, h = 0;
    test.check(h264_sps_dimensions(sps.data(), sps.size(), w, h) && w == 320 && h == 240,
               "SPS describes 320x240");
    const auto sps1080 = h264_sps(120, 68, 4);
    test.check(h264_sps_dimensions(sps1080.data(), sps1080.size(), w, h) && w == 1920 && h == 1080,
               "cropped SPS describes 1920x1080");

    const std::vector<uint8_t> pps = {0x68, 0xce, 0x3c, 0x80};
    const std::vector<uint8_t> idr = {0x65, 0x88, 0x84, 0x00};
    const auto packet = annexb({sps, pps, idr});
    std::vector<NalRef> nals;
    split_annexb(packet.data(), packet.size(), nals);
    ParamSets ps(AVB_VIDEO_CODEC_H264);
    test.check(ps.update(nals), "first parameter sets are a change");
    test.check(!ps.update(nals), "repeated parameter sets are no change");
    test.check(ps.complete(), "SPS + PPS complete H.264");
    test.check(is_random_access_nal(AVB_VIDEO_CODEC_H264, nal_type(AVB_VIDEO_CODEC_H264, idr.data(), idr.size())),
               "IDR is random access");

    const auto avcc = ps.configuration_record();
    test.check(avcc.size() > 8 && avcc[0] == 1 && avcc[1] == 66 && (avcc[4] & 3) == 3,
               "avcC header carries profile and 4-byte lengths");
    ParamSets loaded(AVB_VIDEO_CODEC_H264);
    test.equal(loaded.load_extradata(avcc.data(), avcc.size()), 4, "avcC declares 4-byte lengths");
    test.check(loaded.sps().size() == 1 && loaded.sps()[0] == sps &&
                   loaded.pps().size() == 1 && loaded.pps()[0] == pps,
               "avcC round trip keeps SPS/PPS");
    ParamSets from_annexb(AVB_VIDEO_CODEC_H264);
    const auto sets = annexb({sps, pps});
    test.equal(from_annexb.load_extradata(sets.data(), sets.size()), 0, "Annex-B extradata has no length size");
    test.check(from_annexb.complete(), "Annex-B extradata seeds parameter sets");
  }

  test.section("HEVC HDR signalling");
  {
    VideoSignal signal;
    const auto sps = hevc_sps(true);
    test.check(hevc_sps_video_signal(sps.data(), sps.size(), signal), "SPS with VUI parses");
    test.check(signal.primaries == 9 && signal.transfer == 16 && signal.matrix == 9 &&
                   !signal.full_range && signal.bit_depth == 10,
               "VUI states BT.2020 / PQ / BT.2020 NCL, limited range, 10 bits");
    int w = 0, h = 0;
    test.check(hevc_sps_dimensions(sps.data(), sps.size(), w, h) && w == 320 && h == 240,
               "the same SPS still gives its size");
    const auto bare = hevc_sps(false);
    VideoSignal unstated;
    test.check(hevc_sps_video_signal(bare.data(), bare.size(), unstated) &&
                   unstated.primaries == 2 && unstated.transfer == 2 && unstated.bit_depth == 10,
               "an SPS without VUI states nothing");

    avb_hdr_metadata hdr{};
    hdr.has_mastering_display = 1;
    hdr.red_x = 0.708, hdr.red_y = 0.292;
    hdr.green_x = 0.170, hdr.green_y = 0.797;
    hdr.blue_x = 0.131, hdr.blue_y = 0.046;
    hdr.white_x = 0.3127, hdr.white_y = 0.3290;
    hdr.max_luminance = 1000.0;
    hdr.min_luminance = 0.0001;
    hdr.has_content_light_level = 1;
    hdr.max_content_light_level = 1000;
    hdr.max_frame_average_light_level = 400;
    const auto sei = hevc_hdr_sei(hdr);
    std::vector<uint8_t> expected = {137, 24};
    auto u16 = [&](uint32_t v) {
      expected.push_back((uint8_t)(v >> 8));
      expected.push_back((uint8_t)v);
    };
    // Green, blue, red, white in 0.00002 steps; luminance in 0.0001 cd/m2.
    for (uint32_t v : {8500u, 39850u, 6550u, 2300u, 35400u, 14600u, 15635u, 16450u}) u16(v);
    u16(10000000u >> 16);
    u16(10000000u & 0xffff);
    u16(0);
    u16(1);
    expected.insert(expected.end(), {144, 4});
    u16(1000);
    u16(400);
    expected.push_back(0x80);
    test.check(sei.size() > 2 && sei[0] == 0x4e && sei[1] == 0x01, "a prefix SEI NAL header");
    test.check(sei.size() > 2 && nal_to_rbsp(sei.data() + 2, sei.size() - 2) == expected,
               "mastering display and light levels in HEVC's order and units");
    test.equal(sei.size(), expected.size() + 3, "the minimum luminance's zeros are escaped once");
    test.check(hevc_sei_payload_types(sei.data(), sei.size()) == std::vector<int>{137, 144},
               "both messages read back");
    hdr.has_mastering_display = 0;
    const auto light = hevc_hdr_sei(hdr);
    test.check(hevc_sei_payload_types(light.data(), light.size()) == std::vector<int>{144},
               "light levels alone");
    hdr.has_content_light_level = 0;
    test.check(hevc_hdr_sei(hdr).empty(), "nothing asked for, no SEI");
    test.check(hevc_sei_payload_types(sps.data(), sps.size()).empty(), "an SPS is no SEI");
  }

  test.section("AAC and Opus configuration");
  {
    const auto asc = aac_audio_specific_config(48000, 2);
    test.check(asc.size() == 2 && asc[0] == 0x11 && asc[1] == 0x90, "48 kHz stereo AAC-LC ASC is 11 90");
    int rate = 0, channels = 0, object = 0;
    test.check(aac_parse_audio_specific_config(asc.data(), asc.size(), rate, channels, object) &&
                   rate == 48000 && channels == 2 && object == 2,
               "ASC parses back");
    const auto odd = aac_audio_specific_config(37800, 1);
    test.check(aac_parse_audio_specific_config(odd.data(), odd.size(), rate, channels, object) &&
                   rate == 37800 && channels == 1,
               "explicit-rate ASC round trip");
    const auto esds = aac_esds_from_asc(asc.data(), asc.size());
    test.check(aac_asc_from_esds(esds.data(), esds.size()) == asc, "ES descriptor round trip");

    // 7-byte ADTS header (protection absent) for a 10-byte frame.
    const uint8_t adts[] = {0xff, 0xf1, 0x50, 0x80, 0x01, 0x5f, 0xfc, 1, 2, 3};
    test.equal(aac_adts_header_size(adts, sizeof(adts)), (size_t)7, "ADTS header detected");
    test.equal(aac_adts_header_size(asc.data(), asc.size()), (size_t)0, "raw AAC has no ADTS header");

    const auto head = opus_head(2, 312, 48000);
    int pre_skip = 0;
    test.check(head.size() == 19 && opus_parse_head(head.data(), head.size(), channels, pre_skip, rate) &&
                   channels == 2 && pre_skip == 312 && rate == 48000,
               "OpusHead round trip");
  }

  test.section("stream API null safety");
  {
    avb_stream_encoder *enc = nullptr;
    avb_stream_decoder *dec = nullptr;
    test.equal(avb_stream_encoder_open_video(nullptr, nullptr), AVB_ERROR_INVALID_ARGUMENT, "NULL video open");
    test.equal(avb_stream_encoder_open_audio(&enc, nullptr), AVB_ERROR_INVALID_ARGUMENT, "NULL audio params");
    test.equal(avb_stream_decoder_open(&dec, nullptr), AVB_ERROR_INVALID_ARGUMENT, "NULL decode params");
    test.equal(avb_stream_encoder_receive_packet(nullptr, nullptr), AVB_ERROR_INVALID_ARGUMENT, "NULL receive");
    test.equal(avb_stream_decoder_send_packet(nullptr, nullptr), AVB_ERROR_INVALID_ARGUMENT, "NULL send");
    test.check(avb_stream_encoder_get_last_error(nullptr) == nullptr, "NULL encoder error");
    avb_stream_encoder_close(nullptr);
    avb_stream_decoder_close(nullptr);
    const auto vp = avb_video_stream_encode_params_default();
    test.check(vp.max_b_frames == -1 && vp.repeat_parameter_sets == 1 && vp.video.enable == 1,
               "video stream defaults");
    const auto dp = avb_stream_decode_params_default();
    test.check(dp.is_video == 1 && dp.video_memory == AVB_VIDEO_MEMORY_CPU, "decode defaults");
  }

  return test.finish("bitstream contract");
}
