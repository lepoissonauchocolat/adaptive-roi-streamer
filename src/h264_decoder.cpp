#include "h264_decoder.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace roi_streamer {

namespace {

struct PacketResetGuard {
    AVPacket* packet;
    ~PacketResetGuard() noexcept {
        if (packet) {
            packet->data = nullptr;
            packet->size = 0;
        }
    }
};

struct FrameUnrefGuard {
    AVFrame* frame;
    ~FrameUnrefGuard() noexcept {
        if (frame) {
            av_frame_unref(frame);
        }
    }
};

}

H264Decoder::H264Decoder(int64_t max_pixels, std::size_t max_parser_buffer_bytes)
    : max_parser_buffer_bytes_(max_parser_buffer_bytes) {
    if (max_pixels <= 0) {
        throw std::invalid_argument("H264Decoder max_pixels must be positive");
    }
    if (max_parser_buffer_bytes_ == 0) {
        throw std::invalid_argument("H264Decoder max_parser_buffer_bytes must be positive");
    }

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        throw std::runtime_error("H.264 decoder not found in libavcodec");
    }

    codec_ctx_ = make_av_codec_context(codec);
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_ctx_->max_pixels = max_pixels;

    const int open_result = avcodec_open2(codec_ctx_.get(), codec, nullptr);
    if (open_result < 0) {
        throw std::runtime_error("Failed to open H.264 decoder context: " + format_ffmpeg_error(open_result));
    }

    parser_ = make_av_codec_parser(AV_CODEC_ID_H264);
    packet_ = make_av_packet();
    frame_ = make_av_frame();
}

void H264Decoder::ensure_initialized() const {
    if (!codec_ctx_ || !parser_ || !packet_ || !frame_) {
        throw std::logic_error("H264Decoder is in a moved-from state");
    }
}

int H264Decoder::decode_nal_bytes(std::span<const uint8_t> data, const FrameCallback& on_frame) {
    ensure_initialized();
    if (data.empty()) {
        return 0;
    }

    int total_decoded = 0;
    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t chunk_len = std::min(kMaxChunkBytes, data.size() - offset);
        total_decoded += decode_chunk(data.subspan(offset, chunk_len), on_frame);
        offset += chunk_len;
    }
    return total_decoded;
}

int H264Decoder::decode_chunk(std::span<const uint8_t> chunk, const FrameCallback& on_frame) {
    parse_buffer_.resize(chunk.size() + static_cast<std::size_t>(AV_INPUT_BUFFER_PADDING_SIZE));
    std::memcpy(parse_buffer_.data(), chunk.data(), chunk.size());
    std::memset(parse_buffer_.data() + chunk.size(), 0, static_cast<std::size_t>(AV_INPUT_BUFFER_PADDING_SIZE));

    const uint8_t* ptr = parse_buffer_.data();
    std::size_t remaining = chunk.size();
    int decoded_frames = 0;
    bool zero_consumed_prev = false;

    while (remaining > 0) {
        uint8_t* parsed_data = nullptr;
        int parsed_size = 0;
        int consumed = av_parser_parse2(
            parser_.get(),
            codec_ctx_.get(),
            &parsed_data,
            &parsed_size,
            ptr,
            static_cast<int>(remaining),
            AV_NOPTS_VALUE,
            AV_NOPTS_VALUE,
            0);

        if (consumed < 0 || static_cast<std::size_t>(consumed) > remaining) {
            break;
        }

        const std::size_t step = static_cast<std::size_t>(consumed);
        ptr += step;
        remaining -= step;

        if (parsed_size > 0 && parsed_data != nullptr) {
            unparsed_bytes_ = 0;
            packet_->data = parsed_data;
            packet_->size = parsed_size;
            PacketResetGuard reset_guard{packet_.get()};
            decoded_frames += send_and_receive(packet_.get(), on_frame);
        } else {
            if (step == 0) {
                break;
            }
            unparsed_bytes_ += step;
            if (unparsed_bytes_ > max_parser_buffer_bytes_) {
                parser_ = make_av_codec_parser(AV_CODEC_ID_H264);
                unparsed_bytes_ = 0;
                ++stats_.parser_resets;
            }
        }

        if (step == 0) {
            if (zero_consumed_prev) {
                break;
            }
            zero_consumed_prev = true;
        } else {
            zero_consumed_prev = false;
        }
    }

    return decoded_frames;
}

int H264Decoder::flush(const FrameCallback& on_frame) {
    ensure_initialized();
    int decoded_frames = 0;

    uint8_t* parsed_data = nullptr;
    int parsed_size = 0;
    av_parser_parse2(
        parser_.get(),
        codec_ctx_.get(),
        &parsed_data,
        &parsed_size,
        nullptr,
        0,
        AV_NOPTS_VALUE,
        AV_NOPTS_VALUE,
        0);

    unparsed_bytes_ = 0;

    if (parsed_size > 0 && parsed_data != nullptr) {
        packet_->data = parsed_data;
        packet_->size = parsed_size;
        PacketResetGuard reset_guard{packet_.get()};
        decoded_frames += send_and_receive(packet_.get(), on_frame);
    }

    decoded_frames += send_and_receive(nullptr, on_frame);
    return decoded_frames;
}

int H264Decoder::send_and_receive(const AVPacket* packet, const FrameCallback& on_frame) {
    int decoded_frames = 0;
    int send_ret = avcodec_send_packet(codec_ctx_.get(), packet);

    auto drain_frames = [&]() {
        while (true) {
            int recv_ret = avcodec_receive_frame(codec_ctx_.get(), frame_.get());
            if (recv_ret == AVERROR(EAGAIN) || recv_ret == AVERROR_EOF) {
                break;
            }
            if (recv_ret < 0) {
                ++stats_.frame_receive_errors;
                break;
            }
            FrameUnrefGuard unref_guard{frame_.get()};
            if (on_frame) {
                on_frame(*frame_);
            }
            ++decoded_frames;
        }
    };

    if (send_ret == AVERROR(EAGAIN)) {
        drain_frames();
        send_ret = avcodec_send_packet(codec_ctx_.get(), packet);
    }

    if (send_ret < 0 && send_ret != AVERROR(EAGAIN) && send_ret != AVERROR_EOF) {
        ++stats_.packet_send_errors;
        return decoded_frames;
    }

    drain_frames();
    return decoded_frames;
}

}
