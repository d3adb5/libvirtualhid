/**
 * @file tests/unit/test_switch2_protocol.cpp
 * @brief Unit tests for the Nintendo Switch 2 Pro Controller reports and protocol.
 */

// standard includes
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

// local includes
#include "fixtures/fixtures.hpp"
#include "shared/switch2_protocol.hpp"

#include <libvirtualhid/gamepad_adapter.hpp>
#include <libvirtualhid/profiles.hpp>
#include <libvirtualhid/report.hpp>
#include <libvirtualhid/runtime.hpp>

namespace {
  namespace switch2 = lvh::detail::switch2;

  std::int16_t read_i16(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return static_cast<std::int16_t>(bytes[offset] | (bytes[offset + 1U] << 8U));
  }

  std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return bytes[offset] | (bytes[offset + 1U] << 8U) | (bytes[offset + 2U] << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
  }

  struct StickAxes {
    int x;
    int y;
  };

  // SDL's 12-bit stick unpacking.
  StickAxes read_stick(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return {
      bytes[offset] | ((bytes[offset + 1U] & 0x0F) << 8U),
      (bytes[offset + 1U] >> 4U) | (bytes[offset + 2U] << 4U),
    };
  }

  // SDL's encoding of a HD rumble packet for the Pro Controller (SDL_hidapi_switch2.c UpdateRumble).
  std::vector<std::uint8_t> sdl_rumble_packet(std::uint16_t low, std::uint16_t high) {
    constexpr std::uint16_t high_frequency = 0x187;
    constexpr std::uint16_t low_frequency = 0x112;
    const auto low_amp = static_cast<std::uint16_t>(low * 29000 / 65535);
    const auto high_amp = static_cast<std::uint16_t>(high * 29000 / 65535);
    std::vector<std::uint8_t> packet(64, 0);
    packet[0] = 0x02;
    packet[1] = 0x50;
    packet[2] = high_frequency & 0xFF;
    packet[3] = static_cast<std::uint8_t>(((high_amp >> 4U) & 0xFC) | ((high_frequency >> 8U) & 0x03));
    packet[4] = static_cast<std::uint8_t>((high_amp >> 12U) | (low_frequency << 4U));
    packet[5] = static_cast<std::uint8_t>((low_amp & 0xC0) | ((low_frequency >> 4U) & 0x3F));
    packet[6] = static_cast<std::uint8_t>(low_amp >> 8U);
    for (std::size_t index = 1; index < 7U; ++index) {
      packet[0x10 + index] = packet[index];
    }
    return packet;
  }
}  // namespace

TEST(Switch2ProfileTest, DescribesTheWiredProController) {
  const auto profile = lvh::profiles::switch2_pro();

  EXPECT_EQ(profile.gamepad_kind, lvh::GamepadProfileKind::switch2_pro);
  EXPECT_EQ(profile.bus_type, lvh::BusType::usb);
  EXPECT_EQ(profile.vendor_id, 0x057E);
  EXPECT_EQ(profile.product_id, 0x2069);
  EXPECT_EQ(profile.version, 0x0200);
  EXPECT_EQ(profile.name, "Switch 2 Pro Controller");
  EXPECT_EQ(profile.manufacturer, "Nintendo");
  EXPECT_EQ(profile.report_id, 0x05);
  EXPECT_EQ(profile.input_report_size, 64U);
  EXPECT_EQ(profile.output_report_size, 64U);
  EXPECT_TRUE(profile.capabilities.supports_rumble);
  EXPECT_TRUE(profile.capabilities.supports_motion);
  EXPECT_TRUE(profile.capabilities.supports_player_leds);
  EXPECT_TRUE(profile.capabilities.supports_battery);
  EXPECT_EQ(profile.capabilities.rear_paddle_count, 2U);

  ASSERT_EQ(profile.report_descriptor.size(), 97U);
  const std::vector<std::uint8_t> gamepad_application {0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x05};
  EXPECT_TRUE(std::equal(gamepad_application.begin(), gamepad_application.end(), profile.report_descriptor.begin()));
  EXPECT_EQ(profile.report_descriptor.back(), 0xC0);

  const auto found = lvh::profiles::gamepad_profile(lvh::GamepadProfileKind::switch2_pro);
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->product_id, 0x2069);
}

TEST(Switch2ProfileTest, CarriesCaptureAndTwoGripButtons) {
  using enum lvh::GamepadButton;

  const auto profile = lvh::profiles::switch2_pro();
  const auto support = lvh::gamepad_profile_support(profile);

  EXPECT_TRUE(support.supports_misc1_button);
  EXPECT_EQ(support.supported_rear_paddle_count, 2U);
  EXPECT_TRUE(lvh::supports_gamepad_button(profile, paddle1));
  EXPECT_TRUE(lvh::supports_gamepad_button(profile, paddle2));
  EXPECT_FALSE(lvh::supports_gamepad_button(profile, paddle3));
  EXPECT_FALSE(lvh::supports_gamepad_button(profile, touchpad));
}

TEST(Switch2ProfileTest, FakeBackendCreatesItWithBothPaddles) {
  auto runtime = lvh::Runtime::create();
  EXPECT_TRUE(runtime->capabilities().supports_virtual_usb);

  auto created = runtime->create_gamepad(lvh::profiles::switch2_pro());
  ASSERT_TRUE(created) << created.status.message();
  EXPECT_EQ(created.gamepad->profile().capabilities.rear_paddle_count, 2U);

  lvh::GamepadState state;
  state.buttons.set(lvh::GamepadButton::paddle1);
  EXPECT_TRUE(created.gamepad->submit(state).ok());
  EXPECT_TRUE(created.gamepad->close().ok());
}

TEST(Switch2ReportTest, PacksButtonsWhereSdlReadsThem) {
  using enum lvh::GamepadButton;

  const auto pressed = [](lvh::GamepadButton button) {
    lvh::GamepadState state;
    state.buttons.set(button);
    return switch2::pack_unified_report(state, {});
  };

  struct Case {
    lvh::GamepadButton button;
    std::size_t byte;
    std::uint8_t mask;
  };

  // SDL_hidapi_switch2.c HandleSwitchProState: data[5..8].
  const std::vector<Case> cases {
    {y, 5, 0x01},
    {x, 5, 0x02},
    {b, 5, 0x04},
    {a, 5, 0x08},
    {right_shoulder, 5, 0x40},
    {back, 6, 0x01},
    {start, 6, 0x02},
    {right_stick, 6, 0x04},
    {left_stick, 6, 0x08},
    {guide, 6, 0x10},
    {misc1, 6, 0x20},
    {dpad_down, 7, 0x01},
    {dpad_up, 7, 0x02},
    {dpad_right, 7, 0x04},
    {dpad_left, 7, 0x08},
    {left_shoulder, 7, 0x40},
    {paddle1, 8, 0x01},
    {paddle2, 8, 0x02},
  };
  for (const auto &test_case : cases) {
    const auto report = pressed(test_case.button);
    SCOPED_TRACE(static_cast<int>(test_case.button));
    EXPECT_EQ(report[test_case.byte], test_case.mask);
    for (const std::size_t other : {5U, 6U, 7U, 8U}) {
      if (other != test_case.byte) {
        EXPECT_EQ(report[other], 0U);
      }
    }
  }

  lvh::GamepadState triggers;
  triggers.left_trigger = 0.5F;
  triggers.right_trigger = 1.0F;
  const auto report = switch2::pack_unified_report(triggers, {});
  EXPECT_EQ(report[5], 0x80U);
  EXPECT_EQ(report[7], 0x80U);
}

TEST(Switch2ReportTest, PacksSticksAroundTheFactoryCalibration) {
  lvh::GamepadState state;
  state.left_stick = {1.0F, 1.0F};
  state.right_stick = {-1.0F, -0.5F};

  const auto report = switch2::pack_unified_report(state, {});
  ASSERT_EQ(report.size(), 64U);
  EXPECT_EQ(report[0], 0x05U);

  const auto left = read_stick(report, 11);
  const auto right = read_stick(report, 14);
  EXPECT_EQ(left.x, 4095);
  EXPECT_EQ(left.y, 4095);  // Up is positive; SDL inverts Y.
  EXPECT_EQ(right.x, 1);
  EXPECT_EQ(right.y, 1024);

  const auto centred = switch2::pack_unified_report({}, {});
  EXPECT_EQ(read_stick(centred, 11).x, 2048);
  EXPECT_EQ(read_stick(centred, 14).y, 2048);
}

TEST(Switch2ReportTest, PacksMotionInSdlUnitsOnlyWhileImuIsEnabled) {
  lvh::GamepadState state;
  state.gyroscope = lvh::Vector3 {.x = 0.0F, .y = 90.0F, .z = -45.0F};
  state.acceleration = lvh::Vector3 {.x = 9.80665F, .y = 0.0F, .z = 0.0F};
  const switch2::ReportContext context {.counter = 7, .timestamp_us = 123456};

  const auto report = switch2::pack_unified_report(state, context);
  EXPECT_EQ(read_u32(report, 1), 7U);
  EXPECT_EQ(read_u32(report, 0x2B), 123456U);

  // SDL: accel = (raw X, raw Z, -raw Y) * 8 g / 32767; gyro = (raw X, raw Z, -raw Y) * 34.8 / 32767.
  const auto accel_x = read_i16(report, 0x31) * 8.0F * 9.80665F / 32767.0F;
  EXPECT_NEAR(accel_x, 9.80665F, 0.01F);
  const auto gyro_y = read_i16(report, 0x3B) * 34.8F / 32767.0F;
  const auto gyro_z = -read_i16(report, 0x39) * 34.8F / 32767.0F;
  EXPECT_NEAR(gyro_y, 90.0F * std::numbers::pi_v<float> / 180.0F, 0.002F);
  EXPECT_NEAR(gyro_z, -45.0F * std::numbers::pi_v<float> / 180.0F, 0.002F);

  const auto resting = switch2::pack_unified_report({}, {});
  EXPECT_NEAR(read_i16(resting, 0x35) * 8.0F / 32767.0F, 1.0F, 0.001F);  // One g on Y without sensor data.

  const auto disabled = switch2::pack_unified_report(state, {.counter = 1, .timestamp_us = 5, .features = 0x03});
  for (std::size_t offset = 0x2B; offset < 0x3D; ++offset) {
    EXPECT_EQ(disabled[offset], 0U) << offset;
  }
}

TEST(Switch2ReportTest, PacksBatteryState) {
  lvh::GamepadState state;
  state.battery = lvh::GamepadBattery {.state = lvh::GamepadBatteryState::charging, .percentage = 50};

  const auto unified = switch2::pack_unified_report(state, {});
  EXPECT_EQ(unified[0x20] | (unified[0x21] << 8U), 3800);  // Level 5 of 9 between 3.3 V and 4.2 V.
  EXPECT_EQ(unified[0x22], 0x34U);

  const auto pro = switch2::pack_pro_report(state, {});
  EXPECT_EQ(pro[2], 0x01U | 0x02U | (5U << 2U));

  state.battery = lvh::GamepadBattery {.state = lvh::GamepadBatteryState::discharging, .percentage = 100};
  EXPECT_EQ(switch2::pack_pro_report(state, {})[2], 9U << 2U);
  EXPECT_EQ(switch2::pack_unified_report(state, {})[0x22], 0U);
}

TEST(Switch2ReportTest, PacksTheDefaultProReport) {
  using enum lvh::GamepadButton;

  lvh::GamepadState state;
  state.buttons.set(a);
  state.buttons.set(start);
  state.buttons.set(dpad_up);
  state.buttons.set(back);
  state.buttons.set(guide);
  state.buttons.set(misc1);
  state.buttons.set(paddle1);
  state.buttons.set(paddle2);
  state.left_stick = {1.0F, 0.0F};

  const auto report = switch2::pack_pro_report(state, {.counter = 0x1FF, .features = switch2::feature_rumble});
  ASSERT_EQ(report.size(), 64U);
  // hid-switch2 reads raw_data[3..5] for buttons and [6..11] for sticks.
  EXPECT_EQ(report[0], 0x09U);
  EXPECT_EQ(report[1], 0xFFU);
  EXPECT_EQ(report[3], 0x02U | 0x40U);
  EXPECT_EQ(report[4], 0x08U | 0x40U);
  EXPECT_EQ(report[5], 0x01U | 0x02U | 0x04U | 0x08U);
  EXPECT_EQ(read_stick(report, 6).x, 4095);
  EXPECT_EQ(read_stick(report, 6).y, 2048);
  EXPECT_EQ(report[12], 0x38U);
}

TEST(Switch2ReportTest, PackInputReportUsesTheUnifiedLayout) {
  lvh::GamepadState state;
  state.buttons.set(lvh::GamepadButton::paddle1);

  const auto report = lvh::reports::pack_input_report(lvh::profiles::switch2_pro(), state);

  ASSERT_EQ(report.size(), 64U);
  EXPECT_EQ(report[0], 0x05U);
  EXPECT_EQ(report[8], 0x01U);
}

TEST(Switch2ReportTest, DecodesSdlRumble) {
  const auto profile = lvh::profiles::switch2_pro();
  const auto packet = sdl_rumble_packet(0xFFFF, 0x8000);

  const auto outputs = lvh::reports::parse_output_reports(profile, packet);

  ASSERT_EQ(outputs.size(), 1U);
  EXPECT_EQ(outputs[0].kind, lvh::GamepadOutputKind::rumble);
  EXPECT_EQ(outputs[0].low_frequency_rumble, 65535U);
  EXPECT_NEAR(outputs[0].high_frequency_rumble, 32768, 300);
  EXPECT_EQ(outputs[0].raw_report, packet);

  const auto stopped = switch2::decode_rumble(sdl_rumble_packet(0, 0));
  ASSERT_TRUE(stopped.has_value());
  EXPECT_EQ(stopped->low_frequency, 0U);
  EXPECT_EQ(stopped->high_frequency, 0U);
}

TEST(Switch2ReportTest, TakesTheStrongerActuator) {
  auto packet = sdl_rumble_packet(0, 0);
  const auto right = sdl_rumble_packet(0x4000, 0xFFFF);
  std::copy(right.begin() + 1, right.begin() + 7, packet.begin() + 0x11);

  const auto rumble = switch2::decode_rumble(packet);

  ASSERT_TRUE(rumble.has_value());
  EXPECT_NEAR(rumble->low_frequency, 0x4000, 300);
  EXPECT_EQ(rumble->high_frequency, 65535U);
}

TEST(Switch2ReportTest, LeavesOtherOutputReportsRaw) {
  const std::vector<std::uint8_t> short_report {0x02, 0x50};
  EXPECT_FALSE(switch2::decode_rumble(short_report).has_value());

  auto other = sdl_rumble_packet(0xFFFF, 0xFFFF);
  other[0] = 0x03;
  const auto output = lvh::reports::parse_output_report(lvh::profiles::switch2_pro(), other);
  EXPECT_EQ(output.kind, lvh::GamepadOutputKind::raw_report);
}
