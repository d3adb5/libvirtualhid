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
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

  /**
   * @brief Longest USB string descriptor text: 126 UTF-16 code units.
   */
  inline constexpr std::size_t max_usb_serial_length = 126;

  /**
   * @brief Check a USB serial number string.
   *
   * @param serial Serial number text.
   * @return True for at most `max_usb_serial_length` printable ASCII characters.
   */
  bool valid_usb_serial(std::string_view serial);

  /**
   * @brief Derive the serial number stored in the controller's flash.
   *
   * @param stable_id Consumer stable identity; empty uses @p fallback_id.
   * @param fallback_id Runtime device id used without a stable identity.
   * @return `HEJ7` and 10 digits, stable for the same identity.
   */
  std::string flash_serial(std::string_view stable_id, DeviceId fallback_id);

  /**
   * @brief A host command the controller acted on or did not know.
   */
  struct CommandEvent {
    /**
     * @brief What happened.
     */
    enum class Kind {
      player_leds,  ///< The host set the player LEDs.
      unhandled,  ///< The command is not emulated; it was acknowledged without data.
    };

    Kind kind = Kind::unhandled;  ///< Event kind.
    std::uint8_t command = 0;  ///< Command ID.
    std::uint8_t subcommand = 0;  ///< Subcommand ID.
    std::size_t length = 0;  ///< Command data length.
    std::uint8_t player_leds = 0;  ///< LED pattern, bits 0-3 = players 1-4.
  };

  /**
   * @brief Wired Pro Controller state behind the vendor bulk interface.
   *
   * Requests are an 8-byte header (`command, 0x91, transport, subcommand, 0, length, 0, 0`) plus `length` data
   * bytes; replies echo the header with `0x01` and an acknowledgement, then their data. Input reports start after
   * command 0x03/0x0D; command 0x03/0x0A selects their layout for the next start.
   */
  class Controller {
  public:
    /**
     * @brief Create a controller whose flash holds @p serial.
     *
     * @param serial Serial number SDL and hid-switch2 read from flash, at most 14 characters.
     */
    explicit Controller(std::string_view serial);

    /**
     * @brief Return to the state of a freshly plugged controller, as after a bus reset.
     */
    void reset();

    /**
     * @brief Consume bulk OUT bytes; commands may span several packets.
     *
     * @param data Bytes from the host.
     * @return Events of the commands completed by these bytes.
     */
    std::vector<CommandEvent> receive(std::span<const std::uint8_t> data);

    /**
     * @brief Take the next bulk IN chunk.
     *
     * A reply longer than @p capacity continues in the next transfer; replies never share one.
     *
     * @param capacity Transfer size.
     * @return Reply bytes, or nothing while no reply is queued.
     */
    std::optional<std::vector<std::uint8_t>> next_reply(std::size_t capacity);

    /**
     * @brief Whether the host started input reports.
     *
     * @return True after command 0x03/0x0D.
     */
    bool reporting() const;

    /**
     * @brief Get the input report layout in use.
     *
     * @return `unified_report_id` or `pro_report_id`.
     */
    std::uint8_t report_id() const;

    /**
     * @brief Get the enabled feature bits.
     *
     * @return Feature bits from command 0x0C.
     */
    std::uint32_t features() const;

    /**
     * @brief Pack the next input report in the selected layout and advance its counter.
     *
     * @param state Gamepad state.
     * @param timestamp_us IMU timestamp in microseconds.
     * @return 64-byte report.
     */
    std::vector<std::uint8_t> next_report(const GamepadState &state, std::uint32_t timestamp_us);

    /**
     * @brief Pack a report for a HID GET_REPORT request without advancing the counter.
     *
     * @param report_id Requested report ID.
     * @param state Gamepad state.
     * @return Report bytes, or nothing for an unknown report ID.
     */
    std::optional<std::vector<std::uint8_t>> report_snapshot(std::uint8_t report_id, const GamepadState &state) const;

  private:
    std::optional<CommandEvent> handle(std::span<const std::uint8_t> request);
    void reply(std::span<const std::uint8_t> request, std::span<const std::uint8_t> data);
    std::vector<std::uint8_t> read_flash(std::uint32_t address, std::size_t length) const;
    void write_flash(std::uint32_t address, std::span<const std::uint8_t> data);

    std::map<std::uint32_t, std::uint8_t> flash_;
    std::vector<std::uint8_t> partial_;
    std::deque<std::vector<std::uint8_t>> replies_;
    bool reporting_ = false;
    std::uint8_t report_id_ = pro_report_id;
    std::optional<std::uint8_t> selected_report_id_;
    std::uint32_t feature_mask_ = 0;
    std::uint32_t features_ = 0;
    std::uint32_t counter_ = 0;
  };

}  // namespace lvh::detail::switch2
