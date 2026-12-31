/*
 * libtcp: the platform contract.
 *
 * Every backend (c/posix.c, c/win32.c) implements exactly these symbols.
 * The C side is mechanism: one socket call, bounded by a timeout, failure
 * sorted into a portable kind. Policy is Echo: deadlines that span several
 * calls, trying each resolved address, write-all loops, frames, and when a
 * handle may be released.
 *
 * Handles are int64_t, so a POSIX fd and a Winsock SOCKET (UINT_PTR) both
 * fit. Every call that can fail takes a tcp_err the backend fills: no
 * thread-local, so nothing Echo does between the call and reading the
 * error can clobber it.
 *
 * timeout_ms: -1 waits forever, 0 polls once, > 0 waits at most that long.
 * No call raises a signal (no SIGPIPE), and no handle is inherited by a
 * child process.
 */

#ifndef LIBTCP_TCP_H
#define LIBTCP_TCP_H

#include <stdint.h>

/* failed: err->kind and err->code say why */
#define TCP_ERR (-1)

/* the peer closed its side cleanly: a read saw the end of the stream */
#define TCP_EOF (-2)

/* timeout_ms passed with no progress */
#define TCP_TIMEOUT (-3)

/* a try call would have had to wait */
#define TCP_AGAIN (-4)

/* this file cannot go through tcp_send_file (a filesystem or a system without it): copy it instead */
#define TCP_UNSUPPORTED (-5)

/*
 * Failure kinds: what a caller branches on, the same on every platform.
 * err->code keeps the OS number (errno, a WSA code, or for TCP_K_RESOLVE
 * the getaddrinfo code) for tcp_error_text.
 */
#define TCP_K_OTHER 0
#define TCP_K_REFUSED 1
#define TCP_K_RESET 2
#define TCP_K_UNREACHABLE 3
#define TCP_K_ADDR_IN_USE 4
#define TCP_K_ADDR_NOT_AVAILABLE 5
#define TCP_K_NO_FILES 6
#define TCP_K_RESOLVE 7
#define TCP_K_INVALID 8
#define TCP_K_DENIED 9
#define TCP_K_TIMED_OUT 10
#define TCP_K_SHUTDOWN 11

typedef struct tcp_err {
    int32_t kind;
    int32_t code;
} tcp_err;

/* tcp_addr.family: 4 and 6 are IPv4 and IPv6 */
#define TCP_FAMILY_UNIX 1

/*
 * An endpoint. IPv4 (family 4) keeps its address in bytes[0..3], IPv6 (6) in
 * all of bytes. A unix socket (TCP_FAMILY_UNIX) keeps its path in path,
 * NUL-terminated, and an empty path is an unnamed one (the client end of a
 * connection); port and bytes are 0.
 */
typedef struct tcp_addr {
    uint8_t family;
    uint8_t pad;
    uint16_t port;
    uint32_t scope;
    uint8_t bytes[16];
    uint8_t path[108];
} tcp_addr;

/* tcp_listen flags */
#define TCP_LISTEN_REUSE_PORT 1
#define TCP_LISTEN_DUAL_STACK 2

/* tcp_shutdown how */
#define TCP_SHUT_READ 0
#define TCP_SHUT_WRITE 1
#define TCP_SHUT_BOTH 2

/* tcp_set_option opt */
#define TCP_OPT_NODELAY 1
#define TCP_OPT_KEEPALIVE 2
#define TCP_OPT_SEND_BUFFER 3
#define TCP_OPT_RECV_BUFFER 4

/*
 * Resolve host:port into at most max addresses, in the order the system
 * prefers. passive asks for addresses to listen on. Returns how many (at
 * least 1), or TCP_ERR.
 */
int32_t tcp_resolve(const char *host, int32_t port, int32_t passive, tcp_addr *out, int32_t max, tcp_err *err);

/* a numeric address ("127.0.0.1", "::1", "fe80::1%en0") with no lookup; 0, or TCP_ERR (kind invalid) */
int32_t tcp_parse(const char *text, int32_t port, tcp_addr *out, tcp_err *err);

/* the address without its port, as text, into buf (always terminated); returns its length */
int32_t tcp_addr_text(const tcp_addr *addr, char *buf, int32_t len);

/* the longest unix socket path the platform takes, in bytes, without the NUL */
int32_t tcp_unix_path_max(void);

/*
 * A file's identity, which a new file on the same path never shares: device
 * and inode on POSIX, volume serial and file index on Windows.
 */
typedef struct tcp_file_id {
    uint64_t dev;
    uint64_t ino;
} tcp_file_id;

/* the identity of the unix socket file at path: 0, or -1 when path is not one */
int32_t tcp_socket_id(const char *path, tcp_file_id *out);

/*
 * Remove a unix socket's file, but only when path is one (never a plain
 * file someone named the same) and still the file id names (never one
 * another listener put on the path since): 0 when removed, -1 otherwise.
 */
int32_t tcp_unlink_socket(const char *path, const tcp_file_id *id);

/*
 * Remove the unix socket file at path when nothing listens on it any more
 * (its listener died and left it): 0 when removed, -1 otherwise. A live
 * listener is left be, and so is any file that is not a socket. macOS
 * refuses a connect to a full backlog the same way it refuses a dead
 * socket, so such a listener reads as dead: its file is removed and its
 * path taken, though it keeps the connections it has.
 */
int32_t tcp_unlink_stale(const char *path);

/*
 * A listener is opaque, not a socket: each backend keeps in it what it
 * needs to cancel an accept (where a shutdown of a listening socket wakes
 * nobody, a wake). tcp_listener_socket is the socket inside, for
 * tcp_local and tcp_poll_ctl; the listener owns it.
 */

/* listen on one address: a listener, or TCP_ERR */
int64_t tcp_listen(const tcp_addr *at, int32_t backlog, int32_t flags, tcp_err *err);

int64_t tcp_listener_socket(int64_t l);

/* the next connection, its peer in *peer; TCP_TIMEOUT when nobody connected in time */
int64_t tcp_accept(int64_t l, int32_t timeout_ms, tcp_addr *peer, tcp_err *err);

/* the next connection if one is waiting, else TCP_AGAIN */
int64_t tcp_try_accept(int64_t l, tcp_addr *peer, tcp_err *err);

/* tcp_cancel for a listener: every accept waiting on l, and every one after, returns at once */
void tcp_listener_cancel(int64_t l);

/* release the listener and its socket; safe on a negative one */
void tcp_listener_close(int64_t l);

/*
 * connect to one address: a handle, TCP_TIMEOUT, or TCP_ERR. from, when
 * not NULL and its family not 0, is the local address bound first: the
 * family of to, never a unix one (TCP_K_INVALID). Port 0 in it leaves the
 * port to the system, picked at the connect where the OS can
 * (IP_BIND_ADDRESS_NO_PORT on Linux).
 */
int64_t tcp_connect(const tcp_addr *to, const tcp_addr *from, int32_t timeout_ms, tcp_err *err);

/*
 * A connect that does not wait: the handle, with *done 1 when it connected
 * at once (loopback, a unix socket) and 0 while it is in progress, or
 * TCP_ERR. An in-progress handle turns writable when the connect is over,
 * either way; tcp_connect_finish says which. from as for tcp_connect.
 */
int64_t tcp_connect_start(const tcp_addr *to, const tcp_addr *from, int32_t *done, tcp_err *err);

/*
 * Where a started connect is: 0 connected, TCP_AGAIN still in progress, or
 * TCP_ERR with why it failed. It never closes the handle: the caller does.
 */
int32_t tcp_connect_finish(int64_t h, tcp_err *err);

/* the local endpoint of a handle; 0, or TCP_ERR */
int32_t tcp_local(int64_t h, tcp_addr *out, tcp_err *err);

/* the remote endpoint of a connected handle; 0, or TCP_ERR */
int32_t tcp_peer(int64_t h, tcp_addr *out, tcp_err *err);

/*
 * Take over a connected socket something else made (another library's
 * accept): make it what every handle here is (non-blocking, not inherited
 * by a child, no SIGPIPE) and read its peer into *peer. 0, or TCP_ERR. It
 * never closes h, failed or not: the caller does.
 */
int32_t tcp_adopt(int64_t h, tcp_addr *peer, tcp_err *err);

/*
 * Turn a handle blocking (on 1) or back to non-blocking (0), for one that
 * leaves libtcp for code that expects a blocking socket; 0, or TCP_ERR.
 */
int32_t tcp_blocking(int64_t h, int32_t on, tcp_err *err);

/* > 0 bytes read, TCP_EOF, TCP_TIMEOUT, or TCP_ERR; never 0 */
int64_t tcp_recv(int64_t h, uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_err *err);

/* a gather send of a then b, either may be empty: bytes sent from the two in order (may be fewer than alen + blen), TCP_TIMEOUT, or TCP_ERR */
int64_t tcp_sendv(int64_t h, const uint8_t *a, int64_t alen, const uint8_t *b, int64_t blen, int32_t timeout_ms, tcp_err *err);

/* a recv that never waits: TCP_AGAIN instead */
int64_t tcp_try_recv(int64_t h, uint8_t *buf, int64_t len, tcp_err *err);

/* the gathered try send: bytes sent from a then b, in order, or TCP_AGAIN */
int64_t tcp_try_sendv(int64_t h, const uint8_t *a, int64_t alen, const uint8_t *b, int64_t blen, tcp_err *err);

/*
 * Up to count bytes of the open file file, from offset, onto h without
 * waiting, copied by the kernel where it can. The file's own position is not
 * used. Bytes sent (may be fewer than count), 0 when the file ended at
 * offset, TCP_AGAIN, TCP_UNSUPPORTED, or TCP_ERR. file is a C runtime
 * descriptor, on Windows too. There the position moves during the call and is
 * put back, so no other thread may read the file by its position meanwhile.
 */
int64_t tcp_send_file(int64_t h, int32_t file, int64_t offset, int64_t count, tcp_err *err);

/* up to len bytes of file from offset into buf: how many, 0 at its end, or TCP_ERR. The position as in tcp_send_file */
int64_t tcp_read_file(int32_t file, int64_t offset, uint8_t *buf, int64_t len, tcp_err *err);

/* how many bytes file has from offset on, by its size: 0 past its end, and when it has no size (a pipe, a device) */
int64_t tcp_file_left(int32_t file, int64_t offset);

/*
 * Wait until h is ready for interest (TCP_EV_READ and/or TCP_EV_WRITE), or
 * has hung up or failed, so the next call on it says how: 1, 0 when
 * timeout_ms passed first, or TCP_ERR. TCP_AGAIN, on Windows, before the time
 * is up: a tcp_cancel may not wake the wait there, so the caller looks whether
 * it closed h, and calls again with the time left.
 */
int32_t tcp_wait(int64_t h, int32_t interest, int32_t timeout_ms, tcp_err *err);

/* half or full shutdown; 0, or TCP_ERR */
int32_t tcp_shutdown(int64_t h, int32_t how, tcp_err *err);

/*
 * Wake every call blocked on connection h, on any thread: it returns at
 * once, and so does every call made on h after this. The handle stays open
 * until tcp_close.
 *
 * What a cancelled call returns is the backend's: data already there,
 * TCP_EOF, TCP_TIMEOUT, or TCP_ERR of any kind (POSIX cancels with a
 * shutdown, and a recv after it reads the end). The caller that cancelled
 * knows why the call ended; it must not read the result as the peer's doing.
 * Same for tcp_listener_cancel.
 */
void tcp_cancel(int64_t h);

/* release a connection; safe on a negative one */
void tcp_close(int64_t h);

/*
 * A datagram socket (UDP) bound to at, IPv4 or IPv6. With shared not 0 other
 * sockets may bind the same port as well, as everybody who listens to one
 * multicast group on a machine does. Closed with tcp_close; its endpoint
 * is tcp_local. tcp_cancel wakes nobody here: a receive ends at its timeout.
 */
int64_t tcp_udp_open(const tcp_addr *at, int32_t shared, tcp_err *err);

/*
 * Hear what is sent to the IPv4 multicast group, and send to groups, through
 * the interface whose own address through is; NULL leaves the interface to
 * the system. 0, or TCP_ERR.
 */
int32_t tcp_udp_join(int64_t h, const tcp_addr *group, const tcp_addr *through, tcp_err *err);

/* one datagram to one address, whole or not at all: 0, TCP_TIMEOUT, or TCP_ERR */
int32_t tcp_udp_send(int64_t h, const tcp_addr *to, const uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_err *err);

/*
 * The next datagram, and who sent it: its size, which may be 0, TCP_TIMEOUT,
 * or TCP_ERR. What does not fit in len is lost.
 */
int64_t tcp_udp_recv(int64_t h, uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_addr *from, tcp_err *err);

/* set one option; 0, or TCP_ERR. KEEPALIVE takes the idle seconds, 0 turns it off */
int32_t tcp_set_option(int64_t h, int32_t opt, int64_t value, tcp_err *err);

/*
 * A wake: something one thread signals so another stops waiting. Its
 * pollable handle is readable while it is signalled. Opaque, 0 is none.
 */
int64_t tcp_wake_open(tcp_err *err);
int64_t tcp_wake_handle(int64_t w);
void tcp_wake_signal(int64_t w);
void tcp_wake_drain(int64_t w);
void tcp_wake_close(int64_t w);

/* wait until w is signalled or timeout_ms passes: 1 signalled, 0 timed out, TCP_ERR */
int32_t tcp_wake_wait(int64_t w, int32_t timeout_ms, tcp_err *err);

/* the OS text for a failure into buf (always terminated); returns its length */
int32_t tcp_error_text(int32_t kind, int32_t code, char *buf, int32_t len);

/*
 * Readiness: epoll on Linux, kqueue on macOS, wepoll (AFD) on Windows.
 * Level or oneshot, never edge: wepoll has no edge mode, so neither does
 * the contract. A oneshot registration reports once, then stays quiet
 * until it is modified again.
 */

#define TCP_EV_READ 1
#define TCP_EV_WRITE 2
#define TCP_EV_HANGUP 4
#define TCP_EV_ERROR 8

/*
 * With TCP_EV_READ in an ADD: the handle is a listener several polls watch,
 * and a new connection should wake one of them, not all. Linux has that
 * (EPOLLEXCLUSIVE). Elsewhere it is a plain registration: every poll hears of
 * the connection, and those that lose the race to accept find nothing.
 */
#define TCP_EV_SHARED 16

/* the most events one tcp_poll_wait hands back, whatever max asks for */
#define TCP_POLL_BATCH 256

#define TCP_POLL_ADD 0
#define TCP_POLL_MODIFY 1
#define TCP_POLL_REMOVE 2

typedef struct tcp_event {
    uint64_t token;
    uint32_t flags;
    uint32_t pad;
} tcp_event;

int64_t tcp_poll_open(tcp_err *err);

/* interest is TCP_EV_READ and/or TCP_EV_WRITE; 0, or TCP_ERR */
int32_t tcp_poll_ctl(int64_t p, int32_t op, int64_t h, uint64_t token, int32_t interest, int32_t oneshot, tcp_err *err);

/* ready handles into out, one event per token; how many (0 on a timeout), or TCP_ERR */
int32_t tcp_poll_wait(int64_t p, tcp_event *out, int32_t max, int32_t timeout_ms, tcp_err *err);

void tcp_poll_close(int64_t p);

#endif
