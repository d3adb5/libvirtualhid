/**
 * @file src/platform/linux/usbip_device.cpp
 * @brief Device side of a USB/IP connection.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <utility>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>

// local includes
#include "platform/linux/usbip_device.hpp"

namespace lvh::detail::usbip {
  namespace {

    constexpr std::uint32_t cmd_submit = 1;
    constexpr std::uint32_t cmd_unlink = 2;
    constexpr std::uint32_t ret_submit = 3;
    constexpr std::uint32_t ret_unlink = 4;
    constexpr std::uint32_t direction_in = 1;
    constexpr std::size_t header_size = 48;
    constexpr std::uint32_t not_isochronous = 0xFFFFFFFF;
    // Larger than any transfer this code serves; guards the buffer against a corrupt length.
    constexpr std::uint32_t max_transfer_size = 64 * 1024;
    constexpr int send_timeout_ms = 1000;

    std::uint32_t read_be32(std::span<const std::uint8_t> bytes, std::size_t offset) {
      return (static_cast<std::uint32_t>(bytes[offset]) << 24U) | (bytes[offset + 1U] << 16U) |
             (bytes[offset + 2U] << 8U) | bytes[offset + 3U];
    }

    void write_be32(std::vector<std::uint8_t> &bytes, std::size_t offset, std::uint32_t value) {
      bytes[offset] = static_cast<std::uint8_t>(value >> 24U);
      bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
      bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
      bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xFFU);
    }

    std::uint16_t read_le16(std::span<const std::uint8_t> bytes, std::size_t offset) {
      return static_cast<std::uint16_t>(bytes[offset] | (bytes[offset + 1U] << 8U));
    }

  }  // namespace

  DeviceServer::DeviceServer(int fd, Function &function):
      fd_ {fd},
      function_ {function} {
    if (const auto flags = ::fcntl(fd_, F_GETFL); flags >= 0) {
      ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }
  }

  bool DeviceServer::receive() {
    if (!failure_.empty()) {
      return false;
    }
    std::array<std::uint8_t, 4096> chunk {};
    for (;;) {
      const auto received = ::recv(fd_, chunk.data(), chunk.size(), 0);
      if (received > 0) {
        buffer_.insert(buffer_.end(), chunk.begin(), chunk.begin() + received);
        continue;
      }
      if (received == 0) {
        return fail("the host closed the connection");
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      return fail(std::format("receive failed: errno {}", errno));
    }

    std::size_t consumed = 0;
    while (buffer_.size() - consumed >= header_size) {
      const std::span<const std::uint8_t> rest {buffer_.data() + consumed, buffer_.size() - consumed};
      auto size = header_size;
      if (read_be32(rest, 0) == cmd_submit && read_be32(rest, 0x0C) != direction_in) {
        const auto length = read_be32(rest, 0x18);
        if (length > max_transfer_size) {
          return fail(std::format("OUT transfer of {} bytes", length));
        }
        size += length;
      }
      if (rest.size() < size) {
        break;
      }
      if (!handle(rest.first(size))) {
        return false;
      }
      consumed += size;
    }
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(consumed));
    return true;
  }

  bool DeviceServer::service() {
    if (!failure_.empty()) {
      return false;
    }
    for (auto &[endpoint, urbs] : pending_in_) {
      while (!urbs.empty()) {
        auto data = function_.read(endpoint, urbs.front().length);
        if (!data) {
          break;
        }
        const auto urb = urbs.front();
        urbs.pop_front();
        if (!complete(urb.seqnum, status_ok, *data)) {
          return false;
        }
      }
    }
    return true;
  }

  const std::string &DeviceServer::failure() const {
    return failure_;
  }

  bool DeviceServer::handle(std::span<const std::uint8_t> pdu) {
    const auto command = read_be32(pdu, 0);
    const auto seqnum = read_be32(pdu, 4);
    if (command == cmd_unlink) {
      return unlink(seqnum, read_be32(pdu, 0x14));
    }
    if (command == cmd_submit) {
      return submit(pdu);
    }
    return fail(std::format("unknown USB/IP command {}", command));
  }

  bool DeviceServer::submit(std::span<const std::uint8_t> pdu) {
    const auto seqnum = read_be32(pdu, 4);
    const auto in = read_be32(pdu, 0x0C) == direction_in;
    const auto endpoint = static_cast<std::uint8_t>(read_be32(pdu, 0x10) & 0x0FU);
    const auto length = read_be32(pdu, 0x18);
    const auto packets = read_be32(pdu, 0x20);
    if (packets != not_isochronous && packets != 0U) {
      return fail("isochronous transfers are not supported");
    }
    const auto out = pdu.subspan(header_size);

    if (endpoint == 0U) {
      const auto setup_bytes = pdu.subspan(0x28, 8);
      const SetupPacket setup {
        .request_type = setup_bytes[0],
        .request = setup_bytes[1],
        .value = read_le16(setup_bytes, 2),
        .index = read_le16(setup_bytes, 4),
        .length = read_le16(setup_bytes, 6),
      };
      auto reply = function_.control(setup, out);
      if (reply.stall) {
        return complete(seqnum, status_stall, {});
      }
      if (reply.data.size() > std::min<std::size_t>(setup.length, length)) {
        reply.data.resize(std::min<std::size_t>(setup.length, length));
      }
      return complete(seqnum, status_ok, in ? reply.data : std::vector<std::uint8_t> {});
    }

    if (!in) {
      return complete(seqnum, function_.write(endpoint, out) ? status_ok : status_stall, {});
    }
    pending_in_[endpoint].push_back({seqnum, length});
    return service();
  }

  bool DeviceServer::unlink(std::uint32_t seqnum, std::uint32_t victim) {
    // A RET_SUBMIT for an unlinked URB would make vhci drop the connection, so the URB is forgotten here.
    auto found = false;
    for (auto &[endpoint, urbs] : pending_in_) {
      const auto it = std::ranges::find(urbs, victim, &Urb::seqnum);
      if (it != urbs.end()) {
        urbs.erase(it);
        found = true;
      }
    }
    std::vector<std::uint8_t> reply(header_size, 0);
    write_be32(reply, 0, ret_unlink);
    write_be32(reply, 4, seqnum);
    write_be32(reply, 0x14, static_cast<std::uint32_t>(found ? status_unlinked : status_ok));
    return send(reply);
  }

  bool DeviceServer::complete(std::uint32_t seqnum, int status, std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> reply(header_size, 0);
    write_be32(reply, 0, ret_submit);
    write_be32(reply, 4, seqnum);
    write_be32(reply, 0x14, static_cast<std::uint32_t>(status));
    write_be32(reply, 0x18, static_cast<std::uint32_t>(data.size()));
    write_be32(reply, 0x20, not_isochronous);
    reply.insert(reply.end(), data.begin(), data.end());
    return send(reply);
  }

  bool DeviceServer::send(std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
      const auto sent = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
      if (sent > 0) {
        bytes = bytes.subspan(static_cast<std::size_t>(sent));
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd writable {.fd = fd_, .events = POLLOUT, .revents = 0};
        if (::poll(&writable, 1, send_timeout_ms) > 0) {
          continue;
        }
        return fail("the host stopped reading");
      }
      return fail(std::format("send failed: errno {}", errno));
    }
    return true;
  }

  bool DeviceServer::fail(std::string reason) {
    if (failure_.empty()) {
      failure_ = std::move(reason);
    }
    return false;
  }

  std::vector<std::uint8_t> string_descriptor(std::string_view text) {
    constexpr std::size_t max_characters = 126;
    const auto characters = std::min(text.size(), max_characters);
    std::vector<std::uint8_t> descriptor(2U + 2U * characters, 0);
    descriptor[0] = static_cast<std::uint8_t>(descriptor.size());
    descriptor[1] = 0x03;
    for (std::size_t index = 0; index < characters; ++index) {
      descriptor[2U + 2U * index] = static_cast<std::uint8_t>(text[index]);
    }
    return descriptor;
  }

}  // namespace lvh::detail::usbip
