#include "udp_socket.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <system_error>
#include <unistd.h>

namespace roi_streamer {

UdpSocket::UdpSocket() {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        throw std::system_error(errno, std::generic_category(), "Failed to create UDP socket");
    }
}

UdpSocket::~UdpSocket() {
    close_socket();
}

UdpSocket::UdpSocket(UdpSocket&& other) noexcept : fd_(other.fd_), stats_(other.stats_) {
    other.fd_ = -1;
    other.stats_ = {};
}

UdpSocket& UdpSocket::operator=(UdpSocket&& other) noexcept {
    if (this != &other) {
        close_socket();
        fd_ = other.fd_;
        stats_ = other.stats_;
        other.fd_ = -1;
        other.stats_ = {};
    }
    return *this;
}

void UdpSocket::ensure_open() const {
    if (fd_ < 0) {
        throw std::logic_error("UdpSocket is closed or moved-from");
    }
}

void UdpSocket::close_socket() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void UdpSocket::bind(uint16_t port, const std::string& bind_address) {
    ensure_open();

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, bind_address.c_str(), &addr.sin_addr) != 1) {
        throw std::invalid_argument("Invalid IPv4 bind address: " + bind_address);
    }

    if (::bind(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        throw std::system_error(errno, std::generic_category(), "Failed to bind UDP socket");
    }
}

void UdpSocket::set_receive_timeout(int timeout_ms) {
    ensure_open();
    if (timeout_ms < 0) {
        throw std::invalid_argument("Receive timeout must be non-negative");
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        throw std::system_error(errno, std::generic_category(), "Failed to set SO_RCVTIMEO");
    }
}

bool UdpSocket::set_socket_buffers(int send_bytes, int recv_bytes) {
    ensure_open();
    bool all_succeeded = true;
    if (send_bytes > 0) {
        if (::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &send_bytes, sizeof(send_bytes)) < 0) {
            all_succeeded = false;
        }
    }
    if (recv_bytes > 0) {
        if (::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &recv_bytes, sizeof(recv_bytes)) < 0) {
            all_succeeded = false;
        }
    }
    return all_succeeded;
}

std::size_t UdpSocket::send_to(std::span<const uint8_t> data, const std::string& host, uint16_t port) const {
    ensure_open();
    if (data.empty()) {
        return 0;
    }

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &dest.sin_addr) != 1) {
        throw std::invalid_argument("Invalid IPv4 destination host: " + host);
    }

    constexpr int kMaxInterruptRetries = 3;
    for (int attempt = 0; attempt < kMaxInterruptRetries; ++attempt) {
        ssize_t sent = ::sendto(
            fd_,
            data.data(),
            data.size(),
            0,
            reinterpret_cast<const sockaddr*>(&dest),
            sizeof(dest));
        if (sent >= 0) {
            return static_cast<std::size_t>(sent);
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == ENOBUFS || errno == EAGAIN || errno == EWOULDBLOCK) {
            ++stats_.transient_send_drops;
            return 0;
        }
        throw std::system_error(errno, std::generic_category(), "Failed to send UDP packet");
    }

    ++stats_.transient_send_drops;
    return 0;
}

ssize_t UdpSocket::receive_from(std::span<uint8_t> buffer, std::string* sender_ip, uint16_t* sender_port) const {
    ensure_open();
    if (buffer.empty()) {
        return 0;
    }

    sockaddr_in src{};
    socklen_t src_len = sizeof(src);
    ssize_t received = ::recvfrom(
        fd_,
        buffer.data(),
        buffer.size(),
        MSG_TRUNC,
        reinterpret_cast<sockaddr*>(&src),
        &src_len);

    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        throw std::system_error(errno, std::generic_category(), "Failed to receive UDP packet");
    }

    if (static_cast<std::size_t>(received) > buffer.size()) {
        ++stats_.truncated_packets;
        return 0;
    }

    if (sender_ip) {
        char ip_buf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, &src.sin_addr, ip_buf, sizeof(ip_buf))) {
            *sender_ip = ip_buf;
        }
    }
    if (sender_port) {
        *sender_port = ntohs(src.sin_port);
    }

    return received;
}

ssize_t UdpSocket::try_receive_from(std::span<uint8_t> buffer, std::string* sender_ip, uint16_t* sender_port) const {
    ensure_open();
    if (buffer.empty()) {
        return 0;
    }

    sockaddr_in src{};
    socklen_t src_len = sizeof(src);
    ssize_t received = ::recvfrom(
        fd_,
        buffer.data(),
        buffer.size(),
        MSG_TRUNC | MSG_DONTWAIT,
        reinterpret_cast<sockaddr*>(&src),
        &src_len);

    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        throw std::system_error(errno, std::generic_category(), "Failed to receive non-blocking UDP packet");
    }

    if (static_cast<std::size_t>(received) > buffer.size()) {
        ++stats_.truncated_packets;
        return 0;
    }

    if (sender_ip) {
        char ip_buf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, &src.sin_addr, ip_buf, sizeof(ip_buf))) {
            *sender_ip = ip_buf;
        }
    }
    if (sender_port) {
        *sender_port = ntohs(src.sin_port);
    }

    return received;
}

}
