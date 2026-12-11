/**
 * @file tests/fixtures/fake_vhci_attach.c
 * @brief Test stand-in for lvh-vhci-attach: the real checks, /dev/null as uhid, `<own dir>/attach` as target.
 *
 * `<own dir>/exit-codes` lists statuses to return instead, one per run. Fails with 97 when fds above 4 leak in
 * and with 98 when it gets an environment.
 */
#define _POSIX_C_SOURCE 200809L

#include "platform/linux/vhci_attach/vhci_attach.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

static int next_exit_code(const char *path) {
  int codes[32];
  int count = 0;
  int index = 0;
  FILE *file = fopen(path, "r");

  if (file == NULL) {
    return -1;
  }
  while (count < 32 && fscanf(file, "%d", &codes[count]) == 1) {
    ++count;
  }
  fclose(file);
  if (count == 0) {
    return -1;
  }
  file = fopen(path, "w");
  if (file != NULL) {
    for (index = 1; index < count; ++index) {
      fprintf(file, "%d\n", codes[index]);
    }
    fclose(file);
  }
  return codes[0];
}

int main(int argc, char *argv[]) {
  char directory[PATH_MAX];
  char path[PATH_MAX + 32];
  struct stat null_device;
  char *slash = NULL;
  const ssize_t length = readlink("/proc/self/exe", directory, sizeof(directory) - 1);
  int code = 0;

  if (length <= 0) {
    return 99;
  }
  directory[length] = '\0';
  slash = strrchr(directory, '/');
  if (slash == NULL) {
    return 99;
  }
  *slash = '\0';
  if (environ != NULL && environ[0] != NULL) {
    return 98;
  }
  if (fcntl(LVH_VHCI_ATTACH_UHID_FD + 1, F_GETFD) >= 0) {
    return 97;
  }
  snprintf(path, sizeof(path), "%s/exit-codes", directory);
  code = next_exit_code(path);
  if (code >= 0) {
    return code;
  }
  if (stat("/dev/null", &null_device) != 0) {
    return 99;
  }
  snprintf(path, sizeof(path), "%s/attach", directory);
  return lvh_vhci_attach(path, null_device.st_rdev, LVH_VHCI_ATTACH_SOCKET_FD, LVH_VHCI_ATTACH_UHID_FD, argc, argv);
}
