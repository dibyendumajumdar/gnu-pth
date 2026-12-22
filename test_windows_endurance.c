/* Opt-in endurance run: repeat the whole runtime lifecycle and watch
   handle and memory trends. Usage: test_windows_endurance [seconds] */
#include <pth.h>
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno %d, WSA %d)\n", \
            __LINE__, #expr, errno, WSAGetLastError()); \
    exit(1); \
} } while (0)

enum { fibers = 64, sockets = 32, lockers = 16 };

static SIZE_T private_bytes(void)
{
    PROCESS_MEMORY_COUNTERS_EX info;
    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&info,
                               sizeof(info)));
    return info.PrivateUsage;
}

static DWORD handles(void)
{
    DWORD count;
    CHECK(GetProcessHandleCount(GetCurrentProcess(), &count));
    return count;
}

static void *hop(void *arg)
{
    CHECK(pth_yield(NULL) && pth_nap(pth_time(0, 200)));
    return arg;
}

static void free_event(void *arg)
{
    CHECK(pth_event_free(arg, PTH_FREE_THIS));
}

/* Ends by data, timeout, cancellation or managed close, chosen by the caller. */
static void *reader(void *arg)
{
    SOCKET s = *(SOCKET *)arg;
    pth_event_t limit = pth_event(PTH_EVENT_TIME, pth_timeout(0, 2000));
    char byte;
    CHECK(limit && pth_cleanup_push(free_event, limit));
    if (pth_recv_ev(s, &byte, 1, 0, limit) == SOCKET_ERROR)
        CHECK(errno == EINTR || errno == EBADF);
    pth_cleanup_pop(TRUE);
    return arg;
}

static void socket_round(int cycle)
{
    SOCKET s[sockets];
    pth_t t[sockets];
    int i;
    for (i = 0; i < sockets; ++i) {
        struct sockaddr_in addr = {0};
        int len = sizeof(addr), how = (i + cycle) % 4;
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        s[i] = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(s[i] != INVALID_SOCKET && !bind(s[i], (struct sockaddr *)&addr, len));
        CHECK(!getsockname(s[i], (struct sockaddr *)&addr, &len));
        t[i] = pth_spawn(NULL, reader, &s[i]);
        CHECK(t[i] && pth_yield(t[i]));
        if (how == 0)
            CHECK(sendto(s[i], "x", 1, 0, (struct sockaddr *)&addr, len) == 1);
        else if (how == 1)
            CHECK(pth_cancel(t[i]));
        else if (how == 2)
            CHECK(!pth_socket_close(s[i]));
    }
    for (i = 0; i < sockets; ++i) {
        CHECK(pth_join(t[i], NULL));
        if ((i + cycle) % 4 != 2)
            CHECK(!pth_socket_close(s[i]));
    }
}

static pth_mutex_t mutex = PTH_MUTEX_INIT;
static pth_cond_t cond = PTH_COND_INIT;
static long turns;

/* Short timeouts race with releases and notifications from other schedulers. */
static void *locker(void *arg)
{
    int i;
    for (i = 0; i < 20; ++i) {
        pth_event_t limit = pth_event(PTH_EVENT_TIME, pth_timeout(0, 50 * (1 + i % 4)));
        CHECK(limit != NULL);
        if (pth_mutex_acquire(&mutex, FALSE, limit)) {
            ++turns;
            if (i % 5 == 0)
                CHECK(pth_cond_await(&cond, &mutex, limit));
            CHECK(pth_cond_notify(&cond, FALSE) && pth_mutex_release(&mutex));
        }
        CHECK(pth_event_free(limit, PTH_FREE_THIS) && pth_yield(NULL));
    }
    return arg;
}

static void cycle(int number)
{
    pth_t t[fibers];
    int i, n;
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(2 + number % 3));
#endif
    n = pth_sched_count();
    for (i = 0; i < fibers; ++i)
        CHECK((t[i] = pth_spawn_on(i % n, NULL, hop, NULL)) != NULL);
    for (i = 0; i < fibers; ++i)
        CHECK(pth_join(t[i], NULL));
    socket_round(number);
    for (i = 0; i < lockers; ++i)
        CHECK((t[i] = pth_spawn_on(i % n, NULL, locker, NULL)) != NULL);
    for (i = 0; i < lockers; ++i)
        CHECK(pth_join(t[i], NULL));
    CHECK(pth_mp_shutdown() && pth_kill() && !IsThreadAFiber());
}

int main(int argc, char **argv)
{
    ULONGLONG seconds = argc > 1 ? strtoull(argv[1], NULL, 10) : 180;
    ULONGLONG start = GetTickCount64(), report = 0, elapsed = 0;
    DWORD base_handles = 0, peak_handles = 0;
    SIZE_T base_bytes = 0, half_bytes = 0, bytes;
    int cycles = 0;
    CHECK(seconds >= 10);
    puts("seconds cycles handles private-KiB");
    while (elapsed < seconds * 1000) {
        cycle(cycles++);
        elapsed = GetTickCount64() - start;
        /* Allocator caches and lazy runtime handles settle during warmup. */
        if (!base_bytes && elapsed >= seconds * 100) {
            base_handles = handles();
            base_bytes = private_bytes();
        }
        if (!half_bytes && elapsed >= seconds * 500)
            half_bytes = private_bytes();
        if (base_bytes && handles() > peak_handles)
            peak_handles = handles();
        if (elapsed >= report) {
            printf("%7llu %6d %7lu %11zu\n", elapsed / 1000, cycles, handles(),
                   private_bytes() / 1024);
            fflush(stdout);
            report += seconds * 1000 / 12;
        }
    }
    bytes = private_bytes();
    printf("%d cycles, %ld lock turns. Since warmup: handles %lu -> peak %lu, "
           "private bytes %zu -> %zu at half time -> %zu\n", cycles, turns,
           base_handles, peak_handles, base_bytes, half_bytes, bytes);
    /* Private bytes wander by about 150 KiB between samples. A handle
       leaked every cycle, or a few hundred bytes per cycle over a run of
       several minutes, exceeds these limits. */
    CHECK(peak_handles <= base_handles + 8);
    CHECK(bytes <= half_bytes + 512 * 1024);
    return 0;
}
