// Build-time capability/ABI probe only. Opens no file, device or network URL.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/version.h>
#include <libavformat/avformat.h>
#include <libavformat/version.h>
#include <libavutil/avutil.h>
#include <libavutil/version.h>
#include <libavutil/log.h>
#include <libswresample/swresample.h>
#include <libswresample/version.h>
#include <libswscale/swscale.h>
#include <libswscale/version.h>
#include <vpx/vpx_codec.h>
}

#include <cstring>
#include <iostream>
#include <stdexcept>

namespace {
void Require(bool condition, const char* text) {
  if (!condition) throw std::runtime_error(text);
}
void CheckEncoder(const char* name, bool video) {
  const auto* codec = avcodec_find_encoder_by_name(name);
  Require(codec != nullptr, "Required native encoder missing");
  AVCodecContext* context = avcodec_alloc_context3(codec);
  Require(context != nullptr, "Native encoder allocation failed");
  context->thread_count = 1;
  if (video) {
    context->width = 640; context->height = 480;
    context->time_base = AVRational{1,30};
    context->framerate = AVRational{30,1};
    context->pix_fmt = AV_PIX_FMT_YUV420P;
  } else {
    context->sample_rate = 16000;
    context->sample_fmt = AV_SAMPLE_FMT_FLTP;
    context->bit_rate = 20000;
    context->profile = AV_PROFILE_AAC_LOW;
    context->time_base = AVRational{1,16000};
    av_channel_layout_default(&context->ch_layout,1);
  }
  const int result = avcodec_open2(context,codec,nullptr);
  avcodec_free_context(&context);
  Require(result >= 0, "Required native encoder cannot open");
}
}

int main() {
  av_log_set_level(AV_LOG_ERROR);
  try {
    for (const auto* license : {avcodec_license(),avformat_license(),avutil_license(),
                               swresample_license(),swscale_license()}) {
      Require(license && !std::strcmp(license,"LGPL version 2.1 or later"), "Unexpected native license");
    }
    Require(!std::strcmp(av_version_info(),"9.0.2"), "Unexpected FFmpeg version");
    Require(!std::strcmp(vpx_codec_version_str(),"v1.17.0"), "Unexpected libvpx version");
    Require(avcodec_version() == LIBAVCODEC_VERSION_INT &&
        avformat_version() == LIBAVFORMAT_VERSION_INT && avutil_version() == LIBAVUTIL_VERSION_INT &&
        swresample_version() == LIBSWRESAMPLE_VERSION_INT && swscale_version() == LIBSWSCALE_VERSION_INT,
        "Header/runtime ABI mismatch");
    Require(avcodec_find_decoder_by_name("aac") && avcodec_find_decoder_by_name("vp8"),
        "Required native decoder missing");
    Require(!avcodec_find_encoder_by_name("libx264") && !avcodec_find_encoder_by_name("libfdk_aac"),
        "Unrequested encoder present");
    Require(av_guess_format("ipod",nullptr,nullptr) && av_guess_format("matroska",nullptr,nullptr) &&
        av_find_input_format("mov") && av_find_input_format("matroska"), "Required container missing");
    for (int output : {0,1}) {
      void* state = nullptr;
      int count = 0;
      while (const auto* protocol = avio_enum_protocols(&state,output)) {
        Require(!std::strcmp(protocol,"file"), "Unrequested URL protocol present");
        ++count;
      }
      Require(count == 1, "File-only protocol configuration changed");
    }
    CheckEncoder("aac",false);
    CheckEncoder("libvpx",true);
    std::cout << "{\"version\":1,\"ffmpeg\":\"9.0.2\",\"vpx\":\"1.17.0\","
        "\"license\":\"LGPL version 2.1 or later\",\"aacEncoder\":true,\"vp8Encoder\":true,"
        "\"aacDecoder\":true,\"vp8Decoder\":true,\"m4a\":true,\"matroska\":true,"
        "\"fileOnly\":true,\"abiMatched\":true}\n";
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
