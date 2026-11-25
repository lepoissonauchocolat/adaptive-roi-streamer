#pragma once

#include "ffmpeg_raii.hpp"
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace roi_streamer {

class H264Decoder {
public:
    using FrameCallback = std::function<void(const AVFrame&)>;

    H264Decoder();

    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    H264Decoder(H264Decoder&&) noexcept = default;
    H264Decoder& operator=(H264Decoder&&) noexcept = default;

    int decode_nal_bytes(std::span<const uint8_t> data, const FrameCallback& on_frame);
    int flush(const FrameCallback& on_frame);

private:
    int send_and_receive(const AVPacket* packet, const FrameCallback& on_frame);

    AVCodecContextPtr codec_ctx_;
    AVCodecParserPtr parser_;
    AVPacketPtr packet_;
    AVFramePtr frame_;
    std::vector<uint8_t> parse_buffer_;
};

}
