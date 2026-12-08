#include "roi_processor.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace roi_streamer {

namespace {

constexpr int kMinQpOffset = -51;
constexpr int kMaxQpOffset = 51;

bool has_finite_coordinates(const Detection& detection) noexcept {
    return std::isfinite(detection.left) &&
           std::isfinite(detection.top) &&
           std::isfinite(detection.right) &&
           std::isfinite(detection.bottom);
}

void paint_yuv420p_pixel(AVFrame& frame, int x, int y, uint8_t luma, uint8_t chroma_u, uint8_t chroma_v) noexcept {
    if (x < 0 || y < 0 || x >= frame.width || y >= frame.height) {
        return;
    }
    const std::ptrdiff_t y_offset =
        static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(frame.linesize[0]) +
        static_cast<std::ptrdiff_t>(x);
    frame.data[0][y_offset] = luma;

    const int chroma_x = x / 2;
    const int chroma_y = y / 2;
    const std::ptrdiff_t u_offset =
        static_cast<std::ptrdiff_t>(chroma_y) * static_cast<std::ptrdiff_t>(frame.linesize[1]) +
        static_cast<std::ptrdiff_t>(chroma_x);
    const std::ptrdiff_t v_offset =
        static_cast<std::ptrdiff_t>(chroma_y) * static_cast<std::ptrdiff_t>(frame.linesize[2]) +
        static_cast<std::ptrdiff_t>(chroma_x);
    frame.data[1][u_offset] = chroma_u;
    frame.data[2][v_offset] = chroma_v;
}

}

std::size_t attach_regions_of_interest(
    AVFrame& frame,
    std::span<const Detection> detections,
    const RoiQuantizationConfig& config) {
    if (frame.width <= 0 || frame.height <= 0) {
        throw std::invalid_argument("Cannot attach ROI side data to AVFrame with non-positive dimensions");
    }

    av_frame_remove_side_data(&frame, AV_FRAME_DATA_REGIONS_OF_INTEREST);

    const int clamped_background_qp = std::clamp(config.background_qp_offset, kMinQpOffset, kMaxQpOffset);
    const int clamped_foreground_qp = std::clamp(config.foreground_qp_offset, kMinQpOffset, kMaxQpOffset);

    std::vector<AVRegionOfInterest> regions;
    regions.reserve(1U + detections.size());

    AVRegionOfInterest background_region{};
    background_region.self_size = sizeof(AVRegionOfInterest);
    background_region.top = 0;
    background_region.bottom = frame.height;
    background_region.left = 0;
    background_region.right = frame.width;
    background_region.qoffset = AVRational{clamped_background_qp, 1};
    regions.push_back(background_region);

    for (const Detection& detection : detections) {
        if (!has_finite_coordinates(detection)) {
            continue;
        }
        const int left = std::clamp(static_cast<int>(std::floor(detection.left)), 0, frame.width);
        const int top = std::clamp(static_cast<int>(std::floor(detection.top)), 0, frame.height);
        const int right = std::clamp(static_cast<int>(std::ceil(detection.right)), left, frame.width);
        const int bottom = std::clamp(static_cast<int>(std::ceil(detection.bottom)), top, frame.height);
        if (right <= left || bottom <= top) {
            continue;
        }

        AVRegionOfInterest foreground_region{};
        foreground_region.self_size = sizeof(AVRegionOfInterest);
        foreground_region.top = top;
        foreground_region.bottom = bottom;
        foreground_region.left = left;
        foreground_region.right = right;
        foreground_region.qoffset = AVRational{clamped_foreground_qp, 1};
        regions.push_back(foreground_region);
    }

    if (regions.size() > std::numeric_limits<std::size_t>::max() / sizeof(AVRegionOfInterest)) {
        throw std::overflow_error("ROI side data byte size overflow");
    }

    const std::size_t total_bytes = regions.size() * sizeof(AVRegionOfInterest);
    AVFrameSideData* side_data = av_frame_new_side_data(
        &frame,
        AV_FRAME_DATA_REGIONS_OF_INTEREST,
        total_bytes);
    if (!side_data || !side_data->data) {
        throw std::runtime_error("Failed to allocate AV_FRAME_DATA_REGIONS_OF_INTEREST side data");
    }

    auto* destination = reinterpret_cast<AVRegionOfInterest*>(side_data->data);
    std::copy(regions.begin(), regions.end(), destination);

    return regions.size();
}

void draw_roi_debug_overlay(AVFrame& frame, std::span<const Detection> detections) {
    if (detections.empty()) {
        return;
    }
    if (frame.format != AV_PIX_FMT_YUV420P && frame.format != AV_PIX_FMT_YUVJ420P) {
        return;
    }
    if (!frame.data[0] || !frame.data[1] || !frame.data[2] ||
        frame.width <= 0 || frame.height <= 0 ||
        (frame.width % 2) != 0 || (frame.height % 2) != 0) {
        return;
    }
    const int required_chroma_stride = (frame.width + 1) / 2;
    if (frame.linesize[0] < frame.width ||
        frame.linesize[1] < required_chroma_stride ||
        frame.linesize[2] < required_chroma_stride) {
        return;
    }
    if (av_frame_make_writable(&frame) < 0) {
        return;
    }

    constexpr uint8_t kBoxLuma = 215;
    constexpr uint8_t kBoxChromaU = 44;
    constexpr uint8_t kBoxChromaV = 21;
    constexpr int kBorderThickness = 2;

    for (const Detection& detection : detections) {
        if (!has_finite_coordinates(detection)) {
            continue;
        }
        const int left = std::clamp(static_cast<int>(std::floor(detection.left)), 0, frame.width - 1);
        const int top = std::clamp(static_cast<int>(std::floor(detection.top)), 0, frame.height - 1);
        const int right = std::clamp(static_cast<int>(std::ceil(detection.right)) - 1, left, frame.width - 1);
        const int bottom = std::clamp(static_cast<int>(std::ceil(detection.bottom)) - 1, top, frame.height - 1);

        for (int thickness = 0; thickness < kBorderThickness; ++thickness) {
            const int top_row = std::min(top + thickness, bottom);
            const int bottom_row = std::max(bottom - thickness, top);
            for (int x = left; x <= right; ++x) {
                paint_yuv420p_pixel(frame, x, top_row, kBoxLuma, kBoxChromaU, kBoxChromaV);
                paint_yuv420p_pixel(frame, x, bottom_row, kBoxLuma, kBoxChromaU, kBoxChromaV);
            }

            const int left_col = std::min(left + thickness, right);
            const int right_col = std::max(right - thickness, left);
            for (int y = top; y <= bottom; ++y) {
                paint_yuv420p_pixel(frame, left_col, y, kBoxLuma, kBoxChromaU, kBoxChromaV);
                paint_yuv420p_pixel(frame, right_col, y, kBoxLuma, kBoxChromaU, kBoxChromaV);
            }
        }
    }
}

}
