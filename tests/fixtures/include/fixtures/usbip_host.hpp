/**
 * @file tests/fixtures/include/fixtures/usbip_host.hpp
 * @brief Test-only USB/IP host: plays vhci_hcd's side of a connection over a socket.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

// platform includes
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace lvh::test {

  /**
   * @brief Completion of a submitted URB or an unlink.
   */
  struct UsbipReply {
    std::uint32_t command = 0;  ///< 3 = RET_SUBMIT, 4 = RET_UNLINK.
    std::uint32_t seqnum = 0;  ///< Sequence number answered.
    int status = 0;  ///< URB status.
    std::vector<std::uint8_t> data;  ///< IN data.
  };

  /**
   * @brief Submits URBs and reads their completions like vhci_hcd.
   */
  class UsbipHost {
  public:
    /**
     * @brief Use @p fd, a connected stream socket; not owned.
     *
     * @param fd Host end of the connection.
     */
    explicit UsbipHost(int fd):
        fd_ {fd} {}

    /**
     * @brief Submit a URB.
     *
     * @param endpoint Endpoint number.
     * @param in Whether data flows to the host.
     * @param length IN buffer size; OUT transfers send @p out.
     * @param setup Setup packet for endpoint 0.
     * @param out OUT data.
     * @return Sequence number.
     */
    std::uint32_t post(
      std::uint32_t endpoint,
      bool in,
      std::uint32_t length,
      const std::vector<std::uint8_t> &setup = {},
      const std::vector<std::uint8_t> &out = {}
    ) {
      std::vector<std::uint8_t> pdu(48, 0);
      const auto seqnum = ++seqnum_;
      put(pdu, 0, 1);
      put(pdu, 4, seqnum);
      put(pdu, 8, 0x00010002);
      put(pdu, 0x0C, in ? 1U : 0U);
      put(pdu, 0x10, endpoint);
      put(pdu, 0x18, in ? length : static_cast<std::uint32_t>(out.size()));
      put(pdu, 0x20, 0xFFFFFFFF);
      for (std::size_t index = 0; index < setup.size() && index < 8U; ++index) {
        pdu[0x28 + index] = setup[index];
      }
      pdu.insert(pdu.end(), out.begin(), out.end());
      write_all(pdu);
      return seqnum;
    }

    /**
     * @brief Send raw bytes, for malformed-stream tests.
     *
     * @param bytes Bytes to send.
     */
    void write_all(const std::vector<std::uint8_t> &bytes) const {
      std::size_t sent = 0;
      while (sent < bytes.size()) {
        const auto written = ::send(fd_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
        if (written <= 0) {
          return;
        }
        sent += static_cast<std::size_t>(written);
      }
    }

    /**
     * @brief Cancel a URB.
     *
     * @param victim Sequence number to cancel.
     * @return Sequence number of the unlink.
     */
    std::uint32_t unlink(std::uint32_t victim) {
      std::vector<std::uint8_t> pdu(48, 0);
      const auto seqnum = ++seqnum_;
      put(pdu, 0, 2);
      put(pdu, 4, seqnum);
      put(pdu, 0x14, victim);
      write_all(pdu);
      return seqnum;
    }

    /**
     * @brief Read the next completion.
     *
     * @param timeout How long to wait.
     * @return The completion, or nothing on timeout or a closed connection.
     */
    std::optional<UsbipReply> next(std::chrono::milliseconds timeout = std::chrono::milliseconds {1000}) {
      std::vector<std::uint8_t> header;
      if (!read_exact(header, 48, timeout)) {
        return std::nullopt;
      }
      UsbipReply reply;
      reply.command = get(header, 0);
      reply.seqnum = get(header, 4);
      reply.status = static_cast<int>(get(header, 0x14));
      if (reply.command == 3U && !read_exact(reply.data, get(header, 0x18), timeout)) {
        return std::nullopt;
      }
      return reply;
    }

    /**
     * @brief Read completions until the one for @p seqnum; others are kept for @ref take.
     *
     * @param seqnum Sequence number to wait for.
     * @param timeout How long to wait for each completion.
     * @return The completion, or nothing.
     */
    std::optional<UsbipReply> wait(std::uint32_t seqnum, std::chrono::milliseconds timeout = std::chrono::milliseconds {1000}) {
      if (auto early = take(seqnum)) {
        return early;
      }
      while (auto reply = next(timeout)) {
        if (reply->seqnum == seqnum) {
          return reply;
        }
        early_[reply->seqnum] = *reply;
      }
      return std::nullopt;
    }

    /**
     * @brief Take a completion that arrived while waiting for another.
     *
     * @param seqnum Sequence number.
     * @return The completion, if it arrived.
     */
    std::optional<UsbipReply> take(std::uint32_t seqnum) {
      const auto it = early_.find(seqnum);
      if (it == early_.end()) {
        return std::nullopt;
      }
      auto reply = it->second;
      early_.erase(it);
      return reply;
    }

    /**
     * @brief Run a control transfer and wait for it.
     *
     * @return The completion, or nothing.
     */
    std::optional<UsbipReply> control(
      std::uint8_t request_type,
      std::uint8_t request,
      std::uint16_t value,
      std::uint16_t index,
      std::uint16_t length,
      const std::vector<std::uint8_t> &out = {}
    ) {
      const std::vector<std::uint8_t> setup {
        request_type,
        request,
        static_cast<std::uint8_t>(value & 0xFFU),
        static_cast<std::uint8_t>(value >> 8U),
        static_cast<std::uint8_t>(index & 0xFFU),
        static_cast<std::uint8_t>(index >> 8U),
        static_cast<std::uint8_t>(length & 0xFFU),
        static_cast<std::uint8_t>(length >> 8U),
      };
      return wait(post(0, (request_type & 0x80U) != 0U, length, setup, out));
    }

  private:
    static void put(std::vector<std::uint8_t> &bytes, std::size_t offset, std::uint32_t value) {
      bytes[offset] = static_cast<std::uint8_t>(value >> 24U);
      bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
      bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
      bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xFFU);
    }

    static std::uint32_t get(const std::vector<std::uint8_t> &bytes, std::size_t offset) {
      return (static_cast<std::uint32_t>(bytes[offset]) << 24U) | (bytes[offset + 1U] << 16U) |
             (bytes[offset + 2U] << 8U) | bytes[offset + 3U];
    }

    bool read_exact(std::vector<std::uint8_t> &bytes, std::size_t size, std::chrono::milliseconds timeout) const {
      bytes.resize(size);
      std::size_t done = 0;
      while (done < size) {
        pollfd readable {.fd = fd_, .events = POLLIN, .revents = 0};
        if (::poll(&readable, 1, static_cast<int>(timeout.count())) <= 0) {
          return false;
        }
        const auto received = ::recv(fd_, bytes.data() + done, size - done, 0);
        if (received <= 0) {
          return false;
        }
        done += static_cast<std::size_t>(received);
      }
      return true;
    }

    int fd_;
    std::uint32_t seqnum_ = 0;
    std::map<std::uint32_t, UsbipReply> early_;
  };

}  // namespace lvh::test
