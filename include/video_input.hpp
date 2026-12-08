#pragma once

#include "ffmpeg_raii.hpp"

#include <cstdint>
#include <memory>
#include <string>

extern "C" {
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
}

namespace roi_streamer {

struct AVFormatContextDeleter {
    void operator()(AVFormatContext* context) const noexcept {
        if (context) {
            avformat_close_input(&context);
        }
    }
};

struct AVDictionaryDeleter {
    void operator()(AVDictionary* dictionary) const noexcept {
        if (dictionary) {
            av_dict_free(&dictionary);
        }
    }
};

using AVFormatContextPtr = std::unique_ptr<AVFormatContext, AVFormatContextDeleter>;
using AVDictionaryPtr = std::unique_ptr<AVDictionary, AVDictionaryDeleter>;

struct VideoInputConfig {
    std::string input_path;
    int target_width{0};
    int target_height{0};
    int requested_fps{30};
    bool loop_file{false};
};

class VideoInputReader {
public:
    static constexpr int kMinDimension = 16;
    static constexpr int kMaxWidth = 7680;
    static constexpr int kMaxHeight = 4320;
    static constexpr int64_t kMaxDecoderPixels = 7680LL * 4320LL;

    explicit VideoInputReader(const VideoInputConfig& config);

    VideoInputReader(const VideoInputReader&) = delete;
    VideoInputReader& operator=(const VideoInputReader&) = delete;

    AVFramePtr read_next_frame();

    int width() const noexcept { return output_width_; }
    int height() const noexcept { return output_height_; }
    int detected_fps() const noexcept { return detected_fps_; }

private:
    AVFramePtr convert_to_yuv420p(const AVFrame& source_frame);
    bool rewind_file();

    bool is_live_device_{false};
    bool loop_file_{false};
    bool reached_eof_{false};
    int video_stream_index_{-1};
    int output_width_{0};
    int output_height_{0};
    int detected_fps_{30};
    int64_t output_frame_index_{0};

    AVFormatContextPtr format_context_;
    AVCodecContextPtr codec_context_;
    AVPacketPtr packet_;
    AVFramePtr decoded_frame_;
    SwsContextPtr swscale_context_;

    int cached_source_width_{0};
    int cached_source_height_{0};
    int cached_source_format_{-1};
};

}
