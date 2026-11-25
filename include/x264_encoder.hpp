#pragma once

#include "ffmpeg_raii.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace roi_streamer {

struct EncoderConfig {
    int width{640};
    int height{480};
    int fps{30};
    int bitrate_kbps{1000};
    int max_nal_size{1350};
    std::string preset{"ultrafast"};
    std::string tune{"zerolatency"};
};

struct EncodedNal {
    std::vector<uint8_t> payload;
    int type{0};
    int priority{0};
};

struct EncodedFrame {
    std::vector<EncodedNal> nals;
    int64_t pts{0};
    bool is_keyframe{false};
};

class X264Encoder {
public:
    explicit X264Encoder(const EncoderConfig& config);

    X264Encoder(const X264Encoder&) = delete;
    X264Encoder& operator=(const X264Encoder&) = delete;

    X264Encoder(X264Encoder&&) noexcept = default;
    X264Encoder& operator=(X264Encoder&&) noexcept = default;

    EncodedFrame encode(const AVFrame& frame);
    std::vector<EncodedFrame> flush();

private:
    EncoderConfig config_;
    X264EncoderPtr encoder_;
};

}
