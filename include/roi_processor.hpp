#pragma once

#include "ffmpeg_raii.hpp"
#include "object_detector.hpp"

#include <cstddef>
#include <span>

namespace roi_streamer {

struct RoiQuantizationConfig {
    int background_qp_offset{14};
    int foreground_qp_offset{-10};
};

std::size_t attach_regions_of_interest(
    AVFrame& frame,
    std::span<const Detection> detections,
    const RoiQuantizationConfig& config = {});

void draw_roi_debug_overlay(
    AVFrame& frame,
    std::span<const Detection> detections);

}
