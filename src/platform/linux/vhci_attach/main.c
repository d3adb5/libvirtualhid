/**
 * @file src/platform/linux/vhci_attach/main.c
 * @brief Setgid helper that attaches a USB/IP device to vhci_hcd for callers holding a read-write /dev/uhid.
 *
 * Install root:<group> mode 2755, where <group> may write vhci_hcd.0/attach. Usage: `helper port devid speed`
 * with the stream socket on fd 3 and /dev/uhid (read-write) on fd 4. Exit status: 0, an errno, or 200-202.
 */
#include "vhci_attach.h"

#include <sys/sysmacros.h>

/* Fixed: never taken from arguments or the environment. */
#define LVH_VHCI_ATTACH_PATH "/sys/devices/platform/vhci_hcd.0/attach"
/* /dev/uhid is misc device 10:239 (UHID_MINOR in linux/miscdevice.h). */
#define LVH_UHID_MAJOR 10
#define LVH_UHID_MINOR 239

int main(int argc, char *argv[]) {
  return lvh_vhci_attach(
    LVH_VHCI_ATTACH_PATH,
    makedev(LVH_UHID_MAJOR, LVH_UHID_MINOR),
    LVH_VHCI_ATTACH_SOCKET_FD,
    LVH_VHCI_ATTACH_UHID_FD,
    argc,
    argv
  );
}
