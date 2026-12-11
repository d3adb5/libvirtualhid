/**
 * @file src/core/backend.cpp
 * @brief Internal fake backend and backend selection definitions.
 */

// standard includes
#include <memory>
#include <utility>
#include <vector>

// local includes
#include "core/backend.hpp"

namespace lvh::detail {
  namespace {

    /**
     * @brief In-memory gamepad backend used for portable tests.
     */
    class FakeGamepad final: public BackendGamepad {
    public:
      OperationStatus submit(
        const GamepadState & /*state*/,
        const std::vector<std::uint8_t> & /*report*/
      ) override {
        return OperationStatus::success();
      }

      void set_output_callback(OutputCallback callback) override {
        output_callback_ = std::move(callback);
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }

    private:
      OutputCallback output_callback_;
    };

    /**
     * @brief In-memory keyboard backend used for portable tests.
     */
    class FakeKeyboard final: public BackendKeyboard {
    public:
      OperationStatus submit(const KeyboardEvent & /*event*/) override {
        return OperationStatus::success();
      }

      OperationStatus type_text(const KeyboardTextEvent & /*event*/) override {
        return OperationStatus::success();
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }
    };

    /**
     * @brief In-memory mouse backend used for portable tests.
     */
    class FakeMouse final: public BackendMouse {
    public:
      OperationStatus submit(const MouseEvent & /*event*/) override {
        return OperationStatus::success();
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }
    };

    /**
     * @brief In-memory touchscreen backend used for portable tests.
     */
    class FakeTouchscreen final: public BackendTouchscreen {
    public:
      OperationStatus place_contact(const TouchContact & /*contact*/) override {
        return OperationStatus::success();
      }

      OperationStatus release_contact(std::int32_t /*contact_id*/, PointerTransition /*transition*/) override {
        return OperationStatus::success();
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }
    };

    /**
     * @brief In-memory trackpad backend used for portable tests.
     */
    class FakeTrackpad final: public BackendTrackpad {
    public:
      OperationStatus place_contact(const TouchContact & /*contact*/) override {
        return OperationStatus::success();
      }

      OperationStatus release_contact(std::int32_t /*contact_id*/, PointerTransition /*transition*/) override {
        return OperationStatus::success();
      }

      OperationStatus button(bool /*pressed*/) override {
        return OperationStatus::success();
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }
    };

    /**
     * @brief In-memory pen tablet backend used for portable tests.
     */
    class FakePenTablet final: public BackendPenTablet {
    public:
      OperationStatus place_tool(const PenToolState & /*state*/) override {
        return OperationStatus::success();
      }

      OperationStatus button(PenButton /*button*/, bool /*pressed*/) override {
        return OperationStatus::success();
      }

      OperationStatus close() override {
        return OperationStatus::success();
      }
    };

    /**
     * @brief In-memory backend used by default for API validation.
     */
    class FakeBackend final: public Backend {
    public:
      explicit FakeBackend(bool virtual_usb):
          virtual_usb_ {virtual_usb} {
        capabilities_.backend_name = "fake";
        capabilities_.supports_gamepad = true;
        capabilities_.supports_keyboard = true;
        capabilities_.supports_mouse = true;
        capabilities_.supports_touchscreen = true;
        capabilities_.supports_trackpad = true;
        capabilities_.supports_pen_tablet = true;
        capabilities_.supports_output_reports = true;
        capabilities_.supports_virtual_usb = virtual_usb;
      }

      const BackendCapabilities &capabilities() const override {
        return capabilities_;
      }

      bool implements_virtual_usb() const override {
        return true;
      }

      BackendGamepadCreationResult create_gamepad(DeviceId /*id*/, const CreateGamepadOptions &options) override {
        if (options.profile.gamepad_kind == GamepadProfileKind::switch2_pro && !virtual_usb_) {
          return {
            OperationStatus::failure(ErrorCode::virtual_usb_unavailable, "virtual USB is off (RuntimeOptions::fake_backend_virtual_usb)"),
            nullptr,
          };
        }
        return {
          OperationStatus::success(),
          std::make_unique<FakeGamepad>(),
          std::nullopt,
          options.profile.capabilities.rear_paddle_count,
        };
      }

      BackendKeyboardCreationResult create_keyboard(
        DeviceId /*id*/,
        const CreateKeyboardOptions & /*options*/
      ) override {
        return {OperationStatus::success(), std::make_unique<FakeKeyboard>()};
      }

      BackendMouseCreationResult create_mouse(DeviceId /*id*/, const CreateMouseOptions & /*options*/) override {
        return {OperationStatus::success(), std::make_unique<FakeMouse>()};
      }

      BackendTouchscreenCreationResult create_touchscreen(
        DeviceId /*id*/,
        const CreateTouchscreenOptions & /*options*/
      ) override {
        return {OperationStatus::success(), std::make_unique<FakeTouchscreen>()};
      }

      BackendTrackpadCreationResult create_trackpad(DeviceId /*id*/, const CreateTrackpadOptions & /*options*/) override {
        return {OperationStatus::success(), std::make_unique<FakeTrackpad>()};
      }

      BackendPenTabletCreationResult create_pen_tablet(
        DeviceId /*id*/,
        const CreatePenTabletOptions & /*options*/
      ) override {
        return {OperationStatus::success(), std::make_unique<FakePenTablet>()};
      }

    private:
      bool virtual_usb_;
      BackendCapabilities capabilities_;
    };

  }  // namespace

  std::unique_ptr<Backend> create_backend(const RuntimeOptions &options) {
    if (options.backend == BackendKind::fake) {
      return std::make_unique<FakeBackend>(options.fake_backend_virtual_usb);
    }

    auto backend = create_platform_backend();
    backend->apply_options(options);
    return backend;
  }

}  // namespace lvh::detail
