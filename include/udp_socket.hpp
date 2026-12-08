#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace roi_streamer {

struct UdpSocketStats {
    uint64_t transient_send_drops{0};
    uint64_t truncated_packets{0};
};

class UdpSocket {
public:
    UdpSocket();
    ~UdpSocket();

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    UdpSocket(UdpSocket&& other) noexcept;
    UdpSocket& operator=(UdpSocket&& other) noexcept;

    void bind(uint16_t port, const std::string& bind_address = "127.0.0.1");
    void set_receive_timeout(int timeout_ms);
    bool set_socket_buffers(int send_bytes, int recv_bytes);

    std::size_t send_to(std::span<const uint8_t> data, const std::string& host, uint16_t port) const;
    ssize_t receive_from(std::span<uint8_t> buffer, std::string* sender_ip = nullptr, uint16_t* sender_port = nullptr) const;
    ssize_t try_receive_from(std::span<uint8_t> buffer, std::string* sender_ip = nullptr, uint16_t* sender_port = nullptr) const;

    UdpSocketStats stats() const noexcept { return stats_; }
    int native_handle() const noexcept { return fd_; }

private:
    void ensure_open() const;
    void close_socket() noexcept;
    int fd_{-1};
    mutable UdpSocketStats stats_{};
};

}
