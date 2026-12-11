/**
 * @file tests/unit/test_switch2_protocol.cpp
 * @brief Unit tests for the Nintendo Switch 2 Pro Controller reports and protocol.
 */

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <string>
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

TEST(Switch2ProfileTest, FakeBackendCanRefuseVirtualUsbForFallbackTests) {
  lvh::RuntimeOptions options;
  options.fake_backend_virtual_usb = false;
  auto runtime = lvh::Runtime::create(options);
  EXPECT_FALSE(runtime->capabilities().supports_virtual_usb);

  const auto refused = runtime->create_gamepad(lvh::profiles::switch2_pro());
  EXPECT_FALSE(refused);
  EXPECT_EQ(refused.status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  auto fallback = runtime->create_gamepad(lvh::profiles::switch_pro());
  ASSERT_TRUE(fallback) << fallback.status.message();
  EXPECT_TRUE(fallback.gamepad->close().ok());
}

TEST(Switch2ProfileTest, RuntimeRejectsPhysicalIdentitiesThatAreNoUsbSerial) {
  auto runtime = lvh::Runtime::create();
  auto profile = lvh::profiles::switch2_pro();
  profile.linux_phys = "seat\t1";
  EXPECT_EQ(runtime->create_gamepad(profile).status.code(), lvh::ErrorCode::invalid_argument);
  profile.linux_phys = std::string(127, 'x');
  EXPECT_EQ(runtime->create_gamepad(profile).status.code(), lvh::ErrorCode::invalid_argument);
  profile.linux_phys = "hermes-kms-1";
  auto created = runtime->create_gamepad(profile);
  ASSERT_TRUE(created) << created.status.message();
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

namespace {
  using Bytes = std::vector<std::uint8_t>;

  Bytes request(std::uint8_t command, std::uint8_t subcommand, const Bytes &data = {}) {
    Bytes bytes {command, 0x91, 0x00, subcommand, 0x00, static_cast<std::uint8_t>(data.size()), 0x00, 0x00};
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
  }

  // SDL's RecvBulkData: 64-byte reads until a short one or `size` bytes.
  Bytes read_reply(switch2::Controller &controller, std::size_t size) {
    Bytes reply;
    while (reply.size() < size) {
      const auto want = std::min<std::size_t>(64, size - reply.size());
      const auto chunk = controller.next_reply(want);
      if (!chunk) {
        break;
      }
      reply.insert(reply.end(), chunk->begin(), chunk->end());
      if (chunk->size() < want) {
        break;
      }
    }
    return reply;
  }

  Bytes transact(switch2::Controller &controller, const Bytes &bytes, std::size_t size = 64) {
    static_cast<void>(controller.receive(bytes));
    return read_reply(controller, size);
  }

  // SDL's ReadFlashBlock: 0x40 bytes from `address`, data at +0x10 of a 0x50-byte reply.
  Bytes read_block(switch2::Controller &controller, std::uint32_t address) {
    Bytes data(8, 0);
    for (std::size_t index = 0; index < 4U; ++index) {
      data[4 + index] = static_cast<std::uint8_t>(address >> (8U * index));
    }
    return transact(controller, request(0x02, 0x01, data), 0x50);
  }

  // SDL_hidapi_switch2.c InitUSB, after the flash reads.
  const std::vector<Bytes> &sdl_init_sequence() {
    static const std::vector<Bytes> sequence {
      request(0x07, 0x01),
      request(0x0C, 0x02, {0x27, 0, 0, 0}),
      request(0x11, 0x01),
      request(0x0A, 0x08, {0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x35, 0x00, 0x46, 0, 0, 0, 0, 0, 0, 0, 0}),
      request(0x0C, 0x04, {0x27, 0, 0, 0}),
      request(0x01, 0x0C),
      request(0x01, 0x01),
      request(0x08, 0x02, {0x01, 0, 0, 0}),
      request(0x03, 0x0A, {0x05, 0, 0, 0}),
      request(0x03, 0x0D, {0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}),
    };
    return sequence;
  }
}  // namespace

TEST(Switch2ControllerTest, ServesSdlFlashReads) {
  switch2::Controller controller {"HEJ7000000042"};

  const auto identity = read_block(controller, 0x13000);
  ASSERT_EQ(identity.size(), 0x50U);
  EXPECT_EQ(Bytes(identity.begin(), identity.begin() + 8), (Bytes {0x02, 0x01, 0x00, 0x01, 0x00, 0xF8, 0x00, 0x00}));
  EXPECT_EQ(identity[8], 0x40U);
  EXPECT_EQ(read_u32(identity, 12), 0x13000U);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(&identity[0x12])), "HEJ7000000042");
  EXPECT_EQ(identity[0x10 + 0x12] | (identity[0x10 + 0x13] << 8U), 0x057E);
  EXPECT_EQ(identity[0x10 + 0x14] | (identity[0x10 + 0x15] << 8U), 0x2069);

  for (const std::uint32_t address : {0x13080U, 0x130C0U}) {
    const auto block = read_block(controller, address);
    const auto *calibration = &block[0x10 + 0x28];
    // SDL ParseStickCalibration: neutral, max and min, X then Y, 12 bits each.
    EXPECT_EQ(calibration[0] | ((calibration[1] & 0x0F) << 8U), 2048);
    EXPECT_EQ((calibration[1] >> 4U) | (calibration[2] << 4U), 2048);
    EXPECT_EQ(calibration[3] | ((calibration[4] & 0x0F) << 8U), 2047);
    EXPECT_EQ((calibration[4] >> 4U) | (calibration[5] << 4U), 2047);
    EXPECT_EQ(calibration[6] | ((calibration[7] & 0x0F) << 8U), 2047);
    EXPECT_EQ((calibration[7] >> 4U) | (calibration[8] << 4U), 2047);
  }

  const auto gyro_bias = read_block(controller, 0x13040);
  const auto accel_bias = read_block(controller, 0x13100);
  for (std::size_t offset = 0; offset < 12U; ++offset) {
    EXPECT_EQ(gyro_bias[0x10 + 4 + offset], 0U);
    EXPECT_EQ(accel_bias[0x10 + 12 + offset], 0U);
  }

  for (const std::uint32_t address : {0x1FC040U, 0x1FC080U}) {
    const auto user = read_block(controller, address);
    EXPECT_FALSE(user[0x10] == 0xB2 && user[0x11] == 0xA1) << "no user calibration magic";
  }
  EXPECT_FALSE(controller.next_reply(64).has_value());
}

TEST(Switch2ControllerTest, ServesHidSwitch2MemoryReads) {
  switch2::Controller controller {"HEJ7000000042"};

  const auto serial = transact(controller, request(0x02, 0x04, {0x10, 0x7E, 0, 0, 0x02, 0x30, 0x01, 0x00}));
  ASSERT_EQ(serial.size(), 32U);
  EXPECT_EQ(serial[8], 0x10U);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(&serial[16]), 13), "HEJ7000000042");

  const auto calibration = transact(controller, request(0x02, 0x04, {0x09, 0x7E, 0, 0, 0xA8, 0x30, 0x01, 0x00}));
  ASSERT_EQ(calibration.size(), 25U);
  EXPECT_EQ(calibration[16], 0x00U);
  EXPECT_EQ(calibration[17], 0x08U);

  const auto capped = transact(controller, request(0x02, 0x04, {0xFF, 0x7E, 0, 0, 0x00, 0x30, 0x01, 0x00}), 0x100);
  EXPECT_EQ(capped.size(), 16U + 0x50U);
}

TEST(Switch2ControllerTest, KeepsFlashWritesAcrossResets) {
  switch2::Controller controller {"HEJ7000000042"};
  Bytes data {0x00, 0x00, 0x00, 0x00, 0x40, 0xC0, 0x1F, 0x00, 0xB2, 0xA1};

  const auto ack = transact(controller, request(0x02, 0x05, data));
  EXPECT_EQ(ack.size(), 16U);
  controller.reset();

  const auto block = read_block(controller, 0x1FC040);
  EXPECT_EQ(block[0x10], 0xB2U);
  EXPECT_EQ(block[0x11], 0xA1U);
}

TEST(Switch2ControllerTest, SplitsRepliesAcrossTransfersAndJoinsSplitCommands) {
  switch2::Controller controller {"HEJ7000000042"};
  const auto command = request(0x02, 0x01, {0, 0, 0, 0, 0x00, 0x30, 0x01, 0x00});

  EXPECT_TRUE(controller.receive(std::span(command).first(5)).empty());
  EXPECT_FALSE(controller.next_reply(64).has_value());
  static_cast<void>(controller.receive(std::span(command).subspan(5)));

  const auto first = controller.next_reply(64);
  const auto second = controller.next_reply(64);
  ASSERT_TRUE(first && second);
  EXPECT_EQ(first->size(), 64U);
  EXPECT_EQ(second->size(), 16U);
  EXPECT_FALSE(controller.next_reply(64).has_value());
  EXPECT_FALSE(controller.next_reply(0).has_value());
}

TEST(Switch2ControllerTest, SdlInitSelectsTheUnifiedReportWithMotion) {
  switch2::Controller controller {"HEJ7000000042"};
  EXPECT_FALSE(controller.reporting());

  for (const auto &command : sdl_init_sequence()) {
    const auto events = controller.receive(command);
    EXPECT_TRUE(events.empty()) << "command " << int {command[0]} << "/" << int {command[3]} << " reported";
    const auto reply = read_reply(controller, 0x40);
    ASSERT_GE(reply.size(), 8U);
    EXPECT_EQ(reply[0], command[0]);
    EXPECT_EQ(reply[1], 0x01U);
    EXPECT_EQ(reply[3], command[3]);
  }

  EXPECT_TRUE(controller.reporting());
  EXPECT_EQ(controller.report_id(), 0x05U);
  EXPECT_EQ(controller.features(), 0x27U);

  lvh::GamepadState state;
  state.buttons.set(lvh::GamepadButton::paddle1);
  const auto first = controller.next_report(state, 4000);
  const auto second = controller.next_report(state, 8000);
  EXPECT_EQ(first[0], 0x05U);
  EXPECT_EQ(read_u32(second, 1), read_u32(first, 1) + 1U);
  EXPECT_EQ(read_u32(second, 0x2B), 8000U);
  EXPECT_EQ(second[8], 0x01U);

  // SDL turns motion off when the game doesn't use sensors: 0x0C/0x04 with 0x23.
  const auto sensors_off = transact(controller, request(0x0C, 0x04, {0x23, 0, 0, 0}), 12);
  EXPECT_EQ(sensors_off.size(), 12U);
  EXPECT_EQ(controller.features(), 0x23U);
  EXPECT_EQ(read_u32(controller.next_report(state, 12000), 0x2B), 0U);

  static_cast<void>(transact(controller, request(0x0C, 0x05, {0x20, 0, 0, 0})));
  EXPECT_EQ(controller.features(), 0x03U);
  static_cast<void>(transact(controller, request(0x0C, 0x03, {0x01, 0, 0, 0})));
  static_cast<void>(transact(controller, request(0x0C, 0x04, {0x27, 0, 0, 0})));
  EXPECT_EQ(controller.features(), 0x26U);
}

TEST(Switch2ControllerTest, StartWithoutSelectionUsesTheProReport) {
  switch2::Controller controller {"HEJ7000000042"};
  const auto start = request(0x03, 0x0D, {0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});

  const auto reply = transact(controller, start);
  EXPECT_EQ(reply, (Bytes {0x03, 0x01, 0x00, 0x0D, 0x00, 0xF8, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00}));
  EXPECT_EQ(controller.report_id(), 0x09U);
  EXPECT_EQ(controller.next_report({}, 0)[0], 0x09U);

  static_cast<void>(transact(controller, request(0x03, 0x0A, {0x05, 0, 0, 0})));
  static_cast<void>(transact(controller, start));
  EXPECT_EQ(controller.report_id(), 0x05U);
  // The selection was used up by that start: a later plain start (hid-switch2 after SDL let go) resets it.
  static_cast<void>(transact(controller, start));
  EXPECT_EQ(controller.report_id(), 0x09U);

  controller.reset();
  EXPECT_FALSE(controller.reporting());
  EXPECT_EQ(controller.features(), 0U);
}

TEST(Switch2ControllerTest, ReportsPlayerLeds) {
  switch2::Controller controller {"HEJ7000000042"};

  struct Case {
    Bytes command;
    std::uint8_t pattern;
  };

  const std::vector<Case> cases {
    {request(0x09, 0x07, {0x03, 0, 0, 0, 0, 0, 0, 0}), 0x03},
    {request(0x09, 0x02), 0x02},
    {request(0x09, 0x05), 0x0F},
    {request(0x09, 0x06), 0x00},
    {request(0x09, 0x08, {0x09, 0, 0, 0}), 0x09},
  };
  for (const auto &test_case : cases) {
    const auto events = controller.receive(test_case.command);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].kind, switch2::CommandEvent::Kind::player_leds);
    EXPECT_EQ(events[0].player_leds, test_case.pattern);
    EXPECT_EQ(read_reply(controller, 8).size(), 8U) << "fits SDL's 8-byte LED reply buffer";
  }
}

TEST(Switch2ControllerTest, AcknowledgesAndReportsUnknownCommands) {
  switch2::Controller controller {"HEJ7000000042"};

  const auto events = controller.receive(request(0x1A, 0x02, {1, 2, 3}));
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].kind, switch2::CommandEvent::Kind::unhandled);
  EXPECT_EQ(events[0].command, 0x1AU);
  EXPECT_EQ(events[0].subcommand, 0x02U);
  EXPECT_EQ(events[0].length, 3U);
  EXPECT_EQ(read_reply(controller, 64), (Bytes {0x1A, 0x01, 0x00, 0x02, 0x00, 0xF8, 0x00, 0x00}));

  // Over Bluetooth transport the acknowledgement differs.
  auto bluetooth = request(0x0B, 0x04);
  bluetooth[2] = 0x01;
  EXPECT_EQ(controller.receive(bluetooth).size(), 1U);
  const auto reply = read_reply(controller, 64);
  EXPECT_EQ(reply[4], 0x10U);
  EXPECT_EQ(reply[5], 0x78U);
}

TEST(Switch2ControllerTest, AnswersInformationCommands) {
  switch2::Controller controller {"HEJ7000000042"};

  const auto firmware = transact(controller, request(0x10, 0x01));
  ASSERT_EQ(firmware.size(), 20U);
  EXPECT_EQ(firmware[8 + 3], 0x02U) << "controller type: Pro";

  const auto voltage = transact(controller, request(0x0B, 0x03));
  ASSERT_EQ(voltage.size(), 12U);
  EXPECT_EQ(voltage[8] | (voltage[9] << 8U), 4200);

  EXPECT_EQ(transact(controller, request(0x07, 0x01)).size(), 9U);
  EXPECT_EQ(transact(controller, request(0x11, 0x01)).size(), 12U);
}

TEST(Switch2ControllerTest, SnapshotsReportsWithoutAdvancing) {
  switch2::Controller controller {"HEJ7000000042"};
  lvh::GamepadState state;
  state.buttons.set(lvh::GamepadButton::paddle2);

  const auto pro = controller.report_snapshot(0x09, state);
  const auto unified = controller.report_snapshot(0x05, state);
  ASSERT_TRUE(pro && unified);
  EXPECT_EQ((*pro)[5], 0x08U);
  EXPECT_EQ((*unified)[8], 0x02U);
  EXPECT_FALSE(controller.report_snapshot(0x30, state).has_value());
  EXPECT_EQ(controller.next_report(state, 0)[1], 1U);
}
