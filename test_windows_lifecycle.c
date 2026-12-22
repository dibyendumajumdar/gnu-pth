/* Each failed startup must leave the host usable for the next attempt. */
#include <pth.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include "test_windows_fault.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

static SIZE_T private_bytes(void)
{
    PROCESS_MEMORY_COUNTERS_EX info;
    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&info,
                               sizeof(info)));
    return info.PrivateUsage;
}

static void *child(void *arg)
{
    CHECK(pth_yield(NULL));
    return arg;
}

static void cycle(int round)
{
    void *result;
    pth_t t;
    pth_test_arm(round % 2 ? FAIL_POLLER : FAIL_FIBER, 0);
    CHECK(!pth_init() && !IsThreadAFiber());
    CHECK(pth_init());
    pth_test_arm(FAIL_FIBER, 0);
    CHECK(!pth_spawn(NULL, child, NULL) && errno == ENOMEM);
#ifdef PTH_MP
    CHECK(pth_mp_init(2));
    /* Worker 2 starts before worker 3 fails. Both must be reclaimed and
       the original worker must still accept work. */
    pth_test_arm(FAIL_WORKER + round % 4, 3);
    CHECK(!pth_mp_init(4) && pth_sched_count() == 2);
    t = pth_spawn_on(1, NULL, child, &round);
    CHECK(t && pth_join(t, &result) && result == &round);
    CHECK(pth_mp_init(4));
#endif
    t = pth_spawn_on(pth_sched_count() - 1, NULL, child, &round);
    CHECK(t && pth_join(t, &result) && result == &round);
    CHECK(pth_mp_shutdown() && pth_kill() && !IsThreadAFiber());
}

int main(void)
{
    DWORD before, after;
    SIZE_T initial, final;
    for (int i = 0; i < 4; ++i)
        cycle(i);
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &before));
    initial = private_bytes();
    for (int i = 0; i < 32; ++i)
        cycle(i);
    final = private_bytes();
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &after));
    printf("32 cycles: handles %lu -> %lu, private bytes %zu -> %zu\n",
           before, after, initial, final);
    /* Allow a few lazy runtime handles, but catch even one leak per cycle.
       Allocator caches affect private bytes, so report them separately. */
    CHECK(after <= before + 4);
    return 0;
}
