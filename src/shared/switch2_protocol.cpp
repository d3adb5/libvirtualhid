/**
 * @file src/shared/switch2_protocol.cpp
 * @brief Nintendo Switch 2 Pro Controller report definitions.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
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

    constexpr std::size_t header_size = 8;
    constexpr std::uint8_t reply_direction = 0x01;
    constexpr std::size_t flash_block_size = 0x40;
    constexpr std::size_t max_flash_read = 0x50;
    constexpr std::uint32_t flash_address_mask = 0x1FFFFF;
    constexpr std::uint8_t command_flash = 0x02;
    constexpr std::uint8_t command_init = 0x03;
    constexpr std::uint8_t command_unknown_07 = 0x07;
    constexpr std::uint8_t command_player_leds = 0x09;
    constexpr std::uint8_t command_battery = 0x0B;
    constexpr std::uint8_t command_features = 0x0C;
    constexpr std::uint8_t command_firmware_info = 0x10;
    constexpr std::uint8_t command_unknown_11 = 0x11;

    std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
      if (bytes.size() < offset + 4U) {
        return 0;
      }
      return bytes[offset] | (bytes[offset + 1U] << 8U) | (bytes[offset + 2U] << 16U) |
             (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
    }

    // Factory data at 0x13000: serial at +2, VID/PID at +0x12, body/button/highlight/grip colours at +0x19.
    std::vector<std::uint8_t> factory_identity_block(std::string_view serial) {
      std::vector<std::uint8_t> block(flash_block_size, 0xFF);
      std::fill_n(block.begin(), 0x12, std::uint8_t {0});
      block[0] = 0x01;
      std::memcpy(&block[2], serial.data(), std::min<std::size_t>(serial.size(), 14U));
      put_u16(block, 0x12, vendor_id);
      put_u16(block, 0x14, pro_product_id);
      block[0x16] = 0x01;
      block[0x17] = 0x06;
      block[0x18] = 0x01;
      constexpr std::array<std::uint8_t, 12> colours {0x23, 0x23, 0x23, 0xA0, 0xA0, 0xA0, 0xE6, 0xE6, 0xE6, 0x32, 0x32, 0x32};
      std::ranges::copy(colours, block.begin() + 0x19);
      return block;
    }

    // Stick calibration at +0x28 of 0x13080 and 0x130C0: neutral 2048 and 2047 both ways on X and Y, as SDL and
    // hid-switch2 unpack it.
    std::vector<std::uint8_t> factory_stick_block() {
      std::vector<std::uint8_t> block(flash_block_size, 0xFF);
      constexpr std::array<std::uint8_t, 9> calibration {0x00, 0x08, 0x80, 0xFF, 0xF7, 0x7F, 0xFF, 0xF7, 0x7F};
      std::ranges::copy(calibration, block.begin() + 0x28);
      return block;
    }

    // Gyro (0x13040, floats at +4/+8/+12) and accelerometer (0x13100, floats at +12/+16/+20) biases of zero.
    std::vector<std::uint8_t> zero_bias_block(std::size_t zeros) {
      std::vector<std::uint8_t> block(flash_block_size, 0xFF);
      std::fill_n(block.begin(), zeros, std::uint8_t {0});
      return block;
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

  bool valid_usb_serial(std::string_view serial) {
    return serial.size() <= max_usb_serial_length && std::ranges::all_of(serial, [](char character) {
             return character >= 0x20 && character <= 0x7E;
           });
  }

  std::string flash_serial(std::string_view stable_id, DeviceId fallback_id) {
    const auto identity = stable_id.empty() ? std::format("lvh-device-{}", fallback_id) : std::string {stable_id};
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto character : identity) {
      hash ^= static_cast<std::uint8_t>(character);
      hash *= 1099511628211ULL;
    }
    return std::format("HEJ7{:010}", hash % 10000000000ULL);
  }

  Controller::Controller(std::string_view serial) {
    write_flash(0x13000, factory_identity_block(serial));
    write_flash(0x13040, zero_bias_block(0x10));
    write_flash(0x13080, factory_stick_block());
    write_flash(0x130C0, factory_stick_block());
    write_flash(0x13100, zero_bias_block(0x18));
  }

  void Controller::reset() {
    partial_.clear();
    replies_.clear();
    reporting_ = false;
    report_id_ = pro_report_id;
    selected_report_id_.reset();
    feature_mask_ = 0;
    features_ = 0;
  }

  std::vector<CommandEvent> Controller::receive(std::span<const std::uint8_t> data) {
    std::vector<CommandEvent> events;
    partial_.insert(partial_.end(), data.begin(), data.end());
    while (partial_.size() >= header_size && partial_.size() >= header_size + partial_[5]) {
      const auto length = header_size + partial_[5];
      const std::vector<std::uint8_t> request(partial_.begin(), partial_.begin() + static_cast<std::ptrdiff_t>(length));
      partial_.erase(partial_.begin(), partial_.begin() + static_cast<std::ptrdiff_t>(length));
      if (auto event = handle(request); event.has_value()) {
        events.push_back(*event);
      }
    }
    return events;
  }

  std::optional<std::vector<std::uint8_t>> Controller::next_reply(std::size_t capacity) {
    if (replies_.empty() || capacity == 0U) {
      return std::nullopt;
    }
    auto &front = replies_.front();
    const auto size = std::min(capacity, front.size());
    std::vector<std::uint8_t> chunk(front.begin(), front.begin() + static_cast<std::ptrdiff_t>(size));
    if (size == front.size()) {
      replies_.pop_front();
    } else {
      front.erase(front.begin(), front.begin() + static_cast<std::ptrdiff_t>(size));
    }
    return chunk;
  }

  bool Controller::reporting() const {
    return reporting_;
  }

  std::uint8_t Controller::report_id() const {
    return report_id_;
  }

  std::uint32_t Controller::features() const {
    return features_;
  }

  std::vector<std::uint8_t> Controller::next_report(const GamepadState &state, std::uint32_t timestamp_us) {
    ++counter_;
    const ReportContext context {.counter = counter_, .timestamp_us = timestamp_us, .features = features_};
    return report_id_ == unified_report_id ? pack_unified_report(state, context) : pack_pro_report(state, context);
  }

  std::optional<std::vector<std::uint8_t>> Controller::report_snapshot(std::uint8_t report_id, const GamepadState &state) const {
    const ReportContext context {.counter = counter_, .timestamp_us = 0, .features = features_ & ~feature_imu};
    if (report_id == unified_report_id) {
      return pack_unified_report(state, context);
    }
    if (report_id == pro_report_id) {
      return pack_pro_report(state, context);
    }
    return std::nullopt;
  }

  void Controller::reply(std::span<const std::uint8_t> request, std::span<const std::uint8_t> data) {
    // USB transport acknowledges with 0x00 0xF8, Bluetooth with 0x10 0x78.
    const bool bluetooth = request[2] != 0U;
    std::vector<std::uint8_t> response {
      request[0],
      reply_direction,
      request[2],
      request[3],
      static_cast<std::uint8_t>(bluetooth ? 0x10 : 0x00),
      static_cast<std::uint8_t>(bluetooth ? 0x78 : 0xF8),
      0x00,
      0x00,
    };
    response.insert(response.end(), data.begin(), data.end());
    replies_.push_back(std::move(response));
  }

  std::vector<std::uint8_t> Controller::read_flash(std::uint32_t address, std::size_t length) const {
    std::vector<std::uint8_t> bytes(length, 0xFF);
    for (std::size_t index = 0; index < length; ++index) {
      if (const auto it = flash_.find((address + index) & flash_address_mask); it != flash_.end()) {
        bytes[index] = it->second;
      }
    }
    return bytes;
  }

  void Controller::write_flash(std::uint32_t address, std::span<const std::uint8_t> data) {
    for (std::size_t index = 0; index < data.size(); ++index) {
      flash_[(address + index) & flash_address_mask] = data[index];
    }
  }

  std::optional<CommandEvent> Controller::handle(std::span<const std::uint8_t> request) {
    const auto command = request[0];
    const auto subcommand = request[3];
    const auto data = request.subspan(header_size);
    const auto argument = read_u32(data, 0);

    switch (command) {
      case command_flash:
        if (subcommand == 0x01 || subcommand == 0x04) {
          // 0x01 reads a 0x40-byte block (SDL); 0x04 reads data[0] bytes up to 0x50 (hid-switch2).
          const auto address = read_u32(data, 4);
          const auto size = subcommand == 0x01 ? flash_block_size : std::min<std::size_t>(data.empty() ? 0 : data[0], max_flash_read);
          std::vector<std::uint8_t> payload(8, 0);
          payload[0] = static_cast<std::uint8_t>(size);
          put_u32(payload, 4, address);
          const auto bytes = read_flash(address, size);
          payload.insert(payload.end(), bytes.begin(), bytes.end());
          reply(request, payload);
          return std::nullopt;
        }
        if ((subcommand == 0x02 || subcommand == 0x05) && data.size() >= 8U) {
          const auto address = read_u32(data, 4);
          write_flash(address, data.subspan(8));
          std::vector<std::uint8_t> payload(8, 0);
          payload[0] = static_cast<std::uint8_t>(data.size() - 8U);
          put_u32(payload, 4, address);
          reply(request, payload);
          return std::nullopt;
        }
        break;
      case command_init:
        if (subcommand == 0x0A) {
          selected_report_id_ = data.empty() ? pro_report_id : data[0];
          reply(request, {});
          return std::nullopt;
        }
        if (subcommand == 0x0D) {
          // A selection applies to the next start; a start without one (hid-switch2) gets the default layout.
          report_id_ = selected_report_id_ == unified_report_id ? unified_report_id : pro_report_id;
          selected_report_id_.reset();
          reporting_ = true;
          constexpr std::array<std::uint8_t, 4> started {0x01, 0x00, 0x00, 0x00};
          reply(request, started);
          return std::nullopt;
        }
        break;
      case command_player_leds:
        if (subcommand >= 0x01 && subcommand <= 0x08) {
          std::uint8_t pattern = 0;
          if (subcommand <= 0x04) {
            pattern = static_cast<std::uint8_t>(1U << (subcommand - 1U));
          } else if (subcommand == 0x05) {
            pattern = 0x0F;
          } else if (subcommand >= 0x07) {
            pattern = data.empty() ? 0 : static_cast<std::uint8_t>(data[0] & 0x0FU);
          }
          reply(request, {});
          return CommandEvent {
            .kind = CommandEvent::Kind::player_leds,
            .command = command,
            .subcommand = subcommand,
            .length = data.size(),
            .player_leds = pattern,
          };
        }
        break;
      case command_battery:
        if (subcommand == 0x03) {
          std::vector<std::uint8_t> payload(4, 0);
          put_u16(payload, 0, full_battery_mv);
          reply(request, payload);
          return std::nullopt;
        }
        break;
      case command_features:
        if (subcommand >= 0x01 && subcommand <= 0x06) {
          if (subcommand == 0x02) {
            feature_mask_ = argument;
          } else if (subcommand == 0x03) {
            feature_mask_ &= ~argument;
          } else if (subcommand == 0x04) {
            // SDL sends the whole set here (0x27, then 0x23 or 0x27 for its sensor switch).
            features_ = argument & feature_mask_;
          } else if (subcommand == 0x05) {
            features_ &= ~argument;
          }
          constexpr std::array<std::uint8_t, 4> none {};
          reply(request, none);
          return std::nullopt;
        }
        break;
      case command_firmware_info:
        if (subcommand == 0x01) {
          // Firmware 1.0.14, controller type 2 (Pro), no DSP version.
          constexpr std::array<std::uint8_t, 12> info {0x01, 0x00, 0x0E, 0x02, 0x0C, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
          reply(request, info);
          return std::nullopt;
        }
        break;
      case command_unknown_07:
        if (subcommand == 0x01) {
          constexpr std::array<std::uint8_t, 1> zero {};
          reply(request, zero);
          return std::nullopt;
        }
        break;
      case command_unknown_11:
        if (subcommand == 0x01) {
          constexpr std::array<std::uint8_t, 4> one {0x01, 0x00, 0x00, 0x00};
          reply(request, one);
          return std::nullopt;
        }
        break;
      default:
        break;
    }

    // Commands SDL 3.4 and hid-switch2 send whose effects are not emulated: acknowledged without data.
    constexpr std::array<std::array<std::uint8_t, 2>, 4> known_without_data {{
      {0x01, 0x01},  // Enable rumble.
      {0x01, 0x0C},  // Unknown, part of SDL's init.
      {0x08, 0x02},  // Enable charging grip buttons.
      {0x0A, 0x08},  // Vibration data.
    }};
    reply(request, {});
    if (std::ranges::find(known_without_data, std::array {command, subcommand}) != known_without_data.end()) {
      return std::nullopt;
    }
    return CommandEvent {.kind = CommandEvent::Kind::unhandled, .command = command, .subcommand = subcommand, .length = data.size()};
  }

}  // namespace lvh::detail::switch2
