#include "congestion_controller.hpp"
#include "frame_generator.hpp"
#include "metrics_logger.hpp"
#include "object_detector.hpp"
#include "roi_processor.hpp"
#include "telemetry_protocol.hpp"
#include "udp_socket.hpp"
#include "video_input.hpp"
#include "x264_encoder.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

volatile std::sig_atomic_t g_running = 1;

void handle_signal(int) {
    g_running = 0;
}

void print_usage(const char* program_name) {
    std::cout << "Usage: " << program_name << " [options]\n"
              << "  --host <ipv4>              Destination IPv4 address (default: 127.0.0.1)\n"
              << "  --port <1-65535>           Destination media UDP port (default: 5000)\n"
              << "  --feedback-bind <ipv4>     Local bind address for telemetry (default: 127.0.0.1)\n"
              << "  --feedback-port <0-65535>  Local telemetry UDP port (default: port+1, 0 disables)\n"
              << "  --width <even int>         Frame width (default: 640 or video native)\n"
              << "  --height <even int>        Frame height (default: 480 or video native)\n"
              << "  --fps <1-240>              Target frame rate (default: 30 or video native)\n"
              << "  --bitrate <10-500000>      Base target bitrate in kbps (default: 1000)\n"
              << "  --min-bitrate <kbps>       Minimum adaptive bitrate in kbps (default: max(100, bitrate/4))\n"
              << "  --min-bg-qp <0-51>         Minimum background QP offset (default: 6)\n"
              << "  --max-bg-qp <0-51>         Maximum background QP offset (default: 22)\n"
              << "  --fg-qp <-51-0>            Foreground ROI QP offset (default: -10)\n"
              << "  --frames <n>               Number of frames to send (default: 0 = unlimited)\n"
              << "  --input <path>             Local video file or /dev/videoN device\n"
              << "  --loop                     Loop local video file input\n"
              << "  --model <path|none>        ONNX model path (default: models/yolov8n.onnx)\n"
              << "  --conf <0.01-0.99>         Detection confidence threshold (default: 0.45)\n"
              << "  --roi-debug                Draw bounding boxes on frames and log each frame\n"
              << "  --csv <path>               Write per-frame benchmark metrics to CSV file\n"
              << "  --raw-udp                  Send raw Annex-B NALs without media telemetry header\n"
              << "  -h, --help                 Show this help message\n";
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

float parse_float(std::string_view raw, float min_val, float max_val, const char* flag) {
    float value{};
    const char* begin = raw.data();
    const char* end = raw.data() + raw.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || !std::isfinite(value) || value < min_val || value > max_val) {
        throw std::invalid_argument(std::string("Invalid value for ") + flag + ": " + std::string(raw));
    }
    return value;
}

struct SenderOptions {
    std::string host{"127.0.0.1"};
    uint16_t port{5000};
    std::string feedback_bind{"127.0.0.1"};
    uint16_t feedback_port{5001};
    bool feedback_port_specified{false};
    int width{640};
    int height{480};
    int fps{30};
    bool width_specified{false};
    bool height_specified{false};
    bool fps_specified{false};
    int bitrate_kbps{1000};
    int min_bitrate_kbps{0};
    int min_background_qp_offset{6};
    int max_background_qp_offset{22};
    int foreground_qp_offset{-10};
    int max_udp_payload{1400};
    int64_t max_frames{0};
    std::string input_path{};
    bool loop_input{false};
    std::string model_path{"models/yolov8n.onnx"};
    float confidence_threshold{0.45f};
    bool roi_debug{false};
    std::string csv_path{};
    bool raw_udp{false};
    bool show_help{false};
};

SenderOptions parse_args(int argc, char** argv) {
    SenderOptions options{};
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

        if (argument == "--host") {
            options.host = std::string(next_value("--host"));
        } else if (argument == "--port") {
            options.port = parse_int<uint16_t>(next_value("--port"), 1, 65535, "--port");
        } else if (argument == "--feedback-bind") {
            options.feedback_bind = std::string(next_value("--feedback-bind"));
        } else if (argument == "--feedback-port") {
            options.feedback_port = parse_int<uint16_t>(next_value("--feedback-port"), 0, 65535, "--feedback-port");
            options.feedback_port_specified = true;
        } else if (argument == "--width") {
            options.width = parse_int<int>(
                next_value("--width"),
                roi_streamer::SyntheticFrameGenerator::kMinDimension,
                roi_streamer::SyntheticFrameGenerator::kMaxWidth,
                "--width");
            if ((options.width % 2) != 0) {
                throw std::invalid_argument("Invalid value for --width: must be an even integer");
            }
            options.width_specified = true;
        } else if (argument == "--height") {
            options.height = parse_int<int>(
                next_value("--height"),
                roi_streamer::SyntheticFrameGenerator::kMinDimension,
                roi_streamer::SyntheticFrameGenerator::kMaxHeight,
                "--height");
            if ((options.height % 2) != 0) {
                throw std::invalid_argument("Invalid value for --height: must be an even integer");
            }
            options.height_specified = true;
        } else if (argument == "--fps") {
            options.fps = parse_int<int>(next_value("--fps"), 1, 240, "--fps");
            options.fps_specified = true;
        } else if (argument == "--bitrate") {
            options.bitrate_kbps = parse_int<int>(next_value("--bitrate"), 50, 500000, "--bitrate");
        } else if (argument == "--min-bitrate") {
            options.min_bitrate_kbps = parse_int<int>(next_value("--min-bitrate"), 50, 500000, "--min-bitrate");
        } else if (argument == "--min-bg-qp") {
            options.min_background_qp_offset = parse_int<int>(next_value("--min-bg-qp"), 0, 51, "--min-bg-qp");
        } else if (argument == "--max-bg-qp") {
            options.max_background_qp_offset = parse_int<int>(next_value("--max-bg-qp"), 0, 51, "--max-bg-qp");
        } else if (argument == "--fg-qp") {
            options.foreground_qp_offset = parse_int<int>(next_value("--fg-qp"), -51, 0, "--fg-qp");
        } else if (argument == "--frames") {
            options.max_frames = parse_int<int64_t>(
                next_value("--frames"),
                0,
                std::numeric_limits<int64_t>::max(),
                "--frames");
        } else if (argument == "--input") {
            options.input_path = std::string(next_value("--input"));
        } else if (argument == "--loop") {
            options.loop_input = true;
        } else if (argument == "--model") {
            options.model_path = std::string(next_value("--model"));
        } else if (argument == "--conf") {
            options.confidence_threshold = parse_float(next_value("--conf"), 0.01f, 0.99f, "--conf");
        } else if (argument == "--roi-debug") {
            options.roi_debug = true;
        } else if (argument == "--csv") {
            options.csv_path = std::string(next_value("--csv"));
        } else if (argument == "--raw-udp") {
            options.raw_udp = true;
        } else {
            throw std::invalid_argument("Unknown option: " + std::string(argument));
        }
    }

    if (options.min_background_qp_offset > options.max_background_qp_offset) {
        throw std::invalid_argument("--min-bg-qp must not exceed --max-bg-qp");
    }
    if (options.min_bitrate_kbps == 0) {
        options.min_bitrate_kbps = std::max(50, options.bitrate_kbps / 4);
    }
    if (options.min_bitrate_kbps > options.bitrate_kbps) {
        throw std::invalid_argument("--min-bitrate must not exceed --bitrate");
    }
    if (!options.feedback_port_specified) {
        options.feedback_port = (!options.raw_udp && options.port < 65535U)
            ? static_cast<uint16_t>(options.port + 1U)
            : static_cast<uint16_t>(0U);
    }
    return options;
}

std::size_t send_nal_packets(
    const roi_streamer::UdpSocket& socket,
    const roi_streamer::EncodedFrame& encoded,
    const std::string& host,
    uint16_t port,
    int max_udp_payload,
    bool raw_udp,
    uint32_t& sequence_number,
    std::vector<uint8_t>& packet_buffer,
    uint64_t& packets_sent) {
    std::size_t bytes_sent = 0;
    const std::size_t header_overhead = raw_udp ? 0U : roi_streamer::kMediaPacketHeaderBytes;
    const std::size_t chunk_limit = static_cast<std::size_t>(std::max(512, max_udp_payload)) - header_overhead;

    for (const auto& nal : encoded.nals) {
        std::size_t offset = 0;
        while (offset < nal.payload.size()) {
            const std::size_t chunk_size = std::min(chunk_limit, nal.payload.size() - offset);
            const std::span<const uint8_t> chunk(nal.payload.data() + offset, chunk_size);

            std::size_t sent = 0;
            if (raw_udp) {
                sent = socket.send_to(chunk, host, port);
            } else {
                const roi_streamer::MediaPacketHeader header{
                    sequence_number++,
                    roi_streamer::steady_clock_microseconds()};
                roi_streamer::serialize_media_packet(header, chunk, packet_buffer);
                sent = socket.send_to(packet_buffer, host, port);
            }

            if (sent > 0) {
                bytes_sent += sent;
                ++packets_sent;
            }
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
        const SenderOptions options = parse_args(argc, argv);
        if (options.show_help) {
            print_usage(argc > 0 ? argv[0] : "sender");
            return 0;
        }

        roi_streamer::UdpSocket media_socket;
        if (!media_socket.set_socket_buffers(1024 * 1024, 0)) {
            std::cerr << "[sender] Warning: could not resize UDP send buffer to 1 MiB\n";
        }

        std::unique_ptr<roi_streamer::UdpSocket> feedback_socket;
        if (options.feedback_port > 0U && !options.raw_udp) {
            feedback_socket = std::make_unique<roi_streamer::UdpSocket>();
            feedback_socket->bind(options.feedback_port, options.feedback_bind);
        }

        std::unique_ptr<roi_streamer::SyntheticFrameGenerator> synthetic_generator;
        std::unique_ptr<roi_streamer::VideoInputReader> video_reader;

        int active_width = options.width;
        int active_height = options.height;
        int active_fps = options.fps;

        if (!options.input_path.empty()) {
            roi_streamer::VideoInputConfig input_config{};
            input_config.input_path = options.input_path;
            input_config.target_width = options.width_specified ? options.width : 0;
            input_config.target_height = options.height_specified ? options.height : 0;
            input_config.requested_fps = options.fps;
            input_config.loop_file = options.loop_input;

            video_reader = std::make_unique<roi_streamer::VideoInputReader>(input_config);
            active_width = video_reader->width();
            active_height = video_reader->height();
            if (!options.fps_specified) {
                active_fps = video_reader->detected_fps();
            }
        } else {
            synthetic_generator = std::make_unique<roi_streamer::SyntheticFrameGenerator>(
                active_width,
                active_height);
        }

        std::unique_ptr<roi_streamer::ObjectDetector> detector;
        if (!options.model_path.empty() && options.model_path != "none") {
            roi_streamer::ObjectDetectorConfig detector_config{};
            detector_config.model_path = options.model_path;
            detector_config.confidence_threshold = options.confidence_threshold;
            detector = std::make_unique<roi_streamer::ObjectDetector>(detector_config);
        }

        roi_streamer::CongestionControllerConfig congestion_config{};
        congestion_config.base_bitrate_kbps = options.bitrate_kbps;
        congestion_config.min_bitrate_kbps = options.min_bitrate_kbps;
        congestion_config.min_background_qp_offset = options.min_background_qp_offset;
        congestion_config.initial_background_qp_offset = std::clamp(
            14,
            options.min_background_qp_offset,
            options.max_background_qp_offset);
        congestion_config.max_background_qp_offset = options.max_background_qp_offset;
        congestion_config.foreground_qp_offset = options.foreground_qp_offset;

        roi_streamer::CongestionController congestion_controller(congestion_config);

        roi_streamer::EncoderConfig encoder_config{};
        encoder_config.width = active_width;
        encoder_config.height = active_height;
        encoder_config.fps = active_fps;
        encoder_config.bitrate_kbps = options.bitrate_kbps;
        encoder_config.max_nal_size = std::max(512, options.max_udp_payload - 64);

        roi_streamer::X264Encoder encoder(encoder_config);

        std::unique_ptr<roi_streamer::MetricsLogger> metrics_logger;
        if (!options.csv_path.empty()) {
            metrics_logger = std::make_unique<roi_streamer::MetricsLogger>(options.csv_path);
        }

        std::cout << "[sender] Streaming " << active_width << "x" << active_height
                  << " @ " << active_fps << " fps (" << options.bitrate_kbps << " kbps) -> "
                  << options.host << ":" << options.port << " via UDP"
                  << " | source=" << (video_reader ? options.input_path : "synthetic")
                  << " | roi=" << (detector ? options.model_path : "disabled")
                  << " | roi_debug=" << (options.roi_debug ? "on" : "off")
                  << " | telemetry=" << (feedback_socket ? std::to_string(options.feedback_port) : "off");
        if (metrics_logger) {
            std::cout << " | csv=" << options.csv_path;
        }
        std::cout << "\n";

        const auto stream_start_time = std::chrono::steady_clock::now();
        const auto frame_interval = std::chrono::microseconds(1000000 / active_fps);
        auto next_frame_time = stream_start_time;
        auto previous_frame_time = stream_start_time;

        uint64_t total_frames = 0;
        uint64_t total_nals = 0;
        uint64_t total_packets = 0;
        uint64_t total_bytes = 0;
        uint64_t telemetry_reports_received = 0;
        uint64_t telemetry_packets_rejected = 0;
        uint64_t inference_errors = 0;
        uint32_t media_sequence_number = 0;

        roi_streamer::TelemetrySample latest_telemetry{};
        roi_streamer::AdaptationDecision active_decision = congestion_controller.current_decision();
        double smoothed_fps = static_cast<double>(active_fps);

        std::vector<uint8_t> packet_buffer;
        packet_buffer.reserve(static_cast<std::size_t>(std::max(512, options.max_udp_payload)));
        std::array<uint8_t, 256> feedback_buffer{};

        auto poll_telemetry = [&]() {
            if (!feedback_socket) {
                return;
            }
            constexpr int kMaxFeedbackReadsPerFrame = 32;
            for (int read_index = 0; read_index < kMaxFeedbackReadsPerFrame; ++read_index) {
                std::string feedback_sender_ip;
                ssize_t received = feedback_socket->try_receive_from(feedback_buffer, &feedback_sender_ip);
                if (received <= 0) {
                    break;
                }
                if (feedback_sender_ip != options.host) {
                    ++telemetry_packets_rejected;
                    continue;
                }
                roi_streamer::TelemetryPacket telemetry_packet{};
                const std::span<const uint8_t> datagram(
                    feedback_buffer.data(),
                    static_cast<std::size_t>(received));
                if (!roi_streamer::try_parse_telemetry_packet(datagram, telemetry_packet)) {
                    ++telemetry_packets_rejected;
                    continue;
                }

                const uint64_t now_us = roi_streamer::steady_clock_microseconds();
                double rtt_ms = latest_telemetry.rtt_ms;
                constexpr uint64_t kMaxPlausibleElapsedUs = 60000000ULL;
                constexpr uint64_t kMaxPlausibleHoldUs = 10000000ULL;
                if (telemetry_packet.echoed_sender_timestamp_us > 0ULL &&
                    telemetry_packet.echoed_sender_timestamp_us <= now_us &&
                    telemetry_packet.receiver_hold_delay_us <= kMaxPlausibleHoldUs) {
                    const uint64_t total_elapsed_us = now_us - telemetry_packet.echoed_sender_timestamp_us;
                    if (total_elapsed_us <= kMaxPlausibleElapsedUs) {
                        const uint64_t rtt_us = (total_elapsed_us > telemetry_packet.receiver_hold_delay_us)
                            ? (total_elapsed_us - telemetry_packet.receiver_hold_delay_us)
                            : 0ULL;
                        rtt_ms = static_cast<double>(rtt_us) / 1000.0;
                    }
                }

                latest_telemetry.packet_loss_percent =
                    static_cast<double>(telemetry_packet.packet_loss_basis_points) / 100.0;
                latest_telemetry.jitter_ms =
                    static_cast<double>(telemetry_packet.jitter_microseconds) / 1000.0;
                latest_telemetry.rtt_ms = rtt_ms;

                active_decision = congestion_controller.on_telemetry(latest_telemetry);
                if (active_decision.target_bitrate_kbps != encoder.target_bitrate_kbps()) {
                    if (!encoder.update_target_bitrate_kbps(active_decision.target_bitrate_kbps)) {
                        std::cerr << "[sender] Warning: failed to reconfigure x264 target bitrate to "
                                  << active_decision.target_bitrate_kbps << " kbps\n";
                    }
                }
                ++telemetry_reports_received;
            }
        };

        while (g_running != 0) {
            if (options.max_frames > 0 && total_frames >= static_cast<uint64_t>(options.max_frames)) {
                break;
            }

            poll_telemetry();

            roi_streamer::AVFramePtr frame = video_reader
                ? video_reader->read_next_frame()
                : synthetic_generator->generate_next();
            if (!frame) {
                break;
            }

            std::vector<roi_streamer::Detection> detections;
            double inference_milliseconds = 0.0;
            std::size_t roi_region_count = 0;

            roi_streamer::RoiQuantizationConfig roi_config{};
            roi_config.background_qp_offset = active_decision.background_qp_offset;
            roi_config.foreground_qp_offset = active_decision.foreground_qp_offset;

            if (detector) {
                const auto inference_start = std::chrono::steady_clock::now();
                try {
                    detections = detector->detect(*frame);
                } catch (const std::exception& inference_ex) {
                    ++inference_errors;
                    std::cerr << "[sender] Warning: frame inference failed, falling back to background ROI: "
                              << inference_ex.what() << "\n";
                    detections.clear();
                }
                const auto inference_end = std::chrono::steady_clock::now();
                inference_milliseconds = std::chrono::duration<double, std::milli>(
                    inference_end - inference_start).count();

                roi_region_count = roi_streamer::attach_regions_of_interest(
                    *frame,
                    detections,
                    roi_config);

                if (options.roi_debug) {
                    roi_streamer::draw_roi_debug_overlay(*frame, detections);
                }
            } else if (feedback_socket) {
                roi_region_count = roi_streamer::attach_regions_of_interest(
                    *frame,
                    detections,
                    roi_config);
            }

            const auto encode_start = std::chrono::steady_clock::now();
            roi_streamer::EncodedFrame encoded = encoder.encode(*frame);
            const auto encode_end = std::chrono::steady_clock::now();
            const double encode_milliseconds = std::chrono::duration<double, std::milli>(
                encode_end - encode_start).count();

            total_nals += encoded.nals.size();
            const std::size_t frame_bytes = send_nal_packets(
                media_socket,
                encoded,
                options.host,
                options.port,
                options.max_udp_payload,
                options.raw_udp,
                media_sequence_number,
                packet_buffer,
                total_packets);
            total_bytes += frame_bytes;
            ++total_frames;

            const auto frame_complete_time = std::chrono::steady_clock::now();
            const double frame_delta_seconds = std::chrono::duration<double>(
                frame_complete_time - previous_frame_time).count();
            previous_frame_time = frame_complete_time;
            if (total_frames > 1ULL && frame_delta_seconds > 1e-6) {
                const double instantaneous_fps = 1.0 / frame_delta_seconds;
                smoothed_fps = smoothed_fps * 0.85 + instantaneous_fps * 0.15;
            }

            const double actual_bitrate_kbps =
                (static_cast<double>(frame_bytes) * 8.0 * static_cast<double>(active_fps)) / 1000.0;

            if (metrics_logger) {
                const int64_t elapsed_raw_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    frame_complete_time - stream_start_time).count();
                const uint64_t elapsed_ms = elapsed_raw_ms > 0 ? static_cast<uint64_t>(elapsed_raw_ms) : 0ULL;
                roi_streamer::MetricsRecord record{};
                record.elapsed_ms = elapsed_ms;
                record.frame_index = total_frames;
                record.fps = smoothed_fps;
                record.inference_latency_ms = inference_milliseconds;
                record.encode_latency_ms = encode_milliseconds;
                record.target_bitrate_kbps = encoder.target_bitrate_kbps();
                record.actual_bitrate_kbps = actual_bitrate_kbps;
                record.foreground_qp_offset = active_decision.foreground_qp_offset;
                record.background_qp_offset = active_decision.background_qp_offset;
                record.detections = detections.size();
                record.packet_loss_percent = latest_telemetry.packet_loss_percent;
                record.jitter_ms = latest_telemetry.jitter_ms;
                record.rtt_ms = latest_telemetry.rtt_ms;
                record.congestion_state = active_decision.state;
                metrics_logger->write_record(record);
            }

            if (total_frames == 1 ||
                options.roi_debug ||
                (total_frames % static_cast<uint64_t>(active_fps) == 0)) {
                std::cout << "[sender] frame=" << total_frames
                          << " keyframe=" << (encoded.is_keyframe ? "yes" : "no")
                          << " nals=" << encoded.nals.size()
                          << " frame_bytes=" << frame_bytes
                          << " detections=" << detections.size()
                          << " roi_regions=" << roi_region_count
                          << " infer_ms=" << std::fixed << std::setprecision(2) << inference_milliseconds
                          << " encode_ms=" << encode_milliseconds
                          << " target_kbps=" << encoder.target_bitrate_kbps()
                          << " bg_qp=" << active_decision.background_qp_offset
                          << " loss=" << latest_telemetry.packet_loss_percent << "%"
                          << " rtt_ms=" << latest_telemetry.rtt_ms
                          << " state=" << roi_streamer::congestion_state_to_string(active_decision.state)
                          << "\n";
            }

            next_frame_time += frame_interval;
            const auto now = std::chrono::steady_clock::now();
            if (next_frame_time < now) {
                next_frame_time = now;
            } else {
                std::this_thread::sleep_until(next_frame_time);
            }
        }

        for (const auto& flushed : encoder.flush()) {
            total_nals += flushed.nals.size();
            total_bytes += send_nal_packets(
                media_socket,
                flushed,
                options.host,
                options.port,
                options.max_udp_payload,
                options.raw_udp,
                media_sequence_number,
                packet_buffer,
                total_packets);
        }

        if (metrics_logger) {
            metrics_logger->flush();
        }

        const auto socket_stats = media_socket.stats();
        std::cout << "[sender] Done. frames=" << total_frames
                  << " nals=" << total_nals
                  << " udp_packets=" << total_packets
                  << " send_drops=" << socket_stats.transient_send_drops
                  << " telemetry_rx=" << telemetry_reports_received
                  << " telemetry_rejected=" << telemetry_packets_rejected
                  << " inference_errors=" << inference_errors
                  << " bytes=" << total_bytes << "\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[sender] Error: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "[sender] Error: unknown non-standard exception\n";
        return 1;
    }
}
