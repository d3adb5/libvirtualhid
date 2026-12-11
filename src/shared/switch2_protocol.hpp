/**
 * @file src/shared/switch2_protocol.hpp
 * @brief Nintendo Switch 2 Pro Controller reports shared by the profile and USB transports.
 *
 * Layouts follow SDL 3.4's HIDAPI Switch 2 driver and ndeadly's switch2_controller_research.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// local includes
#include <libvirtualhid/types.hpp>

namespace lvh::detail::switch2 {

  inline constexpr std::uint16_t vendor_id = 0x057E;  ///< Nintendo.
  inline constexpr std::uint16_t pro_product_id = 0x2069;  ///< Switch 2 Pro Controller.
  inline constexpr std::uint16_t pro_device_version = 0x0200;  ///< bcdDevice of the wired controller.
  inline constexpr std::uint8_t unified_report_id = 0x05;  ///< Input report shared by all Switch 2 controllers.
  inline constexpr std::uint8_t pro_report_id = 0x09;  ///< Pro Controller input report, the default.
  inline constexpr std::uint8_t rumble_report_id = 0x02;  ///< Pro Controller HD rumble output report.
  inline constexpr std::size_t report_size = 64;  ///< Input and output report size, report ID included.

  /**
   * @brief Interval between input reports.
   *
   * SDL derives its IMU time base from 100 consecutive reports and expects one every 4 ms.
   */
  inline constexpr std::chrono::microseconds report_interval {4000};

  inline constexpr std::uint32_t feature_buttons = 0x01;  ///< Feature bit: buttons.
  inline constexpr std::uint32_t feature_analog = 0x02;  ///< Feature bit: sticks.
  inline constexpr std::uint32_t feature_imu = 0x04;  ///< Feature bit: motion data in report 0x05.
  inline constexpr std::uint32_t feature_rumble = 0x20;  ///< Feature bit: rumble.

  /**
   * @brief Volatile fields of an input report.
   */
  struct ReportContext {
    std::uint32_t counter = 0;  ///< Report counter.
    std::uint32_t timestamp_us = 0;  ///< IMU timestamp in microseconds; report 0x05 only.
    std::uint32_t features = feature_buttons | feature_analog | feature_imu;  ///< Enabled feature bits.
  };

  /**
   * @brief Rumble amplitudes decoded from an output report.
   */
  struct Rumble {
    std::uint16_t low_frequency = 0;  ///< Low-band amplitude.
    std::uint16_t high_frequency = 0;  ///< High-band amplitude.
  };

  /**
   * @brief Get the wired Pro Controller's HID report descriptor.
   *
   * @return Report descriptor bytes (reports 0x05 and 0x09 in, 0x02 out).
   */
  const std::vector<std::uint8_t> &pro_report_descriptor();

  /**
   * @brief Pack report 0x05, the layout SDL selects.
   *
   * @param state Gamepad state; motion uses the portable axes, deg/s and m/s^2.
   * @param context Counter, IMU timestamp and enabled features.
   * @return 64-byte report starting with its report ID.
   */
  std::vector<std::uint8_t> pack_unified_report(const GamepadState &state, const ReportContext &context);

  /**
   * @brief Pack report 0x09, the Pro Controller's default layout.
   *
   * @param state Gamepad state.
   * @param context Counter and enabled features.
   * @return 64-byte report starting with its report ID.
   */
  std::vector<std::uint8_t> pack_pro_report(const GamepadState &state, const ReportContext &context);

  /**
   * @brief Decode HD rumble output report 0x02.
   *
   * @param report Output report starting with its report ID.
   * @return Strongest amplitudes of both actuators, scaled to the full 16-bit range, or nothing for other reports.
   */
  std::optional<Rumble> decode_rumble(std::span<const std::uint8_t> report);

}  // namespace lvh::detail::switch2
