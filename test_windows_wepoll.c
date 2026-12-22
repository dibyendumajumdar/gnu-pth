/* Windows readiness tests use native nonblocking sockets and Pth events. */
#include "pth.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d, WSA %d)\n", \
            __LINE__, #expr, errno, WSAGetLastError()); \
    exit(1); \
} } while (0)

extern uint64_t pth_test_token(pth_event_t);
extern void pth_test_late_read(uint64_t);

static SOCKET udp(void)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {0};
    u_long nb = 1;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(s != INVALID_SOCKET && !bind(s, (struct sockaddr *)&addr, sizeof(addr)));
    CHECK(!ioctlsocket(s, FIONBIO, &nb));
    return s;
}

static void ping(SOCKET s)
{
    struct sockaddr_in addr;
    int len = sizeof(addr);
    CHECK(!getsockname(s, (struct sockaddr *)&addr, &len));
    CHECK(sendto(s, "x", 1, 0, (struct sockaddr *)&addr, len) == 1);
}

static void *waiter(void *arg)
{
    pth_event_t ev = arg;
    CHECK(pth_wait(ev) == 1);
    if (pth_event_status(ev) == PTH_STATUS_FAILED)
        CHECK(errno == EBADF);
    return ev;
}

static pth_t park(pth_event_t ev)
{
    pth_t t = pth_spawn(NULL, waiter, ev);
    CHECK(t && pth_yield(t));
    CHECK(pth_event_status(ev) == PTH_STATUS_PENDING);
    return t;
}

#ifdef PTH_MP
extern unsigned long pth_test_wait_gate(HANDLE, HANDLE);
extern int pth_test_fill_wake(int);
static HANDLE entered, release;
static unsigned long before;

static void *arm(void *arg)
{
    before = pth_test_wait_gate(entered, release);
    return NULL;
}

static void *count_job(void *arg)
{
    int *count = arg;
    ++*count;
    CHECK(pth_test_wait_gate(NULL, NULL) == before);
    return arg;
}

static void test_backpressure(void)
{
    pth_t jobs[64], worker;
    int counts[64] = {0};
    void *result;
    int i;
    entered = CreateEventW(NULL, FALSE, FALSE, NULL);
    release = CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(entered && release);
    worker = pth_spawn_on(1, NULL, arm, NULL);
    CHECK(worker && WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
    CHECK(pth_test_fill_wake(1));
    for (i = 0; i < 64; ++i) {
        jobs[i] = pth_spawn_on(1, NULL, count_job, &counts[i]);
        CHECK(jobs[i]);
    }
    CHECK(SetEvent(release));
    CHECK(pth_join(worker, NULL));
    for (i = 0; i < 64; ++i) {
        CHECK(pth_join(jobs[i], &result) && result == &counts[i]);
        CHECK(counts[i] == 1);
    }
    CloseHandle(entered);
    CloseHandle(release);
}

static void *remote_read(void *arg)
{
    SOCKET s = *(SOCKET *)arg;
    char byte;
    pth_event_t ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    CHECK(ev && pth_wait(ev) == 1 && pth_event_status(ev) == PTH_STATUS_OCCURRED);
    CHECK(recv(s, &byte, 1, 0) == 1 && byte == 'r');
    CHECK(pth_event_free(ev, PTH_FREE_THIS) && !pth_socket_close(s));
    return arg;
}

static void test_remote_read(void)
{
    SOCKET receiver = udp(), sender = udp();
    struct sockaddr_in addr;
    int len = sizeof(addr);
    void *result;
    CHECK(!getsockname(receiver, (struct sockaddr *)&addr, &len));
    pth_t t = pth_spawn_on(2, NULL, remote_read, &receiver);
    CHECK(t && pth_nap(pth_time(0, 10000)));
    CHECK(sendto(sender, "r", 1, 0, (struct sockaddr *)&addr, len) == 1);
    CHECK(pth_join(t, &result) && result == &receiver);
    CHECK(!closesocket(sender));
}

static void *foreign(void *arg)
{
    SOCKET s = *(SOCKET *)arg;
    pth_event_t ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    CHECK(ev && pth_wait(ev) == -1 && errno == EBUSY);
    CHECK(pth_event_status(ev) == PTH_STATUS_FAILED);
    CHECK(pth_socket_close(s) == -1 && errno == EBUSY);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}
#endif

static void test_close(void)
{
    SOCKET s = udp(), extracted;
    pth_event_t ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    pth_t t = park(ev);
    uint64_t old = pth_test_token(ev);
    CHECK(pth_event_extract(ev, &extracted) && extracted == s);
#ifdef PTH_MP
    pth_t other = pth_spawn_on(1, NULL, foreign, &s);
    CHECK(other && pth_join(other, NULL));
#endif
    CHECK(!pth_socket_close(s));
    CHECK(pth_join(t, NULL) && pth_event_status(ev) == PTH_STATUS_FAILED);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));

    s = udp();
    ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    t = park(ev);
    CHECK((uint32_t)pth_test_token(ev) == (uint32_t)old && pth_test_token(ev) != old);
    pth_test_late_read(old);
    CHECK(pth_event_status(ev) == PTH_STATUS_PENDING);
    ping(s);
    CHECK(pth_join(t, NULL) && pth_event_status(ev) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_free(ev, PTH_FREE_THIS) && !pth_socket_close(s));
}

static void test_waiters(void)
{
    SOCKET s = udp();
    pth_event_t a = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    pth_event_t b = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    pth_event_t w = pth_socket_event(s, PTH_UNTIL_FD_WRITEABLE);
    pth_t ta = park(a), tb = park(b);
    CHECK(pth_wait(w) == 1 && pth_event_status(w) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_status(a) == PTH_STATUS_PENDING);
    ping(s);
    CHECK(pth_join(ta, NULL) && pth_join(tb, NULL));
    CHECK(pth_event_status(a) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_status(b) == PTH_STATUS_OCCURRED);
    CHECK(pth_wait(a) == 1); /* level triggered until consumed */
    CHECK(pth_event_free(a, PTH_FREE_THIS) && pth_event_free(b, PTH_FREE_THIS));
    CHECK(pth_event_free(w, PTH_FREE_THIS) && !pth_socket_close(s));
}

static void test_cancel(void)
{
    SOCKET s = udp();
    pth_event_t ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    pth_t t = park(ev);
    void *result;
    CHECK(pth_cancel(t) && pth_join(t, &result) && result == PTH_CANCELED);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    ev = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    ping(s);
    CHECK(pth_wait(ev) == 1 && pth_event_status(ev) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_free(ev, PTH_FREE_THIS) && !pth_socket_close(s));
}

static void test_tcp(void)
{
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKET server;
    struct sockaddr_in addr = {0};
    int len = sizeof(addr);
    pth_event_t ev;
    u_long nb = 1;
    char byte;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(listener, (struct sockaddr *)&addr, len) && !listen(listener, 1));
    CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len));
    CHECK(!connect(client, (struct sockaddr *)&addr, len));
    server = accept(listener, NULL, NULL);
    CHECK(server != INVALID_SOCKET && !closesocket(listener));
    CHECK(!ioctlsocket(server, FIONBIO, &nb));
    ev = pth_socket_event(server, PTH_UNTIL_FD_READABLE);
    CHECK(ev && send(client, "x", 1, 0) == 1);
    CHECK(pth_wait(ev) == 1 && recv(server, &byte, 1, 0) == 1 && byte == 'x');
    CHECK(!shutdown(client, SD_SEND));
    CHECK(pth_wait(ev) == 1 && recv(server, &byte, 1, 0) == 0);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    CHECK(!pth_socket_close(server) && !closesocket(client));
}

static void test_scale(void)
{
    enum { count = 160 };
    SOCKET sockets[count];
    pth_event_t events[count], timer;
    int i;
    timer = pth_event(PTH_EVENT_TIME, pth_timeout(0, 5000));
    CHECK(timer);
    for (i = 0; i < count; ++i) {
        sockets[i] = udp();
        events[i] = pth_socket_event(sockets[i], PTH_UNTIL_FD_READABLE);
        CHECK(events[i] && pth_event_concat(timer, events[i], NULL));
    }
    CHECK(pth_wait(timer) == 1 && pth_event_status(timer) == PTH_STATUS_OCCURRED);
    pth_event_isolate(timer);
    CHECK(pth_event_free(timer, PTH_FREE_THIS));
    ping(sockets[count - 1]);
    CHECK(pth_wait(events[0]) == 1);
    CHECK(pth_event_status(events[count - 1]) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_free(events[0], PTH_FREE_ALL));
    for (i = 0; i < count; ++i)
        CHECK(!pth_socket_close(sockets[i]));
}

int main(void)
{
    int i;
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(3));
    test_backpressure();
    test_remote_read();
#endif
    CHECK(!pth_socket_event(INVALID_SOCKET, PTH_UNTIL_FD_READABLE));
    test_waiters();
    test_cancel();
    test_tcp();
    for (i = 0; i < 20; ++i)
        test_close();
    test_scale();
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
