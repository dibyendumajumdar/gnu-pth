/* A remote release dequeues a waiter whose own event has already fired. */
#include "pth.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

enum { MUTEX, RWLOCK, rounds = 16 };
static pth_mutex_t mutex = PTH_MUTEX_INIT;
static pth_rwlock_t rwlock = PTH_RWLOCK_INIT;
static HANDLE held, go, done;
static volatile LONG armed;
static int kind;

static int acquire(int exclusive, pth_event_t ev)
{
    if (kind == MUTEX)
        return pth_mutex_acquire(&mutex, FALSE, ev);
    return pth_rwlock_acquire(&rwlock, exclusive ? PTH_RWLOCK_RW : PTH_RWLOCK_RD, FALSE, ev);
}

static int release(void)
{
    return kind == MUTEX ? pth_mutex_release(&mutex) : pth_rwlock_release(&rwlock);
}

/* Stalls scheduler 1 in the OS until the waiter's scheduler asks for the release. */
static void *holder(void *arg)
{
    CHECK(acquire(TRUE, NULL));
    SetEvent(held);
    CHECK(WaitForSingleObject(go, 10000) == WAIT_OBJECT_0);
    CHECK(release());
    SetEvent(done);
    return NULL;
}

/* Runs in the waiter's scheduler after it has drained its inbox for this
   pass. The release therefore lands between the waiter becoming ready
   and its wakeup message being delivered. */
static int fire(void *arg)
{
    if (InterlockedCompareExchange(&armed, 0, 1) != 1)
        return FALSE;
    SetEvent(go);
    CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
    return TRUE;
}

/* The lock was handed over although the waiter's own event fired too.
   It exits at once, so the late wakeup message finds a dead thread. */
static void *waiter(void *arg)
{
    pth_event_t ev = pth_event(PTH_EVENT_FUNC, fire, NULL, pth_time(0, 1000));
    CHECK(ev && acquire(TRUE, ev));
    CHECK(pth_event_status(ev) == PTH_STATUS_OCCURRED);
    CHECK(release() && pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}

/* Queued behind the waiter. Nobody else will wake it. */
static void *heir(void *arg)
{
    pth_event_t ev = pth_event(PTH_EVENT_TIME, pth_timeout(3, 0));
    CHECK(ev && acquire(FALSE, ev) && release());
    CHECK(pth_event_free(ev, PTH_FREE_THIS));
    return NULL;
}

int main(void)
{
    pth_attr_t detached;
    int round;
    held = CreateEvent(NULL, FALSE, FALSE, NULL);
    go = CreateEvent(NULL, FALSE, FALSE, NULL);
    done = CreateEvent(NULL, FALSE, FALSE, NULL);
    CHECK(held && go && done && pth_init() && pth_mp_init(3));
    detached = pth_attr_new();
    CHECK(detached && pth_attr_set(detached, PTH_ATTR_JOINABLE, FALSE));
    for (round = 0; round < rounds; ++round) {
        pth_t h, w, u;
        kind = round % 2;
        CHECK((h = pth_spawn_on(1, NULL, holder, NULL)) != NULL);
        while (WaitForSingleObject(held, 0) != WAIT_OBJECT_0)
            CHECK(pth_nap(pth_time(0, 1000)));
        /* Alternate so a freed control block also receives the late wakeup. */
        w = pth_spawn_on(2, round & 2 ? detached : NULL, waiter, NULL);
        CHECK(w && pth_nap(pth_time(0, 20000)));
        CHECK((u = pth_spawn_on(0, NULL, heir, NULL)) != NULL);
        CHECK(pth_nap(pth_time(0, 20000)));
        InterlockedExchange(&armed, 1);
        CHECK(pth_join(u, NULL) && pth_join(h, NULL));
        if (!(round & 2))
            CHECK(pth_join(w, NULL));
    }
    CHECK(pth_attr_destroy(detached));
    CHECK(pth_mp_shutdown() && pth_kill());
    puts("ALL WAKE RACE TESTS PASSED");
    return 0;
}
