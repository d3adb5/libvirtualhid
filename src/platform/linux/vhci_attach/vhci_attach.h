/**
 * @file src/platform/linux/vhci_attach/vhci_attach.h
 * @brief Attach request checks of the setgid vhci_hcd helper, shared with the library.
 *
 * The helper gains only the group allowed to write vhci_hcd's `attach`. A caller proves it may already create
 * virtual HID devices by passing a read-write `/dev/uhid` descriptor.
 */
#ifndef LVH_VHCI_ATTACH_H
#define LVH_VHCI_ATTACH_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Descriptor of the USB/IP stream socket handed to the kernel. */
#define LVH_VHCI_ATTACH_SOCKET_FD 3
/** @brief Descriptor of the caller's read-write `/dev/uhid`. */
#define LVH_VHCI_ATTACH_UHID_FD 4
/** @brief Highest port number accepted; vhci_hcd checks its own port count. */
#define LVH_VHCI_ATTACH_MAX_PORT 4095UL
/** @brief Exit status: the arguments are not `port devid speed` in range. */
#define LVH_VHCI_ATTACH_EXIT_USAGE 200
/** @brief Exit status: the socket descriptor is not a stream socket. */
#define LVH_VHCI_ATTACH_EXIT_SOCKET 201
/** @brief Exit status: the uhid descriptor is not `/dev/uhid` opened read-write. */
#define LVH_VHCI_ATTACH_EXIT_UHID 202

  /**
   * @brief Check an attach request and write it to @p attach_path.
   *
   * @param attach_path vhci_hcd `attach` file.
   * @param uhid_rdev Device number `/dev/uhid` must have.
   * @param socket_fd Stream socket the kernel will serve the device over.
   * @param uhid_fd Read-write `/dev/uhid` descriptor.
   * @param argc Argument count, program name included.
   * @param argv `program port devid speed`: decimal, speed 1 (low) to 3 (high).
   * @return 0, the errno of a failed open or write, or an `LVH_VHCI_ATTACH_EXIT_*` status.
   */
  int lvh_vhci_attach(const char *attach_path, dev_t uhid_rdev, int socket_fd, int uhid_fd, int argc, char *const argv[]);

#ifdef __cplusplus
}
#endif

#endif
