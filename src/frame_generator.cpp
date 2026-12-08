#include "frame_generator.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace roi_streamer {

namespace {

int ping_pong(uint64_t value, int limit) {
    if (limit <= 0) {
        return 0;
    }
    const uint64_t ulimit = static_cast<uint64_t>(limit);
    const uint64_t cycle = ulimit * 2ULL;
    const uint64_t mod = value % cycle;
    const uint64_t pos = mod < ulimit ? mod : (cycle - mod);
    return static_cast<int>(pos);
}

}

SyntheticFrameGenerator::SyntheticFrameGenerator(int width, int height)
    : width_(width), height_(height) {
    if (width_ < kMinDimension || height_ < kMinDimension ||
        width_ > kMaxWidth || height_ > kMaxHeight ||
        (width_ % 2 != 0) || (height_ % 2 != 0)) {
        throw std::invalid_argument("Frame dimensions must be even integers within supported bounds");
    }
}

AVFramePtr SyntheticFrameGenerator::generate_next() {
    AVFramePtr frame = make_av_frame();
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width_;
    frame->height = height_;

    const int buffer_result = av_frame_get_buffer(frame.get(), 32);
    if (buffer_result < 0) {
        throw std::runtime_error("Failed to allocate AVFrame image buffers: " + format_ffmpeg_error(buffer_result));
    }
    const int writable_result = av_frame_make_writable(frame.get());
    if (writable_result < 0) {
        throw std::runtime_error("Failed to make AVFrame writable: " + format_ffmpeg_error(writable_result));
    }
    if (!frame->data[0] || !frame->data[1] || !frame->data[2] ||
        frame->linesize[0] < width_ ||
        frame->linesize[1] < width_ / 2 ||
        frame->linesize[2] < width_ / 2) {
        throw std::runtime_error("Invalid AVFrame buffer layout");
    }

    const uint64_t t = static_cast<uint64_t>(frame_index_);
    const int box_w = std::min(width_, std::max(32, width_ / 5));
    const int box_h = std::min(height_, std::max(32, height_ / 5));
    const int box_x = ping_pong(t * 6ULL, std::max(1, width_ - box_w));
    const int box_y = ping_pong(t * 4ULL, std::max(1, height_ - box_h));

    for (int y = 0; y < height_; ++y) {
        uint8_t* row = frame->data[0] + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(frame->linesize[0]);
        const bool in_box_y = (y >= box_y && y < box_y + box_h);
        const uint64_t uy = static_cast<uint64_t>(y);
        for (int x = 0; x < width_; ++x) {
            const uint64_t ux = static_cast<uint64_t>(x);
            if (in_box_y && x >= box_x && x < box_x + box_w) {
                const bool border = (x - box_x < 4) || (box_x + box_w - 1 - x < 4) ||
                                    (y - box_y < 4) || (box_y + box_h - 1 - y < 4);
                row[x] = border ? 240 : static_cast<uint8_t>(180ULL + ((ux + uy + t * 3ULL) % 55ULL));
            } else {
                const uint64_t wave = ((ux + uy + t * 4ULL) / 2ULL) & 0x7FULL;
                row[x] = static_cast<uint8_t>(32ULL + wave);
            }
        }
    }

    const int chroma_w = width_ / 2;
    const int chroma_h = height_ / 2;
    const int box_cx0 = box_x / 2;
    const int box_cx1 = (box_x + box_w) / 2;
    const int box_cy0 = box_y / 2;
    const int box_cy1 = (box_y + box_h) / 2;

    for (int y = 0; y < chroma_h; ++y) {
        uint8_t* u_row = frame->data[1] + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(frame->linesize[1]);
        uint8_t* v_row = frame->data[2] + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(frame->linesize[2]);
        const bool in_box_y = (y >= box_cy0 && y < box_cy1);
        const uint64_t uy = static_cast<uint64_t>(y);
        for (int x = 0; x < chroma_w; ++x) {
            const uint64_t ux = static_cast<uint64_t>(x);
            if (in_box_y && x >= box_cx0 && x < box_cx1) {
                u_row[x] = 64;
                v_row[x] = 216;
            } else {
                u_row[x] = static_cast<uint8_t>(96ULL + ((uy + t * 2ULL) % 64ULL));
                v_row[x] = static_cast<uint8_t>(96ULL + ((ux + t * 3ULL) % 64ULL));
            }
        }
    }

    frame->pts = frame_index_++;
    return frame;
}

}
