/* Native Windows TCP and UDP wrapper tests, with or without worker threads. */
#include "pth.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    int native = WSAGetLastError(); \
    fprintf(stderr, "line %d: %s failed (errno %d, WSA %d)\n", \
            __LINE__, #expr, errno, native); \
    exit(1); \
} } while (0)

static SOCKET bound(int type, struct sockaddr_in *address)
{
    SOCKET fd = socket(AF_INET, type, 0);
    int len = sizeof(*address);
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd != INVALID_SOCKET);
    CHECK(!bind(fd, (struct sockaddr *)address, len));
    CHECK(!getsockname(fd, (struct sockaddr *)address, &len));
    return fd;
}

static pth_event_t timer(long us)
{
    pth_event_t ev = pth_event(PTH_EVENT_TIME, pth_timeout(us / 1000000, us % 1000000));
    CHECK(ev);
    return ev;
}

static void timed_out(pth_event_t ev)
{
    int native = WSAGetLastError();
    CHECK(errno == EINTR && native == WSAEINTR);
    CHECK(pth_event_status(ev) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_isolate(ev) == NULL);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
}

enum { bytes = 1024 * 1024 };

static void *client(void *arg)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int sendbuf = 4096;
    unsigned char data[16384];
    pth_event_t deadline = timer(5000000);
    CHECK(!setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char *)&sendbuf, sizeof(sendbuf)));
    CHECK(!pth_connect_ev(s, arg, sizeof(struct sockaddr_in), deadline));
    for (int sent = 0; sent < bytes; ) {
        int n = bytes - sent;
        if (n > sizeof(data))
            n = sizeof(data);
        for (int i = 0; i < n; i++)
            data[i] = (unsigned char)(sent + i);
        int wrote = pth_send_ev(s, data, n, 0, deadline);
        CHECK(wrote > 0 && wrote <= n);
        sent += wrote;
    }
    CHECK(!shutdown(s, SD_SEND));
    CHECK(pth_recv(s, data, 1, 0) == 1 && data[0] == 'x');
    CHECK(pth_recv(s, data, 1, 0) == 0);
    CHECK(pth_event_free(deadline, PTH_FREE_THIS));
    CHECK(!pth_socket_close(s));
    return arg;
}

static void test_tcp(void)
{
    struct sockaddr_in address, peer;
    SOCKET listener = bound(SOCK_STREAM, &address);
    int len = sizeof(peer);
    unsigned char data[4096];
    CHECK(!listen(listener, 4));
    pth_event_t deadline = timer(10000);
    CHECK(pth_accept_ev(listener, NULL, NULL, deadline) == INVALID_SOCKET);
    timed_out(deadline);
    pth_t t = pth_spawn_on(pth_sched_count() - 1, NULL, client, &address);
    CHECK(t);
    SOCKET s = pth_accept(listener, (struct sockaddr *)&peer, &len);
    CHECK(s != INVALID_SOCKET && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(!pth_socket_close(listener));
    CHECK(pth_nap(pth_time(0, 25000)));
    int got = 0;
    for (;;) {
        int n = pth_recv(s, data, sizeof(data), 0);
        CHECK(n >= 0);
        if (!n)
            break;
        for (int i = 0; i < n; ++i)
            CHECK(data[i] == (unsigned char)(i + got));
        got += n;
    }
    CHECK(got == bytes);
    CHECK(pth_send(s, "x", 1, 0) == 1);
    CHECK(!pth_socket_close(s) && pth_join(t, NULL));
}

/* Withhold reads until the nonblocking sender exhausts both TCP buffers. */
static void test_backpressure(void)
{
    struct sockaddr_in addr;
    SOCKET listener = bound(SOCK_STREAM, &addr);
    SOCKET sender = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int capacity = 4096;
    static const char data[16384] = {1};
    struct linger reset = {1, 0};
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_RCVBUF, (char *)&capacity, sizeof(capacity)));
    CHECK(!setsockopt(sender, SOL_SOCKET, SO_SNDBUF, (char *)&capacity, sizeof(capacity)));
    CHECK(!listen(listener, 1));
    CHECK(!pth_connect(sender, (struct sockaddr *)&addr, sizeof(addr)));
    SOCKET receiver = pth_accept(listener, NULL, NULL);
    CHECK(receiver != INVALID_SOCKET);
    pth_event_t deadline = timer(30000);
    int total = 0;
    for (;;) {
        int n = pth_send_ev(sender, data, sizeof(data), 0, deadline);
        if (n == SOCKET_ERROR)
            break;
        CHECK(n > 0 && total < 32 * 1024 * 1024);
        total += n;
    }
    timed_out(deadline);
    CHECK(total > 0);
    CHECK(!setsockopt(receiver, SOL_SOCKET, SO_LINGER, (char *)&reset, sizeof(reset)));
    CHECK(!pth_socket_close(receiver) && !pth_socket_close(sender));
    CHECK(!pth_socket_close(listener));
}

static void test_errors(void)
{
    struct sockaddr_in addr;
    SOCKET unused = bound(SOCK_STREAM, &addr);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    char byte;
    CHECK(pth_connect(client, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAECONNREFUSED && errno == ECONNREFUSED);
    CHECK(!pth_socket_close(client) && !closesocket(unused));
    CHECK(pth_recv(INVALID_SOCKET, &byte, 1, 0) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAENOTSOCK && errno == EBADF);
    CHECK(pth_send(INVALID_SOCKET, &byte, (size_t)INT_MAX + 1, 0) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAEMSGSIZE && errno == EMSGSIZE);

    SOCKET listener = bound(SOCK_STREAM, &addr);
    CHECK(!listen(listener, 1));
    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(!pth_connect(client, (struct sockaddr *)&addr, sizeof(addr)));
    SOCKET accepted = pth_accept(listener, NULL, NULL);
    CHECK(accepted != INVALID_SOCKET);
    struct linger reset = {1, 0};
    CHECK(!setsockopt(accepted, SOL_SOCKET, SO_LINGER, (char *)&reset, sizeof(reset)));
    CHECK(!pth_socket_close(accepted));
    CHECK(pth_recv(client, &byte, 1, 0) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAECONNRESET && errno == ECONNRESET);
    CHECK(!pth_socket_close(listener) && !pth_socket_close(client));
}

struct pending {
    SOCKET s;
    pth_event_t extra;
    int async_cancel;
};

static void *blocked(void *arg)
{
    struct pending *p = arg;
    char byte;
    if (p->async_cancel)
        pth_cancel_state(PTH_CANCEL_ENABLE | PTH_CANCEL_ASYNCHRONOUS, NULL);
    CHECK(pth_recv_ev(p->s, &byte, 1, 0, p->extra) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAENOTSOCK && errno == EBADF);
    return p;
}

#ifdef PTH_MP
static void *foreign(void *arg)
{
    char byte;
    CHECK(pth_recv(*(SOCKET *)arg, &byte, 1, 0) == SOCKET_ERROR && errno == EBUSY);
    return NULL;
}
#endif

static void test_udp(void)
{
    struct sockaddr_in addr, from;
    int len = sizeof(from);
    SOCKET s = bound(SOCK_DGRAM, &addr);
    SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    char byte;
    pth_event_t timeout = timer(10000);
    CHECK(pth_recvfrom_ev(s, &byte, 1, 0, (struct sockaddr *)&from, &len, timeout) == SOCKET_ERROR);
    timed_out(timeout);
    CHECK(pth_sendto(sender, "u", 1, 0, (struct sockaddr *)&addr, sizeof(addr)) == 1);
#ifdef PTH_MP
    /* Ownership must be checked even when data is already queued. */
    pth_t other = pth_spawn_on(1, NULL, foreign, &s);
    CHECK(other && pth_join(other, NULL));
#endif
    CHECK(pth_recvfrom(s, &byte, 1, 0, (struct sockaddr *)&from, &len) == 1);
    CHECK(byte == 'u' && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(pth_sendto_ev(s, "", 0, 0, (struct sockaddr *)&from, len, NULL) == 0);
    CHECK(pth_recv(sender, &byte, 1, 0) == 0);
    CHECK(!pth_socket_close(sender));

    for (int i = 0; i < 3; ++i) {
        struct pending p = {s, timer(5000000), i == 1};
        pth_event_t second = timer(6000000);
        CHECK(pth_event_concat(p.extra, second, NULL));
        pth_t t = pth_spawn(NULL, blocked, &p);
        void *result;
        CHECK(t && pth_yield(t));
        if (i < 2)
            CHECK(pth_cancel(t));
        else
            CHECK(!pth_socket_close(s));
        CHECK(pth_join(t, &result));
        CHECK(result == (i < 2 ? PTH_CANCELED : &p));
        CHECK(pth_event_walk(p.extra, PTH_WALK_NEXT) == second);
        CHECK(pth_event_walk(second, PTH_WALK_NEXT) == p.extra);
        CHECK(pth_event_free(p.extra, PTH_FREE_ALL));
    }
}

/* Both calls reach the ready queue for one datagram. The winner replaces
   the socket before the other can retry. Never consume the new payload. */
struct race {
    SOCKET original, replacement;
    int stale;
};

static void *racing_read(void *arg)
{
    struct race *r = arg;
    char byte;
    int n = pth_recv(r->original, &byte, 1, 0);
    if (n == SOCKET_ERROR) {
        CHECK(errno == EBADF && WSAGetLastError() == WSAENOTSOCK);
        ++r->stale;
    }
    else {
        struct sockaddr_in address;
        CHECK(n == 1 && byte == 'a');
        CHECK(!pth_socket_close(r->original));
        r->replacement = bound(SOCK_DGRAM, &address);
        CHECK(pth_sendto(r->replacement, "b", 1, 0, (struct sockaddr *)&address,
                         sizeof(address)) == 1);
    }
    return NULL;
}

static void test_reuse(void)
{
    int reused = 0;
    for (int i = 0; i < 32; ++i) {
        struct sockaddr_in address;
        struct race r = {bound(SOCK_DGRAM, &address), INVALID_SOCKET, 0};
        char byte;
        pth_t a = pth_spawn(NULL, racing_read, &r);
        CHECK(a && pth_yield(a));
        pth_t b = pth_spawn(NULL, racing_read, &r);
        CHECK(b && pth_yield(b));
        CHECK(pth_sendto(r.original, "a", 1, 0, (struct sockaddr *)&address,
                         sizeof(address)) == 1);
        CHECK(pth_join(a, NULL) && pth_join(b, NULL) && r.stale == 1);
        CHECK(pth_recv(r.replacement, &byte, 1, 0) == 1 && byte == 'b');
        CHECK(!pth_socket_close(r.replacement));
        reused += r.original == r.replacement;
    }
    printf("Same numeric SOCKET reused in %d of 32 close races\n", reused);
}

struct reader {
    SOCKET s;
    struct sockaddr_in addr;
    unsigned char expected;
    pth_t thread;
};

static volatile LONG started;

static void *read_one(void *arg)
{
    struct reader *r = arg;
    unsigned char byte;
    InterlockedIncrement(&started);
    CHECK(pth_recv(r->s, &byte, 1, 0) == 1 && byte == r->expected);
    CHECK(!pth_socket_close(r->s));
    return NULL;
}

static void test_scale(void)
{
    enum { count = 120 };
    struct reader readers[count];
    SOCKET sender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(sender != INVALID_SOCKET);
    for (int round = 0; round < 2; ++round) {
        started = 0;
        for (int i = 0; i < count; ++i) {
            struct reader *r = &readers[i];
            r->s = bound(SOCK_DGRAM, &r->addr);
            r->expected = (unsigned char)(round * count + i);
            r->thread = pth_spawn_on(i % pth_sched_count(), NULL, read_one, r);
            CHECK(r->thread);
        }
        while (InterlockedCompareExchange(&started, 0, 0) != count)
            CHECK(pth_nap(pth_time(0, 1000)));
        for (int i = count - 1; i >= 0; --i) {
            struct reader *r = &readers[i];
            CHECK(pth_sendto(sender, &r->expected, 1, 0, (struct sockaddr *)&r->addr,
                             sizeof(r->addr)) == 1);
        }
        for (int i = 0; i < count; ++i)
            CHECK(pth_join(readers[i].thread, NULL));
    }
    CHECK(!pth_socket_close(sender));
}

static pth_mutex_t held = PTH_MUTEX_INIT;
static pth_rwlock_t exclusive = PTH_RWLOCK_INIT;

static void *failed_waits(void *arg)
{
    pth_mutex_t mutex = PTH_MUTEX_INIT;
    pth_cond_t cond = PTH_COND_INIT;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    pth_event_t ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    CHECK(s != INVALID_SOCKET && ev && !closesocket(s));

    CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
    CHECK(!pth_cond_await(&cond, &mutex, ev) && errno == EBADF);
    CHECK(pth_mutex_release(&mutex) && cond.cn_waiters == 0);
    CHECK(pth_event_status(ev) == PTH_STATUS_FAILED);
    CHECK(pth_event_walk(ev, PTH_WALK_NEXT) == ev);

    CHECK(!pth_mutex_acquire(&held, FALSE, ev) && errno == EBADF);
    CHECK(pth_event_walk(ev, PTH_WALK_NEXT) == ev);
    CHECK(!pth_rwlock_acquire(&exclusive, PTH_RWLOCK_RD, FALSE, ev) && errno == EBADF);
    CHECK(!pth_rwlock_acquire(&exclusive, PTH_RWLOCK_RW, FALSE, ev) && errno == EBADF);
    CHECK(exclusive.rw_wrwait == 0 && pth_event_walk(ev, PTH_WALK_NEXT) == ev);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}

static void test_registration_failure(void)
{
    CHECK(pth_mutex_acquire(&held, FALSE, NULL));
    CHECK(pth_rwlock_acquire(&exclusive, PTH_RWLOCK_RW, FALSE, NULL));
    pth_t t = pth_spawn(NULL, failed_waits, NULL);
    CHECK(t && pth_join(t, NULL));
    CHECK(pth_rwlock_release(&exclusive) && pth_mutex_release(&held));
}

int main(void)
{
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(3));
#endif
    test_registration_failure();
    test_tcp();
    test_udp();
    test_reuse();
    test_scale();
    test_backpressure();
    test_errors();
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
