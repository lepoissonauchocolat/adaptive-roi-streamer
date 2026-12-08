#pragma once

#include <string_view>

namespace roi_streamer {

enum class CongestionState {
    Stable,
    Degrading,
    Congested,
    Recovering
};

std::string_view congestion_state_to_string(CongestionState state) noexcept;

struct CongestionControllerConfig {
    int base_bitrate_kbps{1000};
    int min_bitrate_kbps{250};
    int min_background_qp_offset{6};
    int initial_background_qp_offset{14};
    int max_background_qp_offset{22};
    int foreground_qp_offset{-10};
    double loss_threshold_percent{2.0};
    double severe_loss_threshold_percent{5.0};
    double rtt_spike_threshold_ms{80.0};
    int recovery_hysteresis_windows{3};
};

struct TelemetrySample {
    double packet_loss_percent{0.0};
    double jitter_ms{0.0};
    double rtt_ms{0.0};
};

struct AdaptationDecision {
    int target_bitrate_kbps{1000};
    int background_qp_offset{14};
    int foreground_qp_offset{-10};
    CongestionState state{CongestionState::Stable};
};

class CongestionController {
public:
    explicit CongestionController(const CongestionControllerConfig& config);

    AdaptationDecision on_telemetry(const TelemetrySample& sample) noexcept;
    AdaptationDecision current_decision() const noexcept;
    double baseline_rtt_ms() const noexcept { return baseline_rtt_ms_; }

private:
    CongestionControllerConfig config_;
    int current_bitrate_kbps_{1000};
    int current_background_qp_offset_{14};
    CongestionState current_state_{CongestionState::Stable};
    double baseline_rtt_ms_{0.0};
    bool has_baseline_rtt_{false};
    int consecutive_healthy_windows_{0};
};

}
