// What the rest of the runtime asks the socket service (runtime/services/bsd.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// True while none of the guest's sockets is connected (or connecting). *connects counts the connections ever made: the
// same number at two times without a connection means there was none in between.
bool bsd_offline(uint64_t *connects);

// Host socket handle behind a guest bsd fd (int fd on POSIX, SOCKET on Windows; -1 on invalid fd),
// used by runtime/services/ssl_tls.c when OpenPak online TLS is active.
intptr_t bsd_host_fd(int32_t guest_fd);
void bsd_close_fd(int32_t guest_fd);
