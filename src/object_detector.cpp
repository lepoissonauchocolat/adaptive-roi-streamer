#include "object_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <stdexcept>

namespace roi_streamer {

ObjectDetector::ObjectDetector(const ObjectDetectorConfig& config)
    : config_(config),
      environment_(ORT_LOGGING_LEVEL_WARNING, "adaptive_roi_streamer"),
      session_options_(),
      session_(nullptr),
      memory_info_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)) {
    if (config_.model_path.empty()) {
        throw std::invalid_argument("ObjectDetector model_path must not be empty");
    }
    if (!std::isfinite(config_.confidence_threshold) ||
        config_.confidence_threshold < 0.0f ||
        config_.confidence_threshold > 1.0f) {
        throw std::invalid_argument("ObjectDetector confidence_threshold must be finite within [0.0, 1.0]");
    }
    if (!std::isfinite(config_.iou_threshold) ||
        config_.iou_threshold < 0.0f ||
        config_.iou_threshold > 1.0f) {
        throw std::invalid_argument("ObjectDetector iou_threshold must be finite within [0.0, 1.0]");
    }
    if (config_.intra_op_num_threads < 1 || config_.intra_op_num_threads > 64) {
        throw std::invalid_argument("ObjectDetector intra_op_num_threads must be within [1, 64]");
    }

    session_options_.SetIntraOpNumThreads(config_.intra_op_num_threads);
    session_options_.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

    session_ = Ort::Session(environment_, config_.model_path.c_str(), session_options_);

    Ort::AllocatorWithDefaultOptions allocator;
    if (session_.GetInputCount() < 1 || session_.GetOutputCount() < 1) {
        throw std::runtime_error("ONNX model must define at least one input and one output tensor");
    }

    const Ort::TypeInfo input_type_info = session_.GetInputTypeInfo(0);
    const auto input_tensor_info = input_type_info.GetTensorTypeAndShapeInfo();
    if (input_tensor_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        throw std::runtime_error("ONNX model input tensor must use float32 element type");
    }

    auto input_name = session_.GetInputNameAllocated(0, allocator);
    auto output_name = session_.GetOutputNameAllocated(0, allocator);
    if (!input_name || !output_name) {
        throw std::runtime_error("Failed to query ONNX input/output tensor names");
    }
    input_tensor_name_ = input_name.get();
    output_tensor_name_ = output_name.get();

    const std::size_t input_element_count =
        static_cast<std::size_t>(kModelChannels) *
        static_cast<std::size_t>(kModelInputHeight) *
        static_cast<std::size_t>(kModelInputWidth);
    input_tensor_buffer_.resize(input_element_count);
}

std::vector<Detection> ObjectDetector::detect(const AVFrame& frame) {
    if (frame.format != AV_PIX_FMT_YUV420P && frame.format != AV_PIX_FMT_YUVJ420P) {
        throw std::invalid_argument("ObjectDetector requires YUV420P input frames");
    }
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.width > kMaxFrameWidth || frame.height > kMaxFrameHeight ||
        (frame.width % 2) != 0 || (frame.height % 2) != 0) {
        throw std::invalid_argument("ObjectDetector requires even frame dimensions within supported bounds");
    }
    if (!frame.data[0] || !frame.data[1] || !frame.data[2]) {
        throw std::invalid_argument("ObjectDetector received AVFrame with null plane pointers");
    }
    const int required_chroma_stride = (frame.width + 1) / 2;
    if (frame.linesize[0] < frame.width ||
        frame.linesize[1] < required_chroma_stride ||
        frame.linesize[2] < required_chroma_stride) {
        throw std::invalid_argument("ObjectDetector received AVFrame with invalid plane strides");
    }

    const LetterboxTransform transform = preprocess_frame(frame);

    const std::array<int64_t, 4> input_shape{
        1,
        kModelChannels,
        kModelInputHeight,
        kModelInputWidth};

    Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
        memory_info_,
        input_tensor_buffer_.data(),
        input_tensor_buffer_.size(),
        input_shape.data(),
        input_shape.size());

    const char* input_names[] = {input_tensor_name_.c_str()};
    const char* output_names[] = {output_tensor_name_.c_str()};

    auto output_tensors = session_.Run(
        Ort::RunOptions{nullptr},
        input_names,
        &input_tensor,
        1,
        output_names,
        1);

    if (output_tensors.empty() || !output_tensors[0].IsTensor()) {
        throw std::runtime_error("ONNX Runtime returned an invalid output tensor");
    }

    const auto type_info = output_tensors[0].GetTensorTypeAndShapeInfo();
    if (type_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        throw std::runtime_error("Unexpected ONNX output tensor element type; expected float32");
    }

    const auto output_shape = type_info.GetShape();
    if (output_shape.size() != 3 ||
        output_shape[0] != 1 ||
        output_shape[1] != kOutputAttributeCount ||
        output_shape[2] != kOutputProposalCount) {
        throw std::runtime_error("Unexpected YOLOv8n output tensor shape; expected [1, 84, 8400]");
    }

    const float* output_data = output_tensors[0].GetTensorData<float>();
    if (!output_data) {
        throw std::runtime_error("ONNX Runtime returned null output tensor data");
    }

    return postprocess_output(output_data, frame.width, frame.height, transform);
}

ObjectDetector::LetterboxTransform ObjectDetector::preprocess_frame(const AVFrame& frame) {
    const float scale_x = static_cast<float>(kModelInputWidth) / static_cast<float>(frame.width);
    const float scale_y = static_cast<float>(kModelInputHeight) / static_cast<float>(frame.height);
    const float scale_factor = std::min(scale_x, scale_y);

    const int resized_width = std::clamp(
        static_cast<int>(std::lround(static_cast<float>(frame.width) * scale_factor)),
        1,
        kModelInputWidth);
    const int resized_height = std::clamp(
        static_cast<int>(std::lround(static_cast<float>(frame.height) * scale_factor)),
        1,
        kModelInputHeight);
    const int pad_x = (kModelInputWidth - resized_width) / 2;
    const int pad_y = (kModelInputHeight - resized_height) / 2;

    if (!swscale_context_ ||
        cached_source_width_ != frame.width ||
        cached_source_height_ != frame.height ||
        cached_source_format_ != frame.format ||
        cached_resized_width_ != resized_width ||
        cached_resized_height_ != resized_height) {
        swscale_context_.reset(sws_getContext(
            frame.width,
            frame.height,
            static_cast<AVPixelFormat>(frame.format),
            resized_width,
            resized_height,
            AV_PIX_FMT_RGB24,
            SWS_BILINEAR,
            nullptr,
            nullptr,
            nullptr));
        if (!swscale_context_) {
            throw std::runtime_error("Failed to create SwsContext for RGB preprocessing");
        }
        cached_source_width_ = frame.width;
        cached_source_height_ = frame.height;
        cached_source_format_ = frame.format;
        cached_resized_width_ = resized_width;
        cached_resized_height_ = resized_height;
    }

    const std::size_t rgb_stride = static_cast<std::size_t>(resized_width) * 3U;
    resized_rgb_buffer_.resize(rgb_stride * static_cast<std::size_t>(resized_height));

    uint8_t* destination_slices[4] = {resized_rgb_buffer_.data(), nullptr, nullptr, nullptr};
    int destination_strides[4] = {static_cast<int>(rgb_stride), 0, 0, 0};

    const int scaled_rows = sws_scale(
        swscale_context_.get(),
        frame.data,
        frame.linesize,
        0,
        frame.height,
        destination_slices,
        destination_strides);
    if (scaled_rows <= 0) {
        throw std::runtime_error("sws_scale failed during RGB preprocessing");
    }

    const float normalized_pad = static_cast<float>(kLetterboxPadValue) / 255.0f;
    std::fill(input_tensor_buffer_.begin(), input_tensor_buffer_.end(), normalized_pad);

    const std::size_t plane_size =
        static_cast<std::size_t>(kModelInputWidth) * static_cast<std::size_t>(kModelInputHeight);
    constexpr float kInverseByteMax = 1.0f / 255.0f;

    for (int row = 0; row < resized_height; ++row) {
        const uint8_t* source_row = resized_rgb_buffer_.data() + static_cast<std::size_t>(row) * rgb_stride;
        const std::size_t destination_row_offset =
            static_cast<std::size_t>(row + pad_y) * static_cast<std::size_t>(kModelInputWidth) +
            static_cast<std::size_t>(pad_x);

        for (int column = 0; column < resized_width; ++column) {
            const std::size_t pixel_offset = static_cast<std::size_t>(column) * 3U;
            const std::size_t tensor_offset = destination_row_offset + static_cast<std::size_t>(column);

            input_tensor_buffer_[tensor_offset] =
                static_cast<float>(source_row[pixel_offset]) * kInverseByteMax;
            input_tensor_buffer_[plane_size + tensor_offset] =
                static_cast<float>(source_row[pixel_offset + 1U]) * kInverseByteMax;
            input_tensor_buffer_[2U * plane_size + tensor_offset] =
                static_cast<float>(source_row[pixel_offset + 2U]) * kInverseByteMax;
        }
    }

    return LetterboxTransform{scale_factor, resized_width, resized_height, pad_x, pad_y};
}

std::vector<Detection> ObjectDetector::postprocess_output(
    const float* output_data,
    int frame_width,
    int frame_height,
    const LetterboxTransform& transform) const {
    std::vector<Detection> candidates;
    const float max_x = static_cast<float>(frame_width);
    const float max_y = static_cast<float>(frame_height);
    const float pad_x_float = static_cast<float>(transform.pad_x);
    const float pad_y_float = static_cast<float>(transform.pad_y);

    for (int proposal_index = 0; proposal_index < kOutputProposalCount; ++proposal_index) {
        float maximum_class_score = 0.0f;
        int best_class_identifier = -1;

        for (int attribute_row = 4; attribute_row < kOutputAttributeCount; ++attribute_row) {
            const float class_score = output_data[
                static_cast<std::size_t>(attribute_row) * static_cast<std::size_t>(kOutputProposalCount) +
                static_cast<std::size_t>(proposal_index)];
            if (std::isfinite(class_score) && class_score > maximum_class_score) {
                maximum_class_score = class_score;
                best_class_identifier = attribute_row - 4;
            }
        }

        if (best_class_identifier < 0 || maximum_class_score < config_.confidence_threshold) {
            continue;
        }
        if (!is_target_class(best_class_identifier)) {
            continue;
        }

        const std::size_t index = static_cast<std::size_t>(proposal_index);
        const std::size_t stride = static_cast<std::size_t>(kOutputProposalCount);
        const float center_x = output_data[0U * stride + index];
        const float center_y = output_data[1U * stride + index];
        const float box_width = output_data[2U * stride + index];
        const float box_height = output_data[3U * stride + index];

        if (!std::isfinite(center_x) || !std::isfinite(center_y) ||
            !std::isfinite(box_width) || !std::isfinite(box_height) ||
            box_width <= 0.0f || box_height <= 0.0f) {
            continue;
        }

        const float half_width = box_width * 0.5f;
        const float half_height = box_height * 0.5f;

        const float left = std::clamp(
            (center_x - half_width - pad_x_float) / transform.scale_factor,
            0.0f,
            max_x);
        const float top = std::clamp(
            (center_y - half_height - pad_y_float) / transform.scale_factor,
            0.0f,
            max_y);
        const float right = std::clamp(
            (center_x + half_width - pad_x_float) / transform.scale_factor,
            0.0f,
            max_x);
        const float bottom = std::clamp(
            (center_y + half_height - pad_y_float) / transform.scale_factor,
            0.0f,
            max_y);

        if (!std::isfinite(left) || !std::isfinite(top) ||
            !std::isfinite(right) || !std::isfinite(bottom) ||
            right <= left || bottom <= top) {
            continue;
        }

        candidates.push_back(Detection{
            left,
            top,
            right,
            bottom,
            maximum_class_score,
            best_class_identifier});
    }

    auto descending_by_confidence = [](const Detection& lhs, const Detection& rhs) {
        return lhs.confidence > rhs.confidence;
    };

    if (candidates.size() > kMaxPreNmsCandidates) {
        std::partial_sort(
            candidates.begin(),
            candidates.begin() + static_cast<std::ptrdiff_t>(kMaxPreNmsCandidates),
            candidates.end(),
            descending_by_confidence);
        candidates.resize(kMaxPreNmsCandidates);
    } else {
        std::sort(candidates.begin(), candidates.end(), descending_by_confidence);
    }

    std::vector<Detection> kept_detections;
    std::vector<bool> suppressed(candidates.size(), false);

    for (std::size_t primary_index = 0; primary_index < candidates.size(); ++primary_index) {
        if (suppressed[primary_index]) {
            continue;
        }

        const Detection& primary = candidates[primary_index];
        kept_detections.push_back(primary);
        if (kept_detections.size() >= kMaxDetections) {
            break;
        }

        for (std::size_t secondary_index = primary_index + 1U;
             secondary_index < candidates.size();
             ++secondary_index) {
            if (suppressed[secondary_index]) {
                continue;
            }
            if (compute_intersection_over_union(primary, candidates[secondary_index]) >= config_.iou_threshold) {
                suppressed[secondary_index] = true;
            }
        }
    }

    return kept_detections;
}

bool ObjectDetector::is_target_class(int class_identifier) const noexcept {
    if (config_.target_class_identifiers.empty()) {
        return true;
    }
    return std::find(
               config_.target_class_identifiers.begin(),
               config_.target_class_identifiers.end(),
               class_identifier) != config_.target_class_identifiers.end();
}

float ObjectDetector::compute_intersection_over_union(
    const Detection& first,
    const Detection& second) noexcept {
    const float intersection_left = std::max(first.left, second.left);
    const float intersection_top = std::max(first.top, second.top);
    const float intersection_right = std::min(first.right, second.right);
    const float intersection_bottom = std::min(first.bottom, second.bottom);

    const float intersection_width = std::max(0.0f, intersection_right - intersection_left);
    const float intersection_height = std::max(0.0f, intersection_bottom - intersection_top);
    const float intersection_area = intersection_width * intersection_height;
    if (intersection_area <= 0.0f) {
        return 0.0f;
    }

    const float first_area = (first.right - first.left) * (first.bottom - first.top);
    const float second_area = (second.right - second.left) * (second.bottom - second.top);
    const float union_area = first_area + second_area - intersection_area;
    if (union_area <= 0.0f) {
        return 0.0f;
    }

    return intersection_area / union_area;
}

}
