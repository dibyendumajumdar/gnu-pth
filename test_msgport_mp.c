/* Cross-scheduler message ports: a receiver on scheduler 0 waits on a port
   while senders on other schedulers pth_msgport_put() into it. Verifies
   every message is delivered (count + checksum) with no lost-wakeup hang,
   exercising the spinlock protection and the put()-side scheduler kick.

   A put notifies only the schedulers that have a thread waiting on the
   port. Two further cases check that this misses nobody: receivers on
   two schedulers sharing one port, and two threads on different
   schedulers exchanging a message through a pair of ports. A missed
   notification hangs the test or, where a watchdog recovers it, makes
   the exchange exceed its time limit. */
#include "pth.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define NSCHED 4
#define NSEND  3            /* senders on schedulers 1..3 */
#define NPER   500
#define NTOTAL (NSEND*NPER)

static pth_msgport_t port;

static void *sender(void *arg)
{
    intptr_t base = (intptr_t)arg;      /* 1..NSEND */
    int i;
    for (i = 0; i < NPER; i++) {
        pth_message_t *m = (pth_message_t *)malloc(sizeof(pth_message_t));
        m->m_replyport = NULL;
        m->m_size      = 0;
        m->m_data      = (void *)(base*1000 + i);
        pth_msgport_put(port, m);
        if ((i & 63) == 0)
            pth_yield(NULL);    /* interleave so the receiver really blocks */
    }
    return NULL;
}

/* ---- several schedulers waiting on one port ---- */
#define NSHARED 600
static pth_msgport_t shared;
static long shared_got[NSCHED];

static void *shared_receiver(void *arg)
{
    static pth_key_t keys[NSCHED] = { PTH_KEY_INIT, PTH_KEY_INIT, PTH_KEY_INIT, PTH_KEY_INIT };
    int id = (int)(intptr_t)arg;
    for (;;) {
        pth_event_t ev = pth_event(PTH_EVENT_MSG|PTH_MODE_STATIC, &keys[id], shared);
        pth_message_t *m;
        pth_wait(ev);
        while ((m = pth_msgport_get(shared)) != NULL) {
            if (m->m_data == NULL)       /* stop marker, one per receiver */
                return NULL;
            shared_got[id]++;
            pth_yield(NULL);             /* let the other receiver compete */
        }
    }
}

static int test_shared(void)
{
    static pth_message_t msgs[NSHARED], stop[2];
    pth_t r1, r2;
    int i;
    shared = pth_msgport_create("shared");
    r1 = pth_spawn_on(1, NULL, shared_receiver, (void *)(intptr_t)1);
    r2 = pth_spawn_on(2, NULL, shared_receiver, (void *)(intptr_t)2);
    if (r1 == NULL || r2 == NULL)
        return 1;
    for (i = 0; i < NSHARED; i++) {
        msgs[i].m_data = &msgs[i];
        pth_msgport_put(shared, &msgs[i]);
        if ((i & 7) == 0)
            pth_nap(pth_time(0, 200));   /* let both receivers park again */
    }
    /* messages are delivered in order, so the markers arrive last */
    for (i = 0; i < 2; i++) {
        stop[i].m_data = NULL;
        pth_msgport_put(shared, &stop[i]);
    }
    pth_join(r1, NULL);
    pth_join(r2, NULL);
    pth_msgport_destroy(shared);
    printf("shared   : %ld + %ld (want %d) %s\n", shared_got[1], shared_got[2], NSHARED,
           shared_got[1] + shared_got[2] == NSHARED ? "OK" : "FAIL");
    return shared_got[1] + shared_got[2] != NSHARED;
}

/* ---- request and reply between two schedulers ---- */
#define NROUND 4000
#define ROUND_LIMIT 10                   /* seconds */
static pth_msgport_t ask, answer;

static void *echo(void *arg)
{
    static pth_key_t key = PTH_KEY_INIT;
    int i;
    (void)arg;
    for (i = 0; i < NROUND; i++) {
        pth_event_t ev = pth_event(PTH_EVENT_MSG|PTH_MODE_STATIC, &key, ask);
        pth_message_t *m;
        while ((m = pth_msgport_get(ask)) == NULL)
            pth_wait(ev);
        pth_msgport_reply(m);
    }
    return NULL;
}

static int test_exchange(void)
{
    static pth_key_t key = PTH_KEY_INIT;
    pth_message_t msg;
    time_t start = time(NULL);
    long took;
    pth_t t;
    int i;
    ask = pth_msgport_create("ask");
    answer = pth_msgport_create("answer");
    msg.m_replyport = answer;
    if ((t = pth_spawn_on(3, NULL, echo, NULL)) == NULL)
        return 1;
    for (i = 0; i < NROUND; i++) {
        pth_event_t ev = pth_event(PTH_EVENT_MSG|PTH_MODE_STATIC, &key, answer);
        pth_msgport_put(ask, &msg);
        while (pth_msgport_get(answer) == NULL)
            pth_wait(ev);
    }
    pth_join(t, NULL);
    pth_msgport_destroy(ask);
    pth_msgport_destroy(answer);
    took = (long)(time(NULL) - start);
    printf("exchange : %d round trips in about %ld s (limit %d) %s\n", NROUND, took,
           ROUND_LIMIT, took <= ROUND_LIMIT ? "OK" : "FAIL");
    return took > ROUND_LIMIT;
}

int main(void)
{
    pth_attr_t attr;
    static pth_key_t evk = PTH_KEY_INIT;
    long got = 0, sum = 0, expect_sum = 0;
    int s, i, fails = 0;

    pth_init();
    if (!pth_mp_init(NSCHED)) { fprintf(stderr, "no PTH_MP\n"); return 1; }
    attr = pth_attr_new();
    pth_attr_set(attr, PTH_ATTR_JOINABLE, FALSE);

    port = pth_msgport_create("test-port");

    for (s = 1; s <= NSEND; s++) {
        if (pth_spawn_on(s, attr, sender, (void *)(intptr_t)s) == NULL) {
            fprintf(stderr, "spawn_on(%d) failed\n", s); return 1;
        }
        for (i = 0; i < NPER; i++)
            expect_sum += s*1000 + i;
    }

    /* receive loop: block on the port, then drain everything available */
    while (got < NTOTAL) {
        pth_event_t ev = pth_event(PTH_EVENT_MSG|PTH_MODE_STATIC, &evk, port);
        pth_message_t *m;
        pth_wait(ev);
        while ((m = pth_msgport_get(port)) != NULL) {
            got++;
            sum += (long)(intptr_t)m->m_data;
            free(m);
        }
    }

    pth_msgport_destroy(port);
    pth_attr_destroy(attr);
    fails += test_shared();
    fails += test_exchange();
    pth_mp_shutdown();

    printf("received : %ld (want %d) %s\n", got, NTOTAL, got==NTOTAL ? "OK":"FAIL");
    printf("checksum : %ld (want %ld) %s\n", sum, expect_sum, sum==expect_sum ? "OK":"FAIL");
    if (got != NTOTAL) fails++;
    if (sum != expect_sum) fails++;
    printf(fails==0 ? "ALL MSGPORT-MP TESTS PASSED\n" : "%d MSGPORT-MP TESTS FAILED\n", fails);
    return fails==0 ? 0 : 1;
}
