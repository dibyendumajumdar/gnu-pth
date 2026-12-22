/* Windows readiness tests use native nonblocking sockets and Pth events. */
#include "pth.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "test_windows_fault.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d, WSA %d)\n", \
            __LINE__, #expr, errno, WSAGetLastError()); \
    exit(1); \
} } while (0)

extern uint64_t pth_test_token(pth_event_t);
extern void pth_test_late_read(uint64_t);
extern unsigned pth_test_slots(void);
extern int pth_test_recycle(SOCKET);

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

/* A scheduler is only sent a wakeup byte once it has declared that it is
   about to block. Hand a token between two schedulers with the delay before
   each notification swept across the idle spin, so that notifications land
   before, during and after the declaration. A missed one is only recovered
   by the one-second watchdog, which counts it. */
static pth_mutex_t turn_mutex = PTH_MUTEX_INIT;
static pth_cond_t turn_cond[2] = {PTH_COND_INIT, PTH_COND_INIT};
static int turn;

static void *take_turns(void *arg)
{
    int id = (int)(intptr_t)arg, i;
    unsigned long before = pth_test_wait_gate(NULL, NULL);
    LARGE_INTEGER freq, from, now;
    CHECK(QueryPerformanceFrequency(&freq));
    for (i = 0; i < 4000; ++i) {
        CHECK(pth_mutex_acquire(&turn_mutex, FALSE, NULL));
        while (turn != id)
            CHECK(pth_cond_await(&turn_cond[id], &turn_mutex, NULL));
        CHECK(pth_mutex_release(&turn_mutex));
        CHECK(QueryPerformanceCounter(&from));
        do
            CHECK(QueryPerformanceCounter(&now));
        while ((now.QuadPart - from.QuadPart) * 1000000 / freq.QuadPart < (i * 7 + id * 3) % 120);
        CHECK(pth_mutex_acquire(&turn_mutex, FALSE, NULL));
        turn = 1 - id;
        CHECK(pth_cond_notify(&turn_cond[1 - id], FALSE));
        CHECK(pth_mutex_release(&turn_mutex));
    }
    CHECK(pth_test_wait_gate(NULL, NULL) == before);
    return arg;
}

static void test_coalesced_wakes(void)
{
    pth_t a = pth_spawn_on(1, NULL, take_turns, (void *)(intptr_t)0);
    pth_t b = pth_spawn_on(2, NULL, take_turns, (void *)(intptr_t)1);
    CHECK(a && b && pth_join(a, NULL) && pth_join(b, NULL));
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

#ifdef PTH_MP
static void *foreign_idle(void *arg)
{
    CHECK(pth_sched_id() == 1);
    return arg;
}
#endif

/* Failures of the poller that an API can report must not end the process. */
static void test_faults(void)
{
    SOCKET s = udp();
    pth_event_t a = pth_socket_event(s, PTH_UNTIL_FD_EXCEPTION);
    pth_event_t b = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
    pth_t ta, tb;
    void *result;

    /* A registration that cannot be added fails the wait. */
    pth_test_arm(FAIL_CTL, 0);
    CHECK(pth_wait(b) == -1 && errno == ENOMEM);
    CHECK(pth_event_status(b) == PTH_STATUS_FAILED);

    /* The poller itself fails once while a socket is being watched. */
    ta = park(a);
    tb = park(b);
    pth_test_arm(FAIL_WAIT, 0);
    CHECK(pth_nap(pth_time(0, 5000)) && !pth_test_fail(FAIL_WAIT, 0));

    /* Cancelling one waiter narrows the interest mask. If that change
       fails, the socket is no longer watched and the other waiter is told. */
    pth_test_arm(FAIL_CTL, 0);
    CHECK(pth_cancel(ta) && pth_join(ta, &result) && result == PTH_CANCELED);
    CHECK(pth_join(tb, NULL) && pth_event_status(b) == PTH_STATUS_FAILED);
    CHECK(!pth_test_fail(FAIL_CTL, 0));

    /* The socket itself is intact and can be registered again. */
    ping(s);
    CHECK(pth_wait(b) == 1 && pth_event_status(b) == PTH_STATUS_OCCURRED);
    CHECK(pth_event_free(a, PTH_FREE_THIS) && pth_event_free(b, PTH_FREE_THIS));
    CHECK(!pth_socket_close(s));

#ifdef PTH_MP
    {
        /* A dropped notification byte delays remote work, bounded by the
           target's watchdog, instead of losing it. */
        SOCKET unused = INVALID_SOCKET;
        ULONGLONG start = GetTickCount64();
        pth_t job;
        pth_test_arm(FAIL_NOTIFY, 1);
        job = pth_spawn_on(1, NULL, foreign_idle, &unused);
        CHECK(job && pth_join(job, &result) && result == &unused);
        CHECK(!pth_test_fail(FAIL_NOTIFY, 1) && GetTickCount64() - start < 5000);
    }
#endif
}

/* Thousands of idle sockets with gaps between their handle values. */
static void test_sparse(void)
{
    enum { count = 4096, active = 8 };
    static SOCKET sockets[2 * count];
    static pth_event_t events[count];
    pth_event_t timer = pth_event(PTH_EVENT_TIME, pth_timeout(0, 5000));
    int i, tries, occurred;
    CHECK(timer);
    for (i = 0; i < 2 * count; ++i) {
        sockets[i] = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(sockets[i] != INVALID_SOCKET);
    }
    /* Free every other handle only now, so the survivors stay apart. */
    for (i = 1; i < 2 * count; i += 2)
        CHECK(!closesocket(sockets[i]));
    for (i = 0; i < count; ++i) {
        struct sockaddr_in addr = {0};
        u_long nb = 1;
        SOCKET s = sockets[i] = sockets[2 * i];
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(!bind(s, (struct sockaddr *)&addr, sizeof(addr)));
        CHECK(!ioctlsocket(s, FIONBIO, &nb));
        events[i] = pth_socket_event(s, PTH_UNTIL_FD_READABLE);
        CHECK(events[i] && pth_event_concat(timer, events[i], NULL));
    }
    CHECK(pth_wait(timer) == 1 && pth_event_status(timer) == PTH_STATUS_OCCURRED);
    pth_event_isolate(timer);
    CHECK(pth_event_free(timer, PTH_FREE_THIS) && pth_test_slots() >= count);

    for (i = 0; i < active; ++i)
        ping(sockets[i * (count / active) + i]);
    /* Readiness is level triggered, so a later wait reports all of them. */
    for (tries = 0; pth_wait(events[0]) != active; ++tries)
        CHECK(tries < 1000 && pth_nap(pth_time(0, 1000)));
    for (i = occurred = 0; i < count; ++i) {
        int hit = pth_event_status(events[i]) == PTH_STATUS_OCCURRED;
        CHECK(hit == (i % (count / active + 1) == 0 && i / (count / active + 1) < active));
        occurred += hit;
    }
    CHECK(occurred == active && pth_event_free(events[0], PTH_FREE_ALL));
    for (i = 0; i < count; ++i)
        CHECK(!pth_socket_close(sockets[i]));
}

/* One blocked receive per socket, ended in each of the four possible ways. */
enum { BY_DATA, BY_TIMEOUT, BY_CANCEL, BY_CLOSE, churn_rounds = 2000 };

struct churn {
    SOCKET s;
    int how;
};

static void free_event(void *arg)
{
    CHECK(pth_event_free(arg, PTH_FREE_THIS));
}

static void *churn_read(void *arg)
{
    struct churn *c = arg;
    pth_event_t limit = pth_event(PTH_EVENT_TIME,
                                  pth_timeout(c->how == BY_TIMEOUT ? 0 : 10, 1000));
    char byte;
    int n;
    CHECK(limit && pth_cleanup_push(free_event, limit));
    n = pth_recv_ev(c->s, &byte, 1, 0, limit);
    if (c->how == BY_DATA)
        CHECK(n == 1 && byte == 'x');
    else
        CHECK(n == SOCKET_ERROR &&
              WSAGetLastError() == (c->how == BY_TIMEOUT ? WSAEINTR : WSAENOTSOCK));
    pth_cleanup_pop(TRUE);
    return c;
}

static void *churn(void *arg)
{
    unsigned slots = 0;
    int i;
    for (i = 0; i < churn_rounds; ++i) {
        struct churn c = { udp(), i % 4 };
        void *result;
        pth_t t = pth_spawn(NULL, churn_read, &c);
        CHECK(t && pth_yield(t));
        if (c.how == BY_DATA)
            ping(c.s);
        else if (c.how == BY_CANCEL)
            CHECK(pth_cancel(t));
        else if (c.how == BY_CLOSE)
            CHECK(!pth_socket_close(c.s));
        CHECK(pth_join(t, &result));
        CHECK(result == (c.how == BY_CANCEL ? PTH_CANCELED : (void *)&c));
        if (c.how != BY_CLOSE)
            CHECK(!pth_socket_close(c.s));
        /* Every closed socket returns its slot, so the table stops growing. */
        if (i == 8)
            slots = pth_test_slots();
        else if (i > 8)
            CHECK(pth_test_slots() == slots);
    }
    return arg;
}

static void test_churn(void)
{
    pth_t workers[3];
    int i, n = pth_sched_count();
    for (i = 0; i < n; ++i) {
        workers[i] = pth_spawn_on(i, NULL, churn, NULL);
        CHECK(workers[i]);
    }
    for (i = 0; i < n; ++i)
        CHECK(pth_join(workers[i], NULL));
}

/* The fiber was made ready by a datagram. Before it runs, the socket value
   comes to denote a different socket. It must not read that socket. */
static void *recycled_read(void *arg)
{
    char byte;
    CHECK(pth_recv(*(SOCKET *)arg, &byte, 1, 0) == SOCKET_ERROR);
    CHECK(WSAGetLastError() == WSAENOTSOCK && errno == EBADF);
    return arg;
}

static void test_recycle(void)
{
    SOCKET s = udp();
    pth_attr_t low = pth_attr_new(), bound;
    pth_state_t state = PTH_STATE_WAITING;
    char byte;
    int tries;
    pth_t t;
    CHECK(low && pth_attr_set(low, PTH_ATTR_PRIO, PTH_PRIO_MIN));
    t = pth_spawn(low, recycled_read, &s);
    CHECK(t && pth_yield(t) && pth_attr_destroy(low));
    bound = pth_attr_of(t);
    CHECK(bound != NULL);
    ping(s);
    /* The reader has minimum priority, so after it becomes ready this
       thread is dispatched first and can observe the ready state. */
    for (tries = 0; state != PTH_STATE_READY; ++tries) {
        CHECK(tries < 100000 && pth_yield(NULL));
        CHECK(pth_attr_get(bound, PTH_ATTR_STATE, &state));
    }
    CHECK(pth_attr_destroy(bound) && pth_test_recycle(s));
    CHECK(pth_join(t, NULL));
    CHECK(recv(s, &byte, 1, 0) == 1 && byte == 'x' && !pth_socket_close(s));
}

int main(void)
{
    int i;
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(3));
    test_backpressure();
    test_remote_read();
    test_coalesced_wakes();
#endif
    CHECK(!pth_socket_event(INVALID_SOCKET, PTH_UNTIL_FD_READABLE));
    test_waiters();
    test_cancel();
    test_tcp();
    for (i = 0; i < 20; ++i)
        test_close();
    test_scale();
    test_faults();
    test_recycle();
    test_sparse();
    test_churn();
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
