#ifndef NONET_LINUX_MONITOR_CODEC_RUNTIME_H_
#define NONET_LINUX_MONITOR_CODEC_RUNTIME_H_

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>
#include <libswresample/version.h>
#include <libswscale/swscale.h>
#include <libswscale/version.h>
#include <vpx/vpx_codec.h>
}

#include <cstring>
#include <string>

namespace nonet {

// Shared helper-only runtime contract. Do not include in the Flutter parent.
inline bool MonitorRecordingRuntimeAllowed() {
  if (!av_version_info() || std::strcmp(av_version_info(), "9.0.2") ||
      !vpx_codec_version_str() || std::strcmp(vpx_codec_version_str(), "v1.17.0") ||
      avcodec_version() != LIBAVCODEC_VERSION_INT || avformat_version() != LIBAVFORMAT_VERSION_INT ||
      avutil_version() != LIBAVUTIL_VERSION_INT || swresample_version() != LIBSWRESAMPLE_VERSION_INT ||
      swscale_version() != LIBSWSCALE_VERSION_INT) return false;
  for (const auto* license : {avcodec_license(), avformat_license(), avutil_license(),
                              swresample_license(), swscale_license()}) {
    if (!license || std::strcmp(license, "LGPL version 2.1 or later")) return false;
  }
  for (const auto* raw : {avcodec_configuration(), avformat_configuration(), avutil_configuration(),
                          swresample_configuration(), swscale_configuration()}) {
    if (!raw) return false;
    const auto configuration = std::string(" ") + raw + " ";
    for (const char* flag : {"--disable-gpl", "--disable-nonfree", "--disable-network", "--disable-static",
                            "--disable-everything", "--disable-autodetect", "--enable-shared"}) {
      if (configuration.find(std::string(" ") + flag + " ") == std::string::npos) return false;
    }
    for (const char* flag : {"--enable-gpl", "--enable-nonfree", "--enable-version3"}) {
      if (configuration.find(std::string(" ") + flag + " ") != std::string::npos) return false;
    }
  }
  return true;
}

}  // namespace nonet
#endif
