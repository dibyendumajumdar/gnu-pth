/*
**  test_mutexcontend.c -- high-contention microbenchmark for the cross-scheduler
**  spinlock that guards a pth_mutex.  Many worker threads all hammer ONE shared
**  pth_mutex; its internal spinlock is therefore the contended cross-scheduler
**  lock.  We report throughput with all workers on a SINGLE scheduler
**  (cooperative, so no cross-CPU contention on the spinlock) versus workers
**  spread over N schedulers (real contention), and verify the counter is exact.
**  The ratio quantifies the contended-lock overhead / anti-scaling; it is the
**  number to watch if the adaptive back-off is ever replaced by a parking lock.
**
**  Each run also reports the CPU time consumed and the distribution of the
**  time one pth_mutex_acquire() took.  Ask for more schedulers than there are
**  processors to see the effect of a preempted lock holder (oversubscription):
**
**      test_mutexcontend [schedulers [workers [iterations]]]
**
**  Not a pass/fail test in the usual sense (a benchmark), but it does assert the
**  final counter, so a broken lock fails it.
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include "pth.h"

#ifdef _WIN32
#include <windows.h>
static double now(void)
{
    LARGE_INTEGER t, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}
static double cpu_now(void)
{
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return (  (double)(((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime)
            + (double)(((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 1e7;
}
static int processors(void)
{
    return (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
}
#else
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static double cpu_now(void)
{
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec)
         + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
static int processors(void)
{
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
}
#endif

#ifndef MC_ITERS
#define MC_ITERS 50000
#endif
#define MC_MAXW 256

static pth_mutex_t mx;
static long        counter;
static long        iters;
static float      *waited;   /* microseconds per acquire, [worker][iteration] */

static void *worker(void *arg)
{
    float *mine = waited + (long)(intptr_t)arg * iters;
    long i;
    for (i = 0; i < iters; i++) {
        double t0 = now();
        pth_mutex_acquire(&mx, FALSE, NULL);
        mine[i] = (float)((now() - t0) * 1e6);
        counter++;                       /* the entire critical section */
        pth_mutex_release(&mx);
    }
    return NULL;
}

static int by_value(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static void run(const char *label, int nsched, int nworkers, int report)
{
    pth_t th[MC_MAXW];
    pth_attr_t attr;
    double wall, cpu, ops = (double)nworkers * (double)iters;
    long n = (long)nworkers * iters;
    int i;

    counter = 0;
    attr = pth_attr_new();
    pth_attr_set(attr, PTH_ATTR_JOINABLE, TRUE);
    wall = now();
    cpu = cpu_now();
    for (i = 0; i < nworkers; i++)
        th[i] = pth_spawn_on(i % nsched, attr, worker, (void *)(intptr_t)i);
    for (i = 0; i < nworkers; i++)
        pth_join(th[i], NULL);
    wall = now() - wall;
    cpu = cpu_now() - cpu;
    pth_attr_destroy(attr);
    if (!report)
        return;

    qsort(waited, (size_t)n, sizeof(float), by_value);
    printf("%-22s %8.3f s -> %10.0f ops/s, cpu %.2f s (%.1f cores)\n",
           label, wall, ops / wall, cpu, cpu / wall);
    printf("%-22s acquire us: p50 %.2f  p99 %.2f  p99.9 %.2f  p99.99 %.2f  max %.0f\n",
           "", waited[n / 2], waited[n - 1 - n / 100], waited[n - 1 - n / 1000],
           waited[n - 1 - n / 10000], waited[n - 1]);
}

int main(int argc, char *argv[])
{
    int ns, nw, want;
    char label[64];

    pth_init();
    want = processors();
    if (want < 2) want = 2;
    if (want > 8) want = 8;
    if (argc > 1)
        want = atoi(argv[1]);
    if (!pth_mp_init(want)) {
        printf("SKIP: multi-scheduler (PTH_MP) not built\n");
        pth_kill();
        return 0;
    }
    ns = pth_sched_count();
    nw = argc > 2 ? atoi(argv[2]) : 2 * ns;
    if (nw < 1) nw = 1;
    if (nw > MC_MAXW) nw = MC_MAXW;
    iters = argc > 3 ? atol(argv[3]) : MC_ITERS;
    if (iters < 100) iters = 100;
    waited = (float *)malloc(sizeof(float) * (size_t)nw * (size_t)iters);
    if (waited == NULL)
        return 1;
    pth_mutex_init(&mx);

    printf("processors=%d schedulers=%d workers=%d iters=%ld\n",
           processors(), ns, nw, iters);
    run("", 1, nw, FALSE);               /* warm up */
    run("1 scheduler:", 1, nw, TRUE);    /* no cross-CPU contention */
    sprintf(label, "%d schedulers:", ns);
    run(label, ns, nw, TRUE);            /* real contention */

    pth_mp_shutdown();

    if (counter != (long)nw * iters) {
        printf("counter=%ld (want %ld) -- MISMATCH (lock broken)\n",
               counter, (long)nw * iters);
        pth_kill();
        return 1;
    }
    printf("counter OK (%ld)\nMUTEXCONTEND DONE\n", counter);
    pth_kill();
    return 0;
}
