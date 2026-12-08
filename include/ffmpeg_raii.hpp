#pragma once

#include <array>
#include <memory>
#include <stdexcept>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <x264.h>
}

namespace roi_streamer {

struct AVFrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        if (frame) {
            av_frame_free(&frame);
        }
    }
};

struct AVPacketDeleter {
    void operator()(AVPacket* packet) const noexcept {
        if (packet) {
            av_packet_free(&packet);
        }
    }
};

struct AVCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        if (ctx) {
            avcodec_free_context(&ctx);
        }
    }
};

struct AVCodecParserDeleter {
    void operator()(AVCodecParserContext* parser) const noexcept {
        if (parser) {
            av_parser_close(parser);
        }
    }
};

struct SwsContextDeleter {
    void operator()(SwsContext* ctx) const noexcept {
        if (ctx) {
            sws_freeContext(ctx);
        }
    }
};

struct X264EncoderDeleter {
    void operator()(x264_t* encoder) const noexcept {
        if (encoder) {
            x264_encoder_close(encoder);
        }
    }
};

using AVFramePtr = std::unique_ptr<AVFrame, AVFrameDeleter>;
using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;
using AVCodecContextPtr = std::unique_ptr<AVCodecContext, AVCodecContextDeleter>;
using AVCodecParserPtr = std::unique_ptr<AVCodecParserContext, AVCodecParserDeleter>;
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;
using X264EncoderPtr = std::unique_ptr<x264_t, X264EncoderDeleter>;

inline AVFramePtr make_av_frame() {
    AVFramePtr frame(av_frame_alloc());
    if (!frame) {
        throw std::runtime_error("Failed to allocate AVFrame");
    }
    return frame;
}

inline AVPacketPtr make_av_packet() {
    AVPacketPtr packet(av_packet_alloc());
    if (!packet) {
        throw std::runtime_error("Failed to allocate AVPacket");
    }
    return packet;
}

inline AVCodecContextPtr make_av_codec_context(const AVCodec* codec) {
    AVCodecContextPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) {
        throw std::runtime_error("Failed to allocate AVCodecContext");
    }
    return ctx;
}

inline AVCodecParserPtr make_av_codec_parser(AVCodecID codec_id) {
    AVCodecParserPtr parser(av_parser_init(codec_id));
    if (!parser) {
        throw std::runtime_error("Failed to initialize AVCodecParserContext");
    }
    return parser;
}

inline std::string format_ffmpeg_error(int error_code) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
    if (av_strerror(error_code, buffer.data(), buffer.size()) == 0) {
        return std::string(buffer.data());
    }
    return "FFmpeg error code " + std::to_string(error_code);
}

}
