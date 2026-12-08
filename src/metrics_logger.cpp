#include "metrics_logger.hpp"

#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace roi_streamer {

MetricsLogger::MetricsLogger(const std::string& csv_path) {
    if (csv_path.empty()) {
        throw std::invalid_argument("MetricsLogger csv_path must not be empty");
    }
    stream_.open(csv_path, std::ios::out | std::ios::trunc);
    if (!stream_.is_open()) {
        throw std::runtime_error("Failed to open CSV metrics log file: " + csv_path);
    }

    stream_ << "elapsed_ms,frame_index,fps,inference_latency_ms,encode_latency_ms,"
               "target_bitrate_kbps,actual_bitrate_kbps,foreground_qp_offset,"
               "background_qp_offset,detections,packet_loss_percent,jitter_ms,"
               "rtt_ms,congestion_state\n";
    if (!stream_.good()) {
        throw std::runtime_error("Failed to write CSV header to: " + csv_path);
    }
    stream_.flush();
}

MetricsLogger::~MetricsLogger() {
    if (stream_.is_open()) {
        stream_.flush();
    }
}

void MetricsLogger::write_record(const MetricsRecord& record) {
    if (!stream_.is_open() || write_failed_) {
        return;
    }

    stream_ << record.elapsed_ms << ','
            << record.frame_index << ','
            << std::fixed << std::setprecision(2) << record.fps << ','
            << record.inference_latency_ms << ','
            << record.encode_latency_ms << ','
            << record.target_bitrate_kbps << ','
            << record.actual_bitrate_kbps << ','
            << record.foreground_qp_offset << ','
            << record.background_qp_offset << ','
            << record.detections << ','
            << record.packet_loss_percent << ','
            << record.jitter_ms << ','
            << record.rtt_ms << ','
            << congestion_state_to_string(record.congestion_state) << '\n';

    if (!stream_.good()) {
        write_failed_ = true;
        std::cerr << "[metrics] Warning: failed writing to CSV log file; disabling further CSV writes\n";
        return;
    }

    ++rows_written_;
    if ((rows_written_ % 10ULL) == 0ULL) {
        stream_.flush();
    }
}

void MetricsLogger::flush() {
    if (stream_.is_open()) {
        stream_.flush();
    }
}

}
