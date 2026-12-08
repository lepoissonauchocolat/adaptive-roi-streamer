#include "telemetry_protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace roi_streamer {

namespace {

void write_be32(uint8_t* destination, uint32_t value) noexcept {
    destination[0] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
    destination[1] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    destination[2] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    destination[3] = static_cast<uint8_t>(value & 0xFFU);
}

void write_be64(uint8_t* destination, uint64_t value) noexcept {
    destination[0] = static_cast<uint8_t>((value >> 56U) & 0xFFULL);
    destination[1] = static_cast<uint8_t>((value >> 48U) & 0xFFULL);
    destination[2] = static_cast<uint8_t>((value >> 40U) & 0xFFULL);
    destination[3] = static_cast<uint8_t>((value >> 32U) & 0xFFULL);
    destination[4] = static_cast<uint8_t>((value >> 24U) & 0xFFULL);
    destination[5] = static_cast<uint8_t>((value >> 16U) & 0xFFULL);
    destination[6] = static_cast<uint8_t>((value >> 8U) & 0xFFULL);
    destination[7] = static_cast<uint8_t>(value & 0xFFULL);
}

uint32_t read_be32(const uint8_t* source) noexcept {
    return (static_cast<uint32_t>(source[0]) << 24U) |
           (static_cast<uint32_t>(source[1]) << 16U) |
           (static_cast<uint32_t>(source[2]) << 8U) |
           static_cast<uint32_t>(source[3]);
}

uint64_t read_be64(const uint8_t* source) noexcept {
    return (static_cast<uint64_t>(source[0]) << 56U) |
           (static_cast<uint64_t>(source[1]) << 48U) |
           (static_cast<uint64_t>(source[2]) << 40U) |
           (static_cast<uint64_t>(source[3]) << 32U) |
           (static_cast<uint64_t>(source[4]) << 24U) |
           (static_cast<uint64_t>(source[5]) << 16U) |
           (static_cast<uint64_t>(source[6]) << 8U) |
           static_cast<uint64_t>(source[7]);
}

}

uint64_t steady_clock_microseconds() noexcept {
    const auto duration = std::chrono::steady_clock::now().time_since_epoch();
    const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    return microseconds > 0 ? static_cast<uint64_t>(microseconds) : 0ULL;
}

void serialize_media_packet(
    const MediaPacketHeader& header,
    std::span<const uint8_t> payload,
    std::vector<uint8_t>& output_buffer) {
    output_buffer.resize(kMediaPacketHeaderBytes + payload.size());
    write_be32(output_buffer.data(), kMediaPacketMagic);
    write_be32(output_buffer.data() + 4U, header.sequence_number);
    write_be64(output_buffer.data() + 8U, header.send_timestamp_us);
    if (!payload.empty()) {
        std::memcpy(output_buffer.data() + kMediaPacketHeaderBytes, payload.data(), payload.size());
    }
}

bool try_parse_media_packet(
    std::span<const uint8_t> datagram,
    MediaPacketHeader& header,
    std::span<const uint8_t>& payload) noexcept {
    if (datagram.size() <= kMediaPacketHeaderBytes) {
        return false;
    }
    if (read_be32(datagram.data()) != kMediaPacketMagic) {
        return false;
    }
    header.sequence_number = read_be32(datagram.data() + 4U);
    header.send_timestamp_us = read_be64(datagram.data() + 8U);
    payload = datagram.subspan(kMediaPacketHeaderBytes);
    return true;
}

std::array<uint8_t, kTelemetryPacketBytes> serialize_telemetry_packet(
    const TelemetryPacket& packet) noexcept {
    std::array<uint8_t, kTelemetryPacketBytes> buffer{};
    write_be32(buffer.data(), kTelemetryPacketMagic);
    write_be32(buffer.data() + 4U, packet.highest_sequence_number);
    write_be32(buffer.data() + 8U, packet.received_packets_interval);
    write_be32(buffer.data() + 12U, packet.lost_packets_interval);
    write_be32(buffer.data() + 16U, std::min(packet.packet_loss_basis_points, kMaxPacketLossBasisPoints));
    write_be32(buffer.data() + 20U, packet.jitter_microseconds);
    write_be64(buffer.data() + 24U, packet.echoed_sender_timestamp_us);
    write_be64(buffer.data() + 32U, packet.receiver_hold_delay_us);
    return buffer;
}

bool try_parse_telemetry_packet(
    std::span<const uint8_t> datagram,
    TelemetryPacket& packet) noexcept {
    if (datagram.size() != kTelemetryPacketBytes) {
        return false;
    }
    if (read_be32(datagram.data()) != kTelemetryPacketMagic) {
        return false;
    }
    const uint32_t loss_basis_points = read_be32(datagram.data() + 16U);
    if (loss_basis_points > kMaxPacketLossBasisPoints) {
        return false;
    }
    packet.highest_sequence_number = read_be32(datagram.data() + 4U);
    packet.received_packets_interval = read_be32(datagram.data() + 8U);
    packet.lost_packets_interval = read_be32(datagram.data() + 12U);
    packet.packet_loss_basis_points = loss_basis_points;
    packet.jitter_microseconds = read_be32(datagram.data() + 20U);
    packet.echoed_sender_timestamp_us = read_be64(datagram.data() + 24U);
    packet.receiver_hold_delay_us = read_be64(datagram.data() + 32U);
    return true;
}

void ReceiverTelemetryTracker::on_media_packet(
    const MediaPacketHeader& header,
    uint64_t arrival_timestamp_us) noexcept {
    constexpr int32_t kMaxPlausibleForwardJump = 100000;

    if (!initialized_) {
        initialized_ = true;
        highest_sequence_number_ = header.sequence_number;
        interval_base_sequence_ = header.sequence_number;
        interval_received_packets_ = 1U;
    } else {
        const int32_t sequence_delta =
            static_cast<int32_t>(header.sequence_number - highest_sequence_number_);
        if (sequence_delta > 0 && sequence_delta <= kMaxPlausibleForwardJump) {
            highest_sequence_number_ = header.sequence_number;
        } else if (sequence_delta > kMaxPlausibleForwardJump) {
            ++total_out_of_order_packets_;
            return;
        } else {
            ++total_out_of_order_packets_;
        }
        if (interval_received_packets_ < std::numeric_limits<uint32_t>::max()) {
            ++interval_received_packets_;
        }
    }

    const double transit_us =
        static_cast<double>(arrival_timestamp_us) - static_cast<double>(header.send_timestamp_us);
    if (std::isfinite(transit_us)) {
        if (!has_previous_transit_) {
            has_previous_transit_ = true;
            previous_transit_us_ = transit_us;
        } else {
            const double delta_us = std::abs(transit_us - previous_transit_us_);
            previous_transit_us_ = transit_us;
            if (std::isfinite(delta_us)) {
                smoothed_jitter_us_ += (delta_us - smoothed_jitter_us_) / 16.0;
            }
        }
    }

    last_sender_timestamp_us_ = header.send_timestamp_us;
    last_arrival_timestamp_us_ = arrival_timestamp_us;
}

TelemetryPacket ReceiverTelemetryTracker::build_interval_report(uint64_t report_timestamp_us) noexcept {
    TelemetryPacket report{};
    if (!initialized_) {
        return report;
    }

    const int32_t sequence_span =
        static_cast<int32_t>(highest_sequence_number_ - interval_base_sequence_);
    const uint32_t expected_packets =
        (sequence_span >= 0) ? (static_cast<uint32_t>(sequence_span) + 1U) : 0U;
    const uint32_t received = interval_received_packets_;
    const uint32_t lost = (expected_packets > received) ? (expected_packets - received) : 0U;

    total_lost_packets_ += static_cast<uint64_t>(lost);

    uint32_t loss_basis_points = 0U;
    if (expected_packets > 0U && lost > 0U) {
        const uint64_t scaled =
            (static_cast<uint64_t>(lost) * static_cast<uint64_t>(kMaxPacketLossBasisPoints)) /
            static_cast<uint64_t>(expected_packets);
        loss_basis_points = static_cast<uint32_t>(
            std::min<uint64_t>(scaled, static_cast<uint64_t>(kMaxPacketLossBasisPoints)));
    }

    const uint64_t hold_delay_us =
        (report_timestamp_us >= last_arrival_timestamp_us_)
            ? (report_timestamp_us - last_arrival_timestamp_us_)
            : 0ULL;

    const double clamped_jitter = std::clamp(
        smoothed_jitter_us_,
        0.0,
        static_cast<double>(std::numeric_limits<uint32_t>::max()));

    report.highest_sequence_number = highest_sequence_number_;
    report.received_packets_interval = received;
    report.lost_packets_interval = lost;
    report.packet_loss_basis_points = loss_basis_points;
    report.jitter_microseconds = static_cast<uint32_t>(std::llround(clamped_jitter));
    report.echoed_sender_timestamp_us = last_sender_timestamp_us_;
    report.receiver_hold_delay_us = hold_delay_us;

    interval_base_sequence_ = highest_sequence_number_ + 1U;
    interval_received_packets_ = 0U;

    return report;
}

}
