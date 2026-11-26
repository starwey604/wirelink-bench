/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_TTY_HOST_H_
#define WLB_TTY_HOST_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int wlb_tty_open(const char *path);
void wlb_tty_close(int fd);
long wlb_tty_read(int fd, uint8_t *buf, size_t cap, int timeout_ms);
long wlb_tty_write_nonblock(int fd, const uint8_t *buf, size_t len);
int wlb_tty_write_all(int fd, const uint8_t *buf, size_t len, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* WLB_TTY_HOST_H_ */
