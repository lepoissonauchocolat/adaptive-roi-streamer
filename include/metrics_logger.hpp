#pragma once

#include "congestion_controller.hpp"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>

namespace roi_streamer {

struct MetricsRecord {
    uint64_t elapsed_ms{0};
    uint64_t frame_index{0};
    double fps{0.0};
    double inference_latency_ms{0.0};
    double encode_latency_ms{0.0};
    int target_bitrate_kbps{0};
    double actual_bitrate_kbps{0.0};
    int foreground_qp_offset{0};
    int background_qp_offset{0};
    std::size_t detections{0};
    double packet_loss_percent{0.0};
    double jitter_ms{0.0};
    double rtt_ms{0.0};
    CongestionState congestion_state{CongestionState::Stable};
};

class MetricsLogger {
public:
    explicit MetricsLogger(const std::string& csv_path);
    ~MetricsLogger();

    MetricsLogger(const MetricsLogger&) = delete;
    MetricsLogger& operator=(const MetricsLogger&) = delete;

    void write_record(const MetricsRecord& record);
    void flush();

private:
    std::ofstream stream_;
    uint64_t rows_written_{0};
    bool write_failed_{false};
};

}
