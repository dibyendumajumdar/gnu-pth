#include <pth.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

static int progress, cleaned;

static void cleanup(void *arg)
{
    ++cleaned;
}

static void *worker(void *arg)
{
    ++progress;
    errno = EDOM;
    SetLastError(1234);
    CHECK(pth_yield(NULL));
    CHECK(GetLastError() == 1234);
    CHECK(errno == EDOM);
    ++progress;
    CHECK(pth_usleep(1500) == 0);
    return arg;
}

static void *sleeper(void *arg)
{
    CHECK(pth_cleanup_push(cleanup, NULL));
    ++progress;
    CHECK(pth_nap(pth_time(60, 0)));
    return NULL;
}

static SIZE_T committed(void)
{
    PROCESS_MEMORY_COUNTERS_EX info;
    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&info,
                               sizeof(info)));
    return info.PrivateUsage;
}

static pth_mutex_t gate = PTH_MUTEX_INIT;

static void *idle(void *arg)
{
    ++progress;
    CHECK(pth_mutex_acquire(&gate, FALSE, NULL));
    CHECK(pth_mutex_release(&gate));
    return arg;
}

static void test_stacks(void)
{
    enum { count = 256 };
    pth_t ids[count];
    SIZE_T before, parked, stopped;
    int i;
    progress = 0;
    CHECK(pth_init());
    CHECK(pth_mutex_acquire(&gate, FALSE, NULL));
    before = committed();
    for (i = 0; i < count; ++i) {
        ids[i] = pth_spawn(NULL, idle, NULL);
        CHECK(ids[i]);
    }
    while (progress < count)
        CHECK(pth_yield(NULL));
    parked = committed();
    CHECK(pth_mutex_release(&gate));
    while (pth_ctrl(PTH_CTRL_GETTHREADS_DEAD) != count)
        CHECK(pth_yield(NULL));
    stopped = committed();
    printf("Private bytes before, parked, stopped before join: %zu %zu %zu\n",
           before, parked, stopped);
    for (i = 0; i < count; ++i)
        CHECK(pth_join(ids[i], NULL));
    CHECK(pth_kill());
}

int main(void)
{
    void *result, *host;
    int i;
    host = ConvertThreadToFiber(NULL);
    CHECK(host && !pth_init() && GetCurrentFiber() == host);
    CHECK(ConvertFiberToThread());
    for (i = 0; i < 10; ++i) {
        pth_t t;
        pth_event_t ev;
        pth_attr_t attr;
        LARGE_INTEGER start, end, freq;
        progress = cleaned = 0;
        CHECK(pth_init() && IsThreadAFiber());
        CHECK(!pth_init());
        CHECK(!strcmp((char *)pth_ctrl(PTH_CTRL_GETNAME, pth_self()), "main"));
        attr = pth_attr_new();
        CHECK(attr && !pth_attr_set(attr, PTH_ATTR_STACK_ADDR, (char *)&i));
        CHECK(pth_attr_set(attr, PTH_ATTR_STACK_SIZE, 4096U));
        t = pth_spawn(attr, worker, &i);
        CHECK(t && pth_attr_destroy(attr));
        CHECK(pth_yield(t) && progress == 1);
        CHECK(pth_join(t, &result) && result == &i && progress == 2);
        t = pth_spawn(NULL, sleeper, NULL);
        CHECK(t && pth_yield(t) && progress == 3);
        CHECK(pth_cancel(t));
        CHECK(pth_join(t, &result) && result == PTH_CANCELED && cleaned == 1);
        CHECK(QueryPerformanceFrequency(&freq));
        QueryPerformanceCounter(&start);
        CHECK(pth_nap(pth_time(0, 3000)));
        QueryPerformanceCounter(&end);
        CHECK((end.QuadPart - start.QuadPart) * 1000 >= 3 * freq.QuadPart);
        ev = pth_event(PTH_EVENT_TIME, pth_timeout(0, 2000));
        CHECK(ev && pth_wait(ev) == 1 && pth_event_free(ev, PTH_FREE_THIS));
        CHECK(!pth_event(PTH_EVENT_SIGS) && errno == ENOSYS);
        CHECK(pth_spawn(NULL, worker, NULL));
        CHECK(pth_kill() && !IsThreadAFiber());
    }
    test_stacks();
    return 0;
}
