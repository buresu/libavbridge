// 10-bit (HDR) video: P010 output and the colour metadata.
//
// The fixture is 10-bit HEVC tagged PQ / BT.2020, a flat picture of luma 600
// and neutral chroma (512) in 10-bit codes. With accept_high_bit_depth_video
// a backend that can keeps all ten bits (P010); without it, or where it
// cannot, the picture is NV12 at eight (luma 150).
//
// Usage: avb_high_bit_depth <fixture.mp4> [backend]

#include "test.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using avb::test::Context;

constexpr int kLuma10 = 600;
constexpr int kChroma10 = 512;

// The sample at (x, y) of a plane, in 10-bit codes.
int sample10(const avb_video_frame &frame, int plane, int x, int y) {
  const unsigned char *row =
      frame.plane_data[plane] + static_cast<size_t>(y) * frame.plane_stride[plane];
  if (frame.format == AVB_PIXEL_FORMAT_P010) {
    uint16_t value = 0;
    std::memcpy(&value, row + static_cast<size_t>(x) * 2, sizeof(value));
    return value >> 6;
  }
  return row[x] * 4;
}

enum class Outcome { ok, skipped, failed };

Outcome check(Context &test, const char *path, avb_backend backend,
              bool accept, bool p010_expected) {
  test.section(accept ? "P010 accepted" : "NV12 only");
  avb_decode_options options = avb_decode_options_default();
  options.backend = backend;
  options.enable_audio = 0;
  options.video_format = AVB_PIXEL_FORMAT_NV12;
  options.accept_high_bit_depth_video = accept ? 1 : 0;
  avb_decoder *decoder = nullptr;
  const avb_result opened = avb_decoder_open(&decoder, path, &options);
  avb_video_frame frame{};
  const avb_result read = opened == AVB_OK
                              ? avb_decoder_read_video_frame(decoder, &frame)
                              : opened;
  if (read != AVB_OK) {
    // 10-bit HEVC is a codec the platform may not have (Windows needs the
    // HEVC extension): not this test's to fail.
    std::printf("SKIP: 10-bit HEVC does not decode here: %s\n",
                avb::test::decoder_error(decoder));
    avb_decoder_close(decoder);
    return Outcome::skipped;
  }

  if (p010_expected)
    test.equal(frame.format, AVB_PIXEL_FORMAT_P010,
               "a 10-bit source arrives as P010 when accepted");
  else if (!accept)
    test.equal(frame.format, AVB_PIXEL_FORMAT_NV12,
               "NV12 is kept when P010 is not accepted");
  test.check(frame.format == AVB_PIXEL_FORMAT_P010 ||
                 frame.format == AVB_PIXEL_FORMAT_NV12,
             "the frame is NV12 or P010");
  test.equal(frame.plane_count, 2, "two planes");
  const int sample_bytes = frame.format == AVB_PIXEL_FORMAT_P010 ? 2 : 1;
  test.check(frame.plane_stride[0] >= frame.width * sample_bytes,
             "the luma stride covers a row");
  test.check(frame.plane_stride[1] >= (frame.width + 1) / 2 * 2 * sample_bytes,
             "the chroma stride covers a row");

  // Ten bits are exact to a code or two through the encode; eight to a step.
  const double tolerance = frame.format == AVB_PIXEL_FORMAT_P010 ? 3.0 : 5.0;
  test.near(sample10(frame, 0, frame.width / 2, frame.height / 2), kLuma10,
            tolerance, "luma keeps its value");
  const int chroma_x = (frame.width / 4) * 2;
  test.near(sample10(frame, 1, chroma_x, frame.height / 4), kChroma10,
            tolerance, "Cb keeps its value");
  test.near(sample10(frame, 1, chroma_x + 1, frame.height / 4), kChroma10,
            tolerance, "Cr keeps its value");

  test.equal(frame.color_transfer, AVB_COLOR_TRANSFER_PQ,
             "the PQ transfer is reported");
  test.equal(frame.color_primaries, AVB_COLOR_PRIMARIES_BT2020,
             "the BT.2020 primaries are reported");
  test.equal(frame.color_matrix, AVB_COLOR_MATRIX_BT2020_NCL,
             "the BT.2020 matrix is reported");

  avb_decoder_release_video_frame(decoder, &frame);
  avb_decoder_close(decoder);
  return Outcome::ok;
}

} // namespace

int main(int argc, char *argv[]) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: %s <fixture.mp4> [backend]\n", argv[0]);
    return 2;
  }
  avb_backend backend = AVB_BACKEND_AUTO;
  if (argc >= 3 && !avb::test::parse_backend(argv[2], backend)) {
    std::fprintf(stderr, "unknown backend '%s'\n", argv[2]);
    return 2;
  }
  if (!avb::test::backend_is_built(backend)) {
    std::printf("SKIP: backend '%s' is not built\n", avb_backend_name(backend));
    return avb::test::skip;
  }

  // The backends that produce P010; the others keep NV12, which is allowed.
  const bool p010 = backend == AVB_BACKEND_FFMPEG ||
                    backend == AVB_BACKEND_MEDIAFOUNDATION;
  Context test;
  if (check(test, argv[1], backend, true, p010) == Outcome::skipped)
    return avb::test::skip;
  check(test, argv[1], backend, false, false);
  return test.finish("high bit depth");
}
