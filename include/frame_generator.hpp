#pragma once

#include "ffmpeg_raii.hpp"
#include <cstdint>

namespace roi_streamer {

class SyntheticFrameGenerator {
public:
    static constexpr int kMinDimension = 16;
    static constexpr int kMaxWidth = 7680;
    static constexpr int kMaxHeight = 4320;

    SyntheticFrameGenerator(int width, int height);

    AVFramePtr generate_next();

    int width() const noexcept { return width_; }
    int height() const noexcept { return height_; }
    int64_t frame_index() const noexcept { return frame_index_; }

private:
    int width_;
    int height_;
    int64_t frame_index_{0};
};

}
