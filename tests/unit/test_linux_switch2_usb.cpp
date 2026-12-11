/**
 * @file tests/unit/test_linux_switch2_usb.cpp
 * @brief Linux Switch 2 Pro Controllers over a fake vhci_hcd; nothing is attached to the kernel.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// lib includes
#include <libvirtualhid/libvirtualhid.hpp>

// local includes
#include "fixtures/fixtures.hpp"
#include "fixtures/linux_backend_test_hooks.hpp"
#include "fixtures/usbip_host.hpp"
#include "platform/linux/usbip_device.hpp"
#include "platform/linux/vhci_attach/vhci_attach.h"
#include "shared/switch2_protocol.hpp"

namespace {
  using Bytes = std::vector<std::uint8_t>;
  namespace fs = std::filesystem;

  constexpr int status_stall = -32;
  constexpr int status_unlinked = -104;

  std::uint32_t read_u32(const Bytes &bytes, std::size_t offset) {
    return bytes[offset] | (bytes[offset + 1U] << 8U) | (bytes[offset + 2U] << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
  }

  void write_file(const fs::path &path, const std::string &text) {
    std::ofstream file {path, std::ios::trunc};
    file << text;
  }

  std::string read_file(const fs::path &path) {
    std::ifstream file {path};
    return {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
  }

  // vhci_hcd's status: 8 high-speed then 8 SuperSpeed ports; used ones carry their bus ID.
  std::string vhci_status(const std::map<unsigned, std::string> &used, bool all_used = false) {
    std::string text = "hub port sta spd dev      sockfd local_busid\n";
    for (unsigned port = 0; port < 16U; ++port) {
      const auto *hub = port < 8U ? "hs" : "ss";
      if (const auto it = used.find(port); it != used.end() || all_used) {
        const auto busid = it != used.end() ? it->second : std::string {"0-0"};
        text += std::format("{}  {:04} 006 002 {:08x} {:06} {}\n", hub, port, 0x10001U + port, 3, busid);
      } else {
        text += std::format("{}  {:04} 004 000 00000000 000000 0-0\n", hub, port);
      }
    }
    return text;
  }

  // SDL 3.4's HIDAPI Switch 2 init over the bulk pipe (SDL_hidapi_switch2.c InitUSB).
  const std::vector<Bytes> sdl_init {
    {0x07, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00},
    {0x0c, 0x91, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00, 0x27, 0x00, 0x00, 0x00},
    {0x11, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00},
    {0x0a, 0x91, 0x00, 0x08, 0x00, 0x14, 0x00, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x35, 0x00, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x0c, 0x91, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00, 0x27, 0x00, 0x00, 0x00},
    {0x01, 0x91, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00},
    {0x01, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00},
    {0x08, 0x91, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00},
    {0x03, 0x91, 0x00, 0x0a, 0x00, 0x04, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00},
    {0x03, 0x91, 0x00, 0x0d, 0x00, 0x08, 0x00, 0x00, 0x01, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
  };

  // SDL's HD rumble packet for low/high amplitudes (SDL_hidapi_switch2.c UpdateRumble).
  Bytes sdl_rumble(std::uint16_t low, std::uint16_t high) {
    constexpr std::uint16_t high_frequency = 0x187;
    constexpr std::uint16_t low_frequency = 0x112;
    const auto low_amp = static_cast<std::uint16_t>(low * 29000 / 65535);
    const auto high_amp = static_cast<std::uint16_t>(high * 29000 / 65535);
    Bytes packet(64, 0);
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

  /**
   * @brief Fake vhci_hcd directory, the full Linux backend, and the kernel's end of the connection.
   */
  class LinuxSwitch2UsbTest: public testing::Test {
  protected:
    void SetUp() override {
      static std::atomic_int sequence = 0;
      root_ = fs::temp_directory_path() / std::format("lvh-switch2-test-{}-{}", ::getpid(), sequence++);
      fs::create_directories(root_ / "vhci_hcd.0");
      fs::create_directories(root_ / "usb");
      write_file(root_ / "vhci_hcd.0" / "status", vhci_status({}));
      write_file(root_ / "vhci_hcd.0" / "attach", "");
      vhci_.controller = root_ / "vhci_hcd.0";
      vhci_.usb_devices = root_ / "usb";
      vhci_.write_attach = [this](const lvh::detail::switch2_usb::AttachRequest &request, int kernel_fd) {
        return fake_attach(request, kernel_fd);
      };
      options_.profile = lvh::profiles::switch2_pro();
      options_.profile.linux_phys = "hermes-kms-3";
      options_.metadata.stable_id = "client-1/pad-0";
    }

    void TearDown() override {
      if (gamepad_) {
        static_cast<void>(gamepad_->close());
      }
      gamepad_.reset();
      backend_.reset();
      if (kernel_ >= 0) {
        ::close(kernel_);
      }
      std::error_code error;
      fs::permissions(root_ / "vhci_hcd.0" / "attach", fs::perms::owner_all, error);
      fs::remove_all(root_, error);
    }

    // Plays vhci_hcd's attach: keeps the kernel end and lists the port as used once enumerated.
    int fake_attach(const lvh::detail::switch2_usb::AttachRequest &request, int kernel_fd) {
      requests_.push_back(std::format("{} {} {} {}", request.port, kernel_fd, request.devid, request.speed));
      if (!attach_errors_.empty()) {
        const auto error = attach_errors_.front();
        attach_errors_.pop_front();
        if (error != 0) {
          return error;
        }
      }
      kernel_ = ::dup(kernel_fd);
      const auto port = request.port;
      write_file(root_ / "vhci_hcd.0" / "status", vhci_status({{port, "10-1"}}));
      return 0;
    }

    lvh::detail::BackendGamepadCreationResult create() {
      backend_ = lvh::detail::test::linux_backend_with_vhci(vhci_);
      backend_->set_log_callback([this](lvh::LogLevel level, const std::string &message) {
        std::lock_guard lock {mutex_};
        logs_.emplace_back(level, message);
      });
      return backend_->create_gamepad(7, options_);
    }

    void attach() {
      auto created = create();
      ASSERT_TRUE(created) << created.status.message();
      ASSERT_GE(kernel_, 0);
      gamepad_ = std::move(created.gamepad);
      gamepad_->set_output_callback([this](const lvh::GamepadOutput &output) {
        std::lock_guard lock {mutex_};
        outputs_.push_back(output);
      });
      host_.emplace(kernel_);
    }

    void configure() {
      const auto reply = host_->control(0x00, 0x09, 1, 0, 0);
      ASSERT_TRUE(reply.has_value());
      ASSERT_EQ(reply->status, 0);
    }

    // SDL's SendBulkData + RecvBulkData: 64-byte reads until a short one.
    Bytes command(const Bytes &request, std::size_t reply_size) {
      const auto sent = host_->wait(host_->post(2, false, 0, {}, request));
      EXPECT_TRUE(sent.has_value() && sent->status == 0);
      Bytes reply;
      while (reply.size() < reply_size) {
        const auto want = std::min<std::size_t>(64, reply_size - reply.size());
        const auto chunk = host_->wait(host_->post(2, true, static_cast<std::uint32_t>(want)));
        if (!chunk) {
          break;
        }
        reply.insert(reply.end(), chunk->data.begin(), chunk->data.end());
        if (chunk->data.size() < want) {
          break;
        }
      }
      return reply;
    }

    Bytes read_flash(std::uint32_t address) {
      Bytes request {0x02, 0x91, 0x00, 0x01, 0x00, 0x08, 0x00, 0x00, 0x40, 0, 0, 0, 0, 0, 0, 0};
      for (std::size_t index = 0; index < 4U; ++index) {
        request[12 + index] = static_cast<std::uint8_t>(address >> (8U * index));
      }
      return command(request, 0x50);
    }

    void run_sdl_init() {
      configure();
      for (const auto &request : sdl_init) {
        const auto reply = command(request, 0x40);
        ASSERT_GE(reply.size(), 8U);
        EXPECT_EQ(reply[0], request[0]);
        EXPECT_EQ(reply[1], 0x01);
        EXPECT_EQ(reply[3], request[3]);
      }
    }

    Bytes next_report() {
      const auto reply = host_->wait(host_->post(1, true, 64));
      return reply ? reply->data : Bytes {};
    }

    std::vector<lvh::GamepadOutput> outputs() {
      std::lock_guard lock {mutex_};
      return outputs_;
    }

    bool logged(std::string_view text) {
      std::lock_guard lock {mutex_};
      return std::ranges::any_of(logs_, [text](const auto &entry) {
        return entry.first == lvh::LogLevel::info && entry.second.find(text) != std::string::npos;
      });
    }

    fs::path root_;
    lvh::detail::switch2_usb::VhciHost vhci_;
    lvh::CreateGamepadOptions options_;
    std::deque<int> attach_errors_;
    std::vector<std::string> requests_;
    int kernel_ = -1;
    std::unique_ptr<lvh::detail::Backend> backend_;
    std::unique_ptr<lvh::detail::BackendGamepad> gamepad_;
    std::optional<lvh::test::UsbipHost> host_;
    std::mutex mutex_;
    std::vector<lvh::GamepadOutput> outputs_;
    std::vector<std::pair<lvh::LogLevel, std::string>> logs_;
  };
}  // namespace

TEST_F(LinuxSwitch2UsbTest, ReportsVirtualUsbWhenAttachIsWritable) {
  backend_ = lvh::detail::test::linux_backend_with_vhci(vhci_);
  EXPECT_TRUE(backend_->implements_virtual_usb());
  EXPECT_TRUE(backend_->capabilities().supports_virtual_usb);

  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores file modes";
  }
  fs::permissions(root_ / "vhci_hcd.0" / "attach", fs::perms::owner_read);
  EXPECT_FALSE(lvh::detail::test::linux_backend_with_vhci(vhci_)->capabilities().supports_virtual_usb);
}

TEST_F(LinuxSwitch2UsbTest, AttachesToTheFirstFreeHighSpeedPortAtFullSpeed) {
  write_file(root_ / "vhci_hcd.0" / "status", vhci_status({{0, "9-1"}, {1, "9-2"}}));
  attach();
  ASSERT_EQ(requests_.size(), 1U);
  unsigned port = 0;
  int fd = 0;
  unsigned devid = 0;
  unsigned speed = 0;
  ASSERT_EQ(std::sscanf(requests_[0].c_str(), "%u %d %u %u", &port, &fd, &devid, &speed), 4);
  EXPECT_EQ(port, 2U);
  EXPECT_GT(fd, 2);
  EXPECT_EQ(devid, 0x10003U);
  EXPECT_EQ(speed, 2U);
}

TEST_F(LinuxSwitch2UsbTest, EnumeratesAsTheWiredController) {
  attach();

  const auto device = host_->control(0x80, 0x06, 0x0100, 0, 18);
  ASSERT_TRUE(device.has_value());
  EXPECT_EQ(device->data, (Bytes {18, 1, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 0x7E, 0x05, 0x69, 0x20, 0x00, 0x02, 1, 2, 3, 1}));

  const auto head = host_->control(0x80, 0x06, 0x0200, 0, 9);
  ASSERT_TRUE(head.has_value());
  const auto total = static_cast<std::uint16_t>(head->data[2] | (head->data[3] << 8U));
  const auto config = host_->control(0x80, 0x06, 0x0200, 0, total);
  ASSERT_TRUE(config.has_value());
  ASSERT_EQ(config->data.size(), total);
  EXPECT_EQ(config->data[4], 2U) << "two interfaces";
  std::vector<std::uint8_t> endpoints;
  for (std::size_t offset = 0; offset < config->data.size(); offset += config->data[offset]) {
    if (config->data[offset + 1U] == 0x05) {
      endpoints.push_back(config->data[offset + 2U]);
    }
  }
  EXPECT_EQ(endpoints, (Bytes {0x81, 0x01, 0x02, 0x82}));

  const auto language = host_->control(0x80, 0x06, 0x0300, 0, 255);
  EXPECT_EQ(language->data, (Bytes {4, 3, 0x09, 0x04}));
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0301, 0x0409, 255)->data, lvh::detail::usbip::string_descriptor("Nintendo"));
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0302, 0x0409, 255)->data, lvh::detail::usbip::string_descriptor("Switch 2 Pro Controller"));
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0303, 0x0409, 255)->data, lvh::detail::usbip::string_descriptor("hermes-kms-3"));
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0304, 0x0409, 255)->status, status_stall);
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0600, 0, 10)->status, status_stall) << "full speed: no device qualifier";

  configure();
  EXPECT_EQ(host_->control(0x80, 0x08, 0, 0, 1)->data, (Bytes {1}));
  EXPECT_EQ(host_->control(0x80, 0x00, 0, 0, 2)->data, (Bytes {1, 0}));
  EXPECT_EQ(host_->control(0x81, 0x06, 0x2200, 0, 255)->data, lvh::profiles::switch2_pro().report_descriptor);
  EXPECT_EQ(host_->control(0x81, 0x06, 0x2100, 0, 9)->data, (Bytes {9, 0x21, 0x11, 0x01, 0, 1, 0x22, 97, 0}));
  EXPECT_EQ(host_->control(0x21, 0x0A, 0, 0, 0)->status, 0) << "SET_IDLE";
  EXPECT_EQ(host_->control(0x21, 0x0B, 1, 0, 0)->status, 0) << "SET_PROTOCOL";
  EXPECT_EQ(host_->control(0xA1, 0x03, 0, 0, 1)->data, (Bytes {1}));
  EXPECT_EQ(host_->control(0x01, 0x0B, 0, 1, 0)->status, 0) << "SET_INTERFACE";
  EXPECT_EQ(host_->control(0x02, 0x01, 0, 0x81, 0)->status, 0) << "CLEAR_FEATURE halt";
  const auto snapshot = host_->control(0xA1, 0x01, 0x0109, 0, 64);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->data.size(), 64U);
  EXPECT_EQ(snapshot->data[0], 0x09);
}

TEST_F(LinuxSwitch2UsbTest, UsesZeroZeroAsSerialWithoutAPhysicalIdentity) {
  options_.profile.linux_phys.clear();
  attach();
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0303, 0x0409, 255)->data, (Bytes {6, 3, '0', 0, '0', 0}));
}

TEST_F(LinuxSwitch2UsbTest, RunsSdlsInitAndStreamsAt250Hz) {
  attach();
  configure();

  const auto identity = read_flash(0x13000);
  ASSERT_EQ(identity.size(), 0x50U);
  const std::string serial(reinterpret_cast<const char *>(&identity[0x12]), 14);
  EXPECT_EQ(serial, lvh::detail::switch2::flash_serial("client-1/pad-0", 7));
  EXPECT_TRUE(serial.starts_with("HEJ7"));

  run_sdl_init();
  lvh::GamepadState state;
  state.buttons.set(lvh::GamepadButton::paddle1);
  state.buttons.set(lvh::GamepadButton::misc1);
  state.left_stick = {.x = 1.0F, .y = 0.0F};
  state.gyroscope = lvh::Vector3 {.x = 0.0F, .y = 90.0F, .z = 0.0F};
  ASSERT_TRUE(gamepad_->submit(state, {}).ok());

  std::uint32_t first = 0;
  Bytes report;
  for (int index = 0; index < 106; ++index) {
    report = next_report();
    ASSERT_EQ(report.size(), 64U);
    if (index == 5) {
      first = read_u32(report, 0x2B);
    }
  }
  EXPECT_EQ(report[0], 0x05) << "SDL selects report 0x05";
  EXPECT_EQ(report[8] & 0x03, 0x01) << "GR only";
  EXPECT_NE(report[6] & 0x20, 0) << "Capture";
  EXPECT_EQ(report[11] | ((report[12] & 0x0F) << 8U), 4095);

  // SDL averages 100 reports and expects 4 ms apart: coefficient 1000 per microsecond, within 10 %.
  const auto coefficient = 1000ULL * (read_u32(report, 0x2B) - first) / (100 * 4);
  EXPECT_GE(coefficient, 900000U);
  EXPECT_LT(coefficient, 1100000U);
  const auto gyro = static_cast<std::int16_t>(report[0x3B] | (report[0x3C] << 8U));
  EXPECT_NEAR(gyro * 34.8F / 32767.0F, 90.0F * std::numbers::pi_v<float> / 180.0F, 0.01F);

  state.buttons.clear();
  state.buttons.set(lvh::GamepadButton::paddle2);
  ASSERT_TRUE(gamepad_->submit(state, {}).ok());
  EXPECT_EQ(next_report()[8] & 0x03, 0x02) << "GL only";
}

TEST_F(LinuxSwitch2UsbTest, SendsNoReportsBeforeTheHostStartsThem) {
  attach();
  configure();
  host_->post(1, true, 64);
  EXPECT_FALSE(host_->next(std::chrono::milliseconds {40}).has_value());
}

TEST_F(LinuxSwitch2UsbTest, DeliversRumbleAndPlayerLeds) {
  attach();
  run_sdl_init();

  ASSERT_EQ(host_->wait(host_->post(1, false, 0, {}, sdl_rumble(0xFFFF, 0x8000)))->status, 0);
  ASSERT_EQ(host_->wait(host_->post(1, false, 0, {}, sdl_rumble(0xFFFF, 0x8000)))->status, 0);
  const auto set_report = host_->control(0x21, 0x09, 0x0202, 0, 64, sdl_rumble(0, 0));
  ASSERT_EQ(set_report->status, 0);
  const auto leds = command({0x09, 0x91, 0x00, 0x07, 0x00, 0x08, 0x00, 0x00, 0x03, 0, 0, 0, 0, 0, 0, 0}, 8);
  EXPECT_EQ(leds.size(), 8U);

  const auto received = outputs();
  ASSERT_EQ(received.size(), 3U) << "a repeated rumble is delivered once";
  EXPECT_EQ(received[0].kind, lvh::GamepadOutputKind::rumble);
  EXPECT_GT(received[0].low_frequency_rumble, 64000U);
  EXPECT_NEAR(received[0].high_frequency_rumble, 32768, 1500);
  EXPECT_EQ(received[1].kind, lvh::GamepadOutputKind::rumble);
  EXPECT_EQ(received[1].low_frequency_rumble, 0U);
  EXPECT_EQ(received[2].kind, lvh::GamepadOutputKind::player_leds);
  EXPECT_EQ(received[2].player_leds, (std::array<bool, 4> {true, true, false, false}));
}

TEST_F(LinuxSwitch2UsbTest, NeverCompletesAnUnlinkedTransfer) {
  attach();
  configure();
  const auto pending = host_->post(2, true, 64);
  const auto unlink = host_->wait(host_->unlink(pending));
  ASSERT_TRUE(unlink.has_value());
  EXPECT_EQ(unlink->command, 4U);
  EXPECT_EQ(unlink->status, status_unlinked);

  const auto reply = command(sdl_init[0], 0x40);
  ASSERT_GE(reply.size(), 8U);
  EXPECT_EQ(reply[0], 0x07);
  EXPECT_FALSE(host_->take(pending).has_value());
}

TEST_F(LinuxSwitch2UsbTest, LogsUnknownCommandsAndStalledClassRequests) {
  attach();
  configure();
  const auto reply = command({0x55, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}, 0x40);
  ASSERT_GE(reply.size(), 8U);
  EXPECT_EQ(reply[0], 0x55);
  EXPECT_EQ(host_->control(0xC0, 0x42, 0, 0, 4)->status, status_stall);
  EXPECT_EQ(host_->control(0x80, 0x06, 0x0600, 0, 10)->status, status_stall);

  EXPECT_TRUE(logged("unknown command 55/01"));
  EXPECT_TRUE(logged("stalled control request c0/42"));
  EXPECT_FALSE(logged("stalled control request 80/06")) << "standard requests stall silently";
  EXPECT_TRUE(logged("attached Switch 2 Pro Controller hermes-kms-3 to vhci_hcd port 0"));
}

TEST_F(LinuxSwitch2UsbTest, ListsTheUsbDeviceAndItsKernelChildren) {
  const auto device = root_ / "usb" / "10-1";
  const auto hid = device / "10-1:1.0" / "0003:057E:2069.0001";
  fs::create_directories(hid / "hidraw" / "hidraw7");
  fs::create_directories(hid / "input" / "input42" / "event21");
  fs::create_directories(hid / "input" / "input42" / "js3");
  fs::create_directories(device / "power");
  write_file(device / "busnum", "10\n");
  write_file(device / "devnum", "2\n");
  attach();

  const auto nodes = gamepad_->device_nodes();
  const auto has = [&nodes](lvh::DeviceNodeKind kind, const std::string &path) {
    return std::ranges::any_of(nodes, [&](const lvh::DeviceNode &node) {
      return node.kind == kind && node.path == path;
    });
  };
  EXPECT_TRUE(has(lvh::DeviceNodeKind::usb_device, "/dev/bus/usb/010/002"));
  EXPECT_TRUE(has(lvh::DeviceNodeKind::sysfs, fs::canonical(device).string()));
  EXPECT_TRUE(has(lvh::DeviceNodeKind::hidraw, "/dev/hidraw7"));
  EXPECT_TRUE(has(lvh::DeviceNodeKind::input_event, "/dev/input/event21"));
  EXPECT_TRUE(has(lvh::DeviceNodeKind::joystick, "/dev/input/js3"));
  EXPECT_EQ(nodes.size(), 8U);

  write_file(root_ / "vhci_hcd.0" / "status", vhci_status({{0, "0-0"}}));
  EXPECT_TRUE(gamepad_->device_nodes().empty()) << "not enumerated yet";
}

TEST_F(LinuxSwitch2UsbTest, CloseDetachesTheDevice) {
  attach();
  ASSERT_TRUE(gamepad_->close().ok());
  std::array<std::uint8_t, 1> byte {};
  EXPECT_EQ(::recv(kernel_, byte.data(), byte.size(), 0), 0) << "the kernel sees the connection end";
  EXPECT_EQ(gamepad_->submit({}, {}).code(), lvh::ErrorCode::device_closed);
  EXPECT_TRUE(gamepad_->device_nodes().empty());
  EXPECT_TRUE(gamepad_->close().ok());
}

TEST_F(LinuxSwitch2UsbTest, FailsSubmitsOnceTheHostDetaches) {
  attach();
  host_.reset();
  ::close(kernel_);
  kernel_ = -1;
  auto status = lvh::OperationStatus::success();
  for (int attempt = 0; attempt < 200 && status.ok(); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
    status = gamepad_->submit({}, {});
  }
  EXPECT_EQ(status.code(), lvh::ErrorCode::backend_failure);
  EXPECT_NE(status.message().find("detached"), std::string::npos);
}

TEST_F(LinuxSwitch2UsbTest, RetriesTheNextPortWhenOneIsTaken) {
  attach_errors_ = {EBUSY, 0};
  attach();
  ASSERT_EQ(requests_.size(), 2U);
  EXPECT_TRUE(requests_[0].starts_with("0 "));
  EXPECT_TRUE(requests_[1].starts_with("1 "));
}

TEST_F(LinuxSwitch2UsbTest, RefusesWhenEveryPortIsTaken) {
  attach_errors_ = {EBUSY, EBUSY, EBUSY, EBUSY, EBUSY, EBUSY, EBUSY, EBUSY};
  const auto created = create();
  EXPECT_EQ(created.status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  EXPECT_EQ(requests_.size(), 8U) << "SuperSpeed ports are skipped";

  write_file(root_ / "vhci_hcd.0" / "status", vhci_status({}, true));
  requests_.clear();
  const auto full = create();
  EXPECT_EQ(full.status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  EXPECT_NE(full.status.message().find("no free"), std::string::npos);
  EXPECT_TRUE(requests_.empty());
}

TEST_F(LinuxSwitch2UsbTest, MapsAttachFailures) {
  attach_errors_ = {EACCES};
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  attach_errors_ = {EINVAL};
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::backend_failure);

  vhci_.controller = root_ / "missing";
  const auto missing = create();
  EXPECT_EQ(missing.status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  EXPECT_NE(missing.status.message().find("modprobe vhci-hcd"), std::string::npos);
}

TEST_F(LinuxSwitch2UsbTest, WritesTheAttachFileByDefault) {
  vhci_.write_attach = nullptr;
  auto created = create();
  ASSERT_TRUE(created) << created.status.message();
  unsigned port = 9;
  int fd = 0;
  EXPECT_EQ(std::sscanf(read_file(root_ / "vhci_hcd.0" / "attach").c_str(), "%u %d", &port, &fd), 2);
  EXPECT_EQ(port, 0U);
  EXPECT_TRUE(created.gamepad->close().ok());

  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores file modes";
  }
  fs::permissions(root_ / "vhci_hcd.0" / "attach", fs::perms::owner_read);
  const auto denied = create();
  EXPECT_EQ(denied.status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  EXPECT_NE(denied.status.message().find("no permission"), std::string::npos);
}

TEST_F(LinuxSwitch2UsbTest, RejectsBadSerialsAndInputEventsBeforeAttaching) {
  options_.profile.linux_phys = "seat\n1";
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::invalid_argument);
  options_.profile.linux_phys = std::string(127, 'a');
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::invalid_argument);
  options_.profile.linux_phys = std::string(126, 'a');
  options_.prefer_input_events = true;
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::unsupported_profile);
  EXPECT_TRUE(requests_.empty());
}

TEST_F(LinuxSwitch2UsbTest, CarriesTwoPaddles) {
  options_.profile.capabilities.rear_paddle_count = 4;
  auto created = create();
  ASSERT_TRUE(created) << created.status.message();
  EXPECT_EQ(created.rear_paddle_count, 2U);
  EXPECT_TRUE(created.gamepad->close().ok());
}

namespace {
  /**
   * @brief Attach through the fake helper: vhci's attach read-only, the helper's own attach file writable.
   */
  class LinuxSwitch2HelperTest: public LinuxSwitch2UsbTest {
  protected:
    void SetUp() override {
      LinuxSwitch2UsbTest::SetUp();
      if (::geteuid() == 0) {
        GTEST_SKIP() << "root ignores file modes";
      }
      fs::create_directories(root_ / "helper");
      helper_ = root_ / "helper" / "lvh-vhci-attach";
      fs::copy_file(LIBVIRTUALHID_TEST_FAKE_VHCI_ATTACH_PATH, helper_);
      fs::permissions(helper_, fs::perms::owner_all);
      write_file(root_ / "helper" / "attach", "");
      fs::permissions(root_ / "vhci_hcd.0" / "attach", fs::perms::owner_read);
      vhci_.write_attach = nullptr;
      vhci_.helper = helper_;
      vhci_.uhid = "/dev/null";
    }

    std::string helper_request() const {
      return read_file(root_ / "helper" / "attach");
    }

    void exit_codes(const std::string &codes) const {
      write_file(root_ / "helper" / "exit-codes", codes);
    }

    fs::path helper_;
  };
}  // namespace

TEST_F(LinuxSwitch2HelperTest, AttachesThroughTheHelperWhenAttachIsReadOnly) {
  auto created = create();
  ASSERT_TRUE(created) << created.status.message();
  EXPECT_TRUE(backend_->capabilities().supports_virtual_usb);
  EXPECT_EQ(helper_request(), "0 3 65537 2") << "the helper sees the socket as fd 3";
  EXPECT_EQ(read_file(root_ / "vhci_hcd.0" / "attach"), "");
  EXPECT_TRUE(created.gamepad->close().ok());
}

TEST_F(LinuxSwitch2HelperTest, MovesToTheNextPortWhenTheHelperFindsItBusy) {
  exit_codes("16\n");
  auto created = create();
  ASSERT_TRUE(created) << created.status.message();
  EXPECT_EQ(helper_request(), "1 3 65538 2");
  EXPECT_TRUE(created.gamepad->close().ok());
}

TEST_F(LinuxSwitch2HelperTest, MapsHelperRefusals) {
  exit_codes("13\n");
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::virtual_usb_unavailable) << "helper not setgid: EACCES";
  exit_codes(std::format("{}\n", LVH_VHCI_ATTACH_EXIT_UHID));
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  exit_codes(std::format("{}\n", LVH_VHCI_ATTACH_EXIT_USAGE));
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::backend_failure);
  exit_codes("250\n");
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::backend_failure);
  EXPECT_EQ(helper_request(), "");

  vhci_.uhid = root_ / "no-uhid";
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::virtual_usb_unavailable);
  vhci_.uhid = "/dev/null";
  vhci_.helper = root_ / "helper" / "missing";
  EXPECT_EQ(create().status.code(), lvh::ErrorCode::virtual_usb_unavailable);
}

TEST_F(LinuxSwitch2HelperTest, OffersVirtualUsbOnlyWithAUsableHelper) {
  EXPECT_TRUE(lvh::detail::switch2_usb::can_attach(vhci_));

  auto without = vhci_;
  without.helper.clear();
  EXPECT_FALSE(lvh::detail::switch2_usb::can_attach(without));
  auto no_uhid = vhci_;
  no_uhid.uhid = root_ / "no-uhid";
  EXPECT_FALSE(lvh::detail::switch2_usb::can_attach(no_uhid));
  auto no_controller = vhci_;
  no_controller.controller = root_ / "missing";
  EXPECT_FALSE(lvh::detail::switch2_usb::can_attach(no_controller));
  fs::permissions(helper_, fs::perms::owner_read | fs::perms::owner_write);
  EXPECT_FALSE(lvh::detail::switch2_usb::can_attach(vhci_)) << "not executable";
}

TEST_F(LinuxSwitch2HelperTest, TakesTheHelperFromRuntimeOptions) {
  auto without = vhci_;
  without.helper.clear();
  auto backend = lvh::detail::test::linux_backend_with_vhci(without);
  EXPECT_FALSE(backend->capabilities().supports_virtual_usb);

  lvh::RuntimeOptions options;
  options.vhci_attach_helper = helper_.string();
  backend->apply_options(options);
  EXPECT_TRUE(backend->capabilities().supports_virtual_usb);
  auto created = backend->create_gamepad(1, options_);
  ASSERT_TRUE(created) << created.status.message();
  EXPECT_EQ(helper_request(), "0 3 65537 2");
  EXPECT_TRUE(created.gamepad->close().ok());
}

TEST(Switch2SerialTest, DerivesStableFlashSerials) {
  namespace switch2 = lvh::detail::switch2;
  const auto serial = switch2::flash_serial("client-1/pad-0", 1);
  EXPECT_EQ(serial.size(), 14U);
  EXPECT_TRUE(serial.starts_with("HEJ7"));
  EXPECT_TRUE(std::ranges::all_of(serial.substr(4), [](char character) {
    return character >= '0' && character <= '9';
  }));
  EXPECT_EQ(serial, switch2::flash_serial("client-1/pad-0", 2));
  EXPECT_NE(serial, switch2::flash_serial("client-1/pad-1", 1));
  EXPECT_EQ(switch2::flash_serial("", 3), switch2::flash_serial("", 3));
  EXPECT_NE(switch2::flash_serial("", 3), switch2::flash_serial("", 4));

  EXPECT_TRUE(switch2::valid_usb_serial(""));
  EXPECT_TRUE(switch2::valid_usb_serial("ares-detached-1 ~"));
  EXPECT_FALSE(switch2::valid_usb_serial("caf\xC3\xA9"));
  EXPECT_FALSE(switch2::valid_usb_serial(std::string(127, 'x')));
}
