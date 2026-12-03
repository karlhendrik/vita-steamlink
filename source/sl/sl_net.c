/*
 * Steam Link Vita: Android (bionic/Linux) <-> Vita (BSD-style newlib) socket translation.
 *
 * Android code passes Linux-layout sockaddrs (u16 family), Linux option numbers and
 * Linux flag bits. The Vita's newlib expects BSD sockaddrs (u8 len + u8 family) and
 * BSD/SCE option numbers. Every call that carries one of these goes through here.
 * epoll is emulated on top of poll().
 */
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/select.h>
#include <pthread.h>

#include "utils/logger.h"

/* ---- Linux (bionic, arm32) values ---- */
#define L_AF_UNSPEC 0
#define L_AF_INET 2
#define L_AF_INET6 10
#define L_SOCK_NONBLOCK 0x800
#define L_SOCK_CLOEXEC 0x80000
#define L_SOL_SOCKET 1
#define L_IPPROTO_IP 0
#define L_IPPROTO_TCP 6
#define L_IPPROTO_UDP 17
#define L_IPPROTO_IPV6 41
#define L_O_NONBLOCK 0x800
#define L_MSG_OOB 0x1
#define L_MSG_PEEK 0x2
#define L_MSG_DONTROUTE 0x4
#define L_MSG_TRUNC 0x20
#define L_MSG_DONTWAIT 0x40
#define L_MSG_WAITALL 0x100
#define L_MSG_NOSIGNAL 0x4000
#define L_FIONBIO 0x5421
#define L_FIONREAD 0x541B

static int af_l2v(int af) {
    if (af == L_AF_INET6) return AF_INET6;
    return af; /* AF_UNSPEC 0, AF_INET 2 match */
}
static int af_v2l(int af) {
    if (af == AF_INET6) return L_AF_INET6;
    return af;
}

/* Linux sockaddr -> BSD sockaddr (into caller buffer). */
static const struct sockaddr *sa_l2v(const void *in, socklen_t len, struct sockaddr_storage *out) {
    if (!in) return NULL;
    if (len > sizeof(*out)) len = sizeof(*out);
    memcpy(out, in, len);
    uint16_t fam = *(const uint16_t *)in;
    ((uint8_t *)out)[0] = (uint8_t)len;
    ((uint8_t *)out)[1] = (uint8_t)af_l2v(fam);
    return (const struct sockaddr *)out;
}
/* BSD sockaddr -> Linux sockaddr, in place. */
static void sa_v2l(void *p) {
    if (!p) return;
    uint8_t fam = ((uint8_t *)p)[1];
    *(uint16_t *)p = (uint16_t)af_v2l(fam);
}

static int msg_l2v(int f) {
    int r = 0;
    if (f & L_MSG_OOB) r |= MSG_OOB;
    if (f & L_MSG_PEEK) r |= MSG_PEEK;
    if (f & L_MSG_DONTROUTE) r |= MSG_DONTROUTE;
    if (f & L_MSG_DONTWAIT) r |= MSG_DONTWAIT;
    if (f & L_MSG_WAITALL) r |= MSG_WAITALL;
    /* MSG_NOSIGNAL / MSG_TRUNC: no SIGPIPE on the Vita, drop */
    return r;
}

static int set_nonblock(int fd, int on) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) fl = 0;
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, fl);
}

int sl_socket(int domain, int type, int protocol) {
    int nb = type & L_SOCK_NONBLOCK;
    type &= ~(L_SOCK_NONBLOCK | L_SOCK_CLOEXEC);
    if (domain == L_AF_INET6) { /* no IPv6 on the Vita: make callers fall back to IPv4 */
        l_debug("socket(AF_INET6) -> refused");
        errno = EAFNOSUPPORT;
        return -1;
    }
    int fd = socket(af_l2v(domain), type, protocol);
    l_debug("socket(%d,%d,%d) -> %d", domain, type, protocol, fd);
    if (fd >= 0 && nb) set_nonblock(fd, 1);
    if (fd >= 0 && type == 2 && protocol == 17) { /* streaming UDP: stack max receive buffer */
        int sz = 512 * 1024;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz) < 0) l_debug("SO_RCVBUF 512K failed: %d", errno);
    } else if (fd >= 0 && type == 1) { /* control TCP: no Nagle delay */
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}

int sl_socketpair(int d, int t, int p, int sv[2]) {
    /* No AF_UNIX on the Vita: a loopback UDP pair is enough for wakeup pipes. */
    int a = sl_socket(L_AF_INET, 2 | (t & L_SOCK_NONBLOCK), 0);
    int b = sl_socket(L_AF_INET, 2 | (t & L_SOCK_NONBLOCK), 0);
    if (a < 0 || b < 0) { if (a >= 0) close(a); if (b >= 0) close(b); return -1; }
    struct sockaddr_in sa = { .sin_len = sizeof sa, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t l = sizeof sa;
    struct sockaddr_in sb = sa;
    if (bind(a, (struct sockaddr *)&sa, sizeof sa) < 0 || bind(b, (struct sockaddr *)&sb, sizeof sb) < 0) goto fail;
    getsockname(a, (struct sockaddr *)&sa, &l); l = sizeof sb;
    getsockname(b, (struct sockaddr *)&sb, &l);
    if (connect(a, (struct sockaddr *)&sb, sizeof sb) < 0 || connect(b, (struct sockaddr *)&sa, sizeof sa) < 0) goto fail;
    sv[0] = a; sv[1] = b;
    l_debug("socketpair -> %d,%d (udp loopback)", a, b);
    return 0;
fail:
    close(a); close(b);
    return -1;
}

int sl_bind(int fd, const void *addr, socklen_t len) {
    struct sockaddr_storage s;
    return bind(fd, sa_l2v(addr, len, &s), len);
}
int sl_connect(int fd, const void *addr, socklen_t len) {
    struct sockaddr_storage s;
    return connect(fd, sa_l2v(addr, len, &s), len);
}
int sl_accept(int fd, void *addr, socklen_t *len) {
    int r = accept(fd, addr, len);
    if (r >= 0) sa_v2l(addr);
    return r;
}
ssize_t sl_sendto(int fd, const void *buf, size_t n, int flags, const void *addr, socklen_t len) {
    struct sockaddr_storage s;
    ssize_t r = sendto(fd, buf, n, msg_l2v(flags), addr ? sa_l2v(addr, len, &s) : NULL, len);
    if (r < 0) l_debug("sendto(%d, %u bytes) failed: errno %d", fd, (unsigned)n, errno);
    return r;
}
ssize_t sl_send(int fd, const void *buf, size_t n, int flags) {
    return send(fd, buf, n, msg_l2v(flags));
}
/* Receive-side counters, one log line per 5 s while data flows. */
#include <psp2/kernel/processmgr.h>
static struct { uint32_t pkts, bytes, again, polls, poll_ms_max; uint64_t t0, last_rx, gap_max, poll_us; } rx;
#include <psp2/kernel/threadmgr.h>
SceUID sl_net_rx_thread;
static void rx_note(ssize_t r) {
    uint64_t t = sceKernelGetProcessTimeWide();
    if (r > 0) {
        if (r > 200) sl_net_rx_thread = sceKernelGetThreadId();
        if (rx.last_rx && t - rx.last_rx > rx.gap_max) rx.gap_max = t - rx.last_rx;
        rx.last_rx = t;
        rx.pkts++; rx.bytes += r;
    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) rx.again++;
    if (!rx.t0) rx.t0 = t;
    if (t - rx.t0 >= 5000000) {
        uint32_t ms = (uint32_t)((t - rx.t0) / 1000);
        if (rx.pkts > 50)
            sl_logf("[net] %u ms: %u packets (%u/s), %u kbit/s, %u EAGAIN, longest gap %u ms; epoll_wait %u calls, "
                    "%u ms total\n", ms, rx.pkts, rx.pkts * 1000 / ms, (unsigned)((uint64_t)rx.bytes * 8 / ms),
                    rx.again, (unsigned)(rx.gap_max / 1000), rx.polls, (unsigned)(rx.poll_us / 1000));
        rx.pkts = rx.bytes = rx.again = rx.polls = 0; rx.gap_max = 0; rx.poll_us = 0; rx.t0 = t;
    }
}
ssize_t sl_recvfrom(int fd, void *buf, size_t n, int flags, void *addr, socklen_t *len) {
    ssize_t r = recvfrom(fd, buf, n, msg_l2v(flags), addr, len);
    rx_note(r);
    if (r >= 0 && addr) sa_v2l(addr);
    return r;
}
ssize_t sl_recv(int fd, void *buf, size_t n, int flags) {
    return recv(fd, buf, n, msg_l2v(flags));
}

/* bionic arm32 msghdr: same field order/sizes as newlib's on 32-bit. */
ssize_t sl_sendmsg(int fd, const struct msghdr *m, int flags) {
    struct msghdr c = *m;
    struct sockaddr_storage s;
    if (c.msg_name) c.msg_name = (void *)sa_l2v(m->msg_name, m->msg_namelen, &s);
    c.msg_control = NULL; c.msg_controllen = 0; /* no ancillary data on the Vita */
    return sendmsg(fd, &c, msg_l2v(flags));
}
ssize_t sl_recvmsg(int fd, struct msghdr *m, int flags) {
    void *ctl = m->msg_control; size_t ctllen = m->msg_controllen;
    m->msg_control = NULL; m->msg_controllen = 0;
    ssize_t r = recvmsg(fd, m, msg_l2v(flags));
    rx_note(r);
    m->msg_control = ctl; m->msg_controllen = 0; (void)ctllen;
    if (r >= 0 && m->msg_name) sa_v2l(m->msg_name);
    return r;
}
void *sl___cmsg_nxthdr(void *mhdr, void *cmsg) { return NULL; }

int sl_getsockname(int fd, void *addr, socklen_t *len) {
    int r = getsockname(fd, addr, len);
    if (r == 0) sa_v2l(addr);
    return r;
}
int sl_getpeername(int fd, void *addr, socklen_t *len) {
    int r = getpeername(fd, addr, len);
    if (r == 0) sa_v2l(addr);
    return r;
}

static int sockopt_l2v(int level, int opt, int *vlevel, int *vopt) {
    switch (level) {
    case L_SOL_SOCKET:
        *vlevel = SOL_SOCKET;
        switch (opt) {
        case 2: *vopt = SO_REUSEADDR; return 1;
        case 3: *vopt = SO_TYPE; return 1;
        case 4: *vopt = SO_ERROR; return 1;
        case 6: *vopt = SO_BROADCAST; return 1;
        case 7: *vopt = SO_SNDBUF; return 1;
        case 8: *vopt = SO_RCVBUF; return 1;
        case 9: *vopt = SO_KEEPALIVE; return 1;
        case 13: *vopt = SO_LINGER; return 1;
        case 15: *vopt = SO_REUSEPORT; return 1;
        case 20: *vopt = SO_RCVTIMEO; return 1;
        case 21: *vopt = SO_SNDTIMEO; return 1;
        }
        return 0;
    case L_IPPROTO_IP:
        *vlevel = IPPROTO_IP;
        switch (opt) {
        case 1: *vopt = IP_TOS; return 1;
        case 2: *vopt = IP_TTL; return 1;
        case 32: *vopt = IP_MULTICAST_IF; return 1;
        case 33: *vopt = IP_MULTICAST_TTL; return 1;
        case 34: *vopt = IP_MULTICAST_LOOP; return 1;
        case 35: *vopt = IP_ADD_MEMBERSHIP; return 1;
        case 36: *vopt = IP_DROP_MEMBERSHIP; return 1;
        }
        return 0;
    case L_IPPROTO_TCP:
        *vlevel = IPPROTO_TCP;
        if (opt == 1) { *vopt = TCP_NODELAY; return 1; }
        return 0;
    }
    return 0;
}

int sl_setsockopt(int fd, int level, int opt, const void *val, socklen_t len) {
    int vl, vo;
    if (!sockopt_l2v(level, opt, &vl, &vo)) {
        l_debug("setsockopt(%d, lvl %d, opt %d): ignored", fd, level, opt);
        return 0;
    }
    int r = setsockopt(fd, vl, vo, val, len);
    if (r < 0 && vl == SOL_SOCKET && (vo == SO_RCVBUF || vo == SO_SNDBUF) && len >= sizeof(int)) {
        int sz = 512 * 1024; /* request above the stack max: clamp instead of failing */
        if (*(const int *)val > sz) r = setsockopt(fd, vl, vo, &sz, sizeof sz);
    }
    if (r < 0) l_debug("setsockopt(%d, lvl %d, opt %d) failed: %d", fd, level, opt, errno);
    return 0; /* the client treats most option failures as fatal; the Vita lacks some */
}
int sl_getsockopt(int fd, int level, int opt, void *val, socklen_t *len) {
    int vl, vo;
    if (!sockopt_l2v(level, opt, &vl, &vo)) {
        if (val && len && *len >= sizeof(int)) *(int *)val = 0;
        return 0;
    }
    return getsockopt(fd, vl, vo, val, len);
}

int sl_fcntl(int fd, int cmd, ...) {
    va_list ap; va_start(ap, cmd);
    int arg = va_arg(ap, int);
    va_end(ap);
    switch (cmd) {
    case 1: /* F_GETFD */ return 0;
    case 2: /* F_SETFD */ return 0;
    case 3: { /* F_GETFL */
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0) return fl;
        return (fl & O_NONBLOCK) ? L_O_NONBLOCK | 2 : 2; /* O_RDWR */
    }
    case 4: /* F_SETFL */
        return set_nonblock(fd, (arg & L_O_NONBLOCK) != 0);
    }
    l_debug("fcntl(%d, %d): ignored", fd, cmd);
    return 0;
}

int sl_ioctl(int fd, int req, ...) {
    va_list ap; va_start(ap, req);
    int *p = va_arg(ap, int *);
    va_end(ap);
    if (req == L_FIONBIO) return set_nonblock(fd, p && *p);
    if (req == L_FIONREAD) {
        char tmp[2048];
        ssize_t n = recv(fd, tmp, sizeof tmp, MSG_PEEK | MSG_DONTWAIT);
        if (p) *p = n > 0 ? (int)n : 0;
        return 0;
    }
    l_debug("ioctl(%d, 0x%x): ignored", fd, req);
    return 0;
}

int sl_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *t) {
    if (n > FD_SETSIZE) n = FD_SETSIZE;
    return select(n, r, w, e, t);
}

/* getaddrinfo: bionic addrinfo has the BSD field order, same as newlib's. */
int sl_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    struct addrinfo h, *hp = NULL;
    if (hints) {
        h = *hints;
        h.ai_family = af_l2v(hints->ai_family);
        h.ai_flags &= (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST);
        hp = &h;
    }
    int r = getaddrinfo(node, service, hp, res);
    if (r == 0) {
        for (struct addrinfo *a = *res; a; a = a->ai_next) {
            a->ai_family = af_v2l(a->ai_family);
            sa_v2l(a->ai_addr);
        }
    } else {
        l_debug("getaddrinfo(%s, %s) -> %d", node ? node : "-", service ? service : "-", r);
    }
    return r == 0 ? 0 : 8; /* bionic EAI_NONAME */
}

int sl_getnameinfo(const void *sa, socklen_t salen, char *host, socklen_t hostlen,
                   char *serv, socklen_t servlen, int flags) {
    uint16_t fam = *(const uint16_t *)sa;
    if (fam != L_AF_INET) return 6; /* EAI_FAMILY */
    const struct sockaddr_in *in = sa; /* port/addr offsets are identical */
    if (host && hostlen && !inet_ntop(AF_INET, &in->sin_addr, host, hostlen)) return 1;
    if (serv && servlen) snprintf(serv, servlen, "%u", ntohs(in->sin_port));
    return 0;
}

const char *sl_inet_ntop(int af, const void *src, char *dst, socklen_t size) {
    return inet_ntop(af_l2v(af), src, dst, size);
}
int sl_inet_pton(int af, const char *src, void *dst) {
    return inet_pton(af_l2v(af), src, dst);
}

unsigned sl_if_nametoindex(const char *n) { return 0; }
char *sl_if_indextoname(unsigned i, char *buf) { return NULL; }

/* ---- epoll emulated with poll() ---- */
#define L_EPOLL_CTL_ADD 1
#define L_EPOLL_CTL_DEL 2
#define L_EPOLL_CTL_MOD 3
#define EP_MAX 64
#define EP_SETS 8

/* Linux arm32 epoll_event is NOT packed: u32 events, then 64-bit data at offset 8. */
typedef struct { uint32_t events; uint32_t pad; uint64_t data; } l_epoll_event;

typedef struct { int used; int n; int fd[EP_MAX]; uint32_t ev[EP_MAX]; uint64_t data[EP_MAX]; } epset;
static epset ep_sets[EP_SETS];
static pthread_mutex_t ep_lock = PTHREAD_MUTEX_INITIALIZER;
#define EP_BASE 0x7e000000

int sl_epoll_create1(int flags) {
    pthread_mutex_lock(&ep_lock);
    for (int i = 0; i < EP_SETS; i++)
        if (!ep_sets[i].used) {
            memset(&ep_sets[i], 0, sizeof ep_sets[i]);
            ep_sets[i].used = 1;
            pthread_mutex_unlock(&ep_lock);
            return EP_BASE + i;
        }
    pthread_mutex_unlock(&ep_lock);
    errno = EMFILE;
    return -1;
}
int sl_epoll_create(int size) { return sl_epoll_create1(0); }

static epset *ep_get(int epfd) {
    int i = epfd - EP_BASE;
    return (i >= 0 && i < EP_SETS && ep_sets[i].used) ? &ep_sets[i] : NULL;
}
int sl_epoll_is(int fd) { return ep_get(fd) != NULL; }
void sl_epoll_close(int fd) { epset *s = ep_get(fd); if (s) s->used = 0; }

int sl_epoll_ctl(int epfd, int op, int fd, l_epoll_event *ev) {
    epset *s = ep_get(epfd);
    if (!s) { errno = EBADF; return -1; }
    pthread_mutex_lock(&ep_lock);
    int k = -1;
    for (int i = 0; i < s->n; i++) if (s->fd[i] == fd) { k = i; break; }
    int r = 0;
    if (op == L_EPOLL_CTL_ADD || op == L_EPOLL_CTL_MOD) {
        if (k < 0) {
            if (op == L_EPOLL_CTL_MOD || s->n >= EP_MAX) { r = -1; errno = op == L_EPOLL_CTL_MOD ? ENOENT : ENOSPC; goto out; }
            k = s->n++;
            s->fd[k] = fd;
        }
        s->ev[k] = ev->events;
        s->data[k] = ev->data;
    } else if (op == L_EPOLL_CTL_DEL) {
        if (k >= 0) {
            s->n--;
            s->fd[k] = s->fd[s->n]; s->ev[k] = s->ev[s->n]; s->data[k] = s->data[s->n];
        }
    }
out:
    pthread_mutex_unlock(&ep_lock);
    return r;
}

int sl_epoll_wait(int epfd, l_epoll_event *out, int max, int timeout) {
    epset *s = ep_get(epfd);
    if (!s) { errno = EBADF; return -1; }
    struct pollfd pf[EP_MAX];
    uint64_t data[EP_MAX];
    pthread_mutex_lock(&ep_lock);
    int n = s->n;
    for (int i = 0; i < n; i++) {
        pf[i].fd = s->fd[i];
        /* EPOLLIN 1, EPOLLPRI 2, EPOLLOUT 4 match POLL* bits */
        pf[i].events = s->ev[i] & (POLLIN | POLLPRI | POLLOUT);
        pf[i].revents = 0;
        data[i] = s->data[i];
    }
    pthread_mutex_unlock(&ep_lock);
    if (n == 0) {
        if (timeout > 0) usleep(timeout * 1000);
        return 0;
    }
    uint64_t pt = sceKernelGetProcessTimeWide();
    int r = poll(pf, n, timeout);
    rx.polls++; rx.poll_us += sceKernelGetProcessTimeWide() - pt;
    if (r <= 0) return r;
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (!pf[i].revents) continue;
        out[k].events = pf[i].revents & (POLLIN | POLLPRI | POLLOUT | POLLERR | POLLHUP);
        out[k].data = data[i];
        k++;
    }
    return k;
}
