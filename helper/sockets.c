/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Socket mode (docs/SOCKETS.md): the helper keeps TCP connections, downloads
 * and DNS on the MiSTer's own network stack, and the guest moves bytes through
 * ring buffers in the shared area. For guests with no TCP/IP stack of their
 * own, like 8-bit machines.
 *
 * netbridge.c calls sk_attach/sk_detach as a socket-mode area comes and goes,
 * sk_fds to add what to wait for, and sk_service each time round its loop.
 *
 * Built with -DSK_TEST_MAIN this file is a program of its own for testing on
 * a PC (Linux or Windows): the area is a 12 KB file, mapped, which a test
 * script plays the guest's part in.
 */
#include "sockets.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <io.h>
typedef SOCKET sock_t;
#  define BAD_SOCK      INVALID_SOCKET
#  define sock_close    closesocket
#  define sock_err()    WSAGetLastError()
#  define E_AGAIN       WSAEWOULDBLOCK
#  define E_INPROGRESS  WSAEWOULDBLOCK
#  define E_REFUSED     WSAECONNREFUSED
#  define E_TIMEDOUT    WSAETIMEDOUT
#  define E_NETUNREACH  WSAENETUNREACH
#  define E_HOSTUNREACH WSAEHOSTUNREACH
#  define E_ADDRINUSE   WSAEADDRINUSE
#  define poll          WSAPoll
#  define popen         _popen
#  define pclose        _pclose
#else
#  include <fcntl.h>
#  include <ifaddrs.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <net/if.h>
#  include <signal.h>
#  include <sys/socket.h>
#  include <sys/wait.h>
#  include <unistd.h>
typedef int sock_t;
#  define BAD_SOCK      (-1)
#  define sock_close    close
#  define sock_err()    errno
#  define E_AGAIN       EAGAIN
#  define E_INPROGRESS  EINPROGRESS
#  define E_REFUSED     ECONNREFUSED
#  define E_TIMEDOUT    ETIMEDOUT
#  define E_NETUNREACH  ENETUNREACH
#  define E_HOSTUNREACH EHOSTUNREACH
#  define E_ADDRINUSE   EADDRINUSE
#endif

/* the area */
#define A_CMDSEQ   0x20
#define A_CMD      0x21
#define A_CMDSOCK  0x22
#define A_CMDLEN   0x24
#define A_PAYLOAD  0x40
#define A_RSPSEQ   0xC0
#define A_RESULT   0xC1
#define A_MSGLEN   0xC2
#define A_MSG      0xC4
#define A_DESC     0x100
#define A_TXRING   0x800
#define A_RXRING   0x1000
#define TXSIZE     0x200
#define RXSIZE     0x800
#define MSGMAX     60

/* descriptor */
#define D_STATE    0
#define D_ERR      1
#define D_RXHEAD   2
#define D_TXTAIL   4
#define D_RXTAIL   8
#define D_TXHEAD   10

enum { ST_CLOSED, ST_CONNECTING, ST_OPEN, ST_LISTENING, ST_EOF, ST_ERROR };
enum { C_CONNECT = 1, C_LISTEN, C_HTTPGET, C_CLOSE, C_RESOLVE, C_STATUS, C_PING, C_RESET };
enum {
	E_OK = 0, E_SYNTAX = 30, E_BADSOCK = 61, E_NOHOST, E_CONNREFUSED, E_TIMEOUT,
	E_UNREACH, E_DOWNLOAD, E_INUSE, E_LOST
};

#define NSOCK 4
#define CONNECT_MS 10000

struct sk {
	int     state;
	sock_t  fd;            /* the connection */
	sock_t  lfd;           /* listening */
	FILE   *pipe;          /* a download (curl's stdout) */
#ifndef _WIN32
	pid_t   pid;
#endif
	uint16_t rx_head, tx_tail;
	long    deadline;
	int     waiting;       /* the current command is answered by this socket */
	int     got_data;
};

static volatile uint8_t *A;
static struct sk sk[NSOCK];
static uint8_t last_seq;
static int busy;           /* a command is in progress (waiting on a socket) */
static int verbose_sk;

/* ---------------------------------------------------------------- helpers */

static long ms(void) {
#ifdef _WIN32
	return (long)GetTickCount64();
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
#endif
}

static void barrier(void) { __sync_synchronize(); }

static unsigned rd16(int off) { return A[off] | A[off + 1] << 8; }
static void wr16(int off, unsigned v) {
	*(volatile uint16_t *)(A + off) = (uint16_t)v;   /* one store: never torn */
}
static int desc(int n) { return A_DESC + n * 0x10; }

static void set_state(int n, int st, int err) {
	sk[n].state = st;
	A[desc(n) + D_ERR] = (uint8_t)err;
	barrier();
	A[desc(n) + D_STATE] = (uint8_t)st;
}

static const char *err_text(int e) {
	switch (e) {
	case E_OK:          return "OK";
	case E_SYNTAX:      return "SYNTAX ERROR";
	case E_BADSOCK:     return "BAD SOCKET";
	case E_NOHOST:      return "HOST NOT FOUND";
	case E_CONNREFUSED: return "CONNECTION REFUSED";
	case E_TIMEOUT:     return "TIMEOUT";
	case E_UNREACH:     return "NETWORK UNREACHABLE";
	case E_DOWNLOAD:    return "DOWNLOAD FAILED";
	case E_INUSE:       return "ADDRESS IN USE";
	case E_LOST:        return "CONNECTION LOST";
	default:            return "ERROR";
	}
}

static int map_errno(int e) {
	if (e == E_REFUSED) return E_CONNREFUSED;
	if (e == E_TIMEDOUT) return E_TIMEOUT;
	if (e == E_NETUNREACH || e == E_HOSTUNREACH) return E_UNREACH;
	if (e == E_ADDRINUSE) return E_INUSE;
	return E_LOST;
}

/* the answer to the current command; extra (may be NULL) goes after "NN,TEXT," */
static void respond(int result, const char *extra) {
	char m[MSGMAX + 1];
	int n = snprintf(m, sizeof m, "%02d,%s%s%s", result, err_text(result), extra ? "," : "", extra ? extra : "");
	if (n > MSGMAX) n = MSGMAX;
	for (int i = 0; i < n; i++) {
		char c = m[i];
		if (c >= 'a' && c <= 'z') c -= 32;
		A[A_MSG + i] = (uint8_t)c;
	}
	A[A_MSGLEN] = (uint8_t)n;
	A[A_RESULT] = (uint8_t)result;
	barrier();
	A[A_RSPSEQ] = last_seq;
	busy = 0;
	if (verbose_sk) fprintf(stderr, "netbridge: socket answer %.*s\n", n, m);
}

/* PETSCII as typed on an 8-bit machine to ASCII: unshifted letters are lower case */
static void payload(char *out, int max) {
	int n = A[A_CMDLEN];
	if (n > 127) n = 127;
	if (n > max - 1) n = max - 1;
	int j = 0;
	for (int i = 0; i < n; i++) {
		uint8_t c = A[A_PAYLOAD + i];
		if (c >= 0x41 && c <= 0x5A) c += 0x20;
		else if (c >= 0x61 && c <= 0x7A) c -= 0x20;
		else if (c >= 0xC1 && c <= 0xDA) c -= 0x80;
		if (c < 0x20 || c > 0x7E) continue;
		out[j++] = (char)c;
	}
	out[j] = 0;
	/* trim spaces */
	while (j && out[j - 1] == ' ') out[--j] = 0;
	char *s = out;
	while (*s == ' ') s++;
	if (s != out) memmove(out, s, strlen(s) + 1);
}

static void set_nonblock(sock_t s) {
#ifdef _WIN32
	u_long one = 1;
	ioctlsocket(s, FIONBIO, &one);
#else
	fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
}

/* "host:port" -> an address; 0 or an error number */
static int lookup(const char *host, const char *port, struct sockaddr_storage *sa, socklen_t *len) {
	struct addrinfo hints, *res;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;          /* the guest's world is IPv4 */
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return E_NOHOST;
	memcpy(sa, res->ai_addr, res->ai_addrlen);
	*len = (socklen_t)res->ai_addrlen;
	freeaddrinfo(res);
	return 0;
}

static void close_sock(int n) {
	struct sk *s = &sk[n];
	if (s->fd != BAD_SOCK) { sock_close(s->fd); s->fd = BAD_SOCK; }
	if (s->lfd != BAD_SOCK) { sock_close(s->lfd); s->lfd = BAD_SOCK; }
	if (s->pipe) {
#ifndef _WIN32
		if (s->pid > 0) { kill(s->pid, SIGTERM); waitpid(s->pid, NULL, 0); s->pid = 0; }
		fclose(s->pipe);
#else
		pclose(s->pipe);
#endif
		s->pipe = NULL;
	}
	s->rx_head = s->tx_tail = 0;
	s->waiting = s->got_data = 0;
	wr16(desc(n) + D_RXHEAD, 0);
	wr16(desc(n) + D_TXTAIL, 0);
	set_state(n, ST_CLOSED, 0);
}

/* ---------------------------------------------------------------- commands */

static int split_hostport(char *p, char **host, char **port) {
	char *c = strrchr(p, ':');
	if (!c || c == p || !c[1]) return 0;
	*c = 0;
	*host = p;
	*port = c + 1;
	return 1;
}

static void cmd_connect(int n, char *p) {
	char *host, *port;
	if (!split_hostport(p, &host, &port)) { respond(E_SYNTAX, NULL); return; }
	struct sockaddr_storage sa;
	socklen_t len;
	int e = lookup(host, port, &sa, &len);
	if (e) { set_state(n, ST_ERROR, e); respond(e, NULL); return; }
	sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd == BAD_SOCK) { set_state(n, ST_ERROR, E_LOST); respond(E_LOST, NULL); return; }
	set_nonblock(fd);
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
	if (connect(fd, (struct sockaddr *)&sa, len) != 0 && sock_err() != E_INPROGRESS
#ifndef _WIN32
	    && sock_err() != EINPROGRESS
#endif
	   ) {
		e = map_errno(sock_err());
		sock_close(fd);
		set_state(n, ST_ERROR, e);
		respond(e, NULL);
		return;
	}
	sk[n].fd = fd;
	sk[n].deadline = ms() + CONNECT_MS;
	sk[n].waiting = 1;
	busy = 1;
	set_state(n, ST_CONNECTING, 0);
}

static void cmd_listen(int n, char *p) {
	if (*p == ':') p++;
	int port = atoi(p);
	if (port <= 0 || port > 65535) { respond(E_SYNTAX, NULL); return; }
	sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd == BAD_SOCK) { respond(E_LOST, NULL); return; }
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
		int e = map_errno(sock_err());
		sock_close(fd);
		set_state(n, ST_ERROR, e);
		respond(e, NULL);
		return;
	}
	set_nonblock(fd);
	sk[n].lfd = fd;
	set_state(n, ST_LISTENING, 0);
	respond(E_OK, NULL);
}

static void cmd_httpget(int n, const char *url) {
	if (!*url || strchr(url, '"') || strchr(url, '\'')) { respond(E_SYNTAX, NULL); return; }
#ifdef _WIN32
	char cmd[300];
	snprintf(cmd, sizeof cmd, "curl -sfL --connect-timeout 10 \"%s\"", url);
	FILE *f = _popen(cmd, "rb");
	if (!f) { set_state(n, ST_ERROR, E_DOWNLOAD); respond(E_DOWNLOAD, NULL); return; }
#else
	int pfd[2];
	if (pipe(pfd) != 0) { respond(E_DOWNLOAD, NULL); return; }
	pid_t pid = fork();
	if (pid < 0) { close(pfd[0]); close(pfd[1]); respond(E_DOWNLOAD, NULL); return; }
	if (pid == 0) {
		dup2(pfd[1], 1);
		close(pfd[0]); close(pfd[1]);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
		/* none of the helper's own: the packet socket, /dev/mem, nbhost */
		for (int i = 3; i < 1024; i++) close(i);
		/* MiSTer's curl has no CA file configured (and the system bundle is
		 * old): use Downloader's bundle, which update_all keeps current,
		 * else the system one */
		static const char *const ca[] = {
			"/media/fat/Scripts/.config/downloader/cacert.pem",
			"/etc/ssl/certs/cacert.pem",
		};
		for (int i = 0; i < 2; i++)
			if (access(ca[i], R_OK) == 0)
				execlp("curl", "curl", "-sfL", "--connect-timeout", "10",
				       "--cacert", ca[i], "--", url, (char *)NULL);
		execlp("curl", "curl", "-sfL", "--connect-timeout", "10", "--", url, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
	FILE *f = fdopen(pfd[0], "rb");
	sk[n].pid = pid;
#endif
	sk[n].pipe = f;
	sk[n].waiting = 1;
	sk[n].got_data = 0;
	busy = 1;
	set_state(n, ST_CONNECTING, 0);
}

static void cmd_resolve(char *p) {
	struct sockaddr_storage sa;
	socklen_t len;
	if (!*p) { respond(E_SYNTAX, NULL); return; }
	if (lookup(p, "80", &sa, &len)) { respond(E_NOHOST, NULL); return; }
	char b[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &((struct sockaddr_in *)&sa)->sin_addr, b, sizeof b);
	respond(E_OK, b);
}

static void own_address(char *b, int n) {
	strcpy(b, "0.0.0.0");
#ifdef _WIN32
	char h[256];
	struct sockaddr_storage sa;
	socklen_t len;
	if (gethostname(h, sizeof h) == 0 && lookup(h, "80", &sa, &len) == 0)
		inet_ntop(AF_INET, &((struct sockaddr_in *)&sa)->sin_addr, b, n);
#else
	/* the first IPv4 address of an interface that is up and not loopback:
	 * wired or Wi-Fi, socket mode works over either */
	struct ifaddrs *ifs, *i;
	if (getifaddrs(&ifs) != 0) return;
	for (i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
		if ((i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
		if (!strcmp(i->ifa_name, "nbhost")) continue;
		inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, b, n);
		break;
	}
	freeifaddrs(ifs);
#endif
}

static void cmd_status(void) {
	char ip[INET_ADDRSTRLEN], h[64], m[MSGMAX];
	own_address(ip, sizeof ip);
	if (gethostname(h, sizeof h) != 0) strcpy(h, "MISTER");
	h[sizeof h - 1] = 0;
	snprintf(m, sizeof m, "%s,%s", ip, h);
	respond(E_OK, m);
}

static void cmd_ping(char *p) {
	if (!*p) { respond(E_SYNTAX, NULL); return; }
	for (char *c = p; *c; c++)   /* a host name, nothing for the shell */
		if (!(*c == '.' || *c == '-' || (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z'))) {
			respond(E_SYNTAX, NULL); return;
		}
	struct sockaddr_storage sa;
	socklen_t len;
	if (lookup(p, "80", &sa, &len)) { respond(E_NOHOST, NULL); return; }
	char cmd[200], line[256];
#ifdef _WIN32
	snprintf(cmd, sizeof cmd, "ping -n 1 -w 2000 %s", p);
#else
	snprintf(cmd, sizeof cmd, "ping -c 1 -W 2 %s 2>/dev/null", p);
#endif
	FILE *f = popen(cmd, "r");
	if (!f) { respond(E_LOST, NULL); return; }
	double t = -1;
	while (fgets(line, sizeof line, f)) {
		char *x = strstr(line, "time=");
		if (!x) x = strstr(line, "time<");
		if (x && t < 0) t = atof(x + 5);
	}
	pclose(f);
	if (t < 0) { respond(E_TIMEOUT, NULL); return; }
	char b[32];
	snprintf(b, sizeof b, "%d MS", (int)(t + 0.5));
	respond(E_OK, b);
}

static void command(void) {
	uint8_t seq = A[A_CMDSEQ];
	if (seq == last_seq || busy) return;
	barrier();
	last_seq = seq;
	int cmd = A[A_CMD], n = A[A_CMDSOCK];
	char p[160];
	payload(p, sizeof p);
	if (verbose_sk) fprintf(stderr, "netbridge: socket command %d socket %d \"%s\"\n", cmd, n, p);
	int needs_sock = cmd == C_CONNECT || cmd == C_LISTEN || cmd == C_HTTPGET || cmd == C_CLOSE;
	if (needs_sock && (n < 0 || n >= NSOCK)) { respond(E_BADSOCK, NULL); return; }
	if ((cmd == C_CONNECT || cmd == C_LISTEN || cmd == C_HTTPGET) && sk[n].state != ST_CLOSED) {
		respond(E_BADSOCK, NULL); return;
	}
	switch (cmd) {
	case C_CONNECT: cmd_connect(n, p); break;
	case C_LISTEN:  cmd_listen(n, p); break;
	case C_HTTPGET: cmd_httpget(n, p); break;
	case C_CLOSE:   close_sock(n); respond(E_OK, NULL); break;
	case C_RESOLVE: cmd_resolve(p); break;
	case C_STATUS:  cmd_status(); break;
	case C_PING:    cmd_ping(p); break;
	case C_RESET:   for (int i = 0; i < NSOCK; i++) close_sock(i); respond(E_OK, NULL); break;
	default:        respond(E_SYNTAX, NULL); break;
	}
}

/* ---------------------------------------------------------------- data */

/* room in the RX ring; a torn rx_tail reads as "full" */
static int rx_room(int n) {
	unsigned used = (uint16_t)(sk[n].rx_head - rd16(desc(n) + D_RXTAIL));
	return used > RXSIZE ? 0 : RXSIZE - (int)used;
}

static void rx_put(int n, const unsigned char *b, int len) {
	int base = A_RXRING + n * RXSIZE;
	for (int i = 0; i < len; i++)
		A[base + ((sk[n].rx_head + i) & (RXSIZE - 1))] = b[i];
	sk[n].rx_head = (uint16_t)(sk[n].rx_head + len);
	barrier();
	wr16(desc(n) + D_RXHEAD, sk[n].rx_head);
}

/* waiting bytes in the TX ring; a torn tx_head reads as "none yet" */
static int tx_avail(int n) {
	unsigned used = (uint16_t)(rd16(desc(n) + D_TXHEAD) - sk[n].tx_tail);
	return used > TXSIZE ? 0 : (int)used;
}

static int pipe_read(struct sk *s, unsigned char *b, int max, int *eof) {
	*eof = 0;
#ifdef _WIN32
	DWORD avail = 0;
	HANDLE h = (HANDLE)_get_osfhandle(_fileno(s->pipe));
	if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) { *eof = 1; return 0; }
	if (!avail) return 0;
	if ((int)avail > max) avail = (DWORD)max;
	DWORD got = 0;
	if (!ReadFile(h, b, avail, &got, NULL)) { *eof = 1; return 0; }
	return (int)got;
#else
	ssize_t r = read(fileno(s->pipe), b, (size_t)max);
	if (r > 0) return (int)r;
	if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) *eof = 1;
	return 0;
#endif
}

/* the exit status of a finished download: 0 good */
static int pipe_finish(int n) {
	struct sk *s = &sk[n];
	int ok;
#ifdef _WIN32
	ok = pclose(s->pipe) == 0;
#else
	int st = 0;
	fclose(s->pipe);
	waitpid(s->pid, &st, 0);
	s->pid = 0;
	ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
	s->pipe = NULL;
	return ok ? 0 : E_DOWNLOAD;
}

static int service_one(int n, long now) {
	struct sk *s = &sk[n];
	unsigned char b[RXSIZE];
	int work = 0;

	if (s->state == ST_CONNECTING && s->fd != BAD_SOCK) {
		struct pollfd p = { .fd = s->fd, .events = POLLOUT };
		if (poll(&p, 1, 0) > 0) {
			int e = 0;
			socklen_t l = sizeof e;
			getsockopt(s->fd, SOL_SOCKET, SO_ERROR, (char *)&e, &l);
			if (e) {
				sock_close(s->fd); s->fd = BAD_SOCK;
				set_state(n, ST_ERROR, map_errno(e));
				if (s->waiting) { s->waiting = 0; respond(map_errno(e), NULL); }
			}
			else {
				set_state(n, ST_OPEN, 0);
				if (s->waiting) { s->waiting = 0; respond(E_OK, NULL); }
			}
			work = 1;
		}
		else if (now > s->deadline) {
			sock_close(s->fd); s->fd = BAD_SOCK;
			set_state(n, ST_ERROR, E_TIMEOUT);
			if (s->waiting) { s->waiting = 0; respond(E_TIMEOUT, NULL); }
		}
		return work;
	}

	if (s->state == ST_LISTENING) {
		sock_t c = accept(s->lfd, NULL, NULL);
		if (c != BAD_SOCK) {
			sock_close(s->lfd); s->lfd = BAD_SOCK;
			set_nonblock(c);
			int one = 1;
			setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
			s->fd = c;
			set_state(n, ST_OPEN, 0);
			work = 1;
		}
		return work;
	}

	if (s->pipe) {   /* a download */
		int room = rx_room(n), eof = 0;
		if (room > 0) {
			int got = pipe_read(s, b, room, &eof);
			if (got > 0) {
				rx_put(n, b, got);
				if (s->state == ST_CONNECTING) set_state(n, ST_OPEN, 0);
				if (s->waiting) { s->waiting = 0; respond(E_OK, NULL); }
				work = 1;
			}
		}
		if (eof) {
			int e = pipe_finish(n);
			set_state(n, e ? ST_ERROR : ST_EOF, e);
			if (s->waiting) { s->waiting = 0; respond(e, NULL); }
			work = 1;
		}
		return work;
	}

	if (s->state != ST_OPEN || s->fd == BAD_SOCK) return 0;

	/* the guest's bytes out */
	int avail = tx_avail(n);
	if (avail > 0) {
		int base = A_TXRING + n * TXSIZE;
		for (int i = 0; i < avail; i++) b[i] = A[base + ((s->tx_tail + i) & (TXSIZE - 1))];
#ifdef _WIN32
		int sent = (int)send(s->fd, (const char *)b, avail, 0);
#else
		int sent = (int)send(s->fd, b, (size_t)avail, MSG_NOSIGNAL);   /* a dropped peer is no signal */
#endif
		if (sent > 0) {
			s->tx_tail = (uint16_t)(s->tx_tail + sent);
			barrier();
			wr16(desc(n) + D_TXTAIL, s->tx_tail);
			work = 1;
		}
		else if (sent < 0 && sock_err() != E_AGAIN
#ifndef _WIN32
		         && sock_err() != EWOULDBLOCK
#endif
		        ) {
			set_state(n, ST_ERROR, E_LOST);
			return 1;
		}
	}
	/* and the peer's in */
	int room = rx_room(n);
	if (room > 0) {
		int got = (int)recv(s->fd, (char *)b, room, 0);
		if (got > 0) { rx_put(n, b, got); work = 1; }
		else if (got == 0) { set_state(n, ST_EOF, 0); work = 1; }
		else if (sock_err() != E_AGAIN
#ifndef _WIN32
		         && sock_err() != EWOULDBLOCK
#endif
		        ) { set_state(n, ST_ERROR, E_LOST); work = 1; }
	}
	return work;
}

/* ---------------------------------------------------------------- interface */

void sk_attach(volatile uint8_t *area, int verbose) {
	A = area;
	verbose_sk = verbose;
	for (int i = 0; i < NSOCK; i++) {
		sk[i].fd = sk[i].lfd = BAD_SOCK;
		sk[i].pipe = NULL;
		close_sock(i);
	}
	busy = 0;
	/* carry on from the guest's sequence number: what is there now is
	 * either answered already or stale from before this helper */
	last_seq = A[A_CMDSEQ];
	A[A_RSPSEQ] = last_seq;
}

void sk_detach(void) {
	if (!A) return;
	for (int i = 0; i < NSOCK; i++) close_sock(i);
	A = NULL;
}

int sk_fds(struct pollfd *p, int max) {
	int k = 0;
	if (!A) return 0;
	for (int i = 0; i < NSOCK && k < max; i++) {
		if (sk[i].fd != BAD_SOCK) {
			p[k].fd = sk[i].fd;
			p[k].events = (short)((sk[i].state == ST_CONNECTING ? POLLOUT : 0) | (rx_room(i) ? POLLIN : 0));
			p[k].revents = 0;
			if (p[k].events) k++;
		}
		else if (sk[i].lfd != BAD_SOCK) {
			p[k].fd = sk[i].lfd; p[k].events = POLLIN; p[k].revents = 0; k++;
		}
#ifndef _WIN32
		else if (sk[i].pipe && rx_room(i)) {
			p[k].fd = fileno(sk[i].pipe); p[k].events = POLLIN; p[k].revents = 0; k++;
		}
#endif
	}
	return k;
}

int sk_service(long now) {
	if (!A) return 0;
	int work = 0;
	if (A[A_CMDSEQ] != last_seq && !busy) { command(); work = 1; }
	for (int i = 0; i < NSOCK; i++) work |= service_one(i, now);
	return work;
}

/* ---------------------------------------------------------------- test main */
#ifdef SK_TEST_MAIN
/* usage: sockets_test <area file> [-v]
 * Serves the 12 KB file as a socket-mode area, attaching and detaching on
 * the same heartbeat rule as netbridge. */
#include <signal.h>
#ifndef _WIN32
#  include <sys/mman.h>
#endif
static volatile int quit;
static void on_sig(int s) { (void)s; quit = 1; }

int main(int argc, char **argv) {
	if (argc < 2) { fprintf(stderr, "usage: %s <area file> [-v]\n", argv[0]); return 1; }
	int verbose = argc > 2 && !strcmp(argv[2], "-v");
	signal(SIGINT, on_sig);
#ifdef _WIN32
	WSADATA w;
	WSAStartup(MAKEWORD(2, 2), &w);
	HANDLE fh = CreateFileA(argv[1], GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (fh == INVALID_HANDLE_VALUE) { fprintf(stderr, "cannot open %s\n", argv[1]); return 1; }
	HANDLE mh = CreateFileMappingA(fh, NULL, PAGE_READWRITE, 0, 0x3000, NULL);
	volatile uint8_t *area = mh ? (volatile uint8_t *)MapViewOfFile(mh, FILE_MAP_ALL_ACCESS, 0, 0, 0x3000) : NULL;
#else
	signal(SIGPIPE, SIG_IGN);
	int fd = open(argv[1], O_RDWR | O_CREAT, 0644);
	if (fd < 0 || ftruncate(fd, 0x3000) != 0) { perror(argv[1]); return 1; }
	volatile uint8_t *area = mmap(NULL, 0x3000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (area == MAP_FAILED) area = NULL;
#endif
	if (!area) { fprintf(stderr, "cannot map %s\n", argv[1]); return 1; }
	fprintf(stderr, "sockets_test: serving %s\n", argv[1]);
	int active = 0, had = 0;
	uint8_t last_beat = 0;
	long last_beat_ms = 0;
	while (!quit) {
		struct pollfd p[8];
		int k = sk_fds(p, 8);
		if (k) poll(p, k, 1);
#ifdef _WIN32
		else Sleep(1);
#else
		else usleep(1000);
#endif
		long now = ms();
		int sig = area[0] == 0xE7 && area[1] == 3 && !memcmp((const void *)(area + 0x18), "MiSTNet", 7);
		uint8_t beat = area[0x1F];
		if (sig && had && beat != last_beat) last_beat_ms = now;
		last_beat = beat;
		had = sig;
		int want = sig && now - last_beat_ms < 1000 && last_beat_ms;
		if (want && !active) { sk_attach(area, verbose); active = 1; if (verbose) fprintf(stderr, "attached\n"); }
		if (!want && active) { sk_detach(); active = 0; area[0x0A] = 0; if (verbose) fprintf(stderr, "detached\n"); }
		if (active) {
			area[0x0A] = 0xA5;
			area[0x0B] = 3;
			sk_service(now);
		}
	}
	if (active) sk_detach();
	return 0;
}
#endif
