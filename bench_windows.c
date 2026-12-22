/* Opt-in release measurements. See WINDOWS-DESIGN.md for the workload. */
#include <pth.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include "wepoll/wepoll.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #expr); exit(1); \
} } while (0)

enum { yields = 500000, samples = 500, fibers = 256, workers = 8, iterations = 25000 };
static LARGE_INTEGER freq;
static pth_mutex_t mutex = PTH_MUTEX_INIT;
static long counter;
static pth_msgport_t port;

static LONGLONG ticks(void)
{
    LARGE_INTEGER t;
    CHECK(QueryPerformanceCounter(&t));
    return t.QuadPart;
}

static double seconds(LONGLONG start)
{
    return (double)(ticks() - start) / freq.QuadPart;
}

static ULONGLONG file_ticks(FILETIME t)
{
    return ((ULONGLONG)t.dwHighDateTime << 32) | t.dwLowDateTime;
}

static double cpu_seconds(void)
{
    FILETIME create, exit_time, kernel, user;
    CHECK(GetProcessTimes(GetCurrentProcess(), &create, &exit_time, &kernel, &user));
    return (file_ticks(kernel) + file_ticks(user)) / 1e7;
}

static SIZE_T private_bytes(void)
{
    PROCESS_MEMORY_COUNTERS_EX m;
    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof(m)));
    return m.PrivateUsage;
}

static void *park(void *arg)
{
    CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
    CHECK(pth_mutex_release(&mutex));
    return NULL;
}

static void memory(void)
{
    pth_t tasks[fibers];
    CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
    SIZE_T before = private_bytes();
    for (int i = 0; i < fibers; ++i)
        CHECK((tasks[i] = pth_spawn(NULL, park, NULL)) != NULL);
    while (pth_ctrl(PTH_CTRL_GETTHREADS_WAITING) != fibers)
        CHECK(pth_yield(NULL));
    printf("parked_private_bytes_per_fiber=%.0f\n", (private_bytes() - (double)before) / fibers);
    CHECK(pth_mutex_release(&mutex));
    for (int i = 0; i < fibers; ++i)
        CHECK(pth_join(tasks[i], NULL));
}

static void *contend(void *arg)
{
    for (int i = 0; i < iterations; ++i) {
        CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
        ++counter;
        CHECK(pth_mutex_release(&mutex));
    }
    return NULL;
}

static void locks(int n)
{
    pth_t tasks[workers];
    counter = 0;
    LONGLONG start = ticks();
    for (int i = 0; i < workers; ++i)
        CHECK((tasks[i] = pth_spawn_on(i % n, NULL, contend, NULL)) != NULL);
    for (int i = 0; i < workers; ++i)
        CHECK(pth_join(tasks[i], NULL));
    double elapsed = seconds(start);
    CHECK(counter == workers * iterations);
    printf("lock_schedulers=%d increments=%ld increments_per_sec=%.0f\n", n, counter, counter / elapsed);
}

static void *receiver(void *arg)
{
    pth_event_t ev = pth_event(PTH_EVENT_MSG, port);
    CHECK(ev && pth_wait(ev) == 1);
    *(LONGLONG *)arg = ticks();
    CHECK(pth_msgport_get(port) != NULL);
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void percentiles(const char *name, double *us)
{
    qsort(us, samples, sizeof(double), compare);
    printf("%s p50=%.1f p95=%.1f p99=%.1f\n", name, us[samples/2-1],
           us[samples*95/100-1], us[samples*99/100-1]);
}

/* Requested against actual duration. Waits shorter than the system timer
   interval are rounded up to it. */
NTSYSAPI LONG NTAPI NtQueryTimerResolution(ULONG *coarsest, ULONG *finest, ULONG *current);

static void timers(void)
{
    static const long naps[] = {100, 1000, 2000, 5000, 20000};
    ULONG coarsest, finest, current;
    CHECK(NtQueryTimerResolution(&coarsest, &finest, &current) == 0);
    printf("timer_interval_us current=%.1f finest=%.1f coarsest=%.1f\n",
           current / 10.0, finest / 10.0, coarsest / 10.0);
    for (int kind = 0; kind <= (int)(sizeof(naps) / sizeof(*naps)); ++kind) {
        double sum = 0, low = 1e9, high = 0;
        long us = kind ? naps[kind - 1] : 1000;
        for (int i = 0; i < 50; ++i) {
            LONGLONG start = ticks();
            if (kind)
                CHECK(pth_nap(pth_time(0, us)));
            else
                Sleep(1);
            double took = seconds(start) * 1e6;
            sum += took;
            low = took < low ? took : low;
            high = took > high ? took : high;
        }
        printf("%s requested_us=%ld actual_us mean=%.0f min=%.0f max=%.0f\n",
               kind ? "pth_nap" : "Sleep", us, sum / 50, low, high);
    }
}

/* Raw cost of waking an idle OS thread, outside Pth, by three mechanisms.
   The differences attribute the remote wake latency to its parts. */
enum { BY_EVENT, BY_RECV, BY_EPOLL };
struct probe {
    int kind;
    HANDLE event, done, port;
    SOCKET reader, writer;
    LONGLONG woke;
};

static DWORD WINAPI probe_thread(void *arg)
{
    struct probe *p = arg;
    char byte;
    for (int i = 0; i < samples; ++i) {
        if (p->kind == BY_EVENT)
            CHECK(WaitForSingleObject(p->event, INFINITE) == WAIT_OBJECT_0);
        else if (p->kind == BY_EPOLL) {
            struct epoll_event e;
            CHECK(epoll_wait(p->port, &e, 1, -1) == 1);
        }
        if (p->kind != BY_EVENT)
            CHECK(recv(p->reader, &byte, 1, 0) == 1);
        p->woke = ticks();
        CHECK(SetEvent(p->done));
    }
    return 0;
}

static void pair(struct probe *p)
{
    struct sockaddr_in addr = {0};
    int len = sizeof(addr);
    BOOL on = TRUE;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    p->writer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(listener != INVALID_SOCKET && p->writer != INVALID_SOCKET);
    CHECK(!bind(listener, (struct sockaddr *)&addr, len) && !listen(listener, 1));
    CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len));
    CHECK(!connect(p->writer, (struct sockaddr *)&addr, len));
    p->reader = accept(listener, NULL, NULL);
    CHECK(p->reader != INVALID_SOCKET && !closesocket(listener));
    CHECK(!setsockopt(p->writer, IPPROTO_TCP, TCP_NODELAY, (char *)&on, sizeof(on)));
}

static void probe(int kind, const char *name)
{
    struct probe p = {kind};
    double us[samples], call = 0;
    HANDLE thread;
    p.event = CreateEvent(NULL, FALSE, FALSE, NULL);
    p.done = CreateEvent(NULL, FALSE, FALSE, NULL);
    CHECK(p.event && p.done);
    if (kind != BY_EVENT)
        pair(&p);
    if (kind == BY_EPOLL) {
        struct epoll_event e = {EPOLLIN};
        p.port = epoll_create1(0);
        CHECK(p.port && !epoll_ctl(p.port, EPOLL_CTL_ADD, p.reader, &e));
    }
    thread = CreateThread(NULL, 0, probe_thread, &p, 0, NULL);
    CHECK(thread != NULL);
    for (int i = 0; i < samples; ++i) {
        Sleep(2); /* let the receiver block and its core go idle */
        LONGLONG start = ticks();
        if (kind == BY_EVENT)
            CHECK(SetEvent(p.event));
        else
            CHECK(send(p.writer, "!", 1, 0) == 1);
        call += seconds(start) * 1e6;
        CHECK(WaitForSingleObject(p.done, 5000) == WAIT_OBJECT_0);
        us[i] = (p.woke - start) * 1e6 / freq.QuadPart;
    }
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    printf("%s_call_us mean=%.1f\n", name, call / samples);
    percentiles(name, us);
    if (kind == BY_EPOLL)
        epoll_close(p.port);
    if (kind != BY_EVENT) {
        closesocket(p.reader);
        closesocket(p.writer);
    }
    CloseHandle(thread);
    CloseHandle(p.event);
    CloseHandle(p.done);
}

/* A directed wakeup: the remote thread is parked on a mutex we release. */
static void *handoff(void *arg)
{
    CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
    *(LONGLONG *)arg = ticks();
    CHECK(pth_mutex_release(&mutex));
    return NULL;
}

static void wake(int n)
{
    double us[samples];
    for (int i = 0; i < samples; ++i) {
        LONGLONG woke;
        CHECK(pth_mutex_acquire(&mutex, FALSE, NULL));
        pth_t t = pth_spawn_on(n - 1, NULL, handoff, &woke);
        CHECK(t && pth_nap(pth_time(0, 2000)));
        LONGLONG start = ticks();
        CHECK(pth_mutex_release(&mutex));
        CHECK(pth_join(t, NULL));
        us[i] = (woke - start) * 1e6 / freq.QuadPart;
    }
    percentiles("mutex_handoff_us", us);
}

static void latency(int n)
{
    double us[samples];
    port = pth_msgport_create("bench");
    CHECK(port);
    for (int i = 0; i < samples; ++i) {
        LONGLONG received;
        pth_message_t msg = {0};
        pth_t t = pth_spawn_on(n - 1, NULL, receiver, &received);
        CHECK(t && pth_nap(pth_time(0, 2000)));
        LONGLONG start = ticks();
        CHECK(pth_msgport_put(port, &msg));
        CHECK(pth_join(t, NULL));
        us[i] = (received - start) * 1e6 / freq.QuadPart;
    }
    pth_msgport_destroy(port);
    percentiles("message_us", us);
}

/* Request and reply through two ports, with the peer on the last
   scheduler and any schedulers in between idle. */
enum { round_trips = 20000 };
static pth_msgport_t ask, answer;

static void *echo(void *arg)
{
    pth_event_t ev = pth_event(PTH_EVENT_MSG, ask);
    CHECK(ev);
    for (int i = 0; i < round_trips; ++i) {
        pth_message_t *m;
        while ((m = pth_msgport_get(ask)) == NULL)
            CHECK(pth_wait(ev) == 1);
        CHECK(pth_msgport_reply(m));
    }
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}

static void exchange(int n)
{
    pth_message_t msg = {0};
    ask = pth_msgport_create("ask");
    answer = pth_msgport_create("answer");
    pth_event_t ev = pth_event(PTH_EVENT_MSG, answer);
    CHECK(ask && answer && ev);
    msg.m_replyport = answer;
    pth_t t = pth_spawn_on(n - 1, NULL, echo, NULL);
    CHECK(t);
    LONGLONG start = ticks();
    double cpu = cpu_seconds();
    for (int i = 0; i < round_trips; ++i) {
        CHECK(pth_msgport_put(ask, &msg));
        while (pth_msgport_get(answer) == NULL)
            CHECK(pth_wait(ev) == 1);
    }
    double elapsed = seconds(start);
    cpu = cpu_seconds() - cpu;
    CHECK(pth_join(t, NULL) && pth_event_free(ev, PTH_FREE_THIS));
    pth_msgport_destroy(ask);
    pth_msgport_destroy(answer);
    printf("message_round_trips_per_sec=%.0f cores=%.1f\n", round_trips / elapsed, cpu / elapsed);
}

int main(void)
{
    WSADATA data;
    CHECK(QueryPerformanceFrequency(&freq) && !WSAStartup(MAKEWORD(2, 2), &data));
    probe(BY_EVENT, "os_event_us");
    probe(BY_RECV, "tcp_recv_us");
    probe(BY_EPOLL, "tcp_wepoll_us");
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(4));
#endif
    int n = pth_sched_count();
    printf("MSVC=%d schedulers=%d\n", _MSC_FULL_VER, n);
    for (int i = 0; i < 1000; ++i)
        CHECK(pth_yield(NULL));
    LONGLONG start = ticks();
    for (int i = 0; i < yields; ++i)
        CHECK(pth_yield(NULL));
    /* Each yield switches to the scheduler and back. */
    printf("fiber_switches_per_sec=%.0f\n", 2.0 * yields / seconds(start));
    double cpu = cpu_seconds();
    start = ticks();
    CHECK(pth_nap(pth_time(3, 0)));
    double wall = seconds(start);
    cpu = cpu_seconds() - cpu;
    printf("idle_cpu_sec=%.6f wall_sec=%.3f one_core_pct=%.3f\n", cpu, wall, 100 * cpu / wall);
    timers();
    memory();
    wake(n);
    latency(n);
    exchange(n);
    locks(1);
    if (n > 1)
        locks(n);
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
