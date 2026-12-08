#include "h264_decoder.hpp"
#include "telemetry_protocol.hpp"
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

void print_usage(const char* program_name) {
    std::cout << "Usage: " << program_name << " [options]\n"
              << "  --bind <ipv4>                 Local bind address (default: 127.0.0.1)\n"
              << "  --port <1-65535>              Local media UDP port (default: 5000)\n"
              << "  --feedback-port <0-65535>     Telemetry UDP port (default: port+1, 0 disables)\n"
              << "  --feedback-host <ipv4>        Override feedback destination IP\n"
              << "  --telemetry-interval-ms <ms>  Telemetry report interval in ms (default: 200)\n"
              << "  --max-frames <n>              Stop after decoding N frames (default: 0 = unlimited)\n"
              << "  --idle-timeout-ms <ms>        Exit after N ms of inactivity (default: 0 = disabled)\n"
              << "  -h, --help                    Show this help message\n";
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
    uint16_t feedback_port{5001};
    bool feedback_port_specified{false};
    std::string feedback_host{};
    int64_t telemetry_interval_ms{200};
    int64_t max_frames{0};
    int64_t idle_timeout_ms{0};
    bool show_help{false};
};

ReceiverOptions parse_args(int argc, char** argv) {
    ReceiverOptions options{};
    for (int index = 1; index < argc; ++index) {
        std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            options.show_help = true;
            return options;
        }
        auto next_value = [&](const char* flag) -> std::string_view {
            if (index + 1 >= argc) {
                throw std::invalid_argument(std::string("Missing value for ") + flag);
            }
            return std::string_view(argv[++index]);
        };

        if (argument == "--bind") {
            options.bind_address = std::string(next_value("--bind"));
        } else if (argument == "--port") {
            options.port = parse_int<uint16_t>(next_value("--port"), 1, 65535, "--port");
        } else if (argument == "--feedback-port") {
            options.feedback_port = parse_int<uint16_t>(next_value("--feedback-port"), 0, 65535, "--feedback-port");
            options.feedback_port_specified = true;
        } else if (argument == "--feedback-host") {
            options.feedback_host = std::string(next_value("--feedback-host"));
        } else if (argument == "--telemetry-interval-ms") {
            options.telemetry_interval_ms = parse_int<int64_t>(
                next_value("--telemetry-interval-ms"),
                50,
                5000,
                "--telemetry-interval-ms");
        } else if (argument == "--max-frames") {
            options.max_frames = parse_int<int64_t>(
                next_value("--max-frames"),
                0,
                std::numeric_limits<int64_t>::max(),
                "--max-frames");
        } else if (argument == "--idle-timeout-ms") {
            options.idle_timeout_ms = parse_int<int64_t>(
                next_value("--idle-timeout-ms"),
                0,
                3600000,
                "--idle-timeout-ms");
        } else {
            throw std::invalid_argument("Unknown option: " + std::string(argument));
        }
    }

    if (!options.feedback_port_specified) {
        options.feedback_port = (options.port < 65535U)
            ? static_cast<uint16_t>(options.port + 1U)
            : static_cast<uint16_t>(0U);
    }
    return options;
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
        const ReceiverOptions options = parse_args(argc, argv);
        if (options.show_help) {
            print_usage(argc > 0 ? argv[0] : "receiver");
            return 0;
        }

        roi_streamer::UdpSocket media_socket;
        if (!media_socket.set_socket_buffers(0, 2 * 1024 * 1024)) {
            std::cerr << "[receiver] Warning: could not resize UDP receive buffer to 2 MiB\n";
        }
        media_socket.bind(options.port, options.bind_address);
        media_socket.set_receive_timeout(50);

        roi_streamer::UdpSocket feedback_socket;
        roi_streamer::H264Decoder decoder;
        roi_streamer::ReceiverTelemetryTracker telemetry_tracker;

        std::cout << "[receiver] Listening for H.264 NAL packets on "
                  << options.bind_address << ":" << options.port << " (UDP)";
        if (options.feedback_port > 0U) {
            std::cout << " | telemetry_port=" << options.feedback_port
                      << " interval_ms=" << options.telemetry_interval_ms;
        } else {
            std::cout << " | telemetry=disabled";
        }
        std::cout << "\n";

        std::vector<uint8_t> receive_buffer(65536);
        uint64_t packets_received = 0;
        uint64_t bytes_received = 0;
        uint64_t frames_decoded = 0;
        uint64_t telemetry_reports_sent = 0;
        std::string last_sender_ip = options.feedback_host;

        auto last_packet_time = std::chrono::steady_clock::now();
        auto next_telemetry_time = last_packet_time + std::chrono::milliseconds(options.telemetry_interval_ms);
        bool received_any = false;

        auto on_frame = [&](const AVFrame& frame) {
            ++frames_decoded;
            const char* format_name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(frame.format));
            if (frames_decoded == 1 || (frames_decoded % 15 == 0) ||
                (options.max_frames > 0 && frames_decoded == static_cast<uint64_t>(options.max_frames))) {
                std::cout << "[receiver] decoded_frame=" << frames_decoded
                          << " resolution=" << frame.width << "x" << frame.height
                          << " pix_fmt=" << (format_name ? format_name : "unknown")
                          << " mean_y=" << std::fixed << std::setprecision(2) << compute_mean_luma(frame)
                          << " udp_packets=" << packets_received
                          << "\n";
            }
        };

        while (g_running != 0) {
            if (options.max_frames > 0 && frames_decoded >= static_cast<uint64_t>(options.max_frames)) {
                break;
            }

            std::string packet_sender_ip;
            ssize_t received_bytes = media_socket.receive_from(receive_buffer, &packet_sender_ip);
            const auto now = std::chrono::steady_clock::now();

            if (received_bytes > 0 && static_cast<std::size_t>(received_bytes) <= receive_buffer.size()) {
                received_any = true;
                last_packet_time = now;
                ++packets_received;
                bytes_received += static_cast<uint64_t>(received_bytes);

                if (options.feedback_host.empty() && !packet_sender_ip.empty()) {
                    last_sender_ip = packet_sender_ip;
                }

                const std::span<const uint8_t> datagram(
                    receive_buffer.data(),
                    static_cast<std::size_t>(received_bytes));

                roi_streamer::MediaPacketHeader media_header{};
                std::span<const uint8_t> nal_payload{};
                if (roi_streamer::try_parse_media_packet(datagram, media_header, nal_payload)) {
                    telemetry_tracker.on_media_packet(
                        media_header,
                        roi_streamer::steady_clock_microseconds());
                    decoder.decode_nal_bytes(nal_payload, on_frame);
                } else {
                    decoder.decode_nal_bytes(datagram, on_frame);
                }
            } else if (options.idle_timeout_ms > 0) {
                const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_packet_time).count();
                if (elapsed_ms >= options.idle_timeout_ms &&
                    (received_any || elapsed_ms >= options.idle_timeout_ms * 2)) {
                    break;
                }
            }

            if (options.feedback_port > 0U &&
                telemetry_tracker.has_received_packets() &&
                !last_sender_ip.empty() &&
                now >= next_telemetry_time) {
                const auto report = telemetry_tracker.build_interval_report(
                    roi_streamer::steady_clock_microseconds());
                if (report.received_packets_interval > 0U) {
                    const auto wire_packet = roi_streamer::serialize_telemetry_packet(report);
                    try {
                        if (feedback_socket.send_to(wire_packet, last_sender_ip, options.feedback_port) > 0U) {
                            ++telemetry_reports_sent;
                        }
                    } catch (const std::exception& send_ex) {
                        std::cerr << "[receiver] Warning: telemetry send failed: " << send_ex.what() << "\n";
                    }
                }
                next_telemetry_time = now + std::chrono::milliseconds(options.telemetry_interval_ms);
            }
        }

        decoder.flush(on_frame);

        const auto socket_stats = media_socket.stats();
        const auto decoder_stats = decoder.stats();
        std::cout << "[receiver] Done. udp_packets=" << packets_received
                  << " bytes=" << bytes_received
                  << " decoded_frames=" << frames_decoded
                  << " decode_errors=" << (decoder_stats.packet_send_errors + decoder_stats.frame_receive_errors)
                  << " parser_resets=" << decoder_stats.parser_resets
                  << " truncated_packets=" << socket_stats.truncated_packets
                  << " telemetry_sent=" << telemetry_reports_sent
                  << " lost_packets=" << telemetry_tracker.total_lost_packets()
                  << " out_of_order=" << telemetry_tracker.total_out_of_order_packets() << "\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[receiver] Error: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "[receiver] Error: unknown non-standard exception\n";
        return 1;
    }
}
