#include "video_input.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace roi_streamer {

namespace {

constexpr int kMaxPacketsPerFrame = 4096;

std::once_flag g_avdevice_once;

void ensure_avdevice_registered() {
    std::call_once(g_avdevice_once, []() {
        avdevice_register_all();
    });
}

bool is_valid_v4l2_device_path(std::string_view path) noexcept {
    constexpr std::string_view kPrefix = "/dev/video";
    if (!path.starts_with(kPrefix) || path.size() <= kPrefix.size()) {
        return false;
    }
    const std::string_view suffix = path.substr(kPrefix.size());
    return std::all_of(suffix.begin(), suffix.end(), [](char ch) {
        return std::isdigit(static_cast<unsigned char>(ch)) != 0;
    });
}

int clamp_even_dimension(int value, int min_value, int max_value) {
    int clamped = std::clamp(value, min_value, max_value);
    if ((clamped % 2) != 0) {
        clamped = (clamped > min_value) ? (clamped - 1) : (clamped + 1);
    }
    return clamped;
}

struct FrameUnrefGuard {
    AVFrame* frame;
    ~FrameUnrefGuard() noexcept {
        if (frame) {
            av_frame_unref(frame);
        }
    }
};

}

VideoInputReader::VideoInputReader(const VideoInputConfig& config)
    : is_live_device_(is_valid_v4l2_device_path(config.input_path)),
      loop_file_(config.loop_file && !is_live_device_) {
    if (config.input_path.empty()) {
        throw std::invalid_argument("VideoInputReader input_path must not be empty");
    }
    if (config.input_path.starts_with("/dev/video") && !is_live_device_) {
        throw std::invalid_argument("Invalid V4L2 device path: " + config.input_path);
    }
    if (config.target_width != 0 &&
        (config.target_width < kMinDimension || config.target_width > kMaxWidth || (config.target_width % 2) != 0)) {
        throw std::invalid_argument("VideoInputReader target_width must be 0 or an even integer within bounds");
    }
    if (config.target_height != 0 &&
        (config.target_height < kMinDimension || config.target_height > kMaxHeight || (config.target_height % 2) != 0)) {
        throw std::invalid_argument("VideoInputReader target_height must be 0 or an even integer within bounds");
    }

    AVFormatContext* raw_format_context = nullptr;
    const AVInputFormat* input_format = nullptr;

    if (is_live_device_) {
        ensure_avdevice_registered();
        input_format = av_find_input_format("v4l2");
        if (!input_format) {
            throw std::runtime_error("FFmpeg v4l2 input device format is unavailable");
        }

        AVDictionary* raw_options = nullptr;
        if (config.target_width > 0 && config.target_height > 0) {
            const std::string video_size =
                std::to_string(config.target_width) + "x" + std::to_string(config.target_height);
            av_dict_set(&raw_options, "video_size", video_size.c_str(), 0);
        }
        if (config.requested_fps > 0) {
            const std::string framerate = std::to_string(config.requested_fps);
            av_dict_set(&raw_options, "framerate", framerate.c_str(), 0);
        }
        AVDictionaryPtr options_guard(raw_options);

        int open_result = avformat_open_input(
            &raw_format_context,
            config.input_path.c_str(),
            input_format,
            &raw_options);
        options_guard.release();
        options_guard.reset(raw_options);

        if (open_result < 0) {
            raw_format_context = nullptr;
            open_result = avformat_open_input(
                &raw_format_context,
                config.input_path.c_str(),
                input_format,
                nullptr);
            if (open_result < 0) {
                throw std::runtime_error(
                    "Failed to open V4L2 video device " + config.input_path + ": " +
                    format_ffmpeg_error(open_result));
            }
        }
    } else {
        AVDictionary* raw_file_options = nullptr;
        av_dict_set(&raw_file_options, "protocol_whitelist", "file", 0);
        av_dict_set(&raw_file_options, "probesize", "5000000", 0);
        av_dict_set(&raw_file_options, "analyzeduration", "2000000", 0);
        AVDictionaryPtr file_options_guard(raw_file_options);

        int open_result = avformat_open_input(
            &raw_format_context,
            config.input_path.c_str(),
            nullptr,
            &raw_file_options);
        file_options_guard.release();
        file_options_guard.reset(raw_file_options);

        if (open_result < 0) {
            throw std::runtime_error(
                "Failed to open local video file " + config.input_path + ": " +
                format_ffmpeg_error(open_result));
        }
    }

    format_context_.reset(raw_format_context);

    const int probe_result = avformat_find_stream_info(format_context_.get(), nullptr);
    if (probe_result < 0) {
        throw std::runtime_error(
            "Failed to probe stream information for " + config.input_path + ": " +
            format_ffmpeg_error(probe_result));
    }

    const AVCodec* decoder_codec = nullptr;
    video_stream_index_ = av_find_best_stream(
        format_context_.get(),
        AVMEDIA_TYPE_VIDEO,
        -1,
        -1,
        &decoder_codec,
        0);
    if (video_stream_index_ < 0 || !decoder_codec) {
        throw std::runtime_error(
            "No decodable video stream found in " + config.input_path + ": " +
            format_ffmpeg_error(video_stream_index_));
    }

    const AVStream* video_stream = format_context_->streams[video_stream_index_];
    codec_context_ = make_av_codec_context(decoder_codec);
    const int params_result = avcodec_parameters_to_context(codec_context_.get(), video_stream->codecpar);
    if (params_result < 0) {
        throw std::runtime_error("Failed to copy video codec parameters: " + format_ffmpeg_error(params_result));
    }
    codec_context_->max_pixels = kMaxDecoderPixels;

    const int codec_open_result = avcodec_open2(codec_context_.get(), decoder_codec, nullptr);
    if (codec_open_result < 0) {
        throw std::runtime_error("Failed to open input video decoder: " + format_ffmpeg_error(codec_open_result));
    }

    const int stream_width = codec_context_->width;
    const int stream_height = codec_context_->height;
    if (stream_width <= 0 || stream_height <= 0 ||
        stream_width > kMaxWidth || stream_height > kMaxHeight) {
        throw std::runtime_error("Input video stream reports unsupported dimensions");
    }

    output_width_ = (config.target_width > 0)
        ? config.target_width
        : clamp_even_dimension(stream_width, kMinDimension, kMaxWidth);
    output_height_ = (config.target_height > 0)
        ? config.target_height
        : clamp_even_dimension(stream_height, kMinDimension, kMaxHeight);

    AVRational frame_rate = av_guess_frame_rate(
        format_context_.get(),
        format_context_->streams[video_stream_index_],
        nullptr);
    if (frame_rate.num > 0 && frame_rate.den > 0) {
        const double fps_double = av_q2d(frame_rate);
        if (std::isfinite(fps_double)) {
            const double clamped_fps = std::clamp(fps_double, 1.0, 240.0);
            detected_fps_ = static_cast<int>(std::lround(clamped_fps));
        }
    } else if (config.requested_fps > 0) {
        detected_fps_ = std::clamp(config.requested_fps, 1, 240);
    }

    packet_ = make_av_packet();
    decoded_frame_ = make_av_frame();
}

bool VideoInputReader::rewind_file() {
    if (is_live_device_ || !loop_file_) {
        return false;
    }
    if (av_seek_frame(format_context_.get(), video_stream_index_, 0, AVSEEK_FLAG_BACKWARD) < 0) {
        return false;
    }
    avcodec_flush_buffers(codec_context_.get());
    reached_eof_ = false;
    return true;
}

AVFramePtr VideoInputReader::read_next_frame() {
    bool rewound_once = false;
    int packets_processed = 0;

    while (packets_processed < kMaxPacketsPerFrame) {
        int receive_result = avcodec_receive_frame(codec_context_.get(), decoded_frame_.get());
        if (receive_result == 0) {
            FrameUnrefGuard unref_guard{decoded_frame_.get()};
            return convert_to_yuv420p(*decoded_frame_);
        }
        if (receive_result == AVERROR_EOF) {
            if (!rewound_once && rewind_file()) {
                rewound_once = true;
                continue;
            }
            return nullptr;
        }
        if (receive_result != AVERROR(EAGAIN)) {
            return nullptr;
        }

        if (reached_eof_) {
            if (!rewound_once && rewind_file()) {
                rewound_once = true;
                continue;
            }
            return nullptr;
        }

        int read_result = av_read_frame(format_context_.get(), packet_.get());
        ++packets_processed;
        if (read_result < 0) {
            reached_eof_ = true;
            avcodec_send_packet(codec_context_.get(), nullptr);
            continue;
        }

        if (packet_->stream_index != video_stream_index_) {
            av_packet_unref(packet_.get());
            continue;
        }

        int send_result = avcodec_send_packet(codec_context_.get(), packet_.get());
        av_packet_unref(packet_.get());
        if (send_result < 0 && send_result != AVERROR(EAGAIN)) {
            continue;
        }
    }

    return nullptr;
}

AVFramePtr VideoInputReader::convert_to_yuv420p(const AVFrame& source_frame) {
    if (source_frame.width <= 0 || source_frame.height <= 0 ||
        source_frame.width > kMaxWidth || source_frame.height > kMaxHeight ||
        source_frame.format == AV_PIX_FMT_NONE ||
        source_frame.hw_frames_ctx != nullptr ||
        !source_frame.data[0]) {
        throw std::runtime_error("Decoded input frame has unsupported format, dimensions, or null data");
    }

    if (!swscale_context_ ||
        cached_source_width_ != source_frame.width ||
        cached_source_height_ != source_frame.height ||
        cached_source_format_ != source_frame.format) {
        swscale_context_.reset(sws_getContext(
            source_frame.width,
            source_frame.height,
            static_cast<AVPixelFormat>(source_frame.format),
            output_width_,
            output_height_,
            AV_PIX_FMT_YUV420P,
            SWS_BILINEAR,
            nullptr,
            nullptr,
            nullptr));
        if (!swscale_context_) {
            throw std::runtime_error("Failed to create SwsContext for YUV420P conversion");
        }
        cached_source_width_ = source_frame.width;
        cached_source_height_ = source_frame.height;
        cached_source_format_ = source_frame.format;
    }

    AVFramePtr output_frame = make_av_frame();
    output_frame->format = AV_PIX_FMT_YUV420P;
    output_frame->width = output_width_;
    output_frame->height = output_height_;

    const int buffer_result = av_frame_get_buffer(output_frame.get(), 32);
    if (buffer_result < 0) {
        throw std::runtime_error("Failed to allocate YUV420P output AVFrame buffer: " + format_ffmpeg_error(buffer_result));
    }
    const int writable_result = av_frame_make_writable(output_frame.get());
    if (writable_result < 0) {
        throw std::runtime_error("Failed to make YUV420P output AVFrame writable: " + format_ffmpeg_error(writable_result));
    }

    const int scaled_rows = sws_scale(
        swscale_context_.get(),
        source_frame.data,
        source_frame.linesize,
        0,
        source_frame.height,
        output_frame->data,
        output_frame->linesize);
    if (scaled_rows <= 0) {
        throw std::runtime_error("sws_scale failed during YUV420P conversion");
    }

    output_frame->pts = output_frame_index_++;
    return output_frame;
}

}
