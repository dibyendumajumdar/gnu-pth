/* Opt-in release measurements. See WINDOWS-DESIGN.md for the workload. */
#include <pth.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>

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
    qsort(us, samples, sizeof(double), compare);
    printf("message_us p50=%.1f p95=%.1f p99=%.1f\n", us[samples/2-1],
           us[samples*95/100-1], us[samples*99/100-1]);
}

int main(void)
{
    CHECK(QueryPerformanceFrequency(&freq));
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
    memory();
    latency(n);
    locks(1);
    if (n > 1)
        locks(n);
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
