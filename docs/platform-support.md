# Platform support

The public C++ API is shared across platforms, but device availability and
feedback depend on the installed backend and selected profile. Query runtime
and effective profile capabilities before enabling optional features.

| Platform | Gamepads                                                                                                                            | Other devices                                                                                          | Requirements                                                             |
|----------|-------------------------------------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------|
| Windows  | Generic, Xbox, PlayStation, Switch Pro                                                                                              | Driver-backed keyboard and relative mouse; Win32 keyboard, text, and mouse fallback                    | AMD64 UMDF package and machine license for driver-backed devices         |
| Linux    | Generic and Xbox 360 through `uinput`; PlayStation, Switch Pro, Xbox One and Series through `uhid`; Switch 2 Pro through `vhci_hcd` | Keyboard, mouse, touchscreen, trackpad, pen tablet through `uinput`; XTest keyboard and mouse fallback | Writable device nodes and required kernel modules                        |
| FreeBSD  | Built-in profiles through `uinput`                                                                                                  | Keyboard, mouse, touchscreen, trackpad, pen tablet through `uinput`; XTest fallback                    | Writable `uinput` device node                                            |
| macOS    | Built-in profiles through the virtual HID broker                                                                                    | CoreGraphics keyboard and mouse                                                                        | Signed broker, Apple entitlement, system permission, and machine license |

## Windows

Install the [Windows driver package](windows-driver.md) to create gamepads
and Raw Input-visible keyboard or relative mouse devices. Without the package
or a valid license, supported keyboard and mouse operations use Win32
fallbacks. Unicode text and absolute mouse movement use Win32 even when the
driver is installed.

Xbox 360 appears to XInput through the package's XUSB companion. The other
profiles use virtual HID. Battery values submitted for Xbox One and Series
can be read through HID, but XInput and applications relying on its battery
API do not receive the remote value. Steam may hide battery indicators for
wired virtual devices. Windows PlayStation devices use USB report framing,
even when the public profile requested Bluetooth.

The published installer targets Windows 11 version 21H2 or later on AMD64.
Windows 10 version 2004 or later has a best-effort path. Windows ARM64 release
packages are not available.

## Linux

Linux needs `uhid` for descriptor-driven profiles and `uinput` for the other
device paths. Xbox One and Series can fall back to `uinput` when `uhid` is
unavailable; that fallback retains ordinary input and rumble but loses native
trigger rumble and battery notifications. FreeBSD uses `uinput` for all
profiles and does not expose descriptor-driven PlayStation, Switch Pro, or
Xbox features.

Consumers without hidraw access can set `CreateGamepadOptions::prefer_input_events`
to create generic and Xbox controllers through uinput even when UHID is
available. This retains ordinary evdev rumble and the requested controller
family, but not native trigger rumble or battery notifications. Linux returns
`unsupported_profile` for this preference with PlayStation or Switch profiles,
instead of silently creating an inaccessible native HID device. The default
remains native HID with the existing uinput fallback for Xbox controllers.

Install persistent rules such as `/etc/udev/rules.d/60-libvirtualhid.rules`
for the account running the host application:

```udev
KERNEL=="uinput", SUBSYSTEM=="misc", OPTIONS+="static_node=uinput", GROUP="input", MODE="0660", TAG+="uaccess"
KERNEL=="uhid", GROUP="input", MODE="0660", TAG+="uaccess"
SUBSYSTEM=="hidraw", KERNEL=="hidraw*", IMPORT{parent}="HID_*"
SUBSYSTEM=="hidraw", KERNEL=="hidraw*", ENV{HID_PHYS}=="libvirtualhid/uhid/*", GROUP="input", MODE="0660", TAG+="uaccess"
SUBSYSTEM=="input", KERNEL=="event*", ATTRS{phys}=="libvirtualhid/uhid/*", GROUP="input", MODE="0660", TAG+="uaccess"
```

The `hidraw` rule imports `HID_PHYS` from the HID parent before matching it.
A one-time `chmod` on a generated device node will not survive device
recreation. Load `uhid` and `uinput`, and load `hid_playstation` when using
the kernel feedback path for PlayStation controllers:

```sh
sudo modprobe -a uhid uinput hid_playstation
sudo udevadm control --reload-rules
sudo udevadm trigger --property-match=DEVNAME=/dev/uinput
sudo udevadm trigger --property-match=DEVNAME=/dev/uhid
sudo udevadm trigger --subsystem-match=hidraw
sudo udevadm trigger --subsystem-match=input
```

The consuming user may need membership in the `input` group and a new login
session. Desktop logins may instead receive access through `uaccess`.

For independent sessions, set `DeviceProfile::linux_phys` to the session's
physical identity on every profile and keep runtimes and device handles owned
by that session. Explicit identities prevent keyboard/mouse XTest fallback
and require exact physical matching during node discovery. PlayStation drivers
can leave their input children's `phys` empty and rename motion/touchpad
devices; discovery therefore also checks the owning HID parent's `HID_PHYS`
and controller identity. It excludes another session's children even when
their names match. The application must provide udev rules that assign the
matching `ID_SEAT` to uinput devices and propagate it from UHID parents to
their input, joystick and hidraw children. A physical identity alone does not
assign a seat or grant/restrict device access.

Linux Switch Pro initialization replies use a device-specific MAC derived
from the supplied stable identity and session physical identity. Supplying an
explicit colon-separated MAC uses that MAC directly. USB status and device
information replies advertise the same identity, so multiple virtual Switch
controllers no longer share a fixed protocol MAC.

### Switch 2 Pro Controller (virtual USB)

SDL and Steam drive the Switch 2 Pro Controller only through libusb, so Linux
attaches `profiles::switch2_pro()` as a full-speed USB device through
`vhci_hcd`, the USB/IP host driver, instead of `uhid`. The library serves the
device over a socket it passes to the kernel; closing the controller, or the
process exiting, detaches it. Each controller takes one of the eight
high-speed `vhci_hcd` ports. FreeBSD, Windows and macOS report
`virtual_usb_unavailable` for this profile.

Writing vhci_hcd's `attach` file plugs in a USB device, and sysfs files take
no `uaccess` ACL. Instead, the attach rights go to a group without members,
and the setgid helper `lvh-vhci-attach` gains that group for callers that
hold a read-write `/dev/uhid` descriptor, the same users who may already create
virtual HID gamepads (the active seat user through `uaccess`, or the `input`
group). Nobody joins a group or logs in again. Load the module at boot and
create the group (here `vhci`):

```sh
echo vhci-hcd | sudo tee /etc/modules-load.d/vhci-hcd.conf
sudo groupadd --system vhci
sudo modprobe vhci-hcd
```

```udev
ACTION=="add|bind", SUBSYSTEM=="platform", KERNEL=="vhci_hcd.*", TEST=="attach", RUN+="/usr/bin/chgrp vhci /sys%p/attach /sys%p/detach", RUN+="/usr/bin/chmod 0220 /sys%p/attach /sys%p/detach"
```

The attributes appear only once the driver binds, hence `bind`. CMake builds
the helper (`LIBVIRTUALHID_BUILD_VHCI_ATTACH_HELPER`, on by default on Linux)
and installs it to `libexec/libvirtualhid/lvh-vhci-attach` with mode 0755,
since an unprivileged install step cannot set its group. Packagers set it,
under any name:

```sh
sudo chown root:vhci /usr/libexec/libvirtualhid/lvh-vhci-attach
sudo chmod 2755 /usr/libexec/libvirtualhid/lvh-vhci-attach
```

Without CMake, compile `src/platform/linux/vhci_attach/main.c` and
`vhci_attach.c` with any C99 compiler; it needs only libc. Consumers pass its
path in `RuntimeOptions::vhci_attach_helper`. The library writes `attach`
itself when it can, so a process already in the group needs no helper, and
runs the helper otherwise. The helper takes `port devid speed` as arguments,
the USB/IP stream socket on descriptor 3 and the read-write `/dev/uhid` on
descriptor 4; it writes only the compiled-in
`/sys/devices/platform/vhci_hcd.0/attach`, reads no environment, and exits
with 0, the errno of the write (`EBUSY`: port taken), or 200 (bad arguments),
201 (no stream socket) or 202 (no read-write `/dev/uhid`). A setgid helper
does not gain its group under `no_new_privs`, for example a systemd service
with `NoNewPrivileges=yes`, or on a `nosuid` mount.

This grants slightly more than `uhid`: a virtual USB device can claim any
device class, such as mass storage or a keyboard, where `uhid` creates HID
devices only. The user at the seat could plug in such a physical device as
well, so the helper trusts the same users as `uhid`.

Without the module or a way to attach,
`BackendCapabilities::supports_virtual_usb` is false and creation fails with
`ErrorCode::virtual_usb_unavailable`, whose message names the cause; it also
fails that way when every port is taken or the helper is refused.

`DeviceProfile::linux_phys` becomes the USB serial number, `00` when empty, as
on the real controller: udev matches it as `ATTR{serial}` on the
`usb_device` and HID children carry it as `HID_UNIQ`. Seat rules can assign
`ID_SEAT` from it on the USB device under `/devices/platform/vhci_hcd.*`.
The flash serial SDL and Steam read derives from `GamepadMetadata::stable_id`.
`device_nodes()` returns the `/dev/bus/usb/BBB/DDD` node, which libusb opens,
the sysfs device, and any `hidraw` and event children a kernel driver created.
`prefer_input_events` is rejected for this profile.

Virtual Xbox One and Series controllers use `uhid` with a kernel-only vendor
marker so physical-controller drivers such as `xpadneo` cannot intercept
Guide-button chords. SDL and the evdev/hidraw interfaces retain the Xbox
vendor and product IDs. Trigger rumble and battery reporting remain available;
no change to xpadneo's physical-controller settings is required.

## FreeBSD

The `uinput` kernel module and a writable `/dev/input/uinput` or
`/dev/uinput` device are required. Generic and Xbox-family profiles provide
ordinary controls and rumble. PlayStation and Switch Pro profiles do not expose
Linux `uhid` features such as motion, battery, or native output reports.

## macOS

Gamepads require the installed, signed, licensed broker and macOS permission
to create virtual HID devices. Keyboard and mouse use CoreGraphics and may
require synthetic-input permission. Touchscreen, trackpad, and pen tablet
creation are unavailable. See [macOS setup](macos-gamepad.md) for installation
and diagnostics.

A game recognizing a profile still depends on that game's input stack. For
streaming, see the [end-user compatibility matrix](end-user-gamepad-guide.md#compatibility-matrix).
