/* Native Windows contexts and scheduler waits. */
#include "pth_p.h"

#ifdef PTH_WIN_TEST
static volatile LONG fault;

void pth_test_arm(int point, int scheduler)
{
    InterlockedExchange(&fault, point * 256 + scheduler);
}

int pth_test_fail(int point, int scheduler)
{
    LONG expected = point * 256 + scheduler;
    return InterlockedCompareExchange(&fault, 0, expected) == expected;
}
#endif

#if cpp
typedef struct {
    void *fiber;
    void (*entry)(void);
} pth_mctx_t;
#endif

intern int pth_fiber_enter(void)
{
    if (IsThreadAFiber())
        return pth_error(FALSE, EPERM);
    if (!ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH))
        return pth_error(FALSE, EAGAIN);
    return TRUE;
}

/* A broken internal invariant, as opposed to a failure that an API can
   report. Name it before terminating. */
intern void pth_win_fatal(const char *what)
{
    DWORD native = GetLastError();
    fprintf(stderr, "**Pth** FATAL: %s (errno %d, Windows error %lu)\n",
            what, errno, (unsigned long)native);
    abort();
}

intern void pth_fiber_leave(void)
{
    if (!ConvertFiberToThread())
        pth_win_fatal("cannot convert the scheduler fiber back to a thread");
}

static VOID WINAPI fiber_entry(void *arg)
{
    pth_mctx_t *ctx = arg;
    ctx->entry();
    /* Returning from a fiber would terminate the host thread. */
    pth_win_fatal("a fiber entry function returned");
}

intern int pth_fiber_create(pth_mctx_t *ctx, void (*entry)(void), unsigned int reserve)
{
    /* The main context borrows the host fiber. */
    if (!reserve) {
        ctx->fiber = GetCurrentFiber();
        return TRUE;
    }
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_FIBER, pth_sched_id()))
        return FALSE;
#endif
    ctx->entry = entry;
    ctx->fiber = CreateFiberEx(16384, reserve, FIBER_FLAG_FLOAT_SWITCH,
                               fiber_entry, ctx);
    return ctx->fiber != NULL;
}

intern void pth_fiber_release(pth_t t)
{
    if (t->mctx.entry && t->mctx.fiber) {
        DeleteFiber(t->mctx.fiber);
        t->mctx.fiber = NULL;
    }
}

intern void pth_mctx_switch(pth_mctx_t *from, pth_mctx_t *to)
{
    DWORD error = GetLastError();
    int saved = errno;
    SwitchToFiber(to->fiber);
    errno = saved;
    SetLastError(error);
}

intern void pth_win_walltime(pth_time_t *tv)
{
    FILETIME ft;
    ULARGE_INTEGER ticks;
    GetSystemTimePreciseAsFileTime(&ft);
    ticks.LowPart = ft.dwLowDateTime;
    ticks.HighPart = ft.dwHighDateTime;
    /* FILETIME counts 100 ns intervals since 1601. */
    ticks.QuadPart -= 116444736000000000ULL;
    tv->tv_sec = (long)(ticks.QuadPart / 10000000);
    tv->tv_usec = (long)(ticks.QuadPart % 10000000 / 10);
}

static int64_t monotonic_us(void)
{
    LARGE_INTEGER counter, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&counter);
    return counter.QuadPart / freq.QuadPart * 1000000 +
           counter.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart;
}

intern void pth_win_monotonic(pth_time_t *tv)
{
    int64_t us = monotonic_us();
    tv->tv_sec = (long)(us / 1000000);
    tv->tv_usec = (long)(us % 1000000);
}

static int64_t as_us(pth_time_t tv)
{
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

intern int pth_fiber_nap(pth_time_t duration)
{
    static pth_key_t key = PTH_KEY_INIT;
    pth_event_t ev;
    int64_t us = as_us(duration);
    if (us <= 0)
        return pth_error(FALSE, EINVAL);
    ev = pth_event(PTH_EVENT_TIME | PTH_MODE_STATIC, &key, duration);
    if (!ev)
        return FALSE;
    ev->deadline_us = monotonic_us() + us;
    return pth_wait(ev) > 0;
}

int pth_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (!req)
        return pth_error(-1, EFAULT);
    if (req->tv_sec < 0 || req->tv_sec > LONG_MAX ||
        req->tv_nsec < 0 || req->tv_nsec >= 1000000000)
        return pth_error(-1, EINVAL);
    if ((req->tv_sec || req->tv_nsec) &&
        !pth_nap(pth_time((long)req->tv_sec, (req->tv_nsec + 999) / 1000)))
        return -1;
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}

int pth_usleep(unsigned int us)
{
    return !us || pth_nap(pth_time(us / 1000000, us % 1000000)) ? 0 : -1;
}

unsigned int pth_sleep(unsigned int sec)
{
    if (sec > LONG_MAX)
        return pth_error(sec, EINVAL);
    return !sec || pth_nap(pth_time(sec, 0)) ? 0 : sec;
}

/* Synchronization events are marked by the wakeup inbox. */
static int event_ready(pth_event_t ev, int64_t wall, int64_t now, int64_t *delay)
{
    int64_t left;
    switch (ev->ev_type) {
    case PTH_EVENT_TIME:
        left = ev->deadline_us ? ev->deadline_us - now : as_us(ev->ev_args.TIME.tv) - wall;
        if (left <= 0)
            return TRUE;
        break;
    case PTH_EVENT_FUNC:
        if (ev->ev_args.FUNC.func(ev->ev_args.FUNC.arg))
            return TRUE;
        left = as_us(ev->ev_args.FUNC.tv);
        break;
    case PTH_EVENT_MSG: {
        /* Also asks pth_msgport_put() to notify this scheduler. */
        return pth_msgport_ready(ev->ev_args.MSG.mp);
    }
    case PTH_EVENT_TID:
        return ev->ev_args.TID.tid ? ev->ev_args.TID.tid->state == ev->ev_goal
                                   : pth_pqueue_elements(&pth_DQ) > 0;
    default:
        return FALSE;
    }
    if (left < *delay)
        *delay = left;
    return FALSE;
}

#ifdef PTH_MP
/* Blocking and being woken through the loopback pair costs both sides
   about 100 microseconds. Work often arrives sooner than that, so watch
   the inboxes briefly first. Producers send nothing meanwhile. */
#ifndef PTH_IDLE_SPIN_US
#define PTH_IDLE_SPIN_US 50
#endif
static int idle_spin(pth_gsched_t *g, int64_t limit)
{
    int64_t until = monotonic_us() + pth_util_min(limit, PTH_IDLE_SPIN_US);
    do {
        if (pth_atomic_ptr_load(&g->wakebox) || pth_atomic_ptr_load(&g->inbox) ||
            (!g->stop && pth_atomic_load(&g->stop_requested))) {
            /* The caller looks at everything, so no nudge is outstanding. */
            pth_atomic_store(&g->nudged, 0);
            return TRUE;
        }
        /* A notification with nothing in the inboxes, such as a message
           on a port: the caller rescans its waiters and may spin again. */
        if (g->nudged && pth_atomic_xchg(&g->nudged, 0))
            return 2;
        /* Give way to any thread that is ready to run on this processor,
           such as a preempted lock holder. Returns at once otherwise. */
        SwitchToThread();
    } while (monotonic_us() < until);
    return FALSE;
}
#endif

void pth_sched_eventmanager(pth_time_t *snapshot, int poll)
{
    pth_t t, next;
#ifdef PTH_MP
    int armed = FALSE, spun = FALSE;
#endif
    for (;;) {
        int timeout = -1;
        int64_t delay = INT64_MAX;
        pth_time_t wall;
        int64_t now = monotonic_us();
        if (poll)
            pth_wepoll_wait(pth_gsched_active, 0);
        pth_time_set(&wall, PTH_TIME_NOW);
        if (pth_gsched_drain(pth_gsched_active))
            poll = TRUE;
        for (t = pth_pqueue_head(&pth_WQ); t; t = next) {
            pth_event_t ev = t->events;
            int ready = pth_cancel_actionable(t);
            next = pth_pqueue_walk(&pth_WQ, t, PTH_WALK_NEXT);
            if (ev) {
                do {
                    if (ev->ev_status == PTH_STATUS_PENDING &&
                        event_ready(ev, as_us(wall), now, &delay))
                        ev->ev_status = PTH_STATUS_OCCURRED;
                    if (ev->ev_status != PTH_STATUS_PENDING)
                        ready = TRUE;
                    ev = ev->ev_next;
                } while (ev != t->events);
            }
            if (ready) {
                pth_wepoll_detach(t->events);
                pth_pqueue_delete(&pth_WQ, t);
                t->state = PTH_STATE_READY;
                pth_pqueue_insert(&pth_RQ, t->prio + 1, t);
                poll = TRUE;
            }
        }
        if (poll) {
#ifdef PTH_MP
            pth_atomic_store(&pth_gsched_active->sleeping, 0);
#endif
            pth_win_monotonic(snapshot);
            return;
        }
        if (delay != INT64_MAX) {
            delay -= monotonic_us() - now;
            if (delay <= 0)
                continue;
            timeout = (int)pth_util_min((delay + 999) / 1000, INT_MAX);
        }
#ifdef PTH_MP
        /* Producers skip the notification unless this flag is set. Anything
           published before it was set may have gone unannounced, so look
           at everything once more before blocking. */
        if (!armed) {
            if (!spun) {
                int found = idle_spin(pth_gsched_active, delay);
                spun = (found != 2);
                if (found)
                    continue;
            }
            pth_atomic_store(&pth_gsched_active->sleeping, 1);
            armed = TRUE;
            continue;
        }
        pth_wepoll_wait(pth_gsched_active, timeout);
        pth_atomic_store(&pth_gsched_active->sleeping, 0);
        armed = spun = FALSE;
#else
        pth_wepoll_wait(pth_gsched_active, timeout);
#endif
    }
}
