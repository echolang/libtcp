/*
 * libtcp on POSIX (macOS, Linux): the c/tcp.h contract over BSD sockets.
 *
 * Every socket is non-blocking and CLOEXEC. A call waits with poll() up to
 * its timeout, then tries the operation; EAGAIN waits again until the
 * deadline. A send and an accept try once before the first wait: they
 * usually find room or a connection. Try calls skip the wait and answer
 * TCP_AGAIN.
 *
 * A failure becomes a TCP_K_* kind where it happens, handed back through
 * the caller's tcp_err, errno kept beside it for the text.
 *
 * Linux sockets are born CLOEXEC (SOCK_CLOEXEC, accept4). macOS has no
 * atomic form: the flag is set right after, and a fork in that gap inherits
 * the fd. Readiness is epoll on Linux, kqueue on macOS. A wake is an
 * eventfd on Linux and a pipe on macOS.
 */

#if defined(__linux__)
/* accept4, SOCK_CLOEXEC and eventfd; it also makes strerror_r the GNU one, handled below */
#define _GNU_SOURCE
#endif

#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#define TCP_EPOLL 1
/* Linux 4.2; a libc older than that leaves it out */
#ifndef IP_BIND_ADDRESS_NO_PORT
#define IP_BIND_ADDRESS_NO_PORT 24
#endif
#else
#include <pthread.h>
#include <sys/event.h>
#define TCP_KQUEUE 1
#endif

#if defined(__APPLE__)
/* BSD sockaddrs carry their own length */
#define TCP_SUN_LEN 1

/* <sys/socket.h> hides it under _POSIX_C_SOURCE */
struct sf_hdtr;
extern int sendfile(int, int, off_t, off_t *, struct sf_hdtr *, int);
#endif

#include "common.h"

/*
 * A listener on Linux is its socket: a shutdown wakes a poll blocked on it, and every accept
 * after it fails. On macOS a shutdown wakes nothing, so a listener is a record that also holds
 * the wake tcp_listener_cancel signals.
 */
#if defined(__linux__)
#define LISTENER_IS_SOCKET 1
#else
typedef struct listener {
    int fd;
    int64_t wake;
} listener;
#endif

/* Linux makes a socket CLOEXEC and non-blocking in the call that creates it */
#if defined(__linux__) && defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
#define BORN_READY 1
#endif

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

/*
 * The most one recv or sendmsg moves. Darwin refuses a single I/O over INT_MAX with EINVAL, and
 * Linux cuts one short near 2 GiB anyway: asking for less is a short count the callers handle.
 */
#define IO_MAX ((int64_t)1 << 30)

static int32_t kind_of(int code)
{
    switch (code) {
    case ECONNREFUSED:
        return TCP_K_REFUSED;
    case ECONNRESET:
    case ECONNABORTED:
    case EPIPE:
    case ENOTCONN:
    case ENETRESET:
        return TCP_K_RESET;
    case EHOSTUNREACH:
    case ENETUNREACH:
    case ENETDOWN:
#ifdef EHOSTDOWN
    case EHOSTDOWN:
#endif
        return TCP_K_UNREACHABLE;
    case EADDRINUSE:
        return TCP_K_ADDR_IN_USE;
    case EADDRNOTAVAIL:
        return TCP_K_ADDR_NOT_AVAILABLE;
    case EMFILE:
    case ENFILE:
        return TCP_K_NO_FILES;
    case EACCES:
    case EPERM:
        return TCP_K_DENIED;
    case ETIMEDOUT:
        return TCP_K_TIMED_OUT;
    case EINVAL:
    case EBADF:
    case ENOTSOCK:
    case EAFNOSUPPORT:
        return TCP_K_INVALID;
#ifdef ESHUTDOWN
    case ESHUTDOWN:
        return TCP_K_SHUTDOWN;
#endif
    default:
        return TCP_K_OTHER;
    }
}

static int64_t now_ms(void)
{
    struct timespec ts;

#if defined(__APPLE__)
    /* the same clock without the wall time macOS works CLOCK_MONOTONIC out from: about half the cost */
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* 1 ready, 0 timed out, 2 woken by wake_fd (-1 for none), TCP_ERR failed */
static int wait_for(int fd, short events, int64_t deadline, int wake_fd, tcp_err *err)
{
    struct pollfd p[2];
    nfds_t n = wake_fd >= 0 ? 2 : 1;
    int rc;

    for (;;) {
        p[0].fd = fd;
        p[0].events = events;
        p[0].revents = 0;
        p[1].fd = wake_fd;
        p[1].events = POLLIN;
        p[1].revents = 0;

        rc = poll(p, n, left_ms(deadline));
        if (rc > 0) {
            if (n == 2 && p[1].revents != 0) {
                return 2;
            }

            if (p[0].revents & POLLNVAL) {
                return (int)fail(err, EBADF);
            }

            /* POLLHUP and POLLERR count as ready: the operation reports what happened */
            return 1;
        }

        if (rc == 0) {
            return 0;
        }

        if (errno != EINTR) {
            return (int)fail(err, errno);
        }
    }
}

static int would_block(int code)
{
    return code == EAGAIN || code == EWOULDBLOCK;
}

/*
 * A failed call on a connected socket. macOS answers EINVAL to an option or getsockname on a
 * socket whose connection is already gone, which reads as a bad argument: when the socket has
 * no peer any more, it is reported as the reset it is.
 */
static int64_t fail_on(int fd, tcp_err *err, int code)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;

    if (code == EINVAL && getpeername(fd, (struct sockaddr *)&ss, &sl) != 0 && errno == ENOTCONN) {
        return fail(err, ENOTCONN);
    }

    return fail(err, code);
}

/* one ioctl per flag, where an fcntl would take a read and a write each */
static int nonblocking_cloexec(int fd)
{
    int one = 1;

    if (ioctl(fd, FIOCLEX) != 0 || ioctl(fd, FIONBIO, &one) != 0) {
        return -1;
    }

    return 0;
}

/* a socket made CLOEXEC, non-blocking and SIGPIPE-free, whatever it was born as */
static int make_ready(int fd)
{
    int one = 1;

    if (nonblocking_cloexec(fd) != 0) {
        return -1;
    }

#ifdef SO_NOSIGPIPE
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) {
        return -1;
    }
#endif

    (void)one;
    return 0;
}

/* a new socket made CLOEXEC, non-blocking and SIGPIPE-free, where it was not born so */
static int prepare(int fd)
{
#ifdef BORN_READY
    /* already both, and every send passes MSG_NOSIGNAL: nothing is left to do */
    (void)fd;
    return 0;
#else
    return make_ready(fd);
#endif
}

/* a socket that is CLOEXEC and non-blocking from its first instant where the OS allows it */
static int open_socket(int family)
{
#ifdef BORN_READY
    return socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#else
    return socket(family, SOCK_STREAM, 0);
#endif
}

static int64_t lookup(const char *host, int32_t port, int flags, tcp_addr *out, int32_t max, tcp_err *err)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *it;
    char portstr[16];
    int32_t n = 0;
    int rc;

    if (host == NULL || host[0] == '\0' || port < 0 || port > UINT16_MAX || out == NULL || max <= 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | flags;

    snprintf(portstr, sizeof portstr, "%d", (int)port);

    rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0) {
        if (rc == EAI_SYSTEM) {
            return fail(err, errno);
        }

        /* a numeric parse that does not parse is bad input, not a failed lookup */
        if (flags & AI_NUMERICHOST) {
            return fail_as(err, TCP_K_INVALID, EINVAL);
        }

        return fail_as(err, TCP_K_RESOLVE, rc);
    }

    for (it = res; it != NULL && n < max; it = it->ai_next) {
        if (it->ai_family == AF_INET || it->ai_family == AF_INET6) {
            from_sockaddr(it->ai_addr, (size_t)it->ai_addrlen, &out[n]);
            n++;
        }
    }

    freeaddrinfo(res);

    if (n == 0) {
        return fail_as(err, TCP_K_RESOLVE, EAI_NONAME);
    }

    return n;
}

int32_t tcp_resolve(const char *host, int32_t port, int32_t passive, tcp_addr *out, int32_t max, tcp_err *err)
{
    return (int32_t)lookup(host, port, passive ? AI_PASSIVE : 0, out, max, err);
}

int32_t tcp_parse(const char *text, int32_t port, tcp_addr *out, tcp_err *err)
{
    int64_t n = lookup(text, port, AI_NUMERICHOST, out, 1, err);

    return n < 0 ? (int32_t)n : 0;
}

int32_t tcp_addr_text(const tcp_addr *addr, char *buf, int32_t len)
{
    struct sockaddr_storage ss;
    socklen_t sl;

    if (buf == NULL || len <= 0) {
        return 0;
    }

    buf[0] = '\0';
    if (addr->family == TCP_FAMILY_UNIX) {
        return unix_text(addr, buf, len);
    }

    if (to_sockaddr(addr, &ss, &sl) != 0) {
        return 0;
    }

    /* NI_NUMERICHOST: no lookup, and an IPv6 scope comes out as %interface */
    if (getnameinfo((struct sockaddr *)&ss, sl, buf, (socklen_t)len, NULL, 0, NI_NUMERICHOST) != 0) {
        buf[0] = '\0';
        return 0;
    }

    return (int32_t)strlen(buf);
}

int64_t tcp_listen(const tcp_addr *at, int32_t backlog, int32_t flags, tcp_err *err)
{
    struct sockaddr_storage ss;
    socklen_t sl;
    int fd;
    int one = 1;
    int v6only;

    if (at == NULL || to_sockaddr(at, &ss, &sl) != 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (backlog <= 0) {
        backlog = SOMAXCONN;
    }

    fd = open_socket(ss.ss_family);
    if (fd < 0) {
        return fail(err, errno);
    }

    if (prepare(fd) != 0) {
        goto failed;
    }

    /* port reuse is a TCP matter: a unix socket's file is what is taken */
    if (ss.ss_family != AF_UNIX && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0) {
        goto failed;
    }

#ifdef SO_REUSEPORT
    if (ss.ss_family != AF_UNIX && (flags & TCP_LISTEN_REUSE_PORT) && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) != 0) {
        goto failed;
    }
#endif

    if (ss.ss_family == AF_INET6) {
        /* one family unless asked: "::" then takes IPv4 too, as ::ffff:a.b.c.d */
        v6only = (flags & TCP_LISTEN_DUAL_STACK) ? 0 : 1;
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only) != 0) {
            goto failed;
        }
    }

    if (bind(fd, (struct sockaddr *)&ss, sl) != 0 || listen(fd, backlog) != 0) {
        goto failed;
    }

#ifdef LISTENER_IS_SOCKET
    return fd;
#else
    {
        listener *l = (listener *)malloc(sizeof *l);

        if (l == NULL) {
            close(fd);
            return fail_as(err, TCP_K_OTHER, ENOMEM);
        }

        l->fd = fd;
        l->wake = tcp_wake_open(err);
        if (l->wake == TCP_ERR) {
            close(fd);
            free(l);
            return TCP_ERR;
        }

        return (int64_t)(intptr_t)l;
    }
#endif

failed:
    {
        int code = errno;

        close(fd);
        return fail(err, code);
    }
}

/* the accepted fd, or -1 with errno set */
static int accept_one(int listener, tcp_addr *peer)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    int fd;

#ifdef BORN_READY
    fd = accept4(listener, (struct sockaddr *)&ss, &sl, SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
    fd = accept(listener, (struct sockaddr *)&ss, &sl);
#endif
    if (fd < 0) {
        return -1;
    }

    /*
     * macOS answers EINVAL to setting up a socket whose peer has already gone (a unix client
     * that connected and closed before the accept): that connection died on the way in, which
     * is its failure and not the listener's, so it is skipped like any aborted one
     */
    if (prepare(fd) != 0) {
        close(fd);
        errno = ECONNABORTED;
        return -1;
    }

    if (peer != NULL) {
        from_sockaddr((struct sockaddr *)&ss, (size_t)sl, peer);
    }

    return fd;
}

/* a client that gave up between the wake and the accept is not this listener's failure */
static int accept_again(int code)
{
#if defined(__linux__)
    /*
     * Linux hands a new connection's pending network error back from accept itself, and
     * accept(2) says to retry these as EAGAIN: it is that connection's, not the listener's.
     */
    switch (code) {
    case ENETDOWN:
    case EPROTO:
    case ENOPROTOOPT:
    case EHOSTDOWN:
    case ENONET:
    case EHOSTUNREACH:
    case EOPNOTSUPP:
    case ENETUNREACH:
        return 1;
    default:
        break;
    }
#endif

    return code == EINTR || would_block(code) || code == ECONNABORTED;
}

int64_t tcp_listener_socket(int64_t l)
{
#ifdef LISTENER_IS_SOCKET
    return l;
#else
    return ((listener *)(intptr_t)l)->fd;
#endif
}

int64_t tcp_accept(int64_t l, int32_t timeout_ms, tcp_addr *peer, tcp_err *err)
{
    int64_t deadline;
    int sock = (int)tcp_listener_socket(l);
#ifdef LISTENER_IS_SOCKET
    int wake_fd = -1;
#else
    int wake_fd = (int)tcp_wake_handle(((listener *)(intptr_t)l)->wake);
#endif
    int ready;
    int fd;

    /* under load a connection is usually waiting already: take it before paying for a poll */
    fd = accept_one(sock, peer);
    if (fd >= 0) {
        return fd;
    }

    if (!accept_again(errno)) {
        return fail(err, errno);
    }

    deadline = deadline_of(timeout_ms);
    for (;;) {
        ready = wait_for(sock, POLLIN, deadline, wake_fd, err);
        if (ready < 0) {
            return TCP_ERR;
        }

        if (ready == 2) {
            return fail_as(err, TCP_K_SHUTDOWN, 0);
        }

        if (ready == 0) {
            return TCP_TIMEOUT;
        }

        fd = accept_one(sock, peer);
        if (fd >= 0) {
            return fd;
        }

        if (!accept_again(errno)) {
            return fail(err, errno);
        }

        if (left_ms(deadline) == 0) {
            return TCP_TIMEOUT;
        }
    }
}

int64_t tcp_try_accept(int64_t l, tcp_addr *peer, tcp_err *err)
{
    int fd = accept_one((int)tcp_listener_socket(l), peer);

    if (fd >= 0) {
        return fd;
    }

    if (accept_again(errno)) {
        return TCP_AGAIN;
    }

    return fail(err, errno);
}

void tcp_listener_cancel(int64_t l)
{
#ifdef LISTENER_IS_SOCKET
    (void)shutdown((int)l, SHUT_RDWR);
#else
    /* never drained: every accept after this finds it signalled */
    tcp_wake_signal(((listener *)(intptr_t)l)->wake);
#endif
}

void tcp_listener_close(int64_t l)
{
#ifdef LISTENER_IS_SOCKET
    if (l >= 0) {
        close((int)l);
    }
#else
    listener *it = (listener *)(intptr_t)l;

    if (it == NULL || l < 0) {
        return;
    }

    close(it->fd);
    tcp_wake_close(it->wake);
    free(it);
#endif
}

/*
 * Bind a socket about to connect to from: 0, or -1 with errno set. With no port, Linux is told to
 * pick it at the connect (IP_BIND_ADDRESS_NO_PORT), where the destination is known, so one local
 * port serves connections to many destinations instead of each bind taking one of its own.
 */
static int bind_from(int fd, const struct sockaddr_storage *ss, socklen_t sl, uint16_t port)
{
#if defined(__linux__)
    int one = 1;

    /* best effort: a kernel before 4.2 binds the port at once, as everywhere else */
    if (port == 0) {
        (void)setsockopt(fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &one, sizeof one);
    }
#else
    (void)port;
#endif

    return bind(fd, (const struct sockaddr *)ss, sl);
}

int64_t tcp_connect_start(const tcp_addr *to, const tcp_addr *from, int32_t *done, tcp_err *err)
{
    struct sockaddr_storage ss;
    struct sockaddr_storage local;
    socklen_t sl;
    socklen_t ll = 0;
    int bound = from != NULL && from->family != 0;
    int fd;
    int code;

    *done = 0;
    if (to == NULL || to_sockaddr(to, &ss, &sl) != 0 || (to->family != TCP_FAMILY_UNIX && to->port == 0)) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    /* a local address binds a TCP connect of its own family: a unix one has no use for it */
    if (bound && (from->family != to->family || from->family == TCP_FAMILY_UNIX || to_sockaddr(from, &local, &ll) != 0)) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    fd = open_socket(ss.ss_family);
    if (fd < 0) {
        return fail(err, errno);
    }

    if (prepare(fd) != 0 || (bound && bind_from(fd, &local, ll, from->port) != 0)) {
        code = errno;
        close(fd);
        return fail(err, code);
    }

    if (connect(fd, (struct sockaddr *)&ss, sl) == 0) {
        *done = 1;
        return fd;
    }

    code = errno;
    if (code == EINPROGRESS || code == EINTR) {
        return fd;
    }

    close(fd);
    /* a unix listener whose backlog is full answers EAGAIN: nobody takes the connection */
    if (code == EAGAIN && ss.ss_family == AF_UNIX) {
        return fail_as(err, TCP_K_REFUSED, ECONNREFUSED);
    }

    return fail(err, code);
}

/* the outcome of a connect the socket has reported writable for: 0, or TCP_ERR */
static int32_t connect_result(int fd, tcp_err *err)
{
    int soerr = 0;
    socklen_t solen = sizeof soerr;

    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &solen) != 0) {
        return (int32_t)fail(err, errno);
    }

    if (soerr != 0) {
        return (int32_t)fail(err, soerr);
    }

    return 0;
}

int32_t tcp_connect_finish(int64_t h, tcp_err *err)
{
    int ready = wait_for((int)h, POLLOUT, deadline_of(0), -1, err);

    if (ready < 0) {
        return TCP_ERR;
    }

    if (ready == 0) {
        return TCP_AGAIN;
    }

    return connect_result((int)h, err);
}

int64_t tcp_connect(const tcp_addr *to, const tcp_addr *from, int32_t timeout_ms, tcp_err *err)
{
    int64_t deadline = deadline_of(timeout_ms);
    int32_t done;
    int64_t fd;
    int ready;

    fd = tcp_connect_start(to, from, &done, err);
    if (fd < 0 || done) {
        return fd;
    }

    ready = wait_for((int)fd, POLLOUT, deadline, -1, err);
    if (ready <= 0) {
        close((int)fd);
        return ready == 0 ? TCP_TIMEOUT : TCP_ERR;
    }

    if (connect_result((int)fd, err) != 0) {
        close((int)fd);
        return TCP_ERR;
    }

    return fd;
}

/* a handle's own endpoint, or its peer's; 0, or TCP_ERR */
static int32_t endpoint(int64_t h, int peer, tcp_addr *out, tcp_err *err)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    int rc = peer ? getpeername((int)h, (struct sockaddr *)&ss, &sl) : getsockname((int)h, (struct sockaddr *)&ss, &sl);

    if (rc != 0) {
        return (int32_t)fail_on((int)h, err, errno);
    }

    from_sockaddr((struct sockaddr *)&ss, (size_t)sl, out);
    return 0;
}

int32_t tcp_local(int64_t h, tcp_addr *out, tcp_err *err)
{
    return endpoint(h, 0, out, err);
}

int32_t tcp_peer(int64_t h, tcp_addr *out, tcp_err *err)
{
    return endpoint(h, 1, out, err);
}

int32_t tcp_adopt(int64_t h, tcp_addr *peer, tcp_err *err)
{
    if (h < 0) {
        return (int32_t)fail_as(err, TCP_K_INVALID, EBADF);
    }

    /* born elsewhere: neither Linux's SOCK_ flags nor accept4 made it ready, so prepare() cannot be trusted to */
    if (make_ready((int)h) != 0) {
        return (int32_t)fail_on((int)h, err, errno);
    }

    return tcp_peer(h, peer, err);
}

int32_t tcp_blocking(int64_t h, int32_t on, tcp_err *err)
{
    int nb = on ? 0 : 1;

    if (ioctl((int)h, FIONBIO, &nb) != 0) {
        return (int32_t)fail_on((int)h, err, errno);
    }

    return 0;
}

int32_t tcp_unix_path_max(void)
{
    struct sockaddr_un un;

    return (int32_t)sizeof un.sun_path - 1;
}

int32_t tcp_socket_id(const char *path, tcp_file_id *out)
{
    struct stat st;

    /* lstat: a symlink to a socket is not one, and is never removed in its place */
    if (path == NULL || out == NULL || lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) {
        return -1;
    }

    out->dev = (uint64_t)st.st_dev;
    out->ino = (uint64_t)st.st_ino;
    return 0;
}

int32_t tcp_unlink_socket(const char *path, const tcp_file_id *id)
{
    tcp_file_id now;

    if (id == NULL || tcp_socket_id(path, &now) != 0 || now.dev != id->dev || now.ino != id->ino) {
        return -1;
    }

    /* POSIX has no unlink by identity: one that swaps the file in between can write the directory, and could remove it as well */
    return unlink(path) == 0 ? 0 : -1;
}

int32_t tcp_unlink_stale(const char *path)
{
    tcp_file_id id;
    tcp_addr at;
    struct sockaddr_storage ss;
    socklen_t sl;
    size_t n;
    int fd;
    int rc;
    int code;

    if (tcp_socket_id(path, &id) != 0) {
        return -1;
    }

    n = strlen(path);
    if (n >= sizeof at.path) {
        return -1;
    }

    memset(&at, 0, sizeof at);
    at.family = TCP_FAMILY_UNIX;
    memcpy(at.path, path, n);
    if (to_sockaddr(&at, &ss, &sl) != 0) {
        return -1;
    }

    fd = open_socket(AF_UNIX);
    if (fd < 0) {
        return -1;
    }

    if (prepare(fd) != 0) {
        close(fd);
        return -1;
    }

    rc = connect(fd, (struct sockaddr *)&ss, sl);
    code = errno;
    close(fd);

    /*
     * Only a refusal says nothing listens. A live listener whose backlog is full answers EAGAIN on
     * Linux, and is left be; macOS refuses it with ECONNREFUSED like a dead one (c/tcp.h). The file
     * removed is the one probed, never one put on the path since.
     */
    if (rc == 0 || code != ECONNREFUSED) {
        return -1;
    }

    return tcp_unlink_socket(path, &id);
}

int64_t tcp_try_recv(int64_t h, uint8_t *buf, int64_t len, tcp_err *err)
{
    ssize_t got;

    if (len <= 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (len > IO_MAX) {
        len = IO_MAX;
    }

    do {
        got = recv((int)h, buf, (size_t)len, 0);
    } while (got < 0 && errno == EINTR);

    if (got > 0) {
        return (int64_t)got;
    }

    if (got == 0) {
        return TCP_EOF;
    }

    if (would_block(errno)) {
        return TCP_AGAIN;
    }

    return fail(err, errno);
}

int64_t tcp_recv(int64_t h, uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_err *err)
{
    int64_t deadline = deadline_of(timeout_ms);
    int64_t got;
    int ready;

    if (len <= 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    for (;;) {
        ready = wait_for((int)h, POLLIN, deadline, -1, err);
        if (ready < 0) {
            return TCP_ERR;
        }

        if (ready == 0) {
            return TCP_TIMEOUT;
        }

        got = tcp_try_recv(h, buf, len, err);
        if (got != TCP_AGAIN) {
            return got;
        }

        if (left_ms(deadline) == 0) {
            return TCP_TIMEOUT;
        }
    }
}

/* one send of up to two buffers, IO_MAX in all, that never waits: bytes sent, TCP_AGAIN, or TCP_ERR */
static int64_t send_now(int64_t h, const uint8_t *a, int64_t alen, const uint8_t *b, int64_t blen, tcp_err *err)
{
    struct iovec iov[2];
    struct msghdr msg;
    ssize_t put;

    if (alen >= IO_MAX) {
        alen = IO_MAX;
        blen = 0;
    } else if (blen > IO_MAX - alen) {
        blen = IO_MAX - alen;
    }

    /* most sends are one buffer, and gathering one costs the kernel more than sending it */
    if (alen == 0 || blen == 0) {
        do {
            put = send((int)h, alen > 0 ? a : b, (size_t)(alen > 0 ? alen : blen), SEND_FLAGS);
        } while (put < 0 && errno == EINTR);
    } else {
        memset(&msg, 0, sizeof msg);
        iov[0].iov_base = (void *)a;
        iov[0].iov_len = (size_t)alen;
        iov[1].iov_base = (void *)b;
        iov[1].iov_len = (size_t)blen;
        msg.msg_iov = iov;
        msg.msg_iovlen = 2;

        do {
            put = sendmsg((int)h, &msg, SEND_FLAGS);
        } while (put < 0 && errno == EINTR);
    }

    if (put >= 0) {
        return (int64_t)put;
    }

    if (would_block(errno)) {
        return TCP_AGAIN;
    }

    return fail(err, errno);
}

int64_t tcp_sendv(int64_t h, const uint8_t *a, int64_t alen, const uint8_t *b, int64_t blen, int32_t timeout_ms, tcp_err *err)
{
    int64_t deadline;
    int64_t put;
    int ready;

    if (alen < 0 || blen < 0 || alen > INT64_MAX - blen) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (alen + blen == 0) {
        return 0;
    }

    /* a send nearly always finds room: try it before paying for a poll */
    put = send_now(h, a, alen, b, blen, err);
    if (put != TCP_AGAIN) {
        return put;
    }

    deadline = deadline_of(timeout_ms);
    for (;;) {
        ready = wait_for((int)h, POLLOUT, deadline, -1, err);
        if (ready < 0) {
            return TCP_ERR;
        }

        if (ready == 0) {
            return TCP_TIMEOUT;
        }

        put = send_now(h, a, alen, b, blen, err);
        if (put != TCP_AGAIN) {
            return put;
        }

        if (left_ms(deadline) == 0) {
            return TCP_TIMEOUT;
        }
    }
}

int64_t tcp_try_sendv(int64_t h, const uint8_t *a, int64_t alen, const uint8_t *b, int64_t blen, tcp_err *err)
{
    if (alen < 0 || blen < 0 || alen > INT64_MAX - blen) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (alen + blen == 0) {
        return 0;
    }

    return send_now(h, a, alen, b, blen, err);
}

#if defined(__linux__) || defined(__APPLE__)
/* an errno that says sendfile cannot serve this file at all: an SMB or NFS mount on macOS, some FUSE and special filesystems on linux */
static int sendfile_unsupported(int code)
{
    return code == EINVAL || code == ENOSYS || code == ENOTSUP || code == EOPNOTSUPP;
}
#endif

int64_t tcp_send_file(int64_t h, int32_t file, int64_t offset, int64_t count, tcp_err *err)
{
    if (offset < 0 || count < 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (count == 0) {
        return 0;
    }

    if (count > IO_MAX) {
        count = IO_MAX;
    }

#if defined(__linux__)
    {
        /*
         * sendfile has no MSG_NOSIGNAL, and raises SIGPIPE for a peer that is gone: the signal is
         * blocked around the call, and one it raised is taken off the thread before it is unblocked.
         * It copies in chunks, so a peer that goes part way raises it and still answers the bytes
         * already sent: a short count is checked too, not only a failure. A caller that blocks
         * SIGPIPE itself keeps it pending.
         */
        sigset_t pipe_set;
        sigset_t old;
        off_t off = (off_t)offset;
        ssize_t put;
        int code;

        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe_set, &old);

        do {
            put = sendfile((int)h, (int)file, &off, (size_t)count);
        } while (put < 0 && errno == EINTR);

        code = errno;
        if ((put < 0 ? code == EPIPE : put < (ssize_t)count) && !sigismember(&old, SIGPIPE)) {
            struct timespec zero = {0, 0};

            while (sigtimedwait(&pipe_set, NULL, &zero) < 0 && errno == EINTR) {
            }
        }

        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (put >= 0) {
            return (int64_t)put;
        }

        if (would_block(code)) {
            return TCP_AGAIN;
        }

        return sendfile_unsupported(code) ? TCP_UNSUPPORTED : fail(err, code);
    }
#elif defined(__APPLE__)
    for (;;) {
        off_t len = (off_t)count;
        int rc = sendfile((int)file, (int)h, (off_t)offset, &len, NULL, 0);

        /* a full socket or a signal still says how much went */
        if (rc == 0 || len > 0) {
            return (int64_t)len;
        }

        if (errno == EINTR) {
            continue;
        }

        if (would_block(errno)) {
            return TCP_AGAIN;
        }

        return sendfile_unsupported(errno) ? TCP_UNSUPPORTED : fail(err, errno);
    }
#else
    (void)h;
    (void)file;
    (void)err;
    return TCP_UNSUPPORTED;
#endif
}

int64_t tcp_read_file(int32_t file, int64_t offset, uint8_t *buf, int64_t len, tcp_err *err)
{
    ssize_t got;

    if (offset < 0 || len < 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    do {
        got = pread((int)file, buf, (size_t)(len > IO_MAX ? IO_MAX : len), (off_t)offset);
    } while (got < 0 && errno == EINTR);

    return got < 0 ? fail(err, errno) : (int64_t)got;
}

int64_t tcp_file_left(int32_t file, int64_t offset)
{
    struct stat st;

    if (offset < 0 || fstat((int)file, &st) != 0 || !S_ISREG(st.st_mode) || (int64_t)st.st_size <= offset) {
        return 0;
    }

    return (int64_t)st.st_size - offset;
}

int32_t tcp_wait(int64_t h, int32_t interest, int32_t timeout_ms, tcp_err *err)
{
    short events = (short)((interest & TCP_EV_READ ? POLLIN : 0) | (interest & TCP_EV_WRITE ? POLLOUT : 0));
    int ready = wait_for((int)h, events, deadline_of(timeout_ms), -1, err);

    return ready < 0 ? TCP_ERR : ready > 0;
}

int32_t tcp_shutdown(int64_t h, int32_t how, tcp_err *err)
{
    int mode = how == TCP_SHUT_READ ? SHUT_RD : how == TCP_SHUT_WRITE ? SHUT_WR : SHUT_RDWR;

    if (shutdown((int)h, mode) != 0) {
        return (int32_t)fail(err, errno);
    }

    return 0;
}

void tcp_cancel(int64_t h)
{
    /* a poll() on h wakes with POLLHUP, and every recv after this reads the end, every send fails */
    if (h >= 0) {
        (void)shutdown((int)h, SHUT_RDWR);
    }
}

void tcp_close(int64_t h)
{
    if (h >= 0) {
        (void)close((int)h);
    }
}

int64_t tcp_udp_open(const tcp_addr *at, int32_t shared, tcp_err *err)
{
    struct sockaddr_storage ss;
    socklen_t sl;
    int one = 1;
    int code;
    int fd;

    if (at == NULL || at->family == TCP_FAMILY_UNIX || to_sockaddr(at, &ss, &sl) != 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    fd = socket(ss.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) {
        return fail(err, errno);
    }

    if (make_ready(fd) != 0) {
        goto failed;
    }

    if (shared) {
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0) {
            goto failed;
        }

#ifdef SO_REUSEPORT
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) != 0) {
            goto failed;
        }
#endif
    }

    if (bind(fd, (struct sockaddr *)&ss, sl) != 0) {
        goto failed;
    }

    return fd;

failed:
    code = errno;
    close(fd);
    return fail(err, code);
}

int32_t tcp_udp_join(int64_t h, const tcp_addr *group, const tcp_addr *through, tcp_err *err)
{
    struct ip_mreq req;

    if (group == NULL || group->family != 4 || (through != NULL && through->family != 4)) {
        return (int32_t)fail_as(err, TCP_K_INVALID, EINVAL);
    }

    memset(&req, 0, sizeof req);
    memcpy(&req.imr_multiaddr, group->bytes, 4);
    if (through != NULL) {
        memcpy(&req.imr_interface, through->bytes, 4);
        if (setsockopt((int)h, IPPROTO_IP, IP_MULTICAST_IF, &req.imr_interface, sizeof req.imr_interface) != 0) {
            return (int32_t)fail(err, errno);
        }
    }

    if (setsockopt((int)h, IPPROTO_IP, IP_ADD_MEMBERSHIP, &req, sizeof req) != 0) {
        return (int32_t)fail(err, errno);
    }

    return 0;
}

int32_t tcp_udp_send(int64_t h, const tcp_addr *to, const uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_err *err)
{
    struct sockaddr_storage ss;
    socklen_t sl;
    int64_t deadline = deadline_of(timeout_ms);
    int ready;

    if (to == NULL || len < 0 || to->family == TCP_FAMILY_UNIX || to_sockaddr(to, &ss, &sl) != 0) {
        return (int32_t)fail_as(err, TCP_K_INVALID, EINVAL);
    }

    for (;;) {
        if (sendto((int)h, buf, (size_t)len, SEND_FLAGS, (struct sockaddr *)&ss, sl) >= 0) {
            return 0;
        }

        if (errno != EINTR && !would_block(errno)) {
            return (int32_t)fail(err, errno);
        }

        ready = wait_for((int)h, POLLOUT, deadline, -1, err);
        if (ready <= 0) {
            return ready == 0 ? TCP_TIMEOUT : TCP_ERR;
        }
    }
}

int64_t tcp_udp_recv(int64_t h, uint8_t *buf, int64_t len, int32_t timeout_ms, tcp_addr *from, tcp_err *err)
{
    struct sockaddr_storage ss;
    socklen_t sl;
    int64_t deadline = deadline_of(timeout_ms);
    ssize_t got;
    int ready;

    if (len <= 0) {
        return fail_as(err, TCP_K_INVALID, EINVAL);
    }

    for (;;) {
        ready = wait_for((int)h, POLLIN, deadline, -1, err);
        if (ready <= 0) {
            return ready == 0 ? TCP_TIMEOUT : TCP_ERR;
        }

        sl = sizeof ss;
        got = recvfrom((int)h, buf, (size_t)len, 0, (struct sockaddr *)&ss, &sl);
        if (got >= 0) {
            if (from != NULL) {
                from_sockaddr((struct sockaddr *)&ss, (size_t)sl, from);
            }

            return (int64_t)got;
        }

        /* refused: an earlier send reached a port nobody listens on, which is no news of this one */
        if (errno != EINTR && errno != ECONNREFUSED && !would_block(errno)) {
            return fail(err, errno);
        }
    }
}

int32_t tcp_set_option(int64_t h, int32_t opt, int64_t value, tcp_err *err)
{
    int v = value > INT32_MAX ? INT32_MAX : value < 0 ? 0 : (int)value;
    int rc;

    switch (opt) {
    case TCP_OPT_NODELAY:
        v = v != 0;
        rc = setsockopt((int)h, IPPROTO_TCP, TCP_NODELAY, &v, sizeof v);
        break;
    case TCP_OPT_KEEPALIVE: {
        int on = v > 0;

        rc = setsockopt((int)h, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
        if (rc == 0 && on) {
#if defined(TCP_KEEPIDLE)
            rc = setsockopt((int)h, IPPROTO_TCP, TCP_KEEPIDLE, &v, sizeof v);
#elif defined(TCP_KEEPALIVE)
            rc = setsockopt((int)h, IPPROTO_TCP, TCP_KEEPALIVE, &v, sizeof v);
#endif
        }
        break;
    }
    case TCP_OPT_SEND_BUFFER:
        rc = setsockopt((int)h, SOL_SOCKET, SO_SNDBUF, &v, sizeof v);
        break;
    case TCP_OPT_RECV_BUFFER:
        rc = setsockopt((int)h, SOL_SOCKET, SO_RCVBUF, &v, sizeof v);
        break;
    default:
        return (int32_t)fail_as(err, TCP_K_INVALID, EINVAL);
    }

    if (rc != 0) {
        return (int32_t)fail_on((int)h, err, errno);
    }

    return 0;
}

/* a wake: the read end polls readable while signalled; on Linux both ends are one eventfd */
typedef struct wake {
    int rd;
    int wr;
} wake;

int64_t tcp_wake_open(tcp_err *err)
{
    wake *w = (wake *)malloc(sizeof *w);

    if (w == NULL) {
        return fail_as(err, TCP_K_OTHER, ENOMEM);
    }

#if defined(__linux__)
    w->rd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (w->rd < 0) {
        int code = errno;

        free(w);
        return fail(err, code);
    }

    w->wr = w->rd;
#else
    {
        int fds[2];

        if (pipe(fds) != 0) {
            int code = errno;

            free(w);
            return fail(err, code);
        }

        if (nonblocking_cloexec(fds[0]) != 0 || nonblocking_cloexec(fds[1]) != 0) {
            int code = errno;

            close(fds[0]);
            close(fds[1]);
            free(w);
            return fail(err, code);
        }

        w->rd = fds[0];
        w->wr = fds[1];
    }
#endif

    return (int64_t)(intptr_t)w;
}

int64_t tcp_wake_handle(int64_t w)
{
    return w != 0 ? ((wake *)(intptr_t)w)->rd : -1;
}

void tcp_wake_signal(int64_t w)
{
    uint64_t one = 1;
    ssize_t put;

    if (w == 0) {
        return;
    }

    /* a full pipe or a saturated counter is already signalled */
    do {
#if defined(__linux__)
        put = write(((wake *)(intptr_t)w)->wr, &one, sizeof one);
#else
        put = write(((wake *)(intptr_t)w)->wr, &one, 1);
#endif
    } while (put < 0 && errno == EINTR);
}

void tcp_wake_drain(int64_t w)
{
    uint8_t buf[64];
    ssize_t got;

    if (w == 0) {
        return;
    }

    do {
        got = read(((wake *)(intptr_t)w)->rd, buf, sizeof buf);
    } while (got > 0 || (got < 0 && errno == EINTR));
}

int32_t tcp_wake_wait(int64_t w, int32_t timeout_ms, tcp_err *err)
{
    if (w == 0) {
        return (int32_t)fail(err, EBADF);
    }

    return (int32_t)wait_for((int)tcp_wake_handle(w), POLLIN, deadline_of(timeout_ms), -1, err);
}

void tcp_wake_close(int64_t w)
{
    wake *it = (wake *)(intptr_t)w;

    if (it == NULL) {
        return;
    }

    close(it->rd);
    if (it->wr != it->rd) {
        close(it->wr);
    }

    free(it);
}

int32_t tcp_error_text(int32_t kind, int32_t code, char *buf, int32_t len)
{
    if (buf == NULL || len <= 0) {
        return 0;
    }

    buf[0] = '\0';

    if (kind == TCP_K_RESOLVE) {
        /* getaddrinfo codes: negative on glibc, positive on macOS, and never errno */
        snprintf(buf, (size_t)len, "%s", gai_strerror(code));
        return (int32_t)strlen(buf);
    }

    /* strerror shares one buffer for unknown codes; strerror_r writes into the caller's */
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    {
        /* the GNU form may hand back a static string instead of filling buf */
        const char *text = strerror_r((int)code, buf, (size_t)len);

        if (text != buf) {
            snprintf(buf, (size_t)len, "%s", text != NULL ? text : "unknown error");
        }
    }
#else
    if (strerror_r((int)code, buf, (size_t)len) != 0) {
        snprintf(buf, (size_t)len, "error %d", (int)code);
    }
#endif

    return (int32_t)strlen(buf);
}

#if defined(TCP_EPOLL)

int64_t tcp_poll_open(tcp_err *err)
{
    int ep = epoll_create1(EPOLL_CLOEXEC);

    if (ep < 0) {
        return fail(err, errno);
    }

    return ep;
}

int32_t tcp_poll_ctl(int64_t p, int32_t op, int64_t h, uint64_t token, int32_t interest, int32_t oneshot, tcp_err *err)
{
    struct epoll_event ev;
    int how = op == TCP_POLL_ADD ? EPOLL_CTL_ADD : op == TCP_POLL_MODIFY ? EPOLL_CTL_MOD : EPOLL_CTL_DEL;

    if (op != TCP_POLL_ADD && op != TCP_POLL_MODIFY && op != TCP_POLL_REMOVE) {
        return (int32_t)fail_as(err, TCP_K_INVALID, EINVAL);
    }

    memset(&ev, 0, sizeof ev);
    if (interest & TCP_EV_READ) {
        ev.events |= EPOLLIN | EPOLLRDHUP;
    }

    if (interest & TCP_EV_WRITE) {
        ev.events |= EPOLLOUT;
    }

    if (oneshot) {
        ev.events |= EPOLLONESHOT;
    }

    ev.data.u64 = token;

#ifdef EPOLLEXCLUSIVE
    /* it takes no other flag but EPOLLIN here; a kernel older than 4.5 refuses it and gets the plain one */
    if ((interest & TCP_EV_SHARED) && op == TCP_POLL_ADD) {
        struct epoll_event one = ev;

        one.events = EPOLLIN | EPOLLEXCLUSIVE;
        if (epoll_ctl((int)p, how, (int)h, &one) == 0) {
            return 0;
        }

        if (errno != EINVAL) {
            return (int32_t)fail(err, errno);
        }
    }
#endif

    if (epoll_ctl((int)p, how, (int)h, &ev) != 0) {
        return (int32_t)fail(err, errno);
    }

    return 0;
}

int32_t tcp_poll_wait(int64_t p, tcp_event *out, int32_t max, int32_t timeout_ms, tcp_err *err)
{
    struct epoll_event events[TCP_POLL_BATCH];
    int64_t deadline = deadline_of(timeout_ms);
    int n;
    int i;

    if (max <= 0) {
        return 0;
    }

    if (max > TCP_POLL_BATCH) {
        max = TCP_POLL_BATCH;
    }

    /* a signal cuts the wait short; 0 has to mean the deadline passed, so wait out the rest */
    do {
        n = epoll_wait((int)p, events, max, left_ms(deadline));
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return (int32_t)fail(err, errno);
    }

    for (i = 0; i < n; i++) {
        uint32_t e = events[i].events;
        uint32_t flags = 0;

        if (e & EPOLLIN) {
            flags |= TCP_EV_READ;
        }

        if (e & EPOLLOUT) {
            flags |= TCP_EV_WRITE;
        }

        if (e & (EPOLLHUP | EPOLLRDHUP)) {
            flags |= TCP_EV_HANGUP;
        }

        if (e & EPOLLERR) {
            flags |= TCP_EV_ERROR;
        }

        out[i].token = events[i].data.u64;
        out[i].flags = flags;
        out[i].pad = 0;
    }

    return n;
}

void tcp_poll_close(int64_t p)
{
    if (p >= 0) {
        close((int)p);
    }
}

#else

/*
 * kqueue has no registration, only a filter per handle and direction, so the contract is
 * rebuilt on top of it. The poller keeps the token each handle was added with, by fd: an ADD of
 * a handle it holds probes the kernel with that token (any touch rewrites udata, so the probe
 * carries the one already there) and refuses with EEXIST. A probe that finds nothing means the
 * handle was closed without a remove, and the kernel dropped its filters with the fd. A MODIFY
 * deletes both filters and adds them again, the only way to clear EV_DISPATCH; finding neither
 * to delete, it takes its add back and answers ENOENT, as a REMOVE does.
 */
/*
 * How one descriptor is registered. held is 0, or HELD with its TCP_EV_* interest and
 * HELD_ONESHOT, and HELD_PENDING until the kernel has it too. Written under the poller's lock,
 * and read without it.
 */
typedef struct kslot {
    uint64_t token;
    uint32_t held;
} kslot;

#define HELD 0x80
#define HELD_ONESHOT 0x40
#define HELD_PENDING 0x100

/* page k holds 64 << k slots, so these cover every int, and a slot never moves once it is there */
#define KPAGES 26

typedef struct kpoll {
    int kq;
    pthread_mutex_t lock;
    kslot *pages[KPAGES];
} kpoll;

/*
 * Merging the two kevents of one handle looks each token up in a table on
 * the stack, linear probing: twice TCP_POLL_BATCH slots, so it never fills, and
 * a full batch costs n lookups rather than n * n / 2 comparisons.
 */
#define MERGE_SLOTS (TCP_POLL_BATCH * 2)

static uint32_t merge_slot(uint64_t token)
{
    /* the murmur3 finalizer: tokens are often small and sequential */
    token ^= token >> 33;
    token *= 0xff51afd7ed558ccdULL;
    token ^= token >> 33;
    return (uint32_t)token & (MERGE_SLOTS - 1);
}

int64_t tcp_poll_open(tcp_err *err)
{
    kpoll *p = calloc(1, sizeof *p);
    int code;

    if (p == NULL) {
        return fail(err, ENOMEM);
    }

    /* a kqueue is never inherited by a child, and takes no fcntl flags */
    p->kq = kqueue();
    if (p->kq < 0) {
        code = errno;
        free(p);
        return fail(err, code);
    }

    pthread_mutex_init(&p->lock, NULL);
    return (int64_t)(intptr_t)p;
}

/* the page fd's slot is on, and which one of that page it is */
static int poll_page(int fd, size_t *at)
{
    uint32_t n = (uint32_t)fd + 64;
    int top = 31 - __builtin_clz(n);

    *at = n - (1u << top);
    return top - 6;
}

/* fd's slot, or NULL when nothing near it was ever registered */
static kslot *poll_slot(kpoll *p, int fd)
{
    size_t at;
    int k = poll_page(fd, &at);
    kslot *page = __atomic_load_n(&p->pages[k], __ATOMIC_ACQUIRE);

    return page == NULL ? NULL : &page[at];
}

/* poll_slot, made if it is not there yet: NULL out of memory. Under the lock */
static kslot *poll_reserve(kpoll *p, int fd)
{
    size_t at;
    int k = poll_page(fd, &at);
    kslot *page = p->pages[k];

    if (page == NULL) {
        page = calloc((size_t)64 << k, sizeof *page);
        if (page == NULL) {
            return NULL;
        }

        __atomic_store_n(&p->pages[k], page, __ATOMIC_RELEASE);
    }

    return &page[at];
}

static uint32_t poll_held(const kslot *slot)
{
    return slot == NULL ? 0 : __atomic_load_n(&slot->held, __ATOMIC_ACQUIRE);
}

static int poll_both(const kslot *slot)
{
    return (poll_held(slot) & (TCP_EV_READ | TCP_EV_WRITE)) == (TCP_EV_READ | TCP_EV_WRITE);
}

/* what a registration is about to be: pending first, so whoever reads the new token sees that too */
static void poll_pend(kslot *slot, uint32_t how, uint64_t token)
{
    __atomic_store_n(&slot->held, how | HELD_PENDING, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->token, token, __ATOMIC_RELEASE);
}

/* what the kernel now has: how, or 0 for nothing */
static void poll_settle(kslot *slot, uint32_t how)
{
    __atomic_store_n(&slot->held, how, __ATOMIC_RELEASE);
}

/* whether the kernel has exactly this registration. The token is read first: see poll_pend */
static int poll_settled(const kslot *slot, uint32_t how, uint64_t token)
{
    return slot != NULL && __atomic_load_n(&slot->token, __ATOMIC_ACQUIRE) == token && poll_held(slot) == how;
}

static void poll_change(struct kevent *ev, int fd, int16_t filter, unsigned short flags, uint64_t token)
{
    EV_SET(ev, (uintptr_t)fd, filter, flags | EV_RECEIPT, 0, 0, (void *)(uintptr_t)token);
}

/* one change for each direction in interest: how many */
static int poll_changes(struct kevent *ev, int fd, int32_t interest, unsigned short flags, uint64_t token)
{
    int n = 0;

    if (interest & TCP_EV_READ) {
        poll_change(&ev[n++], fd, EVFILT_READ, flags, token);
    }

    if (interest & TCP_EV_WRITE) {
        poll_change(&ev[n++], fd, EVFILT_WRITE, flags, token);
    }

    return n;
}

/*
 * Apply changes that each carry EV_RECEIPT, so the kernel answers every one and never waits: how
 * many found no filter (ENOENT), or -1 with err set on any other failure.
 */
static int poll_apply(kpoll *p, struct kevent *changes, int n, tcp_err *err)
{
    struct kevent results[4];
    int missing = 0;
    int got;
    int i;

    got = kevent(p->kq, changes, n, results, n, NULL);
    if (got < 0) {
        fail(err, errno);
        return -1;
    }

    for (i = 0; i < got; i++) {
        int code = (int)results[i].data;

        if (!(results[i].flags & EV_ERROR) || code == 0) {
            continue;
        }

        if (code != ENOENT) {
            fail(err, code);
            return -1;
        }

        missing++;
    }

    return missing;
}

/* turn the filters of a oneshot back on, as they were */
static int32_t poll_rearm(kpoll *p, int fd, int32_t interest, uint64_t token, tcp_err *err)
{
    struct kevent changes[2];
    int n = poll_changes(changes, fd, interest, EV_ENABLE | EV_DISPATCH, token);
    int i;

    for (i = 0; i < n; i++) {
        changes[i].flags &= (unsigned short)~EV_RECEIPT;
    }

    /* no receipts to copy out: with no room for events, a change that fails is the errno */
    return kevent(p->kq, changes, n, NULL, 0, NULL) < 0 ? (int32_t)fail(err, errno) : 0;
}

int32_t tcp_poll_ctl(int64_t handle, int32_t op, int64_t h, uint64_t token, int32_t interest, int32_t oneshot, tcp_err *err)
{
    kpoll *p = (kpoll *)(intptr_t)handle;
    struct kevent changes[4];
    unsigned short on = EV_ADD | EV_ENABLE | (oneshot ? EV_DISPATCH : 0);
    kslot *slot;
    uint32_t how;
    int fd = (int)h;
    int n = 0;
    int missing;
    int32_t rc = 0;

    if (fd < 0) {
        return (int32_t)fail(err, EBADF);
    }

    if (op != TCP_POLL_ADD && op != TCP_POLL_MODIFY && op != TCP_POLL_REMOVE) {
        return (int32_t)fail_as(err, TCP_K_INVALID, EINVAL);
    }

    how = HELD | (uint32_t)(interest & (TCP_EV_READ | TCP_EV_WRITE)) | (oneshot ? HELD_ONESHOT : 0);
    slot = poll_slot(p, fd);

    /*
     * A oneshot armed again as it was, which a server does on every request, from many threads: its
     * filters are there, only disabled. One change turns each back on, without the lock, and a
     * handle closed since answers ENOENT as it would below. One still pending waits for the lock:
     * its filters may be gone for the moment.
     */
    if (op == TCP_POLL_MODIFY && oneshot && poll_settled(slot, how, token)) {
        return poll_rearm(p, fd, interest, token, err);
    }

    pthread_mutex_lock(&p->lock);
    slot = poll_slot(p, fd);

    /* another thread did the same while this one waited: deleting now would fail those rearming it */
    if (op == TCP_POLL_MODIFY && oneshot && poll_settled(slot, how, token)) {
        rc = poll_rearm(p, fd, interest, token, err);
        goto out;
    }

    if (op == TCP_POLL_ADD) {
        if (poll_held(slot)) {
            poll_change(&changes[0], fd, EVFILT_READ, 0, slot->token);
            poll_change(&changes[1], fd, EVFILT_WRITE, 0, slot->token);
            missing = poll_apply(p, changes, 2, err);
            if (missing < 0) {
                rc = TCP_ERR;
                goto out;
            }

            if (missing < 2) {
                rc = (int32_t)fail(err, EEXIST);
                goto out;
            }

            poll_settle(slot, 0);
        }

        slot = poll_reserve(p, fd);
        if (slot == NULL) {
            rc = (int32_t)fail(err, ENOMEM);
            goto out;
        }
    } else {
        poll_change(&changes[n++], fd, EVFILT_READ, EV_DELETE, token);
        poll_change(&changes[n++], fd, EVFILT_WRITE, EV_DELETE, token);
    }

    if (op != TCP_POLL_REMOVE) {
        n += poll_changes(&changes[n], fd, interest, on, token);
    }

    /* before the kernel knows: a wait on another thread may report it at once, and looks here */
    if (slot != NULL && op != TCP_POLL_REMOVE) {
        poll_pend(slot, how, token);
    }

    missing = poll_apply(p, changes, n, err);
    if (missing < 0) {
        /* some of the changes may have landed: leave nothing in the kernel the table does not know */
        poll_change(&changes[0], fd, EVFILT_READ, EV_DELETE, token);
        poll_change(&changes[1], fd, EVFILT_WRITE, EV_DELETE, token);
        poll_apply(p, changes, 2, NULL);
        if (slot != NULL) {
            poll_settle(slot, 0);
        }

        rc = TCP_ERR;
        goto out;
    }

    /* only a delete can miss: an add never answers ENOENT */
    if (op != TCP_POLL_ADD && missing == 2) {
        if (op == TCP_POLL_MODIFY) {
            /* it was never added: take back what this added */
            poll_change(&changes[0], fd, EVFILT_READ, EV_DELETE, token);
            poll_change(&changes[1], fd, EVFILT_WRITE, EV_DELETE, token);
            poll_apply(p, changes, 2, NULL);
        }

        rc = (int32_t)fail(err, ENOENT);
    }

    if (slot != NULL) {
        poll_settle(slot, op == TCP_POLL_REMOVE || rc != 0 ? 0 : how);
    }

out:
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int32_t tcp_poll_wait(int64_t handle, tcp_event *out, int32_t max, int32_t timeout_ms, tcp_err *err)
{
    kpoll *p = (kpoll *)(intptr_t)handle;
    struct kevent events[TCP_POLL_BATCH];
    struct kevent twins[TCP_POLL_BATCH];
    int idents[TCP_POLL_BATCH];
    uint8_t fired[TCP_POLL_BATCH];
    uint8_t dispatch[TCP_POLL_BATCH];
    int16_t slots[MERGE_SLOTS];
    struct timespec ts;
    int64_t deadline = deadline_of(timeout_ms);
    int wait = timeout_ms;
    int n;
    int i;
    int k = 0;
    int32_t count = 0;

    if (max <= 0) {
        return 0;
    }

    if (max > TCP_POLL_BATCH) {
        max = TCP_POLL_BATCH;
    }

    /* a signal cuts the wait short; 0 has to mean the deadline passed, so wait out the rest */
    for (;;) {
        ts.tv_sec = wait / 1000;
        ts.tv_nsec = (long)(wait % 1000) * 1000000L;
        n = kevent(p->kq, NULL, 0, events, max, wait < 0 ? NULL : &ts);
        if (n >= 0 || errno != EINTR) {
            break;
        }

        wait = left_ms(deadline);
    }

    if (n < 0) {
        return (int32_t)fail(err, errno);
    }

    /* a handle ready both ways comes back as two kevents: one event per token */
    memset(slots, 0xff, sizeof slots);
    for (i = 0; i < n; i++) {
        uint64_t token = (uint64_t)(uintptr_t)events[i].udata;
        uint32_t flags = 0;
        uint32_t at;

        if (events[i].filter == EVFILT_READ) {
            flags |= TCP_EV_READ;
        } else if (events[i].filter == EVFILT_WRITE) {
            flags |= TCP_EV_WRITE;
        }

        if (events[i].flags & EV_EOF) {
            flags |= TCP_EV_HANGUP;
            if (events[i].fflags != 0) {
                flags |= TCP_EV_ERROR;
            }
        }

        if (events[i].flags & EV_ERROR) {
            flags |= TCP_EV_ERROR;
        }

        at = merge_slot(token);
        while (slots[at] >= 0 && out[slots[at]].token != token) {
            at = (at + 1) & (MERGE_SLOTS - 1);
        }

        if (slots[at] >= 0) {
            out[slots[at]].flags |= flags;
            fired[slots[at]] |= (uint8_t)(flags & (TCP_EV_READ | TCP_EV_WRITE));
            continue;
        }

        slots[at] = (int16_t)count;
        out[count].token = token;
        out[count].flags = flags;
        out[count].pad = 0;
        idents[count] = (int)events[i].ident;
        fired[count] = (uint8_t)(flags & (TCP_EV_READ | TCP_EV_WRITE));
        dispatch[count] = (events[i].flags & EV_DISPATCH) != 0;
        count++;
    }

    /*
     * A oneshot .both is two knotes, and EV_DISPATCH stops only the one that fired: stop its twin
     * before the token goes out, so the registration reports once until a MODIFY. A oneshot for one
     * direction has no twin, and costs no call here. Two threads waiting on one poller can still
     * each take one half in the moment between.
     */
    for (i = 0; i < count; i++) {
        if (dispatch[i] && fired[i] != (TCP_EV_READ | TCP_EV_WRITE) && poll_both(poll_slot(p, idents[i]))) {
            int16_t twin = (fired[i] & TCP_EV_READ) ? EVFILT_WRITE : EVFILT_READ;

            poll_change(&twins[k++], idents[i], twin, EV_DISABLE, out[i].token);
        }
    }

    if (k > 0) {
        /* the receipts land in events, which is spent */
        kevent(p->kq, twins, k, events, k, NULL);
    }

    return count;
}

void tcp_poll_close(int64_t handle)
{
    kpoll *p = (kpoll *)(intptr_t)handle;
    int k;

    if (p == NULL) {
        return;
    }

    close(p->kq);
    pthread_mutex_destroy(&p->lock);
    for (k = 0; k < KPAGES; k++) {
        free(p->pages[k]);
    }

    free(p);
}

#endif
