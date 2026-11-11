#include "monitor_video_normalizer.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/avutil.h>
#include <libavutil/version.h>
#include <libswscale/swscale.h>
#include <libswscale/version.h>
}

#include <algorithm>
#include <memory>
#include <string>

namespace nonet {
namespace {

struct FrameDeleter {
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using Frame = std::unique_ptr<AVFrame, FrameDeleter>;

bool MinimalLgplRuntime() {
  const char* scale_license = swscale_license();
  const char* util_license = avutil_license();
  const char* raw_configuration = swscale_configuration();
  if (!scale_license || !util_license || !raw_configuration ||
      std::string(scale_license) != "LGPL version 2.1 or later" ||
      std::string(util_license) != "LGPL version 2.1 or later" ||
      swscale_version() != LIBSWSCALE_VERSION_INT || avutil_version() != LIBAVUTIL_VERSION_INT) {
    return false;
  }
  // Defence in depth only. The eventual build/packaging recipe must separately
  // verify archives, shared libraries and corresponding source provenance.
  const std::string configuration = std::string(" ") + raw_configuration + " ";
  for (const char* required : {"--disable-gpl", "--disable-nonfree", "--disable-network",
                              "--disable-everything", "--disable-autodetect", "--enable-shared"}) {
    if (configuration.find(std::string(" ") + required + " ") == std::string::npos) return false;
  }
  for (const char* forbidden : {"--enable-gpl", "--enable-nonfree", "--enable-version3"}) {
    if (configuration.find(std::string(" ") + forbidden + " ") != std::string::npos) return false;
  }
  return true;
}

void RotatePlane(const std::uint8_t* source, std::size_t width, std::size_t height,
    int rotation, std::uint8_t* destination, int destination_stride) {
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      std::size_t dx = x, dy = y;
      switch (rotation) {
        case 90: dx = height - 1 - y; dy = x; break;
        case 180: dx = width - 1 - x; dy = height - 1 - y; break;
        case 270: dx = y; dy = width - 1 - x; break;
        default: break;
      }
      destination[dy * static_cast<std::size_t>(destination_stride) + dx] = source[y * width + x];
    }
  }
}

bool Allocate(Frame& frame, int width, int height) {
  // FFmpeg 9.0.2 frame.c:get_video_buffer: default alignment is at most64,
  // padded height is a multiple of32, plus eight alignment units of padding.
  // Check native allocation, not just visible bytes: a thin frame otherwise
  // multiplies the recording worker's memory well beyond the queue ceiling.
  constexpr std::size_t alignment = 64, height_alignment = 32;
  const auto padded_height = (static_cast<std::size_t>(height) + height_alignment - 1) & ~(height_alignment - 1);
  const int padded_bytes = av_image_get_buffer_size(AV_PIX_FMT_YUV420P,
      width, static_cast<int>(padded_height), static_cast<int>(alignment));
  if (padded_bytes <= 0 || static_cast<std::size_t>(padded_bytes) >
      LocalPcmQueue::max_bytes - 8 * alignment) return false;
  frame->format = AV_PIX_FMT_YUV420P;
  frame->width = width;
  frame->height = height;
  frame->color_range = AVCOL_RANGE_MPEG;
  frame->sample_aspect_ratio = AVRational{1, 1};
  // Use libavutil's default alignment/padding, including for odd/tiny frames.
  // A tightly packed callback copy is not a native SIMD scratch allocation.
  return av_frame_get_buffer(frame.get(), 0) >= 0;
}

}  // namespace

MonitorVideoNormalizer::MonitorVideoNormalizer() {
  if (!MinimalLgplRuntime()) {
    failure_ = MonitorVideoNormalizationFailure::library;
    return;
  }
  scaler_ = sws_alloc_context();
  if (!scaler_) {
    failure_ = MonitorVideoNormalizationFailure::allocation;
    return;
  }
  // A single serial writer owns this context. Keep normalization off callbacks
  // without creating an automatic pool per active recorder.
  scaler_->threads = 1;
}

MonitorVideoNormalizer::~MonitorVideoNormalizer() { sws_freeContext(scaler_); }

std::optional<NormalizedMonitorVideo> MonitorVideoNormalizer::Fail(
    MonitorVideoNormalizationFailure reason) {
  if (failure_ == MonitorVideoNormalizationFailure::none) failure_ = reason;
  return std::nullopt;
}

std::optional<NormalizedMonitorVideo> MonitorVideoNormalizer::Convert(const LocalVideoBlock& block) {
  if (failure_ != MonitorVideoNormalizationFailure::none) return std::nullopt;
  // The worker must revalidate owned input before arithmetic, allocation or any
  // native scaler call; public struct fields alone are no proof of admission.
  if (!block.valid()) return Fail(MonitorVideoNormalizationFailure::input);
  try {
    const bool sideways = block.rotation == 90 || block.rotation == 270;
    const int input_width = sideways ? block.height : block.width;
    const int input_height = sideways ? block.width : block.height;
    const auto input_layout = LocalI420Layout::Create(block.width, block.height);
    constexpr int width = NormalizedMonitorVideo::width, height = NormalizedMonitorVideo::height;
    int picture_width = width, picture_height = height;
    // Products are bounded by the validated frame ceiling. Chroma alignment
    // rounds down to even pixels; fit/letterbox never crops the person's image.
    if (static_cast<std::int64_t>(input_width) * height >
        static_cast<std::int64_t>(input_height) * width) {
      picture_height = static_cast<int>(static_cast<std::int64_t>(input_height) * width / input_width);
    } else {
      picture_width = static_cast<int>(static_cast<std::int64_t>(input_width) * height / input_height);
    }
    picture_width = std::max(2, picture_width & ~1);
    picture_height = std::max(2, picture_height & ~1);
    const int x = ((width - picture_width) / 2) & ~1;
    const int y = ((height - picture_height) / 2) & ~1;
    const auto canvas_layout = LocalI420Layout::Create(width, height);
    NormalizedMonitorVideo output{x, y, picture_width, picture_height, block.local_ns,
        std::vector<std::uint8_t>(canvas_layout->bytes())};
    Frame source(av_frame_alloc()), destination(av_frame_alloc());
    if (!source || !destination) return Fail(MonitorVideoNormalizationFailure::allocation);
    if (!Allocate(source, input_width, input_height) ||
        !Allocate(destination, picture_width, picture_height)) {
      return Fail(MonitorVideoNormalizationFailure::allocation);
    }
    RotatePlane(block.bytes.data(), input_layout->width, input_layout->height,
        block.rotation, source->data[0], source->linesize[0]);
    RotatePlane(block.bytes.data() + block.y_bytes,
        input_layout->chroma_width, input_layout->chroma_height, block.rotation,
        source->data[1], source->linesize[1]);
    RotatePlane(block.bytes.data() + block.y_bytes + block.chroma_bytes,
        input_layout->chroma_width, input_layout->chroma_height, block.rotation,
        source->data[2], source->linesize[2]);
    std::uint8_t* canvas[] = {output.bytes.data(), output.bytes.data() + canvas_layout->y_bytes,
        output.bytes.data() + canvas_layout->y_bytes + canvas_layout->chroma_bytes, nullptr};
    const std::ptrdiff_t strides[] = {width, width / 2, width / 2, 0};
    if (av_image_fill_black(canvas, strides, AV_PIX_FMT_YUV420P,
                            AVCOL_RANGE_MPEG, width, height) < 0) {
      return Fail(MonitorVideoNormalizationFailure::scale);
    }
    // Current FFmpeg frame API: one context accepts dimension changes. Its
    // default scaler is retained; no home-grown resampling/filter threshold.
    if (sws_scale_frame(scaler_, destination.get(), source.get()) < 0) {
      return Fail(MonitorVideoNormalizationFailure::scale);
    }
    // libswscale may write aligned scratch pixels beyond its visible width.
    // Scale into its own padded picture, then copy visible rows into the black
    // canvas; never let SIMD scratch overwrite a letterbox sub-rectangle.
    for (int row = 0; row < picture_height; ++row) {
      std::memcpy(canvas[0] + (row + y) * width + x,
          destination->data[0] + row * destination->linesize[0], picture_width);
    }
    for (int row = 0; row < picture_height / 2; ++row) {
      std::memcpy(canvas[1] + (row + y / 2) * (width / 2) + x / 2,
          destination->data[1] + row * destination->linesize[1], picture_width / 2);
      std::memcpy(canvas[2] + (row + y / 2) * (width / 2) + x / 2,
          destination->data[2] + row * destination->linesize[2], picture_width / 2);
    }
    return output;
  } catch (...) { return Fail(MonitorVideoNormalizationFailure::allocation); }
}

}  // namespace nonet
