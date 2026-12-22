/* Native worker overlap, scheduler affinity and repeated idle wakeups. */
#include "pth.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

enum { workers = 3 };
static volatile LONG arrived;
static DWORD ids[workers + 1];

static void *overlap(void *arg)
{
    int sid = (int)(intptr_t)arg;
    ULONGLONG until = GetTickCount64() + 5000;
    int i;
    CHECK(pth_sched_id() == sid);
    ids[sid] = GetCurrentThreadId();
    InterlockedIncrement(&arrived);
    /* No cooperative yield until all workers are simultaneously inside. */
    while (InterlockedCompareExchange(&arrived, 0, 0) != workers) {
        CHECK(GetTickCount64() < until);
        Sleep(1);
    }
    for (i = 0; i < 100; ++i) {
        CHECK(pth_yield(NULL));
        CHECK(pth_sched_id() == sid && GetCurrentThreadId() == ids[sid]);
    }
    CHECK(!pth_mp_shutdown() && errno == EPERM);
    return arg;
}

static void *echo(void *arg)
{
    CHECK(GetCurrentThreadId() == ids[pth_sched_id()]);
    return arg;
}

int main(void)
{
    pth_t threads[workers + 1];
    void *result;
    int round, i, j;
    ids[0] = GetCurrentThreadId();
    CHECK(pth_init());
    for (round = 0; round < 8; ++round) {
        arrived = 0;
        CHECK(pth_mp_init(2));
        CHECK(pth_mp_init(workers + 1));
        CHECK(pth_mp_init(1) && pth_sched_count() == workers + 1);
        CHECK(!pth_kill() && errno == EBUSY);
        for (i = 1; i <= workers; ++i) {
            threads[i] = pth_spawn_on(i, NULL, overlap, (void *)(intptr_t)i);
            CHECK(threads[i]);
        }
        for (i = 1; i <= workers; ++i) {
            CHECK(pth_join(threads[i], &result) && result == (void *)(intptr_t)i);
            for (j = 0; j < i; ++j)
                CHECK(ids[i] != ids[j]);
        }
        CHECK(pth_nap(pth_time(0, 2000)));
        for (i = 0; i < 200; ++i) {
            pth_t t = pth_spawn_on(1 + i % workers, NULL, echo, &i);
            CHECK(t && pth_join(t, &result) && result == &i);
        }
        CHECK(pth_mp_shutdown() && pth_sched_count() == 1);
    }
    CHECK(pth_kill() && !IsThreadAFiber());
    return 0;
}
