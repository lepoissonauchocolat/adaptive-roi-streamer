#pragma once

#include "ffmpeg_raii.hpp"

#include <onnxruntime_cxx_api.h>

#include <cstdint>
#include <string>
#include <vector>

namespace roi_streamer {

struct Detection {
    float left{0.0f};
    float top{0.0f};
    float right{0.0f};
    float bottom{0.0f};
    float confidence{0.0f};
    int class_identifier{-1};
};

struct ObjectDetectorConfig {
    std::string model_path{"models/yolov8n.onnx"};
    float confidence_threshold{0.45f};
    float iou_threshold{0.45f};
    std::vector<int> target_class_identifiers{};
    int intra_op_num_threads{4};
};

class ObjectDetector {
public:
    static constexpr int kModelInputWidth = 640;
    static constexpr int kModelInputHeight = 640;
    static constexpr int kModelChannels = 3;
    static constexpr int kOutputAttributeCount = 84;
    static constexpr int kOutputProposalCount = 8400;
    static constexpr uint8_t kLetterboxPadValue = 114;
    static constexpr int kMaxFrameWidth = 7680;
    static constexpr int kMaxFrameHeight = 4320;
    static constexpr std::size_t kMaxPreNmsCandidates = 1024;
    static constexpr std::size_t kMaxDetections = 128;

    explicit ObjectDetector(const ObjectDetectorConfig& config);

    ObjectDetector(const ObjectDetector&) = delete;
    ObjectDetector& operator=(const ObjectDetector&) = delete;

    std::vector<Detection> detect(const AVFrame& frame);

private:
    struct LetterboxTransform {
        float scale_factor{1.0f};
        int resized_width{0};
        int resized_height{0};
        int pad_x{0};
        int pad_y{0};
    };

    LetterboxTransform preprocess_frame(const AVFrame& frame);
    std::vector<Detection> postprocess_output(
        const float* output_data,
        int frame_width,
        int frame_height,
        const LetterboxTransform& transform) const;
    bool is_target_class(int class_identifier) const noexcept;
    static float compute_intersection_over_union(
        const Detection& first,
        const Detection& second) noexcept;

    ObjectDetectorConfig config_;
    Ort::Env environment_;
    Ort::SessionOptions session_options_;
    Ort::Session session_;
    Ort::MemoryInfo memory_info_;
    std::string input_tensor_name_;
    std::string output_tensor_name_;

    SwsContextPtr swscale_context_;
    int cached_source_width_{0};
    int cached_source_height_{0};
    int cached_source_format_{-1};
    int cached_resized_width_{0};
    int cached_resized_height_{0};

    std::vector<uint8_t> resized_rgb_buffer_;
    std::vector<float> input_tensor_buffer_;
};

}
