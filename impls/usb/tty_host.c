/* SPDX-License-Identifier: Apache-2.0 */
#include "tty_host.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

int wlb_tty_open(const char *path) {
  if (path == NULL || *path == '\0') return -1;
  int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) {
    fprintf(stderr, "tty_host: open/config %s failed: %s\n", path, strerror(errno));
    return -1;
  }
  struct termios tio;
  if (tcgetattr(fd, &tio) != 0) {
    fprintf(stderr, "tty_host: open/config %s failed: %s\n", path, strerror(errno));
    close(fd);
    return -1;
  }
  cfmakeraw(&tio);
  tio.c_cflag |= (CLOCAL | CREAD);
  tio.c_cc[VMIN] = 1;
  tio.c_cc[VTIME] = 0;
  if (cfsetispeed(&tio, B115200) != 0 || cfsetospeed(&tio, B115200) != 0 ||
      tcsetattr(fd, TCSANOW, &tio) != 0) {
    fprintf(stderr, "tty_host: open/config %s failed: %s\n", path, strerror(errno));
    close(fd);
    return -1;
  }
  int mctl = TIOCM_DTR | TIOCM_RTS;
  (void)ioctl(fd, TIOCMBIS, &mctl);
  (void)tcflush(fd, TCIOFLUSH);
  return fd;
}

void wlb_tty_close(int fd) {
  if (fd >= 0) close(fd);
}

long wlb_tty_read(int fd, uint8_t *buf, size_t cap, int timeout_ms) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ssize_t n = read(fd, buf, cap);
    if (n > 0) return (long)n;
    if (n == 0) {
      struct pollfd hp = {.fd = fd, .events = POLLIN};
      const int hrc = poll(&hp, 1, 0);
      if (hrc < 0 && errno != EINTR) return -1;
      if (hrc > 0 && (hp.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    } else {
      if (errno == EINTR) continue;
      if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    }
    if (attempt != 0 || timeout_ms <= 0) return 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    const int rc = poll(&p, 1, timeout_ms);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (rc == 0) return 0;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
  }
  return 0;
}

long wlb_tty_write_nonblock(int fd, const uint8_t *buf, size_t len) {
  const ssize_t n = write(fd, buf, len);
  if (n >= 0) return (long)n;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
  return -1;
}

int wlb_tty_write_all(int fd, const uint8_t *buf, size_t len, int timeout_ms) {
  size_t off = 0U;
  const uint64_t deadline = wlb_now_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 2000) * 1000000ULL;
  while (off < len) {
    const ssize_t n = write(fd, buf + off, len - off);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
    const uint64_t now = wlb_now_ns();
    if (now >= deadline) return -1;
    int rem_ms = (int)((deadline - now) / 1000000ULL);
    if (rem_ms < 1) rem_ms = 1;
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    const int rc = poll(&p, 1, rem_ms);
    if (rc < 0 && errno != EINTR) return -1;
  }
  return 0;
}
