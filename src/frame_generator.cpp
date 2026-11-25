#include "frame_generator.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace roi_streamer {

namespace {

int ping_pong(int value, int limit) {
    if (limit <= 0) {
        return 0;
    }
    int cycle = limit * 2;
    int mod = value % cycle;
    return mod < limit ? mod : (cycle - mod);
}

}

SyntheticFrameGenerator::SyntheticFrameGenerator(int width, int height)
    : width_(width), height_(height) {
    if (width_ <= 0 || height_ <= 0 || (width_ % 2 != 0) || (height_ % 2 != 0)) {
        throw std::invalid_argument("Frame dimensions must be positive even integers for YUV420P");
    }
}

AVFramePtr SyntheticFrameGenerator::generate_next() {
    AVFramePtr frame = make_av_frame();
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width_;
    frame->height = height_;

    if (av_frame_get_buffer(frame.get(), 32) < 0) {
        throw std::runtime_error("Failed to allocate AVFrame image buffers");
    }
    if (av_frame_make_writable(frame.get()) < 0) {
        throw std::runtime_error("Failed to make AVFrame writable");
    }

    const int t = static_cast<int>(frame_index_);
    const int box_w = std::max(32, width_ / 5);
    const int box_h = std::max(32, height_ / 5);
    const int box_x = ping_pong(t * 6, std::max(1, width_ - box_w));
    const int box_y = ping_pong(t * 4, std::max(1, height_ - box_h));

    for (int y = 0; y < height_; ++y) {
        uint8_t* row = frame->data[0] + y * frame->linesize[0];
        const bool in_box_y = (y >= box_y && y < box_y + box_h);
        for (int x = 0; x < width_; ++x) {
            if (in_box_y && x >= box_x && x < box_x + box_w) {
                const bool border = (x - box_x < 4) || (box_x + box_w - 1 - x < 4) ||
                                    (y - box_y < 4) || (box_y + box_h - 1 - y < 4);
                row[x] = border ? 240 : static_cast<uint8_t>(180 + ((x + y + t * 3) % 55));
            } else {
                const int wave = ((x + y + t * 4) / 2) & 0x7F;
                row[x] = static_cast<uint8_t>(32 + wave);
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
        uint8_t* u_row = frame->data[1] + y * frame->linesize[1];
        uint8_t* v_row = frame->data[2] + y * frame->linesize[2];
        const bool in_box_y = (y >= box_cy0 && y < box_cy1);
        for (int x = 0; x < chroma_w; ++x) {
            if (in_box_y && x >= box_cx0 && x < box_cx1) {
                u_row[x] = 64;
                v_row[x] = 216;
            } else {
                u_row[x] = static_cast<uint8_t>(128 + ((y + t * 2) % 64) - 32);
                v_row[x] = static_cast<uint8_t>(128 + ((x + t * 3) % 64) - 32);
            }
        }
    }

    frame->pts = frame_index_++;
    return frame;
}

}
