/**
 * @file src/platform/linux/switch2_usb_gamepad.cpp
 * @brief Switch 2 Pro Controllers attached to the host through vhci_hcd (USB/IP).
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

// local includes
#include "platform/linux/switch2_usb_gamepad.hpp"
#include "platform/linux/usbip_device.hpp"
#include "platform/linux/vhci_attach/vhci_attach.h"
#include "shared/switch2_protocol.hpp"

namespace lvh::detail::switch2_usb {
  namespace {

    using Bytes = std::vector<std::uint8_t>;

    constexpr std::uint8_t interrupt_endpoint = 1;
    constexpr std::uint8_t bulk_endpoint = 2;
    constexpr unsigned port_free = 4;  // VDEV_ST_NULL
    constexpr unsigned speed_full = 2;  // USB_SPEED_FULL: bInterval 4 = 4 ms, as SDL's IMU timing expects

    constexpr std::uint8_t request_get_status = 0x00;
    constexpr std::uint8_t request_clear_feature = 0x01;
    constexpr std::uint8_t request_set_feature = 0x03;
    constexpr std::uint8_t request_get_descriptor = 0x06;
    constexpr std::uint8_t request_get_configuration = 0x08;
    constexpr std::uint8_t request_set_configuration = 0x09;
    constexpr std::uint8_t request_get_interface = 0x0A;
    constexpr std::uint8_t request_set_interface = 0x0B;
    constexpr std::uint8_t hid_get_report = 0x01;
    constexpr std::uint8_t hid_get_idle = 0x02;
    constexpr std::uint8_t hid_get_protocol = 0x03;
    constexpr std::uint8_t hid_set_report = 0x09;
    constexpr std::uint8_t hid_set_idle = 0x0A;
    constexpr std::uint8_t hid_set_protocol = 0x0B;
    constexpr std::uint8_t descriptor_device = 0x01;
    constexpr std::uint8_t descriptor_configuration = 0x02;
    constexpr std::uint8_t descriptor_string = 0x03;
    constexpr std::uint8_t descriptor_hid = 0x21;
    constexpr std::uint8_t descriptor_report = 0x22;
    constexpr std::uint8_t report_type_input = 0x01;
    constexpr std::uint8_t report_type_output = 0x02;

    void put_u16(Bytes &bytes, std::size_t offset, std::uint16_t value) {
      bytes[offset] = static_cast<std::uint8_t>(value & 0xFFU);
      bytes[offset + 1U] = static_cast<std::uint8_t>(value >> 8U);
    }

    std::string errno_message(int error) {
      return std::error_code(error, std::generic_category()).message();
    }

    std::optional<std::string> read_text(const std::filesystem::path &path) {
      std::ifstream file {path};
      if (!file) {
        return std::nullopt;
      }
      std::ostringstream text;
      text << file.rdbuf();
      return text.str();
    }

    /**
     * @brief One port line of vhci_hcd's `status`: `hub port sta spd dev sockfd local_busid`.
     */
    struct PortStatus {
      std::string hub;
      unsigned port = 0;
      unsigned state = 0;
      std::string busid;
    };

    std::vector<PortStatus> read_ports(const std::string &status) {
      std::vector<PortStatus> ports;
      std::istringstream lines {status};
      std::string line;
      while (std::getline(lines, line)) {
        std::istringstream fields {line};
        PortStatus port;
        std::string speed;
        std::string device;
        std::string sockfd;
        if (fields >> port.hub >> port.port >> port.state >> speed >> device >> sockfd >> port.busid) {
          ports.push_back(std::move(port));
        }
      }
      return ports;
    }

    std::string request_text(const AttachRequest &request, int fd) {
      return std::format("{} {} {} {}", request.port, fd, request.devid, request.speed);
    }

    int write_attach_file(const VhciHost &host, std::string_view request) {
      const auto path = host.controller / "attach";
      const auto fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
      if (fd < 0) {
        return errno;
      }
      const auto written = ::write(fd, request.data(), request.size());
      const auto error = written == static_cast<ssize_t>(request.size()) ? 0 : (written < 0 ? errno : EIO);
      ::close(fd);
      return error;
    }

    // The helper's exit status: 0, an errno, or a refusal of the request.
    int helper_error(int status) {
      if (!WIFEXITED(status)) {
        return EIO;
      }
      const auto code = WEXITSTATUS(status);
      if (code == LVH_VHCI_ATTACH_EXIT_UHID) {
        return EACCES;
      }
      if (code == LVH_VHCI_ATTACH_EXIT_USAGE || code == LVH_VHCI_ATTACH_EXIT_SOCKET) {
        return EINVAL;
      }
      return code < LVH_VHCI_ATTACH_EXIT_USAGE ? code : EIO;
    }

    /**
     * @brief Attach through the setgid helper: socket on fd 3, a read-write /dev/uhid on fd 4.
     */
    int run_helper(const VhciHost &host, const AttachRequest &request, int kernel_fd) {
      const auto uhid = ::open(host.uhid.c_str(), O_RDWR | O_CLOEXEC);
      if (uhid < 0) {
        return errno;
      }
      // Copies above fd 4: the child's dup2 onto 3 and 4 then never meets a source already there.
      const auto socket_copy = ::fcntl(kernel_fd, F_DUPFD_CLOEXEC, LVH_VHCI_ATTACH_UHID_FD + 1);
      const auto uhid_copy = ::fcntl(uhid, F_DUPFD_CLOEXEC, LVH_VHCI_ATTACH_UHID_FD + 1);
      ::close(uhid);
      auto error = socket_copy < 0 || uhid_copy < 0 ? EMFILE : 0;

      posix_spawn_file_actions_t actions;
      if (error == 0) {
        error = ::posix_spawn_file_actions_init(&actions);
      }
      if (error == 0) {
        ::posix_spawn_file_actions_adddup2(&actions, socket_copy, LVH_VHCI_ATTACH_SOCKET_FD);
        ::posix_spawn_file_actions_adddup2(&actions, uhid_copy, LVH_VHCI_ATTACH_UHID_FD);
#if defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 34)
        ::posix_spawn_file_actions_addclosefrom_np(&actions, LVH_VHCI_ATTACH_UHID_FD + 1);
#endif
        auto program = host.helper.string();
        auto port = std::to_string(request.port);
        auto devid = std::to_string(request.devid);
        auto speed = std::to_string(request.speed);
        std::array<char *, 5> arguments {program.data(), port.data(), devid.data(), speed.data(), nullptr};
        std::array<char *, 1> environment {nullptr};
        pid_t child = 0;
        error = ::posix_spawn(&child, program.c_str(), &actions, nullptr, arguments.data(), environment.data());
        ::posix_spawn_file_actions_destroy(&actions);
        if (error == 0) {
          int status = 0;
          while (::waitpid(child, &status, 0) < 0) {
            if (errno != EINTR) {
              status = -1;
              break;
            }
          }
          error = status < 0 ? EIO : helper_error(status);
        }
      }
      for (const auto fd : {socket_copy, uhid_copy}) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
      return error;
    }

    int write_attach(const VhciHost &host, const AttachRequest &request, int kernel_fd) {
      if (host.write_attach) {
        return host.write_attach(request, kernel_fd);
      }
      const auto error = write_attach_file(host, request_text(request, kernel_fd));
      if ((error == EACCES || error == EPERM) && !host.helper.empty()) {
        return run_helper(host, request, kernel_fd);
      }
      return error;
    }

    /**
     * @brief Attach @p kernel_fd to the first free high-speed port.
     *
     * @return The port, or why the host refused.
     */
    std::pair<std::optional<unsigned>, OperationStatus> attach(const VhciHost &host, int kernel_fd) {
      using enum ErrorCode;

      const auto status = read_text(host.controller / "status");
      if (!status) {
        return {
          std::nullopt,
          OperationStatus::failure(virtual_usb_unavailable, std::format("vhci_hcd is not loaded ({} is missing): modprobe vhci-hcd", host.controller.string())),
        };
      }
      for (const auto &port : read_ports(*status)) {
        if (port.hub != "hs" || port.state != port_free) {
          continue;
        }
        const AttachRequest request {.port = port.port, .devid = (1U << 16U) | (port.port + 1U), .speed = speed_full};
        const auto error = write_attach(host, request, kernel_fd);
        if (error == 0) {
          return {port.port, OperationStatus::success()};
        }
        if (error == EBUSY) {
          continue;  // another process took the port first
        }
        const auto target = (host.controller / "attach").string();
        if (error == EACCES || error == EPERM || error == EROFS) {
          return {std::nullopt, OperationStatus::failure(virtual_usb_unavailable, std::format("no permission to write {}: {}", target, errno_message(error)))};
        }
        if (error == ENOENT || error == ENODEV) {
          return {std::nullopt, OperationStatus::failure(virtual_usb_unavailable, std::format("{} is unavailable: {}", target, errno_message(error)))};
        }
        return {std::nullopt, OperationStatus::failure(backend_failure, std::format("vhci_hcd refused the attach: {}", errno_message(error)))};
      }
      return {std::nullopt, OperationStatus::failure(virtual_usb_unavailable, "vhci_hcd has no free high-speed port")};
    }

    /** @brief Accept only the numbered node names created by the kernel. */
    bool numbered(std::string_view name, std::string_view prefix) {
      return name.size() > prefix.size() && name.starts_with(prefix) &&
             name.substr(prefix.size()).find_first_not_of("0123456789") == std::string_view::npos;
    }

    /**
     * @brief Wired Switch 2 Pro Controller served over one USB/IP connection.
     */
    class Switch2UsbGamepad final: public BackendGamepad, private usbip::Function {
    public:
      Switch2UsbGamepad(const CreateGamepadOptions &options, std::string flash_serial, VhciHost host, LogCallback log):
          profile_ {options.profile},
          usb_serial_ {options.profile.linux_phys.empty() ? "00" : options.profile.linux_phys},
          host_ {std::move(host)},
          log_ {std::move(log)},
          controller_ {flash_serial} {}

      Switch2UsbGamepad(const Switch2UsbGamepad &) = delete;
      Switch2UsbGamepad &operator=(const Switch2UsbGamepad &) = delete;
      Switch2UsbGamepad(Switch2UsbGamepad &&) noexcept = delete;
      Switch2UsbGamepad &operator=(Switch2UsbGamepad &&) noexcept = delete;

      ~Switch2UsbGamepad() override {
        static_cast<void>(close());
      }

      OperationStatus start() {
        using enum ErrorCode;

        std::array<int, 2> sockets {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) != 0) {
          return OperationStatus::failure(backend_failure, "failed to create the USB/IP socket: " + errno_message(errno));
        }
        socket_ = sockets[0];
        timer_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        wake_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (timer_ < 0 || wake_ < 0) {
          ::close(sockets[1]);
          return OperationStatus::failure(backend_failure, "failed to create the report timer: " + errno_message(errno));
        }

        auto [port, status] = attach(host_, sockets[1]);
        // The kernel holds its own reference: our end closing (close() or a crash) detaches the device.
        ::close(sockets[1]);
        if (!port) {
          return status;
        }
        port_ = *port;

        constexpr auto interval_ns = std::chrono::nanoseconds {switch2::report_interval}.count();
        itimerspec period {};
        period.it_interval.tv_nsec = interval_ns;
        period.it_value.tv_nsec = interval_ns;
        ::timerfd_settime(timer_, 0, &period, nullptr);
        open_ = true;
        thread_ = std::thread {[this] {
          serve();
        }};
        emit(LogLevel::info, std::format("attached Switch 2 Pro Controller {} to vhci_hcd port {}", usb_serial_, port_));
        return OperationStatus::success();
      }

      OperationStatus submit(const GamepadState &state, const std::vector<std::uint8_t> & /*report*/) override {
        if (!open_) {
          return OperationStatus::failure(ErrorCode::device_closed, "Switch 2 Pro Controller is closed");
        }
        std::lock_guard lock {state_mutex_};
        if (!failure_.empty()) {
          return OperationStatus::failure(ErrorCode::backend_failure, "the host detached the virtual USB device: " + failure_);
        }
        state_ = state;
        return OperationStatus::success();
      }

      void set_output_callback(OutputCallback callback) override {
        std::lock_guard lock {callback_mutex_};
        output_callback_ = std::move(callback);
      }

      /**
       * @brief List the USB device node, its sysfs path and its current hidraw/event/js children.
       */
      std::vector<DeviceNode> device_nodes() const override {
        std::vector<DeviceNode> nodes;
        if (!open_) {
          return nodes;
        }
        const auto status = read_text(host_.controller / "status");
        const auto ports = status ? read_ports(*status) : std::vector<PortStatus> {};
        const auto it = std::ranges::find_if(ports, [this](const PortStatus &port) {
          return port.hub == "hs" && port.port == port_;
        });
        if (it == ports.end() || it->busid == "0-0") {
          return nodes;  // not enumerated yet
        }
        std::error_code error;
        const auto device = std::filesystem::canonical(host_.usb_devices / it->busid, error);
        unsigned bus = 0;
        unsigned address = 0;
        const auto busnum = read_text(device / "busnum");
        const auto devnum = read_text(device / "devnum");
        if (error || !busnum || !devnum || std::sscanf(busnum->c_str(), "%u", &bus) != 1 || std::sscanf(devnum->c_str(), "%u", &address) != 1) {
          return nodes;
        }
        nodes.push_back({.kind = DeviceNodeKind::usb_device, .path = std::format("/dev/bus/usb/{:03}/{:03}", bus, address)});
        nodes.push_back({.kind = DeviceNodeKind::sysfs, .path = device.string()});

        for (std::filesystem::recursive_directory_iterator walk {device, error}, end; !error && walk != end; walk.increment(error)) {
          std::error_code entry_error;
          if (walk->is_symlink(entry_error) || !walk->is_directory(entry_error)) {
            continue;
          }
          const auto name = walk->path().filename().string();
          const auto parent = walk->path().parent_path().filename().string();
          std::optional<DeviceNode> node;
          if (numbered(name, "hidraw") && parent == "hidraw") {
            node = DeviceNode {.kind = DeviceNodeKind::hidraw, .path = "/dev/" + name};
          } else if (numbered(name, "event") && numbered(parent, "input")) {
            node = DeviceNode {.kind = DeviceNodeKind::input_event, .path = "/dev/input/" + name};
          } else if (numbered(name, "js") && numbered(parent, "input")) {
            node = DeviceNode {.kind = DeviceNodeKind::joystick, .path = "/dev/input/" + name};
          }
          if (node) {
            nodes.push_back(*node);
            nodes.push_back({.kind = DeviceNodeKind::sysfs, .path = walk->path().string()});
          }
        }
        return nodes;
      }

      OperationStatus close() override {
        if (open_.exchange(false)) {
          static_cast<void>(::eventfd_write(wake_, 1));
          if (thread_.joinable()) {
            thread_.join();
          }
        }
        for (auto *fd : {&socket_, &timer_, &wake_}) {
          if (*fd >= 0) {
            ::close(*fd);
            *fd = -1;
          }
        }
        return OperationStatus::success();
      }

    private:
      void serve() {
        usbip::DeviceServer server {socket_, *this};
        std::array<pollfd, 3> watched {{
          {.fd = socket_, .events = POLLIN, .revents = 0},
          {.fd = timer_, .events = POLLIN, .revents = 0},
          {.fd = wake_, .events = POLLIN, .revents = 0},
        }};
        for (;;) {
          if (::poll(watched.data(), watched.size(), -1) < 0) {
            if (errno == EINTR) {
              continue;
            }
            disconnect("poll failed: " + errno_message(errno));
            return;
          }
          if (watched[2].revents != 0) {
            return;
          }
          if (watched[0].revents != 0 && (!server.receive() || !server.service())) {
            disconnect(server.failure());
            return;
          }
          if ((watched[1].revents & POLLIN) != 0) {
            std::uint64_t expirations = 0;
            static_cast<void>(::read(timer_, &expirations, sizeof(expirations)));
            // A tick with no IN transfer pending is owed to the next one: one report per tick on average, no backlog.
            report_owed_ = configuration_ == 1 && controller_.reporting();
            if (!server.service()) {
              disconnect(server.failure());
              return;
            }
          }
        }
      }

      void disconnect(const std::string &reason) {
        {
          std::lock_guard lock {state_mutex_};
          failure_ = reason.empty() ? "connection lost" : reason;
        }
        emit(LogLevel::warning, std::format("Switch 2 Pro Controller {} disconnected: {}", usb_serial_, reason));
      }

      void emit(LogLevel level, const std::string &message) const {
        if (log_) {
          log_(level, message);
        }
      }

      void deliver(const GamepadOutput &output) {
        OutputCallback callback;
        {
          std::lock_guard lock {callback_mutex_};
          callback = output_callback_;
        }
        if (callback) {
          callback(output);
        }
      }

      GamepadState current_state() {
        std::lock_guard lock {state_mutex_};
        return state_;
      }

      void rumble(std::span<const std::uint8_t> report) {
        const auto decoded = switch2::decode_rumble(report);
        if (!decoded || (decoded->low_frequency == last_rumble_.low_frequency && decoded->high_frequency == last_rumble_.high_frequency)) {
          return;  // SDL repeats the active rumble every 12 ms
        }
        last_rumble_ = *decoded;
        GamepadOutput output;
        output.kind = GamepadOutputKind::rumble;
        output.low_frequency_rumble = decoded->low_frequency;
        output.high_frequency_rumble = decoded->high_frequency;
        deliver(output);
      }

      Bytes device_descriptor() const {
        Bytes descriptor {18, descriptor_device, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 0, 0, 0, 0, 0, 0, 1, 2, 3, 1};
        put_u16(descriptor, 8, profile_.vendor_id);
        put_u16(descriptor, 10, profile_.product_id);
        put_u16(descriptor, 12, profile_.version);
        return descriptor;
      }

      Bytes hid_descriptor() const {
        Bytes descriptor {9, descriptor_hid, 0x11, 0x01, 0, 1, descriptor_report, 0, 0};
        put_u16(descriptor, 7, static_cast<std::uint16_t>(profile_.report_descriptor.size()));
        return descriptor;
      }

      // Interfaces 0 (HID, interrupt 0x81/0x01) and 1 (vendor, bulk 0x02/0x82) as on the real controller. Its
      // headset interfaces are left out: the host would add a sound card.
      Bytes configuration_descriptor() const {
        Bytes descriptor {9, descriptor_configuration, 0, 0, 2, 1, 0, 0xC0, 0xFA};
        const Bytes hid_association {8, 0x0B, 0, 1, 0x03, 0, 0, 0};
        const Bytes hid_interface {9, 0x04, 0, 0, 2, 0x03, 0, 0, 0};
        const Bytes interrupt_endpoints {7, 0x05, 0x81, 0x03, 64, 0, 4, 7, 0x05, 0x01, 0x03, 64, 0, 4};
        const Bytes vendor_association {8, 0x0B, 1, 1, 0xFF, 0, 0, 0};
        const Bytes vendor_interface {9, 0x04, 1, 0, 2, 0xFF, 0, 0, 0};
        const Bytes bulk_endpoints {7, 0x05, 0x02, 0x02, 64, 0, 0, 7, 0x05, 0x82, 0x02, 64, 0, 0};
        for (const auto &part : {hid_association, hid_interface, hid_descriptor(), interrupt_endpoints, vendor_association, vendor_interface, bulk_endpoints}) {
          descriptor.insert(descriptor.end(), part.begin(), part.end());
        }
        put_u16(descriptor, 2, static_cast<std::uint16_t>(descriptor.size()));
        return descriptor;
      }

      std::optional<Bytes> get_descriptor(const usbip::SetupPacket &setup) const {
        const auto type = static_cast<std::uint8_t>(setup.value >> 8U);
        const auto index = static_cast<std::uint8_t>(setup.value & 0xFFU);
        if (type == descriptor_device) {
          return device_descriptor();
        }
        if (type == descriptor_configuration) {
          return configuration_descriptor();
        }
        if (type != descriptor_string) {
          return std::nullopt;  // device qualifier, BOS: a full-speed USB 2.0 device has none
        }
        switch (index) {
          case 0:
            return Bytes {4, descriptor_string, 0x09, 0x04};
          case 1:
            return usbip::string_descriptor(profile_.manufacturer);
          case 2:
            return usbip::string_descriptor(profile_.name);
          case 3:
            return usbip::string_descriptor(usb_serial_);
          default:
            return std::nullopt;
        }
      }

      std::optional<Bytes> standard_request(const usbip::SetupPacket &setup) {
        const auto recipient = setup.request_type & 0x1FU;
        const auto in = (setup.request_type & 0x80U) != 0U;
        if (in && setup.request == request_get_status) {
          return recipient == 0U ? Bytes {0x01, 0x00} : Bytes {0x00, 0x00};  // self powered
        }
        if (recipient == 0U && in && setup.request == request_get_descriptor) {
          return get_descriptor(setup);
        }
        if (recipient == 0U && in && setup.request == request_get_configuration) {
          return Bytes {configuration_};
        }
        if (recipient == 0U && !in && setup.request == request_set_configuration) {
          // A new configuration follows a reset or a new host: start over as a freshly plugged controller.
          configuration_ = static_cast<std::uint8_t>(setup.value & 0xFFU);
          controller_.reset();
          report_owed_ = false;
          return Bytes {};
        }
        if (recipient == 1U && in && setup.request == request_get_descriptor && setup.index == 0U) {
          const auto type = setup.value >> 8U;
          if (type == descriptor_report) {
            return profile_.report_descriptor;
          }
          if (type == descriptor_hid) {
            return hid_descriptor();
          }
          return std::nullopt;
        }
        if (recipient == 1U && in && setup.request == request_get_interface) {
          return Bytes {0x00};
        }
        if (recipient == 1U && !in && setup.request == request_set_interface && setup.value == 0U) {
          return Bytes {};
        }
        if (!in && (setup.request == request_clear_feature || setup.request == request_set_feature)) {
          return Bytes {};
        }
        return std::nullopt;
      }

      std::optional<Bytes> hid_request(const usbip::SetupPacket &setup, std::span<const std::uint8_t> data) {
        const auto report_type = setup.value >> 8U;
        if ((setup.request_type & 0x80U) != 0U) {
          if (setup.request == hid_get_report && report_type == report_type_input) {
            return controller_.report_snapshot(static_cast<std::uint8_t>(setup.value & 0xFFU), current_state());
          }
          if (setup.request == hid_get_idle) {
            return Bytes {0x00};
          }
          if (setup.request == hid_get_protocol) {
            return Bytes {0x01};
          }
          return std::nullopt;
        }
        if (setup.request == hid_set_report && report_type == report_type_output) {
          rumble(data);
          return Bytes {};
        }
        if (setup.request == hid_set_idle || setup.request == hid_set_protocol) {
          return Bytes {};
        }
        return std::nullopt;
      }

      usbip::ControlReply control(const usbip::SetupPacket &setup, std::span<const std::uint8_t> data) override {
        const auto type = setup.request_type & 0x60U;
        std::optional<Bytes> reply;
        if (type == 0x00U) {
          reply = standard_request(setup);
        } else if (type == 0x20U && (setup.request_type & 0x1FU) == 1U && setup.index == 0U) {
          reply = hid_request(setup, data);
        }
        if (!reply) {
          if (type != 0x00U) {
            emit(LogLevel::info, std::format("Switch 2 Pro Controller stalled control request {:02x}/{:02x} value {:04x} index {:04x}", setup.request_type, setup.request, setup.value, setup.index));
          }
          return {.stall = true, .data = {}};
        }
        return {.stall = false, .data = std::move(*reply)};
      }

      bool write(std::uint8_t endpoint, std::span<const std::uint8_t> data) override {
        if (endpoint == interrupt_endpoint) {
          rumble(data);
          return true;
        }
        if (endpoint != bulk_endpoint) {
          return false;
        }
        for (const auto &event : controller_.receive(data)) {
          if (event.kind == switch2::CommandEvent::Kind::player_leds) {
            GamepadOutput output;
            output.kind = GamepadOutputKind::player_leds;
            for (std::size_t index = 0; index < output.player_leds.size(); ++index) {
              output.player_leds[index] = (event.player_leds & (1U << index)) != 0U;
            }
            deliver(output);
          } else {
            emit(LogLevel::info, std::format("Switch 2 Pro Controller acknowledged unknown command {:02x}/{:02x} ({} bytes)", event.command, event.subcommand, event.length));
          }
        }
        return true;
      }

      std::optional<Bytes> read(std::uint8_t endpoint, std::size_t capacity) override {
        if (endpoint == bulk_endpoint) {
          return controller_.next_reply(capacity);
        }
        if (endpoint != interrupt_endpoint || !report_owed_) {
          return std::nullopt;
        }
        report_owed_ = false;
        using namespace std::chrono;
        const auto now = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
        auto report = controller_.next_report(current_state(), static_cast<std::uint32_t>(now));
        report.resize(std::min(report.size(), capacity));
        return report;
      }

      DeviceProfile profile_;
      std::string usb_serial_;
      VhciHost host_;
      LogCallback log_;
      unsigned port_ = 0;
      int socket_ = -1;
      int timer_ = -1;
      int wake_ = -1;
      std::atomic_bool open_ = false;
      std::thread thread_;

      std::mutex state_mutex_;
      GamepadState state_;
      std::string failure_;
      mutable std::mutex callback_mutex_;
      OutputCallback output_callback_;

      // I/O thread only.
      switch2::Controller controller_;
      std::uint8_t configuration_ = 0;
      bool report_owed_ = false;
      switch2::Rumble last_rumble_;
    };

  }  // namespace

  bool can_attach(const VhciHost &host) {
    if (::access((host.controller / "attach").c_str(), W_OK) == 0) {
      return true;
    }
    std::error_code error;
    if (host.helper.empty() || ::access(host.helper.c_str(), X_OK) != 0 || !std::filesystem::is_directory(host.controller, error)) {
      return false;
    }
    const auto uhid = ::open(host.uhid.c_str(), O_RDWR | O_CLOEXEC);
    if (uhid < 0) {
      return false;
    }
    ::close(uhid);
    return true;
  }

  BackendGamepadCreationResult create_gamepad(
    DeviceId id,
    const CreateGamepadOptions &options,
    const VhciHost &host,
    const LogCallback &log
  ) {
    if (!switch2::valid_usb_serial(options.profile.linux_phys)) {
      return {OperationStatus::failure(ErrorCode::invalid_argument, "linux_phys must be at most 126 printable ASCII characters for a USB serial number"), nullptr};
    }
    auto gamepad = std::make_unique<Switch2UsbGamepad>(options, switch2::flash_serial(options.metadata.stable_id, id), host, log);
    if (auto status = gamepad->start(); !status.ok()) {
      return {std::move(status), nullptr};
    }
    // The controller carries GR and GL only.
    const auto paddles = std::min<std::uint8_t>(options.profile.capabilities.rear_paddle_count, 2);
    return {OperationStatus::success(), std::move(gamepad), std::nullopt, paddles};
  }

}  // namespace lvh::detail::switch2_usb
