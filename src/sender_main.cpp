#include "frame_generator.hpp"
#include "udp_socket.hpp"
#include "x264_encoder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace {

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false);
}

struct SenderOptions {
    std::string host{"127.0.0.1"};
    uint16_t port{5000};
    int width{640};
    int height{480};
    int fps{30};
    int bitrate_kbps{1000};
    int max_udp_payload{1400};
    int64_t max_frames{0};
};

SenderOptions parse_args(int argc, char** argv) {
    SenderOptions opts{};
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        auto next_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::invalid_argument(std::string("Missing value for ") + flag);
            }
            return argv[++i];
        };

        if (arg == "--host") {
            opts.host = next_val("--host");
        } else if (arg == "--port") {
            opts.port = static_cast<uint16_t>(std::stoi(next_val("--port")));
        } else if (arg == "--width") {
            opts.width = std::stoi(next_val("--width"));
        } else if (arg == "--height") {
            opts.height = std::stoi(next_val("--height"));
        } else if (arg == "--fps") {
            opts.fps = std::stoi(next_val("--fps"));
        } else if (arg == "--bitrate") {
            opts.bitrate_kbps = std::stoi(next_val("--bitrate"));
        } else if (arg == "--frames") {
            opts.max_frames = std::stoll(next_val("--frames"));
        }
    }
    return opts;
}

std::size_t send_nal_packets(
    const roi_streamer::UdpSocket& socket,
    const roi_streamer::EncodedFrame& encoded,
    const std::string& host,
    uint16_t port,
    int max_udp_payload,
    uint64_t& packets_sent) {
    std::size_t bytes_sent = 0;
    const std::size_t chunk_limit = static_cast<std::size_t>(std::max(512, max_udp_payload));

    for (const auto& nal : encoded.nals) {
        std::size_t offset = 0;
        while (offset < nal.payload.size()) {
            const std::size_t chunk_size = std::min(chunk_limit, nal.payload.size() - offset);
            std::span<const uint8_t> chunk(nal.payload.data() + offset, chunk_size);
            bytes_sent += socket.send_to(chunk, host, port);
            ++packets_sent;
            offset += chunk_size;
        }
    }
    return bytes_sent;
}

}

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        const SenderOptions opts = parse_args(argc, argv);

        roi_streamer::UdpSocket socket;
        socket.set_socket_buffers(1024 * 1024, 0);

        roi_streamer::SyntheticFrameGenerator generator(opts.width, opts.height);

        roi_streamer::EncoderConfig enc_cfg{};
        enc_cfg.width = opts.width;
        enc_cfg.height = opts.height;
        enc_cfg.fps = opts.fps;
        enc_cfg.bitrate_kbps = opts.bitrate_kbps;
        enc_cfg.max_nal_size = std::max(512, opts.max_udp_payload - 50);

        roi_streamer::X264Encoder encoder(enc_cfg);

        std::cout << "[sender] Streaming " << opts.width << "x" << opts.height
                  << " @ " << opts.fps << " fps (" << opts.bitrate_kbps << " kbps) -> "
                  << opts.host << ":" << opts.port << " via UDP\n";

        const auto frame_interval = std::chrono::microseconds(1000000 / std::max(1, opts.fps));
        auto next_frame_time = std::chrono::steady_clock::now();

        uint64_t total_frames = 0;
        uint64_t total_nals = 0;
        uint64_t total_packets = 0;
        uint64_t total_bytes = 0;

        while (g_running.load()) {
            if (opts.max_frames > 0 && static_cast<int64_t>(total_frames) >= opts.max_frames) {
                break;
            }

            roi_streamer::AVFramePtr frame = generator.generate_next();
            roi_streamer::EncodedFrame encoded = encoder.encode(*frame);

            total_nals += encoded.nals.size();
            const std::size_t frame_bytes = send_nal_packets(
                socket,
                encoded,
                opts.host,
                opts.port,
                opts.max_udp_payload,
                total_packets);
            total_bytes += frame_bytes;
            ++total_frames;

            if (total_frames == 1 || (total_frames % static_cast<uint64_t>(opts.fps) == 0)) {
                std::cout << "[sender] frame=" << total_frames
                          << " keyframe=" << (encoded.is_keyframe ? "yes" : "no")
                          << " nals=" << encoded.nals.size()
                          << " frame_bytes=" << frame_bytes
                          << " total_packets=" << total_packets
                          << " total_kb=" << (total_bytes / 1024) << "\n";
            }

            next_frame_time += frame_interval;
            std::this_thread::sleep_until(next_frame_time);
        }

        for (const auto& flushed : encoder.flush()) {
            total_nals += flushed.nals.size();
            total_bytes += send_nal_packets(
                socket,
                flushed,
                opts.host,
                opts.port,
                opts.max_udp_payload,
                total_packets);
        }

        std::cout << "[sender] Done. frames=" << total_frames
                  << " nals=" << total_nals
                  << " udp_packets=" << total_packets
                  << " bytes=" << total_bytes << "\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[sender] Error: " << ex.what() << "\n";
        return 1;
    }
}
