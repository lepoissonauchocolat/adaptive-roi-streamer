#include "x264_encoder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>

namespace roi_streamer {

namespace {

constexpr int kMinDimension = 16;
constexpr int kMaxWidth = 7680;
constexpr int kMaxHeight = 4320;
constexpr int kMinFps = 1;
constexpr int kMaxFps = 240;
constexpr int kMinBitrateKbps = 10;
constexpr int kMaxBitrateKbps = 500000;
constexpr int kMaxNalSize = 65000;
constexpr int kMacroblockSize = 16;
constexpr float kMinQuantOffset = -51.0f;
constexpr float kMaxQuantOffset = 51.0f;

void append_nals(EncodedFrame& target, const x264_nal_t* nals, int nal_count) {
    if (nal_count <= 0 || nals == nullptr) {
        return;
    }
    target.nals.reserve(static_cast<std::size_t>(nal_count));
    for (int i = 0; i < nal_count; ++i) {
        if (nals[i].p_payload == nullptr || nals[i].i_payload <= 0) {
            continue;
        }
        EncodedNal nal{};
        nal.type = nals[i].i_type;
        nal.priority = nals[i].i_ref_idc;
        nal.payload.assign(
            nals[i].p_payload,
            nals[i].p_payload + static_cast<std::ptrdiff_t>(nals[i].i_payload));
        target.nals.push_back(std::move(nal));
    }
}

}

X264Encoder::X264Encoder(const EncoderConfig& config) : config_(config) {
    if (config_.width < kMinDimension || config_.height < kMinDimension ||
        config_.width > kMaxWidth || config_.height > kMaxHeight ||
        (config_.width % 2 != 0) || (config_.height % 2 != 0)) {
        throw std::invalid_argument("Encoder dimensions must be even integers within supported bounds");
    }
    if (config_.fps < kMinFps || config_.fps > kMaxFps) {
        throw std::invalid_argument("Encoder FPS must be within [1, 240]");
    }
    if (config_.bitrate_kbps < kMinBitrateKbps || config_.bitrate_kbps > kMaxBitrateKbps) {
        throw std::invalid_argument("Encoder bitrate_kbps is out of supported range");
    }
    if (config_.max_nal_size < 0 || config_.max_nal_size > kMaxNalSize) {
        throw std::invalid_argument("Encoder max_nal_size is out of supported range");
    }

    x264_param_t param{};
    if (x264_param_default_preset(&param, config_.preset.c_str(), config_.tune.c_str()) < 0) {
        throw std::runtime_error("Failed to configure x264 default preset/tune");
    }

    param.i_csp = X264_CSP_I420;
    param.i_width = config_.width;
    param.i_height = config_.height;
    param.i_fps_num = static_cast<uint32_t>(config_.fps);
    param.i_fps_den = 1;
    param.i_timebase_num = 1;
    param.i_timebase_den = static_cast<uint32_t>(config_.fps);
    param.b_vfr_input = 0;
    param.b_repeat_headers = 1;
    param.b_annexb = 1;
    param.i_keyint_max = config_.fps;
    param.i_bframe = 0;
    param.i_log_level = X264_LOG_WARNING;

    param.rc.i_rc_method = X264_RC_ABR;
    param.rc.i_aq_mode = X264_AQ_VARIANCE;
    param.rc.i_bitrate = config_.bitrate_kbps;
    param.rc.i_vbv_max_bitrate = config_.bitrate_kbps;
    param.rc.i_vbv_buffer_size = std::max(config_.bitrate_kbps / 2, 100);

    if (config_.max_nal_size > 0) {
        param.i_slice_max_size = config_.max_nal_size;
        param.b_sliced_threads = 0;
        param.i_threads = 1;
    }

    if (x264_param_apply_profile(&param, "baseline") < 0) {
        throw std::runtime_error("Failed to apply x264 baseline profile");
    }

    encoder_.reset(x264_encoder_open(&param));
    if (!encoder_) {
        throw std::runtime_error("Failed to open x264 encoder");
    }

    macroblock_columns_ = (config_.width + kMacroblockSize - 1) / kMacroblockSize;
    macroblock_rows_ = (config_.height + kMacroblockSize - 1) / kMacroblockSize;
    quant_offsets_buffer_.resize(
        static_cast<std::size_t>(macroblock_columns_) * static_cast<std::size_t>(macroblock_rows_),
        0.0f);
}

bool X264Encoder::populate_quant_offsets_from_side_data(const AVFrame& frame) {
    const AVFrameSideData* roi_side_data =
        av_frame_get_side_data(&frame, AV_FRAME_DATA_REGIONS_OF_INTEREST);
    if (!roi_side_data || !roi_side_data->data || roi_side_data->size < sizeof(AVRegionOfInterest)) {
        return false;
    }

    std::fill(quant_offsets_buffer_.begin(), quant_offsets_buffer_.end(), 0.0f);

    std::size_t byte_offset = 0;
    bool applied_any = false;

    while (byte_offset + sizeof(AVRegionOfInterest) <= roi_side_data->size) {
        AVRegionOfInterest region{};
        std::memcpy(&region, roi_side_data->data + byte_offset, sizeof(AVRegionOfInterest));

        if (region.self_size < sizeof(AVRegionOfInterest)) {
            break;
        }
        const std::size_t step_bytes = static_cast<std::size_t>(region.self_size);
        if (step_bytes > roi_side_data->size - byte_offset) {
            break;
        }
        byte_offset += step_bytes;

        if (region.qoffset.den == 0) {
            continue;
        }

        const int clamped_left = std::clamp(region.left, 0, config_.width);
        const int clamped_right = std::clamp(region.right, clamped_left, config_.width);
        const int clamped_top = std::clamp(region.top, 0, config_.height);
        const int clamped_bottom = std::clamp(region.bottom, clamped_top, config_.height);
        if (clamped_right <= clamped_left || clamped_bottom <= clamped_top) {
            continue;
        }

        const int start_column = std::clamp(clamped_left / kMacroblockSize, 0, macroblock_columns_);
        const int end_column = std::clamp(
            (clamped_right + kMacroblockSize - 1) / kMacroblockSize,
            start_column,
            macroblock_columns_);
        const int start_row = std::clamp(clamped_top / kMacroblockSize, 0, macroblock_rows_);
        const int end_row = std::clamp(
            (clamped_bottom + kMacroblockSize - 1) / kMacroblockSize,
            start_row,
            macroblock_rows_);

        const float qp_delta = std::clamp(
            static_cast<float>(av_q2d(region.qoffset)),
            kMinQuantOffset,
            kMaxQuantOffset);

        for (int row = start_row; row < end_row; ++row) {
            const std::size_t row_offset =
                static_cast<std::size_t>(row) * static_cast<std::size_t>(macroblock_columns_);
            for (int column = start_column; column < end_column; ++column) {
                quant_offsets_buffer_[row_offset + static_cast<std::size_t>(column)] = qp_delta;
            }
        }
        applied_any = true;
    }

    return applied_any;
}

EncodedFrame X264Encoder::encode(const AVFrame& frame) {
    if (!encoder_) {
        throw std::logic_error("X264Encoder is in a moved-from state");
    }
    if (frame.format != AV_PIX_FMT_YUV420P) {
        throw std::invalid_argument("X264Encoder requires AV_PIX_FMT_YUV420P frames");
    }
    if (frame.width != config_.width || frame.height != config_.height) {
        throw std::invalid_argument("Input AVFrame dimensions do not match X264Encoder config");
    }
    if (!frame.data[0] || !frame.data[1] || !frame.data[2]) {
        throw std::invalid_argument("Input AVFrame has null plane pointers");
    }
    if (frame.linesize[0] < config_.width ||
        frame.linesize[1] < config_.width / 2 ||
        frame.linesize[2] < config_.width / 2) {
        throw std::invalid_argument("Input AVFrame linesizes are smaller than frame dimensions");
    }

    x264_picture_t pic_in{};
    x264_picture_init(&pic_in);
    pic_in.img.i_csp = X264_CSP_I420;
    pic_in.img.i_plane = 3;
    for (int i = 0; i < 3; ++i) {
        pic_in.img.i_stride[i] = frame.linesize[i];
        pic_in.img.plane[i] = frame.data[i];
    }
    pic_in.i_pts = frame.pts;

    if (populate_quant_offsets_from_side_data(frame)) {
        pic_in.prop.quant_offsets = quant_offsets_buffer_.data();
        pic_in.prop.quant_offsets_free = nullptr;
    }

    x264_picture_t pic_out{};
    x264_nal_t* nals = nullptr;
    int nal_count = 0;

    int frame_size = x264_encoder_encode(encoder_.get(), &nals, &nal_count, &pic_in, &pic_out);
    if (frame_size < 0) {
        throw std::runtime_error("x264_encoder_encode failed");
    }

    EncodedFrame result{};
    result.pts = pic_out.i_pts;
    result.is_keyframe = (pic_out.b_keyframe != 0);
    append_nals(result, nals, nal_count);

    return result;
}

std::vector<EncodedFrame> X264Encoder::flush() {
    if (!encoder_) {
        throw std::logic_error("X264Encoder is in a moved-from state");
    }

    std::vector<EncodedFrame> frames;
    while (x264_encoder_delayed_frames(encoder_.get()) > 0) {
        x264_picture_t pic_out{};
        x264_nal_t* nals = nullptr;
        int nal_count = 0;

        int frame_size = x264_encoder_encode(encoder_.get(), &nals, &nal_count, nullptr, &pic_out);
        if (frame_size <= 0) {
            break;
        }

        EncodedFrame result{};
        result.pts = pic_out.i_pts;
        result.is_keyframe = (pic_out.b_keyframe != 0);
        append_nals(result, nals, nal_count);
        frames.push_back(std::move(result));
    }
    return frames;
}

bool X264Encoder::update_target_bitrate_kbps(int new_bitrate_kbps) {
    if (!encoder_) {
        throw std::logic_error("X264Encoder is in a moved-from state");
    }
    const int clamped_bitrate = std::clamp(new_bitrate_kbps, kMinBitrateKbps, kMaxBitrateKbps);
    if (clamped_bitrate == config_.bitrate_kbps) {
        return true;
    }

    x264_param_t current_param{};
    x264_encoder_parameters(encoder_.get(), &current_param);
    current_param.rc.i_bitrate = clamped_bitrate;
    current_param.rc.i_vbv_max_bitrate = clamped_bitrate;
    current_param.rc.i_vbv_buffer_size = std::max(clamped_bitrate / 2, 100);

    if (x264_encoder_reconfig(encoder_.get(), &current_param) < 0) {
        return false;
    }
    config_.bitrate_kbps = clamped_bitrate;
    return true;
}

}
