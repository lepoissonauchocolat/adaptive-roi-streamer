#pragma once

#include "ffmpeg_raii.hpp"
#include <cstdint>

namespace roi_streamer {

class SyntheticFrameGenerator {
public:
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
