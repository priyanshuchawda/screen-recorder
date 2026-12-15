#include <cstdio>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
}

int main() {
    const unsigned avformat = avformat_version();
    const unsigned avcodec = avcodec_version();
    const unsigned avutil = avutil_version();
    const unsigned swresample = swresample_version();
    const char* configuration = avformat_configuration();

    std::printf("libavformat=%u.%u.%u libavcodec=%u.%u.%u "
                "libavutil=%u.%u.%u libswresample=%u.%u.%u\n",
                AV_VERSION_MAJOR(avformat), AV_VERSION_MINOR(avformat),
                AV_VERSION_MICRO(avformat), AV_VERSION_MAJOR(avcodec),
                AV_VERSION_MINOR(avcodec), AV_VERSION_MICRO(avcodec),
                AV_VERSION_MAJOR(avutil), AV_VERSION_MINOR(avutil),
                AV_VERSION_MICRO(avutil), AV_VERSION_MAJOR(swresample),
                AV_VERSION_MINOR(swresample), AV_VERSION_MICRO(swresample));
    std::printf("libavformat configuration: %s\n",
                configuration ? configuration : "unavailable");

    return AV_VERSION_MAJOR(avformat) == 63 &&
                   AV_VERSION_MAJOR(avcodec) == 63 &&
                   AV_VERSION_MAJOR(avutil) == 61 &&
                   AV_VERSION_MAJOR(swresample) == 7
               ? 0
               : 1;
}
