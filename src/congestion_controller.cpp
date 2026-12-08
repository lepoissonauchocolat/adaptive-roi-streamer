#include "congestion_controller.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace roi_streamer {

std::string_view congestion_state_to_string(CongestionState state) noexcept {
    switch (state) {
        case CongestionState::Stable:
            return "stable";
        case CongestionState::Degrading:
            return "degrading";
        case CongestionState::Congested:
            return "congested";
        case CongestionState::Recovering:
            return "recovering";
    }
    return "unknown";
}

CongestionController::CongestionController(const CongestionControllerConfig& config)
    : config_(config) {
    if (config_.base_bitrate_kbps < 50 || config_.base_bitrate_kbps > 500000) {
        throw std::invalid_argument("CongestionController base_bitrate_kbps out of range");
    }
    config_.min_bitrate_kbps = std::clamp(config_.min_bitrate_kbps, 50, config_.base_bitrate_kbps);
    config_.min_background_qp_offset = std::clamp(config_.min_background_qp_offset, 0, 51);
    config_.max_background_qp_offset = std::clamp(
        config_.max_background_qp_offset,
        config_.min_background_qp_offset,
        51);
    config_.initial_background_qp_offset = std::clamp(
        config_.initial_background_qp_offset,
        config_.min_background_qp_offset,
        config_.max_background_qp_offset);
    config_.foreground_qp_offset = std::clamp(config_.foreground_qp_offset, -51, 0);
    if (!std::isfinite(config_.loss_threshold_percent) || config_.loss_threshold_percent <= 0.0) {
        config_.loss_threshold_percent = 2.0;
    }
    if (!std::isfinite(config_.severe_loss_threshold_percent) ||
        config_.severe_loss_threshold_percent <= config_.loss_threshold_percent) {
        config_.severe_loss_threshold_percent = config_.loss_threshold_percent * 2.5;
    }
    if (!std::isfinite(config_.rtt_spike_threshold_ms) || config_.rtt_spike_threshold_ms <= 0.0) {
        config_.rtt_spike_threshold_ms = 80.0;
    }
    if (config_.recovery_hysteresis_windows < 1) {
        config_.recovery_hysteresis_windows = 1;
    }

    current_bitrate_kbps_ = config_.base_bitrate_kbps;
    current_background_qp_offset_ = config_.initial_background_qp_offset;
    current_state_ = CongestionState::Stable;
}

AdaptationDecision CongestionController::on_telemetry(const TelemetrySample& sample) noexcept {
    const double loss = std::isfinite(sample.packet_loss_percent)
        ? std::clamp(sample.packet_loss_percent, 0.0, 100.0)
        : 0.0;
    const double rtt_ms = std::isfinite(sample.rtt_ms)
        ? std::clamp(sample.rtt_ms, 0.0, 60000.0)
        : 0.0;

    if (!has_baseline_rtt_ && rtt_ms > 0.0) {
        baseline_rtt_ms_ = rtt_ms;
        has_baseline_rtt_ = true;
    }

    const double dynamic_rtt_limit_ms = has_baseline_rtt_
        ? std::max(config_.rtt_spike_threshold_ms, baseline_rtt_ms_ * 1.5 + 15.0)
        : config_.rtt_spike_threshold_ms;

    const bool severe_congestion =
        (loss >= config_.severe_loss_threshold_percent) ||
        (rtt_ms > dynamic_rtt_limit_ms * 1.5);
    const bool moderate_congestion =
        (loss > config_.loss_threshold_percent) ||
        (rtt_ms > dynamic_rtt_limit_ms);

    if (severe_congestion) {
        consecutive_healthy_windows_ = 0;
        current_state_ = CongestionState::Congested;
        const int reduced_bitrate = static_cast<int>(std::lround(static_cast<double>(current_bitrate_kbps_) * 0.75));
        current_bitrate_kbps_ = std::max(config_.min_bitrate_kbps, reduced_bitrate);
        current_background_qp_offset_ = std::min(
            config_.max_background_qp_offset,
            current_background_qp_offset_ + 4);
    } else if (moderate_congestion) {
        consecutive_healthy_windows_ = 0;
        current_state_ = CongestionState::Degrading;
        const int reduced_bitrate = static_cast<int>(std::lround(static_cast<double>(current_bitrate_kbps_) * 0.88));
        current_bitrate_kbps_ = std::max(config_.min_bitrate_kbps, reduced_bitrate);
        current_background_qp_offset_ = std::min(
            config_.max_background_qp_offset,
            current_background_qp_offset_ + 2);
    } else if (loss <= config_.loss_threshold_percent * 0.5) {
        if (rtt_ms > 0.0) {
            baseline_rtt_ms_ = has_baseline_rtt_
                ? (baseline_rtt_ms_ * 0.85 + rtt_ms * 0.15)
                : rtt_ms;
            has_baseline_rtt_ = true;
        }
        ++consecutive_healthy_windows_;
        if (consecutive_healthy_windows_ >= config_.recovery_hysteresis_windows) {
            const int bitrate_step = std::max(25, config_.base_bitrate_kbps / 20);
            current_bitrate_kbps_ = std::min(config_.base_bitrate_kbps, current_bitrate_kbps_ + bitrate_step);
            current_background_qp_offset_ = std::max(
                config_.min_background_qp_offset,
                current_background_qp_offset_ - 1);
            if (current_bitrate_kbps_ >= config_.base_bitrate_kbps &&
                current_background_qp_offset_ <= config_.min_background_qp_offset) {
                current_state_ = CongestionState::Stable;
            } else {
                current_state_ = CongestionState::Recovering;
            }
        }
    } else {
        consecutive_healthy_windows_ = 0;
    }

    return current_decision();
}

AdaptationDecision CongestionController::current_decision() const noexcept {
    return AdaptationDecision{
        current_bitrate_kbps_,
        current_background_qp_offset_,
        config_.foreground_qp_offset,
        current_state_};
}

}
