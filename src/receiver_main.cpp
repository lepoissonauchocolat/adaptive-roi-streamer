#include "h264_decoder.hpp"
#include "udp_socket.hpp"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <libavutil/pixdesc.h>
}

namespace {

volatile std::sig_atomic_t g_running = 1;

void handle_signal(int) {
    g_running = 0;
}

template <typename T>
T parse_int(std::string_view raw, T min_val, T max_val, const char* flag) {
    T value{};
    const char* begin = raw.data();
    const char* end = raw.data() + raw.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < min_val || value > max_val) {
        throw std::invalid_argument(std::string("Invalid value for ") + flag + ": " + std::string(raw));
    }
    return value;
}

struct ReceiverOptions {
    std::string bind_address{"127.0.0.1"};
    uint16_t port{5000};
    int64_t max_frames{0};
    int64_t idle_timeout_ms{0};
};

ReceiverOptions parse_args(int argc, char** argv) {
    ReceiverOptions opts{};
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        auto next_val = [&](const char* flag) -> std::string_view {
            if (i + 1 >= argc) {
                throw std::invalid_argument(std::string("Missing value for ") + flag);
            }
            return std::string_view(argv[++i]);
        };

        if (arg == "--bind") {
            opts.bind_address = std::string(next_val("--bind"));
        } else if (arg == "--port") {
            opts.port = parse_int<uint16_t>(next_val("--port"), 1, 65535, "--port");
        } else if (arg == "--max-frames") {
            opts.max_frames = parse_int<int64_t>(
                next_val("--max-frames"),
                0,
                std::numeric_limits<int64_t>::max(),
                "--max-frames");
        } else if (arg == "--idle-timeout-ms") {
            opts.idle_timeout_ms = parse_int<int64_t>(
                next_val("--idle-timeout-ms"),
                0,
                3600000,
                "--idle-timeout-ms");
        } else {
            throw std::invalid_argument("Unknown option: " + std::string(arg));
        }
    }
    return opts;
}

double compute_mean_luma(const AVFrame& frame) {
    if (frame.format != AV_PIX_FMT_YUV420P && frame.format != AV_PIX_FMT_YUVJ420P) {
        return 0.0;
    }
    if (!frame.data[0] || frame.width <= 0 || frame.height <= 0 || frame.linesize[0] < frame.width) {
        return 0.0;
    }
    uint64_t sum = 0;
    const std::ptrdiff_t stride = static_cast<std::ptrdiff_t>(frame.linesize[0]);
    for (int y = 0; y < frame.height; ++y) {
        const uint8_t* row = frame.data[0] + static_cast<std::ptrdiff_t>(y) * stride;
        for (int x = 0; x < frame.width; ++x) {
            sum += row[x];
        }
    }
    const uint64_t pixel_count = static_cast<uint64_t>(frame.width) * static_cast<uint64_t>(frame.height);
    return static_cast<double>(sum) / static_cast<double>(pixel_count);
}

}

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    try {
        const ReceiverOptions opts = parse_args(argc, argv);

        roi_streamer::UdpSocket socket;
        socket.set_socket_buffers(0, 2 * 1024 * 1024);
        socket.bind(opts.port, opts.bind_address);
        socket.set_receive_timeout(200);

        roi_streamer::H264Decoder decoder;

        std::cout << "[receiver] Listening for H.264 NAL packets on "
                  << opts.bind_address << ":" << opts.port << " (UDP)\n";

        std::vector<uint8_t> recv_buffer(65536);
        uint64_t packets_received = 0;
        uint64_t bytes_received = 0;
        uint64_t frames_decoded = 0;

        auto last_packet_time = std::chrono::steady_clock::now();
        bool received_any = false;

        auto on_frame = [&](const AVFrame& frame) {
            ++frames_decoded;
            const char* fmt_name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame.format));
            if (frames_decoded == 1 || (frames_decoded % 15 == 0) ||
                (opts.max_frames > 0 && frames_decoded == static_cast<uint64_t>(opts.max_frames))) {
                std::cout << "[receiver] decoded_frame=" << frames_decoded
                          << " resolution=" << frame.width << "x" << frame.height
                          << " pix_fmt=" << (fmt_name ? fmt_name : "unknown")
                          << " mean_y=" << std::fixed << std::setprecision(2) << compute_mean_luma(frame)
                          << " udp_packets=" << packets_received
                          << "\n";
            }
        };

        while (g_running != 0) {
            if (opts.max_frames > 0 && frames_decoded >= static_cast<uint64_t>(opts.max_frames)) {
                break;
            }

            ssize_t n = socket.receive_from(recv_buffer);
            if (n > 0 && static_cast<std::size_t>(n) <= recv_buffer.size()) {
                received_any = true;
                last_packet_time = std::chrono::steady_clock::now();
                ++packets_received;
                bytes_received += static_cast<uint64_t>(n);

                decoder.decode_nal_bytes(
                    std::span<const uint8_t>(recv_buffer.data(), static_cast<std::size_t>(n)),
                    on_frame);
            } else if (opts.idle_timeout_ms > 0) {
                const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_packet_time).count();
                if (elapsed_ms >= opts.idle_timeout_ms &&
                    (received_any || elapsed_ms >= opts.idle_timeout_ms * 2)) {
                    break;
                }
            }
        }

        decoder.flush(on_frame);

        std::cout << "[receiver] Done. udp_packets=" << packets_received
                  << " bytes=" << bytes_received
                  << " decoded_frames=" << frames_decoded << "\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[receiver] Error: " << ex.what() << "\n";
        return 1;
    }
}
