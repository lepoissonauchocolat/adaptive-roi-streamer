#include "x264_encoder.hpp"

#include <algorithm>
#include <stdexcept>

namespace roi_streamer {

X264Encoder::X264Encoder(const EncoderConfig& config) : config_(config) {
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
    param.i_keyint_max = std::max(1, config_.fps);
    param.i_bframe = 0;
    param.i_log_level = X264_LOG_WARNING;

    param.rc.i_rc_method = X264_RC_ABR;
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
}

EncodedFrame X264Encoder::encode(const AVFrame& frame) {
    if (frame.format != AV_PIX_FMT_YUV420P) {
        throw std::invalid_argument("X264Encoder requires AV_PIX_FMT_YUV420P frames");
    }
    if (frame.width != config_.width || frame.height != config_.height) {
        throw std::invalid_argument("Input AVFrame dimensions do not match X264Encoder config");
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
    result.nals.reserve(static_cast<std::size_t>(nal_count));

    for (int i = 0; i < nal_count; ++i) {
        EncodedNal nal{};
        nal.type = nals[i].i_type;
        nal.priority = nals[i].i_ref_idc;
        nal.payload.assign(nals[i].p_payload, nals[i].p_payload + nals[i].i_payload);
        result.nals.push_back(std::move(nal));
    }

    return result;
}

std::vector<EncodedFrame> X264Encoder::flush() {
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
        result.nals.reserve(static_cast<std::size_t>(nal_count));

        for (int i = 0; i < nal_count; ++i) {
            EncodedNal nal{};
            nal.type = nals[i].i_type;
            nal.priority = nals[i].i_ref_idc;
            nal.payload.assign(nals[i].p_payload, nals[i].p_payload + nals[i].i_payload);
            result.nals.push_back(std::move(nal));
        }
        frames.push_back(std::move(result));
    }
    return frames;
}

}
