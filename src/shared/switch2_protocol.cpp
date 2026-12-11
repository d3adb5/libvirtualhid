/**
 * @file src/shared/switch2_protocol.cpp
 * @brief Nintendo Switch 2 Pro Controller report definitions.
 */

// standard includes
#include <algorithm>
#include <cmath>
#include <numbers>
#include <string_view>

// local includes
#include "shared/switch2_protocol.hpp"

#include <libvirtualhid/report.hpp>

namespace lvh::detail::switch2 {
  namespace {

    constexpr float standard_gravity = 9.80665F;
    // SDL: accel = raw * 8 g / 32767, gyro = raw * 34.8 / 32767 rad/s.
    constexpr float acceleration_scale = 32767.0F / (8.0F * standard_gravity);
    constexpr float gyroscope_scale = 32767.0F / 34.8F * std::numbers::pi_v<float> / 180.0F;
    constexpr int stick_neutral = 2048;
    constexpr int stick_range = 2047;
    // SDL clamps HD rumble to 29000 of 65535 before the 10-bit encoding: 29000 >> 6.
    constexpr int rumble_full_scale = 453;
    constexpr std::size_t right_actuator_offset = 0x10;
    constexpr std::uint16_t empty_battery_mv = 3300;
    constexpr std::uint16_t full_battery_mv = 4200;
    constexpr std::uint8_t charge_state_charging = 0x34;
    constexpr std::uint8_t charge_state_full = 0x20;

    void put_u16(std::vector<std::uint8_t> &report, std::size_t offset, std::uint16_t value) {
      report[offset] = static_cast<std::uint8_t>(value & 0xFFU);
      report[offset + 1U] = static_cast<std::uint8_t>(value >> 8U);
    }

    void put_u32(std::vector<std::uint8_t> &report, std::size_t offset, std::uint32_t value) {
      for (std::size_t index = 0; index < 4U; ++index) {
        report[offset + index] = static_cast<std::uint8_t>((value >> (8U * index)) & 0xFFU);
      }
    }

    std::uint16_t scaled_i16(float value, float scale) {
      if (std::isnan(value)) {
        return 0;
      }
      const auto scaled = std::lround(std::clamp(value * scale, -32768.0F, 32767.0F));
      return static_cast<std::uint16_t>(static_cast<std::int16_t>(scaled));
    }

    std::uint16_t stick_value(float value) {
      return static_cast<std::uint16_t>(stick_neutral + std::lround(reports::clamp_axis(value) * stick_range));
    }

    void put_stick(std::vector<std::uint8_t> &report, std::size_t offset, const Stick &stick) {
      const auto x = stick_value(stick.x);
      const auto y = stick_value(stick.y);
      report[offset] = static_cast<std::uint8_t>(x & 0xFFU);
      report[offset + 1U] = static_cast<std::uint8_t>(((x >> 8U) & 0x0FU) | ((y & 0x0FU) << 4U));
      report[offset + 2U] = static_cast<std::uint8_t>(y >> 4U);
    }

    std::uint8_t bit(bool set, std::uint8_t mask) {
      return set ? mask : std::uint8_t {0};
    }

    struct Buttons {
      explicit Buttons(const GamepadState &state):
          set {state.buttons},
          left_trigger {state.left_trigger > 0.0F},
          right_trigger {state.right_trigger > 0.0F} {}

      bool operator()(GamepadButton button) const {
        return set.test(button);
      }

      ButtonSet set;
      bool left_trigger;
      bool right_trigger;
    };

    std::uint8_t battery_level(const std::optional<GamepadBattery> &battery) {
      const auto percentage = battery ? std::min<int>(battery->percentage, 100) : 100;
      return static_cast<std::uint8_t>((percentage * 9 + 50) / 100);
    }

    bool on_external_power(const std::optional<GamepadBattery> &battery) {
      return !battery || battery->state == GamepadBatteryState::charging || battery->state == GamepadBatteryState::full;
    }

    std::uint16_t decode_amplitude(int amplitude) {
      return static_cast<std::uint16_t>(std::min(65535, amplitude * 65535 / rumble_full_scale));
    }

    // The wired Pro Controller's descriptor: report 0x05 (63 vendor bytes), report 0x09 (2 vendor bytes,
    // 21 buttons, four 12-bit axes, 52 vendor bytes) and output report 0x02 (63 bytes).
    constexpr std::string_view descriptor_hex =
      "05010905a101850505ff0901150026ff00953f75088102850909019502810205091901291525019515750181"
      "0295017503810305010901a100093009310933093526ff0f9504750c8102c005ff090226ff00953475088102"
      "85020901953f9102c0";

    std::vector<std::uint8_t> bytes_from_hex(std::string_view hex) {
      const auto nibble = [](char digit) {
        return static_cast<std::uint8_t>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
      };
      std::vector<std::uint8_t> bytes;
      for (std::size_t index = 0; index + 1U < hex.size(); index += 2U) {
        bytes.push_back(static_cast<std::uint8_t>((nibble(hex[index]) << 4U) | nibble(hex[index + 1U])));
      }
      return bytes;
    }

  }  // namespace

  const std::vector<std::uint8_t> &pro_report_descriptor() {
    static const auto descriptor = bytes_from_hex(descriptor_hex);
    return descriptor;
  }

  std::vector<std::uint8_t> pack_unified_report(const GamepadState &state, const ReportContext &context) {
    using enum GamepadButton;

    const auto normalized = reports::normalize_state(state);
    const Buttons pressed {normalized};
    std::vector<std::uint8_t> report(report_size, 0);
    report[0] = unified_report_id;
    put_u32(report, 1, context.counter);
    report[5] = bit(pressed(y), 0x01) | bit(pressed(x), 0x02) | bit(pressed(b), 0x04) | bit(pressed(a), 0x08) |
                bit(pressed(right_shoulder), 0x40) | bit(pressed.right_trigger, 0x80);
    report[6] = bit(pressed(back), 0x01) | bit(pressed(start), 0x02) | bit(pressed(right_stick), 0x04) |
                bit(pressed(left_stick), 0x08) | bit(pressed(guide), 0x10) | bit(pressed(misc1), 0x20);
    report[7] = bit(pressed(dpad_down), 0x01) | bit(pressed(dpad_up), 0x02) | bit(pressed(dpad_right), 0x04) |
                bit(pressed(dpad_left), 0x08) | bit(pressed(left_shoulder), 0x40) | bit(pressed.left_trigger, 0x80);
    report[8] = bit(pressed(paddle1), 0x01) | bit(pressed(paddle2), 0x02);
    put_stick(report, 11, normalized.left_stick);
    put_stick(report, 14, normalized.right_stick);

    const auto level = battery_level(normalized.battery);
    put_u16(report, 0x20, static_cast<std::uint16_t>(empty_battery_mv + (full_battery_mv - empty_battery_mv) * level / 9));
    if (normalized.battery && normalized.battery->state == GamepadBatteryState::charging) {
      report[0x22] = charge_state_charging;
    } else if (on_external_power(normalized.battery)) {
      report[0x22] = charge_state_full;
    }
    report[0x2A] = 0x01;

    if ((context.features & feature_imu) != 0U) {
      // Raw axes as SDL reads them: X, Y and Z where SDL reports X, -Z and Y.
      const auto acceleration = normalized.acceleration.value_or(Vector3 {.y = standard_gravity});
      const auto gyroscope = normalized.gyroscope.value_or(Vector3 {});
      put_u32(report, 0x2B, context.timestamp_us);
      put_u16(report, 0x31, scaled_i16(acceleration.x, acceleration_scale));
      put_u16(report, 0x33, scaled_i16(-acceleration.z, acceleration_scale));
      put_u16(report, 0x35, scaled_i16(acceleration.y, acceleration_scale));
      put_u16(report, 0x37, scaled_i16(gyroscope.x, gyroscope_scale));
      put_u16(report, 0x39, scaled_i16(-gyroscope.z, gyroscope_scale));
      put_u16(report, 0x3B, scaled_i16(gyroscope.y, gyroscope_scale));
    }
    return report;
  }

  std::vector<std::uint8_t> pack_pro_report(const GamepadState &state, const ReportContext &context) {
    using enum GamepadButton;

    const auto normalized = reports::normalize_state(state);
    const Buttons pressed {normalized};
    std::vector<std::uint8_t> report(report_size, 0);
    report[0] = pro_report_id;
    report[1] = static_cast<std::uint8_t>(context.counter & 0xFFU);
    const auto charging = normalized.battery && normalized.battery->state == GamepadBatteryState::charging;
    report[2] = static_cast<std::uint8_t>(
      bit(on_external_power(normalized.battery), 0x01) | bit(charging, 0x02) | (battery_level(normalized.battery) << 2U)
    );
    report[3] = bit(pressed(b), 0x01) | bit(pressed(a), 0x02) | bit(pressed(y), 0x04) | bit(pressed(x), 0x08) |
                bit(pressed(right_shoulder), 0x10) | bit(pressed.right_trigger, 0x20) | bit(pressed(start), 0x40) |
                bit(pressed(right_stick), 0x80);
    report[4] = bit(pressed(dpad_down), 0x01) | bit(pressed(dpad_right), 0x02) | bit(pressed(dpad_left), 0x04) |
                bit(pressed(dpad_up), 0x08) | bit(pressed(left_shoulder), 0x10) | bit(pressed.left_trigger, 0x20) |
                bit(pressed(back), 0x40) | bit(pressed(left_stick), 0x80);
    report[5] = bit(pressed(guide), 0x01) | bit(pressed(misc1), 0x02) | bit(pressed(paddle1), 0x04) |
                bit(pressed(paddle2), 0x08);
    put_stick(report, 6, normalized.left_stick);
    put_stick(report, 9, normalized.right_stick);
    report[12] = (context.features & feature_rumble) != 0U ? 0x38 : 0x30;
    return report;
  }

  std::optional<Rumble> decode_rumble(std::span<const std::uint8_t> report) {
    constexpr std::size_t actuator_size = 6;
    if (report.size() < 1U + right_actuator_offset + actuator_size || report[0] != rumble_report_id) {
      return std::nullopt;
    }

    Rumble rumble;
    for (const auto offset : {std::size_t {1}, std::size_t {1} + right_actuator_offset}) {
      // Byte 0 is 0x50 | sequence; then 10-bit frequencies and amplitudes, high band first.
      const auto *encoded = &report[offset + 1U];
      const auto high = (encoded[1] >> 2U) | ((encoded[2] & 0x0FU) << 6U);
      const auto low = (encoded[3] >> 6U) | (encoded[4] << 2U);
      rumble.high_frequency = std::max(rumble.high_frequency, decode_amplitude(high));
      rumble.low_frequency = std::max(rumble.low_frequency, decode_amplitude(low));
    }
    return rumble;
  }

}  // namespace lvh::detail::switch2
