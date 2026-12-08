#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace roi_streamer {

inline constexpr uint32_t kMediaPacketMagic = 0x524F4931U;
inline constexpr uint32_t kTelemetryPacketMagic = 0x524F4954U;
inline constexpr std::size_t kMediaPacketHeaderBytes = 16U;
inline constexpr std::size_t kTelemetryPacketBytes = 40U;
inline constexpr uint32_t kMaxPacketLossBasisPoints = 10000U;

struct MediaPacketHeader {
    uint32_t sequence_number{0};
    uint64_t send_timestamp_us{0};
};

struct TelemetryPacket {
    uint32_t highest_sequence_number{0};
    uint32_t received_packets_interval{0};
    uint32_t lost_packets_interval{0};
    uint32_t packet_loss_basis_points{0};
    uint32_t jitter_microseconds{0};
    uint64_t echoed_sender_timestamp_us{0};
    uint64_t receiver_hold_delay_us{0};
};

uint64_t steady_clock_microseconds() noexcept;

void serialize_media_packet(
    const MediaPacketHeader& header,
    std::span<const uint8_t> payload,
    std::vector<uint8_t>& output_buffer);

bool try_parse_media_packet(
    std::span<const uint8_t> datagram,
    MediaPacketHeader& header,
    std::span<const uint8_t>& payload) noexcept;

std::array<uint8_t, kTelemetryPacketBytes> serialize_telemetry_packet(
    const TelemetryPacket& packet) noexcept;

bool try_parse_telemetry_packet(
    std::span<const uint8_t> datagram,
    TelemetryPacket& packet) noexcept;

class ReceiverTelemetryTracker {
public:
    void on_media_packet(const MediaPacketHeader& header, uint64_t arrival_timestamp_us) noexcept;
    bool has_received_packets() const noexcept { return initialized_; }
    TelemetryPacket build_interval_report(uint64_t report_timestamp_us) noexcept;

    uint64_t total_lost_packets() const noexcept { return total_lost_packets_; }
    uint64_t total_out_of_order_packets() const noexcept { return total_out_of_order_packets_; }

private:
    bool initialized_{false};
    uint32_t highest_sequence_number_{0};
    uint32_t interval_base_sequence_{0};
    uint32_t interval_received_packets_{0};
    uint64_t total_lost_packets_{0};
    uint64_t total_out_of_order_packets_{0};

    bool has_previous_transit_{false};
    double previous_transit_us_{0.0};
    double smoothed_jitter_us_{0.0};

    uint64_t last_sender_timestamp_us_{0};
    uint64_t last_arrival_timestamp_us_{0};
};

}
