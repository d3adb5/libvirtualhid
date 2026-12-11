/**
 * @file src/platform/linux/vhci_attach/vhci_attach.c
 * @brief Attach request checks of the setgid vhci_hcd helper.
 */
#ifndef _POSIX_C_SOURCE
  #define _POSIX_C_SOURCE 200809L
#endif

#include "vhci_attach.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Strict unsigned decimal: digits only, no sign or spaces, at most max. */
static int parse_decimal(const char *text, unsigned long max, unsigned long *value) {
  unsigned long result = 0;
  const char *digit = text;

  if (text == NULL || *text == '\0') {
    return 0;
  }
  for (; *digit != '\0'; ++digit) {
    unsigned long next = 0;
    if (*digit < '0' || *digit > '9' || result > max / 10UL) {
      return 0;
    }
    next = (unsigned long) (*digit - '0');
    if (next > max - result * 10UL) {
      return 0;
    }
    result = result * 10UL + next;
  }
  *value = result;
  return 1;
}

static int is_stream_socket(int fd) {
  struct stat status;
  int type = 0;
  socklen_t length = sizeof(type);

  return fstat(fd, &status) == 0 && S_ISSOCK(status.st_mode) &&
         getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) == 0 && type == SOCK_STREAM;
}

static int is_read_write_uhid(int fd, dev_t uhid_rdev) {
  struct stat status;
  const int flags = fcntl(fd, F_GETFL);

  return fstat(fd, &status) == 0 && S_ISCHR(status.st_mode) && status.st_rdev == uhid_rdev && flags >= 0 &&
         (flags & O_ACCMODE) == O_RDWR;
}

int lvh_vhci_attach(const char *attach_path, dev_t uhid_rdev, int socket_fd, int uhid_fd, int argc, char *const argv[]) {
  unsigned long port = 0;
  unsigned long devid = 0;
  unsigned long speed = 0;
  char request[64];
  int length = 0;
  int fd = -1;
  ssize_t written = 0;
  int error = 0;

  if (argc != 4 || argv == NULL || !parse_decimal(argv[1], LVH_VHCI_ATTACH_MAX_PORT, &port) || !parse_decimal(argv[2], 0xFFFFFFFFUL, &devid) || !parse_decimal(argv[3], 3UL, &speed) || speed < 1UL) {
    return LVH_VHCI_ATTACH_EXIT_USAGE;
  }
  if (!is_stream_socket(socket_fd)) {
    return LVH_VHCI_ATTACH_EXIT_SOCKET;
  }
  if (!is_read_write_uhid(uhid_fd, uhid_rdev)) {
    return LVH_VHCI_ATTACH_EXIT_UHID;
  }

  length = snprintf(request, sizeof(request), "%lu %d %lu %lu", port, socket_fd, devid, speed);
  if (length <= 0 || (size_t) length >= sizeof(request)) {
    return LVH_VHCI_ATTACH_EXIT_USAGE;
  }
  fd = open(attach_path, O_WRONLY | O_CLOEXEC | O_NOCTTY);
  if (fd < 0) {
    return errno;
  }
  written = write(fd, request, (size_t) length);
  error = written == (ssize_t) length ? 0 : (written < 0 ? errno : EIO);
  close(fd);
  return error;
}
