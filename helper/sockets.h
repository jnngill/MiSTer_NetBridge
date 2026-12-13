/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Socket mode of the shared area (docs/SOCKETS.md). */
#ifndef NETBRIDGE_SOCKETS_H
#define NETBRIDGE_SOCKETS_H

#include <stdint.h>
#ifdef _WIN32
#  include <winsock2.h>
#else
#  include <poll.h>
#endif

/* a socket-mode area is being served from now on (closes anything left over) */
void sk_attach(volatile uint8_t *area, int verbose);
/* ... no longer: every socket is closed */
void sk_detach(void);
/* what to wait for: fills up to max entries, returns how many */
int  sk_fds(struct pollfd *p, int max);
/* commands and data; returns 1 if anything moved */
int  sk_service(long now_ms);

#endif
