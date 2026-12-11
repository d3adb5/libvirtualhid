/**
 * @file src/platform/linux/switch2_usb_gamepad.hpp
 * @brief Switch 2 Pro Controllers attached to the host through vhci_hcd (USB/IP).
 */
#pragma once

// standard includes
#include <filesystem>
#include <functional>
#include <string_view>

// local includes
#include "core/backend.hpp"

namespace lvh::detail::switch2_usb {

  /**
   * @brief Where vhci_hcd and attached USB devices appear in sysfs.
   *
   * Tests point these at a fake directory and replace @ref write_attach.
   */
  struct VhciHost {
    std::filesystem::path controller {"/sys/devices/platform/vhci_hcd.0"};  ///< vhci_hcd's sysfs directory.
    std::filesystem::path usb_devices {"/sys/bus/usb/devices"};  ///< USB devices by bus ID.

    /**
     * @brief Write an attach request (`port sockfd devid speed`).
     *
     * Empty writes `<controller>/attach`. It runs before the caller closes its copy of @p kernel_fd.
     *
     * @param request Request text.
     * @param kernel_fd Socket the kernel serves the device over.
     * @return 0, or the errno of the failed write.
     */
    std::function<int(std::string_view request, int kernel_fd)> write_attach;
  };

  /**
   * @brief Check whether this process may attach devices.
   *
   * @param host vhci_hcd location.
   * @return True when `<controller>/attach` is writable.
   */
  bool attach_writable(const VhciHost &host);

  /**
   * @brief Attach a wired Switch 2 Pro Controller to the host.
   *
   * The USB serial number is `options.profile.linux_phys` ("00" when empty); the flash serial derives from
   * `options.metadata.stable_id`. One I/O thread per controller serves the device and sends a report every 4 ms.
   *
   * @param id Runtime-assigned device id.
   * @param options Creation options with the `switch2_pro` profile.
   * @param host vhci_hcd location.
   * @param log Diagnostics sink; called from the I/O thread too.
   * @return The controller, or `virtual_usb_unavailable` when the host cannot attach it.
   */
  BackendGamepadCreationResult create_gamepad(
    DeviceId id,
    const CreateGamepadOptions &options,
    const VhciHost &host,
    const LogCallback &log
  );

}  // namespace lvh::detail::switch2_usb
