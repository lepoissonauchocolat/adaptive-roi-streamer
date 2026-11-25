#include "h264_decoder.hpp"

#include <cstring>
#include <stdexcept>

namespace roi_streamer {

H264Decoder::H264Decoder() {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        throw std::runtime_error("H.264 decoder not found in libavcodec");
    }

    codec_ctx_ = make_av_codec_context(codec);
    codec_ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;

    if (avcodec_open2(codec_ctx_.get(), codec, nullptr) < 0) {
        throw std::runtime_error("Failed to open H.264 decoder context");
    }

    parser_ = make_av_codec_parser(AV_CODEC_ID_H264);
    packet_ = make_av_packet();
    frame_ = make_av_frame();
}

int H264Decoder::decode_nal_bytes(std::span<const uint8_t> data, const FrameCallback& on_frame) {
    if (data.empty()) {
        return 0;
    }

    parse_buffer_.resize(data.size() + AV_INPUT_BUFFER_PADDING_SIZE);
    std::memcpy(parse_buffer_.data(), data.data(), data.size());
    std::memset(parse_buffer_.data() + data.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);

    const uint8_t* ptr = parse_buffer_.data();
    std::size_t remaining = data.size();
    int decoded_frames = 0;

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

        if (consumed < 0) {
            break;
        }

        ptr += consumed;
        remaining -= static_cast<std::size_t>(consumed);

        if (parsed_size > 0 && parsed_data != nullptr) {
            packet_->data = parsed_data;
            packet_->size = parsed_size;
            decoded_frames += send_and_receive(packet_.get(), on_frame);
            packet_->data = nullptr;
            packet_->size = 0;
        }
    }

    return decoded_frames;
}

int H264Decoder::flush(const FrameCallback& on_frame) {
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

    if (parsed_size > 0 && parsed_data != nullptr) {
        packet_->data = parsed_data;
        packet_->size = parsed_size;
        decoded_frames += send_and_receive(packet_.get(), on_frame);
        packet_->data = nullptr;
        packet_->size = 0;
    }

    decoded_frames += send_and_receive(nullptr, on_frame);
    return decoded_frames;
}

int H264Decoder::send_and_receive(const AVPacket* packet, const FrameCallback& on_frame) {
    int send_ret = avcodec_send_packet(codec_ctx_.get(), packet);
    if (send_ret < 0 && send_ret != AVERROR(EAGAIN) && send_ret != AVERROR_EOF) {
        return 0;
    }

    int decoded_frames = 0;
    while (true) {
        int recv_ret = avcodec_receive_frame(codec_ctx_.get(), frame_.get());
        if (recv_ret == AVERROR(EAGAIN) || recv_ret == AVERROR_EOF) {
            break;
        }
        if (recv_ret < 0) {
            break;
        }

        if (on_frame) {
            on_frame(*frame_);
        }
        av_frame_unref(frame_.get());
        ++decoded_frames;
    }

    return decoded_frames;
}

}
