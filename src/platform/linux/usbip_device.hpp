/**
 * @file src/platform/linux/usbip_device.hpp
 * @brief Device side of a USB/IP connection, as attached to vhci_hcd.
 *
 * Wire format: Documentation/usb/usbip_protocol.rst. The kernel (vhci_hcd) is the host and submits URBs; this
 * code answers them for an emulated device.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lvh::detail::usbip {

  inline constexpr int status_ok = 0;  ///< URB completed.
  inline constexpr int status_stall = -32;  ///< -EPIPE: endpoint stalled.
  inline constexpr int status_unlinked = -104;  ///< -ECONNRESET: URB cancelled before completion.

  /**
   * @brief USB control setup packet.
   */
  struct SetupPacket {
    std::uint8_t request_type = 0;  ///< bmRequestType.
    std::uint8_t request = 0;  ///< bRequest.
    std::uint16_t value = 0;  ///< wValue.
    std::uint16_t index = 0;  ///< wIndex.
    std::uint16_t length = 0;  ///< wLength.
  };

  /**
   * @brief Answer to a control request.
   */
  struct ControlReply {
    bool stall = false;  ///< Stall the request instead of completing it.
    std::vector<std::uint8_t> data;  ///< IN data; clipped to wLength by the server.
  };

  /**
   * @brief The emulated device behind a connection.
   */
  class Function {
  public:
    Function(const Function &) = delete;
    Function &operator=(const Function &) = delete;
    Function(Function &&) noexcept = delete;
    Function &operator=(Function &&) noexcept = delete;
    virtual ~Function() = default;

    /**
     * @brief Answer a control request on endpoint 0.
     *
     * @param setup Setup packet.
     * @param data OUT data stage, empty for IN requests.
     * @return Reply data or a stall.
     */
    virtual ControlReply control(const SetupPacket &setup, std::span<const std::uint8_t> data) = 0;

    /**
     * @brief Consume an OUT transfer to a non-control endpoint.
     *
     * @param endpoint Endpoint number without the direction bit.
     * @param data Transfer data.
     * @return False to stall the transfer.
     */
    virtual bool write(std::uint8_t endpoint, std::span<const std::uint8_t> data) = 0;

    /**
     * @brief Produce data for an IN transfer to a non-control endpoint.
     *
     * @param endpoint Endpoint number without the direction bit.
     * @param capacity Transfer buffer size.
     * @return Data of at most @p capacity bytes, or nothing to keep the transfer pending (a NAK).
     */
    virtual std::optional<std::vector<std::uint8_t>> read(std::uint8_t endpoint, std::size_t capacity) = 0;

  protected:
    Function() = default;
  };

  /**
   * @brief Serves one USB/IP connection for a @ref Function.
   *
   * Single-threaded: call @ref receive when the socket is readable and @ref service when the function may have
   * new IN data. IN transfers wait in submission order per endpoint.
   */
  class DeviceServer {
  public:
    /**
     * @brief Serve @p fd, a connected stream socket; the caller keeps ownership.
     *
     * @param fd Socket whose peer is the USB/IP host. Switched to non-blocking mode.
     * @param function Emulated device.
     */
    DeviceServer(int fd, Function &function);

    /**
     * @brief Read and handle everything the host has sent.
     *
     * @return False when the host closed the connection or broke the protocol.
     */
    bool receive();

    /**
     * @brief Complete pending IN transfers the function now has data for.
     *
     * @return False when the connection failed.
     */
    bool service();

    /**
     * @brief Get why the connection ended, for logs.
     *
     * @return Empty while it is healthy.
     */
    const std::string &failure() const;

  private:
    struct Urb {
      std::uint32_t seqnum = 0;
      std::uint32_t length = 0;
    };

    bool handle(std::span<const std::uint8_t> pdu);
    bool submit(std::span<const std::uint8_t> pdu);
    bool unlink(std::uint32_t seqnum, std::uint32_t victim);
    bool complete(std::uint32_t seqnum, int status, std::span<const std::uint8_t> data);
    bool send(std::span<const std::uint8_t> bytes);
    bool fail(std::string reason);

    int fd_;
    Function &function_;
    std::vector<std::uint8_t> buffer_;
    std::map<std::uint8_t, std::deque<Urb>> pending_in_;
    std::string failure_;
  };

  /**
   * @brief Build a USB string descriptor from ASCII text.
   *
   * @param text Text of at most 126 characters; longer text is truncated.
   * @return Descriptor bytes.
   */
  std::vector<std::uint8_t> string_descriptor(std::string_view text);

}  // namespace lvh::detail::usbip
