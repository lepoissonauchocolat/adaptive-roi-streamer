#pragma once

#include "ffmpeg_raii.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace roi_streamer {

class H264Decoder {
public:
    static constexpr int64_t kDefaultMaxPixels = 3840LL * 2160LL;
    static constexpr std::size_t kDefaultMaxParserBufferBytes = 4 * 1024 * 1024;
    static constexpr std::size_t kMaxChunkBytes = 16 * 1024 * 1024;

    using FrameCallback = std::function<void(const AVFrame&)>;

    explicit H264Decoder(
        int64_t max_pixels = kDefaultMaxPixels,
        std::size_t max_parser_buffer_bytes = kDefaultMaxParserBufferBytes);

    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    H264Decoder(H264Decoder&&) noexcept = default;
    H264Decoder& operator=(H264Decoder&&) noexcept = default;

    int decode_nal_bytes(std::span<const uint8_t> data, const FrameCallback& on_frame);
    int flush(const FrameCallback& on_frame);

private:
    void ensure_initialized() const;
    int decode_chunk(std::span<const uint8_t> chunk, const FrameCallback& on_frame);
    int send_and_receive(const AVPacket* packet, const FrameCallback& on_frame);

    AVCodecContextPtr codec_ctx_;
    AVCodecParserPtr parser_;
    AVPacketPtr packet_;
    AVFramePtr frame_;
    std::vector<uint8_t> parse_buffer_;
    std::size_t max_parser_buffer_bytes_{kDefaultMaxParserBufferBytes};
    std::size_t unparsed_bytes_{0};
};

}
